// What the guest mixer thread waits for, and on Android the game's helper sound
// thread too. Only those two record, each for itself; other threads just mark the
// objects they signal. Their timers log the result.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#if defined(__linux__)
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace rex::audio::wait_trace {

enum class Kind : uint8_t {
  kObject,
  kObjects,
  kSignalAndWait,
  kCriticalSection,
  kSpinLock,
  kSleep,
  kYield,
  kVoiceLock,
  kXma,
  kSubmit,
  kKernelLock,
};

inline const char* Name(Kind kind) {
  static constexpr const char* kNames[] = {
      "wait for one object", "wait for several objects", "signal and wait",
      "critical section",    "spin lock",                "sleep",
      "yield",               "voice lock",               "XMA decoder",
      "sound submit",        "kernel object lock"};
  return kNames[size_t(kind)];
}

inline int64_t Now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

inline uint32_t ThreadId() {
#if defined(__linux__)
  thread_local const uint32_t id = uint32_t(syscall(SYS_gettid));
  return id;
#else
  return 0;
#endif
}

// Set once the mixer is being traced; objects are only marked from then on.
// Defined in rexruntime, so every library sees the same one.
extern std::atomic<bool> g_enabled;

// The last signal of a waitable object.
struct SignalMark {
  std::atomic<uint32_t> thread{0};
  std::atomic<uint32_t> entry{0};  // where that guest thread started
  std::atomic<int64_t> time{0};

  void Set(uint32_t guest_entry) {
    thread.store(ThreadId(), std::memory_order_relaxed);
    entry.store(guest_entry, std::memory_order_relaxed);
    time.store(Now(), std::memory_order_release);
  }
};

struct Waker {
  uint32_t thread = 0, entry = 0, count = 0;
  // Only for signals seen during the wait: how long until the signal, and from
  // the signal until the mixer ran again.
  uint32_t timed = 0;
  int64_t until_signal = 0, after_signal = 0;
};

struct Site {
  Kind kind = Kind::kObject;
  std::array<uint32_t, 3> callers{};  // guest return addresses, nearest first
  uint32_t count = 0;
  int64_t total = 0, longest = 0;
  std::array<Waker, 3> wakers{};
};

struct Recorder {
  // The mixer's guest registers and memory, to name the calling game code.
  const uint64_t* guest_lr = nullptr;
  const uint64_t* guest_sp = nullptr;
  const uint8_t* guest_memory = nullptr;
  uint32_t stack_top = 0;  // r1 before the callback; every guest frame is below it

  std::array<Site, 48> sites{};
  uint32_t site_count = 0;
  int64_t traced = 0, untracked = 0;  // untracked: the site table was full

  // The wait in progress.
  int depth = 0;
  uint32_t waker = 0, waker_entry = 0;
  int64_t signal_time = 0;  // 0 for a lock: the holder, not a signal

  // The helper is measured in rounds, from leaving its idle wait until it is
  // back in it. `idle` is that wait's guest return address (0 for the mixer).
  uint32_t idle = 0;
  // `woke` is the time from the signal until the thread ran again, or -1.
  void (*round)(void* owner, bool begin, int64_t woke) = nullptr;
  void* owner = nullptr;

  uint32_t Load(uint32_t address) const {
    uint32_t value;
    __builtin_memcpy(&value, guest_memory + address, sizeof(value));
    return __builtin_bswap32(value);
  }

  // The kernel call's return address, then two more from the guest stack. The
  // game's wait wrappers make the first one alike for unrelated waits.
  std::array<uint32_t, 3> Callers() const {
    std::array<uint32_t, 3> callers{};
    if (guest_lr) callers[0] = uint32_t(*guest_lr);
    if (!guest_sp || !guest_memory) return callers;
    const auto on_stack = [this](uint32_t sp) {
      return !(sp & 3) && sp > 16 && sp < stack_top && stack_top - sp < 128 * 1024;
    };
    uint32_t sp = uint32_t(*guest_sp);
    for (size_t i = 1; i < callers.size(); ++i) {
      if (!on_stack(sp)) break;
      const uint32_t back = Load(sp);
      if (back <= sp || !on_stack(back)) break;
      callers[i] = Load(back - 8);  // where Xbox 360 prologues keep LR
      sp = back;
    }
    return callers;
  }

  void Add(Kind kind, const std::array<uint32_t, 3>& callers, int64_t start, int64_t end) {
    const int64_t time = end - start;
    Site* site = nullptr;
    for (uint32_t i = 0; i < site_count; ++i) {
      if (sites[i].kind == kind && sites[i].callers == callers) {
        site = &sites[i];
        break;
      }
    }
    if (!site && site_count < sites.size()) {
      site = &sites[site_count++];
      *site = Site{};
      site->kind = kind;
      site->callers = callers;
    }
    traced += time;
    if (!site) {
      untracked += time;
    } else {
      ++site->count;
      site->total += time;
      site->longest = std::max(site->longest, time);
      // A signal from before the wait did not end it.
      if (waker && (!signal_time || signal_time >= start)) {
        for (Waker& slot : site->wakers) {
          if (slot.count && (slot.thread != waker || slot.entry != waker_entry)) continue;
          slot.thread = waker;
          slot.entry = waker_entry;
          ++slot.count;
          if (signal_time) {
            ++slot.timed;
            slot.until_signal += signal_time - start;
            slot.after_signal += end - signal_time;
          }
          break;
        }
      }
    }
    waker = waker_entry = 0;
    signal_time = 0;
  }

  void Reset() {
    site_count = 0;
    traced = untracked = 0;
  }
};

// Non-null on the mixer thread while it runs the guest callback, and on the
// helper thread for good. Also in rexruntime: the game's own library times the
// voice lock through it.
extern constinit thread_local Recorder* t_recorder;

// Times one wait. Inside another Scope it does nothing, so the outer name wins.
class Scope {
 public:
  explicit Scope(Kind kind, uint32_t caller = 0) : recorder_(t_recorder), kind_(kind) {
    if (!recorder_ || recorder_->depth++) return;
    callers_ = recorder_->Callers();
    if (caller) callers_ = {caller, 0, 0};
    start_ = Now();
    if (recorder_->idle && kind == Kind::kObject && callers_[0] == recorder_->idle) {
      idle_ = true;
      recorder_->round(recorder_->owner, false, -1);
      return;
    }
    outer_ = true;
  }
  ~Scope() {
    if (!recorder_) return;
    --recorder_->depth;
    if (outer_) recorder_->Add(kind_, callers_, start_, Now());
    if (idle_) {
      // A signal from before the wait did not wake it.
      const int64_t signaled = recorder_->signal_time;
      recorder_->waker = recorder_->waker_entry = 0;
      recorder_->signal_time = 0;
      recorder_->round(recorder_->owner, true, signaled >= start_ ? Now() - signaled : -1);
    }
  }
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;

 private:
  Recorder* recorder_;
  Kind kind_;
  bool outer_ = false;
  bool idle_ = false;
  std::array<uint32_t, 3> callers_{};
  int64_t start_ = 0;
};

// A wait that just ended on this object. Of several, the latest signal counts.
inline void Woken(const SignalMark& mark) {
  Recorder* recorder = t_recorder;
  if (!recorder) return;
  const int64_t time = mark.time.load(std::memory_order_acquire);
  if (time <= recorder->signal_time) return;
  recorder->signal_time = time;
  recorder->waker = mark.thread.load(std::memory_order_relaxed);
  recorder->waker_entry = mark.entry.load(std::memory_order_relaxed);
}

#if defined(__ANDROID__)
// Starts measuring the calling thread as the mixer's helper. The pointers are its
// guest registers and memory; `idle` is described at Recorder::idle.
void TraceHelper(const uint64_t* guest_lr, const uint64_t* guest_sp, const uint8_t* guest_memory,
                 uint32_t idle);
#endif

// The thread that held a lock the mixer is about to wait for, and the game
// function it took the lock in.
inline void HeldBy(uint32_t thread, uint32_t function) {
  if (Recorder* recorder = t_recorder) {
    recorder->waker = thread;
    recorder->waker_entry = function;
  }
}

}  // namespace rex::audio::wait_trace
