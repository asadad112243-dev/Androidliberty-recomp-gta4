/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#if defined(__ANDROID__)
#include <sys/resource.h>
#include <android/log.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <sched.h>
#include <unistd.h>
#endif
#include <algorithm>
#include <array>
#include <chrono>
#include <atomic>
#include <optional>
#include <string>
#include <rex/assert.h>
#include <rex/audio/audio_driver.h>
#include <rex/audio/audio_system.h>
#include <rex/audio/flags.h>
#include <rex/audio/sound_log.h>
#include <rex/audio/wait_trace.h>
#include <rex/audio/xma/decoder.h>
#include <rex/dbg.h>
#include <rex/diagnostics/gta4_transition.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/memory/ring_buffer.h>
#include <rex/ppc/context.h>
#include <rex/stream.h>
#include <rex/string/buffer.h>
#include <rex/system/thread_state.h>
#include <rex/thread.h>
#include <rex/cvar.h>
#include <rex/platform.h>

#if REX_PLATFORM_MAC && !REX_PLATFORM_IOS
#include <pthread/qos.h>
#endif

// Each guest audio block is 256 samples (~5.3 ms at 48 kHz) and the queue
// runs full, so the depth is the audio latency: 64 blocks lagged ~340 ms
// behind the picture on Android. 32 (~170 ms) removes the noticeable delay;
// 16 (~85 ms) was lower still but stuttered briefly with the game's frame
// hitches, on the Retroid Pocket 5 and on a Snapdragon 8 Elite phone.
REXCVAR_DEFINE_INT32(
    audio_maxqframes, REX_PLATFORM_ANDROID ? 32 : 64, "Audio",
    "Maximum buffered guest audio blocks (range 1-64). The backend selects the initial depth.");

// As with normal Microsoft, there are like twelve different ways to access
// the audio APIs. Early games use XMA*() methods almost exclusively to touch
// decoders. Later games use XAudio*() and direct memory writes to the XMA
// structures (as opposed to the XMA* calls), meaning that we have to support
// both.
//
// For ease of implementation, most audio related processing is handled in
// AudioSystem, and the functions here call off to it.
// The XMA*() functions just manipulate the audio system in the guest context
// and let the normal AudioSystem handling take it, to prevent duplicate
// implementations. They can be found in xboxkrnl_audio_xma.cc

#include "handoff_trace.inc"

namespace rex::audio {

namespace {

// Logs what the output counted, every 10 s with any silence. Runs on the audio
// worker, between blocks: the output's own callback must not log.
class OutputReporter {
 public:
  void Poll() {
    const auto now = std::chrono::steady_clock::now();
    if (now - start_ < std::chrono::seconds(10)) return;
    AudioOutputStats& stats = g_audio_output_stats;
    const uint32_t filled = stats.filled.exchange(0, std::memory_order_relaxed);
    const uint32_t silent = stats.silent.exchange(0, std::memory_order_relaxed);
    const uint32_t lowest = stats.lowest_queued.exchange(UINT32_MAX, std::memory_order_relaxed);
    const uint64_t gap = stats.longest_gap_ns.exchange(0, std::memory_order_relaxed);
    if (silent) {
      REXAPU_WARN(
          "audio: {} of {} blocks were silence (no guest frame ready), {} queued, lowest {}; "
          "longest wait between output callbacks {:.0f} ms; {:.1f} s",
          silent, silent + filled, stats.queued.load(std::memory_order_relaxed), lowest, gap / 1e6,
          std::chrono::duration<double>(now - start_).count());
    }
    start_ = now;
  }

 private:
  std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
};

}  // namespace

#if defined(__ANDROID__)
namespace {

// Guest blocks handed to the output, for the mixer's log line. Fewer than the
// blocks mixed means some callbacks returned without sound.
std::atomic<uint32_t> g_blocks_submitted{0};

// Logs every 10 s how long the guest mixer takes per block, beside the output's
// "blocks were silence" line. A block is 5.3 ms of sound. CPU time close to the
// total means the mixer is slow; far below it means the mixer is waiting, and
// the "mixer-wait" lines say on what (see wait_trace.h).
class MixerTimer {
 public:
  explicit MixerTimer(bool helper = false) : helper_(helper) {}

  ~MixerTimer() {
    if (schedstat_ >= 0) close(schedstat_);
  }

  // On the measured thread, before the first block.
  void Attach(const uint64_t* guest_lr, const uint64_t* guest_sp, const uint8_t* guest_memory) {
    waits_.guest_lr = guest_lr;
    waits_.guest_sp = guest_sp;
    waits_.guest_memory = guest_memory;
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/schedstat", int(gettid()));
    schedstat_ = open(path, O_RDONLY | O_CLOEXEC);
    wait_trace::g_enabled.store(true, std::memory_order_relaxed);
  }

  // Helper only: a block is a round between two idle waits.
  void AttachHelper(uint32_t idle) {
    waits_.idle = idle;
    waits_.owner = this;
    waits_.round = [](void* owner, bool begin, int64_t woke) {
      auto* timer = static_cast<MixerTimer*>(owner);
      if (!begin) return timer->End();
      timer->wake_us_ = woke >= 0 ? uint32_t(woke / 1000) : 0;
      if (woke >= 0) {
        timer->woke_ += woke;
        ++timer->wakes_;
      }
      timer->Begin();
    };
    wait_trace::t_recorder = &waits_;  // so that its first idle wait is seen
  }

  void Begin() {
    running_ = true;
    traced_start_ = waits_.traced;
    queued_start_ = QueuedTime();
    getrusage(RUSAGE_THREAD, &usage_start_);
    // The helper is measured from inside its own guest frame.
    waits_.stack_top = uint32_t(*waits_.guest_sp) + (helper_ ? 16 : 0);
    waits_.depth = 0;
    wait_trace::t_recorder = &waits_;
    wall_start_ = Now(CLOCK_MONOTONIC);
    cpu_start_ = Now(CLOCK_THREAD_CPUTIME_ID);
  }

  void End() {
    if (!running_) return;
    running_ = false;
    const int64_t now = Now(CLOCK_MONOTONIC);
    // The helper stays traced, to see who ends its idle wait.
    if (!helper_) wait_trace::t_recorder = nullptr;
    const int64_t queued = QueuedTime() - queued_start_;
    queued_ += queued;
    rusage usage{};
    getrusage(RUSAGE_THREAD, &usage);
    gave_up_ += usage.ru_nvcsw - usage_start_.ru_nvcsw;
    pushed_off_ += usage.ru_nivcsw - usage_start_.ru_nivcsw;
    const int64_t block = now - wall_start_;
    wall_ += block;
    longest_ = std::max(longest_, block);
    // A block holds 256 samples at 48 kHz.
    if (block > 5'333'333) ++late_;
    const int64_t cpu = Now(CLOCK_THREAD_CPUTIME_ID) - cpu_start_;
    cpu_ += cpu;
    ++blocks_;
    const int core = sched_getcpu();
    if (sound_log::Active()) {
      sound_log::Work work;
      work.start_ns = wall_start_;
      work.wall_us = uint32_t(block / 1000);
      work.cpu_us = uint32_t(cpu / 1000);
      work.queued_us = uint32_t(queued / 1000);
      work.waited_us = uint32_t((waits_.traced - traced_start_) / 1000);
      work.wake_us = wake_us_;
      work.core = core;
      helper_ ? sound_log::Helper(work) : sound_log::Mixer(work);
    }
    if (core >= 0 && core < int(cores_.size())) ++cores_[core];
    if (!report_start_) report_start_ = now;
    if (now - report_start_ < 10'000'000'000LL) return;

    std::string cores;
    for (size_t i = 0; i < cores_.size(); ++i) {
      if (cores_[i]) cores += " " + std::to_string(i) + ":" + std::to_string(cores_[i]);
    }
    if (helper_) {
      REXAPU_WARN(
          "helper: {} rounds in {:.1f} s, {:.2f} ms each ({:.2f} ms on CPU), {} over 5.3 ms, "
          "longest {:.1f} ms; ran {:.2f} ms after being signaled; rounds per core:{}",
          blocks_, (now - report_start_) / 1e9, wall_ / 1e6 / blocks_, cpu_ / 1e6 / blocks_, late_,
          longest_ / 1e6, wakes_ ? woke_ / 1e6 / wakes_ : 0.0, cores);
    } else {
      const uint64_t kicks = g_xma_kick_stats.kicks.exchange(0, std::memory_order_relaxed);
      const uint64_t kick_ns = g_xma_kick_stats.ns.exchange(0, std::memory_order_relaxed);
      const uint64_t longest_kick =
          g_xma_kick_stats.longest_ns.exchange(0, std::memory_order_relaxed);
      REXAPU_WARN(
          "mixer: {} blocks in {:.1f} s, {:.2f} ms each ({:.2f} ms on CPU), {} over 5.3 ms, longest "
          "{:.1f} ms, {} submitted; sound decoding {} requests, {:.0f} ms in all, longest {:.1f} ms; "
          "blocks per core:{}",
          blocks_, (now - report_start_) / 1e9, wall_ / 1e6 / blocks_, cpu_ / 1e6 / blocks_, late_,
          longest_ / 1e6, g_blocks_submitted.exchange(0, std::memory_order_relaxed), kicks,
          kick_ns / 1e6, longest_kick / 1e6, cores);
    }
    ReportWaits();
    report_start_ = now;
    wall_ = cpu_ = longest_ = 0;
    blocks_ = late_ = 0;
    cores_.fill(0);
    waits_.Reset();
    queued_ = gave_up_ = pushed_off_ = 0;
    woke_ = 0;
    wakes_ = 0;
  }

 private:
  // Time this thread has spent ready to run with no core free, or 0 if the
  // kernel does not say.
  int64_t QueuedTime() const {
    char text[96];
    const ssize_t size = schedstat_ >= 0 ? pread(schedstat_, text, sizeof(text) - 1, 0) : -1;
    if (size <= 0) return 0;
    text[size] = 0;
    long long ran = 0, queued = 0;
    return std::sscanf(text, "%lld %lld", &ran, &queued) == 2 ? queued : 0;
  }

  static std::string ThreadName(uint32_t tid) {
    char path[64], name[32] = "gone";
    std::snprintf(path, sizeof(path), "/proc/self/task/%u/comm", tid);
    if (const int file = open(path, O_RDONLY | O_CLOEXEC); file >= 0) {
      const ssize_t size = read(file, name, sizeof(name) - 1);
      close(file);
      if (size > 0) name[name[size - 1] == '\n' ? size - 1 : size] = 0;
    }
    return name;
  }

  void ReportWaits() {
    const double per_block = 1e6 * blocks_;
    const char* who = helper_ ? "helper" : "mixer";
    const char* unit = helper_ ? "round" : "block";
    REXAPU_WARN(
        "{}-wait: a {} takes {:.2f} ms: {:.2f} on CPU, {:.2f} waiting for a free core{}, "
        "{:.2f} asleep; the waits below cover {:.2f} ms ({:.2f} unlisted); per {} it gave up "
        "the core {:.1f} times and was pushed off {:.1f} times",
        who, unit, wall_ / per_block, cpu_ / per_block, queued_ / per_block,
        schedstat_ >= 0 ? "" : " (not readable)", (wall_ - cpu_ - queued_) / per_block,
        waits_.traced / per_block, waits_.untracked / per_block, unit, double(gave_up_) / blocks_,
        double(pushed_off_) / blocks_);

    const auto end = waits_.sites.begin() + waits_.site_count;
    std::sort(waits_.sites.begin(), end, [](const wait_trace::Site& a, const wait_trace::Site& b) {
      return a.total > b.total;
    });
    const uint32_t shown = std::min<uint32_t>(waits_.site_count, 8);
    for (uint32_t i = 0; i < shown; ++i) {
      const wait_trace::Site& site = waits_.sites[i];
      std::string wakers;
      for (const wait_trace::Waker& waker : site.wakers) {
        if (!waker.count) continue;
        errno = 0;
        const int nice = getpriority(PRIO_PROCESS, waker.thread);
        char text[192];
        int length = std::snprintf(text, sizeof(text), "; %s %s (tid %u, %s %08X, nice %s) %ux",
                                   waker.timed ? "woken by" : "held by",
                                   ThreadName(waker.thread).c_str(), waker.thread,
                                   waker.timed ? "start" : "in", waker.entry,
                                   errno ? "?" : std::to_string(nice).c_str(), waker.count);
        wakers.append(text, size_t(std::clamp(length, 0, int(sizeof(text)) - 1)));
        if (waker.timed) {
          length = std::snprintf(text, sizeof(text), ", signal after %.2f ms, ran %.2f ms later",
                                 waker.until_signal / 1e6 / waker.timed,
                                 waker.after_signal / 1e6 / waker.timed);
          wakers.append(text, size_t(std::clamp(length, 0, int(sizeof(text)) - 1)));
        }
      }
      REXAPU_WARN(
          "{}-wait {}: {} at {:08X}<{:08X}<{:08X}: {} times, {:.2f} ms per {}, longest "
          "{:.1f} ms{}",
          who, i + 1, wait_trace::Name(site.kind), site.callers[0], site.callers[1], site.callers[2],
          site.count, site.total / per_block, unit, site.longest / 1e6, wakers);
    }
  }

  static int64_t Now(clockid_t clock) {
    timespec time{};
    clock_gettime(clock, &time);
    return int64_t(time.tv_sec) * 1'000'000'000LL + time.tv_nsec;
  }

  int64_t wall_start_ = 0, cpu_start_ = 0, report_start_ = 0, wall_ = 0, cpu_ = 0;
  int64_t longest_ = 0;
  uint32_t blocks_ = 0, late_ = 0;
  std::array<uint32_t, 16> cores_{};
  wait_trace::Recorder waits_;
  int schedstat_ = -1;
  int64_t queued_start_ = 0, queued_ = 0, gave_up_ = 0, pushed_off_ = 0;
  rusage usage_start_{};
  const bool helper_;
  bool running_ = false;
  int64_t woke_ = 0;
  uint32_t wakes_ = 0, wake_us_ = 0;
  int64_t traced_start_ = 0;
};

}  // namespace

namespace wait_trace {

void TraceHelper(const uint64_t* guest_lr, const uint64_t* guest_sp, const uint8_t* guest_memory,
                 uint32_t idle) {
  // Never freed: the thread may still pass through a Scope while it exits.
  auto* timer = new MixerTimer(true);
  timer->Attach(guest_lr, guest_sp, guest_memory);
  timer->AttachHelper(idle);
  sound_log::Attach(sound_log::Role::kHelper);
}

}  // namespace wait_trace
#endif

AudioSystem::AudioSystem(runtime::FunctionDispatcher* function_dispatcher)
    : memory_(function_dispatcher->memory()),
      function_dispatcher_(function_dispatcher),
      worker_running_(false) {
  queued_frames_ = std::min(
      static_cast<uint32_t>(kMaximumQueuedFrames),
      std::max(static_cast<uint32_t>(REXCVAR_GET(audio_maxqframes)),
               static_cast<uint32_t>(1)));

  for (size_t i = 0; i < kMaximumClientCount; ++i) {
    client_semaphores_[i] = rex::thread::Semaphore::Create(0, queued_frames_);
    assert_not_null(client_semaphores_[i]);
    wait_handles_[i] = client_semaphores_[i].get();
  }
  shutdown_event_ = rex::thread::Event::CreateAutoResetEvent(false);
  assert_not_null(shutdown_event_);
  wait_handles_[kMaximumClientCount] = shutdown_event_.get();

  xma_decoder_ = std::make_unique<rex::audio::XmaDecoder>(function_dispatcher_);

  resume_event_ = rex::thread::Event::CreateAutoResetEvent(false);
  assert_not_null(resume_event_);
}

AudioSystem::~AudioSystem() {
  if (xma_decoder_) {
    xma_decoder_->Shutdown();
  }
  handoff::Shutdown();
#if defined(__ANDROID__)
  sound_log::Stop();  // its function names come from the dispatcher
#endif
}

X_STATUS AudioSystem::Setup(system::KernelState* kernel_state) {
  handoff::Initialize();
#if defined(__ANDROID__)
  // Before any sound thread starts. The launcher names the file for "Play (Debug
  // Log)" runs. Not a cvar: the in-game menu would save it for every later run.
  if (const char* path = std::getenv("LIBERTY_SOUND_LOG")) {
    sound_log::Start(path, [dispatcher = function_dispatcher_] {
      return dispatcher->SnapshotHostFunctions();
    });
  }
#endif
  X_STATUS result = xma_decoder_->Setup(kernel_state);
  if (result) {
    return result;
  }

  worker_running_ = true;
  worker_thread_ = system::object_ref<system::XHostThread>(
      new system::XHostThread(kernel_state, 128 * 1024, 0, [this]() {
        WorkerThreadMain();
        return 0;
      }));

  worker_thread_->set_name("Audio Worker");
  worker_thread_->Create();

  return X_STATUS_SUCCESS;
}

void AudioSystem::WorkerThreadMain() {
#if REX_PLATFORM_MAC && !REX_PLATFORM_IOS
  // The guest mixer callback is the producer for the native output ring. Give
  // it interactive QoS so graphics and code-generation load cannot starve
  // audio production long enough to drain the reliability buffer.
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif

#if defined(__ANDROID__)
  // Same reason as the macOS QoS above: render threads saturate the big
  // cores, and an equal-priority audio producer underruns (crackling).
  // -16 is Android's ANDROID_PRIORITY_AUDIO, which apps may request.
  {
    const int result = setpriority(PRIO_PROCESS, gettid(), -16);
    __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp", "audio-priority %s tid=%d result=%d errno=%d",
                        "audio_system.cpp", int(gettid()), result, result ? errno : 0);
  }
#endif
  // Initialize driver and ringbuffer.
  Initialize();

  // Main run loop.
  uint32_t diag_pump_count = 0;
#if defined(__ANDROID__)
  MixerTimer mixer_timer;
  {
    const PPCContext* context = worker_thread_->thread_state()->context();
    mixer_timer.Attach(&context->lr, &context->r1.u64, memory()->virtual_membase());
    sound_log::Attach(sound_log::Role::kMixer);
  }
#endif
  OutputReporter output_reporter;
  while (worker_running_) {
    output_reporter.Poll();
    diagnostics::gta4_transition::RecordSteady(
        diagnostics::gta4_transition::EventSource::kAudio,
        diagnostics::gta4_transition::EventType::kAudioWaitBegin);
    const uint64_t handoff_wait_begin = handoff::Enabled() ? handoff::Clock() : 0;
    auto result = rex::thread::WaitAny(
        wait_handles_, rex::countof(wait_handles_), true,
        std::chrono::milliseconds(500));
    diagnostics::gta4_transition::RecordSteady(
        diagnostics::gta4_transition::EventSource::kAudio,
        diagnostics::gta4_transition::EventType::kAudioWaitEnd, 0, 0, 0,
        result.first == rex::thread::WaitResult::kFailed
            ? diagnostics::gta4_transition::kFlagError
            : diagnostics::gta4_transition::kFlagNone,
        static_cast<uint64_t>(result.first), result.second);
    if (handoff_wait_begin) handoff::Record("audio-wait", result.second, {handoff::Clock()-handoff_wait_begin, uint64_t(result.first)});
    if (result.first == rex::thread::WaitResult::kFailed) {
      REXAPU_WARN("AudioWorker: WaitAny failed");
      continue;
    }

    if (result.first == rex::thread::WaitResult::kTimeout) {
      if (diag_pump_count < 5) {
        REXAPU_NOISY_DEBUG(
            "AudioWorker: WaitAny timed out (no semaphore signals)");
      }
    }

    if (result.first == thread::WaitResult::kSuccess && result.second == kMaximumClientCount) {
      if (paused_) {
        pause_fence_.Signal();
        thread::Wait(resume_event_.get(), false);
      }
      continue;
    }

    bool pumped = false;
    if (result.first == rex::thread::WaitResult::kSuccess) {
      auto index = result.second;

      std::shared_ptr<ClientDispatchState> dispatch;
      auto global_lock = global_critical_region_.Acquire();
      dispatch = clients_[index].dispatch;
      global_lock.unlock();

      // UnregisterClient removes the dispatch state from the table first, then
      // takes this lock exclusively. A state copied just before removal either
      // finishes its callback before unregistration returns, or observes
      // accepting=false and does not enter guest code. This closes the window
      // where a copied callback argument could outlive the guest audio engine.
      std::optional<std::shared_lock<std::shared_mutex>> dispatch_lock;
      if (dispatch) {
        dispatch_lock.emplace(dispatch->mutex);
      }
      const uint32_t client_callback =
          dispatch && dispatch->accepting ? dispatch->callback : 0;
      const uint32_t client_callback_arg =
          dispatch && dispatch->accepting ? dispatch->wrapped_callback_arg : 0;

      if (client_callback) {
        if (diag_pump_count < 10) {
          REXAPU_DEBUG("AudioWorker: dispatching callback {:08X} with arg {:08X} for client {}",
                       client_callback, client_callback_arg, index);
        }
        SCOPE_profile_cpu_i("apu", "rex::audio::AudioSystem->client_callback");
        diagnostics::gta4_transition::RecordSteady(
            diagnostics::gta4_transition::EventSource::kAudio,
            diagnostics::gta4_transition::EventType::kAudioCallbackBegin,
            client_callback, 0, 0,
            diagnostics::gta4_transition::kFlagBefore, index, 0,
            client_callback_arg);
        handoff::Span handoff_callback("guest-mixer", index, client_callback, client_callback_arg);
        uint64_t args[] = {client_callback_arg};
#if defined(__ANDROID__)
        mixer_timer.Begin();
#endif
        function_dispatcher_->Execute(worker_thread_->thread_state(), client_callback, args,
                                      rex::countof(args));
#if defined(__ANDROID__)
        mixer_timer.End();
#endif
        diagnostics::gta4_transition::RecordSteady(
            diagnostics::gta4_transition::EventSource::kAudio,
            diagnostics::gta4_transition::EventType::kAudioCallbackEnd,
            client_callback, 0, 0,
            diagnostics::gta4_transition::kFlagAfter, index, 0,
            client_callback_arg);
        if (diag_pump_count < 10) {
          REXAPU_DEBUG("AudioWorker: callback returned for client {}", index);
        }
        diag_pump_count++;
      } else {
        REXAPU_DEBUG("AudioWorker: semaphore signaled for client {} but callback is 0", index);
      }
      pumped = true;
    }

    if (!worker_running_) {
      break;
    }

    if (!pumped) {
      SCOPE_profile_cpu_i("apu", "Sleep");
      rex::thread::Sleep(std::chrono::milliseconds(500));
    }
  }
  worker_running_ = false;

  // TODO(benvanik): call module API to kill?
}

int AudioSystem::FindFreeClient() {
  for (size_t i = 0; i < kMaximumClientCount; i++) {
    auto& client = clients_[i];
    if (!client.in_use) {
      return i;
    }
  }

  return -1;
}

void AudioSystem::Initialize() {}

void AudioSystem::Shutdown() {
  if (!worker_running_) {
    return;
  }

  // Shut down XMA decoder first - its worker can stall in FFmpeg
  if (xma_decoder_) {
    xma_decoder_->Shutdown();
  }

  worker_running_ = false;
  shutdown_event_->Set();
  if (worker_thread_) {
    // The worker may be stuck inside a guest callback that is itself blocked
    // on guest objects (e.g. KeWaitForMultipleObjects).
    // Terminate the thread to break the deadlock.
    worker_thread_->Terminate(0);
    worker_thread_.reset();
  }

  // Destroy all active client drivers before the semaphores they reference.
  // Move the strong references out so backend shutdown never runs under the
  // global client-table lock.
  std::array<std::shared_ptr<AudioDriver>, kMaximumClientCount> drivers;
  for (size_t i = 0; i < kMaximumClientCount; i++) {
    if (clients_[i].in_use) {
      drivers[i] = std::move(clients_[i].driver);
      if (clients_[i].wrapped_callback_arg) {
        memory()->SystemHeapFree(clients_[i].wrapped_callback_arg);
      }
      clients_[i] = {};
    }
  }
  for (auto& driver : drivers) {
    driver.reset();
  }
}

X_STATUS AudioSystem::RegisterClient(uint32_t callback, uint32_t callback_arg, size_t* out_index) {
  handoff::Record("audio-register", callback, {callback_arg});
  REXAPU_DEBUG("AudioSystem::RegisterClient: callback={:08X} callback_arg={:08X}", callback,
               callback_arg);
  auto global_lock = global_critical_region_.Acquire();

  auto index = FindFreeClient();
  assert_true(index >= 0);
  REXAPU_DEBUG("AudioSystem::RegisterClient: using client index={} queued_frames={}", index,
               queued_frames_);

  auto* client_semaphore = client_semaphores_[index].get();
  AudioDriver* raw_driver = nullptr;
  auto result = CreateDriver(index, client_semaphore, &raw_driver);
  if (XFAILED(result)) {
    return result;
  }
  assert_not_null(raw_driver);
  std::shared_ptr<AudioDriver> driver(raw_driver,
                                      [this](AudioDriver* value) { DestroyDriver(value); });

  uint32_t ptr = memory()->SystemHeapAlloc(0x4);
  memory::store_and_swap<uint32_t>(memory()->TranslateVirtual(ptr), callback_arg);

  clients_[index] = {
      .driver = driver,
      .dispatch = std::make_shared<ClientDispatchState>(callback, ptr),
      .callback = callback,
      .callback_arg = callback_arg,
      .wrapped_callback_arg = ptr,
      .in_use = true,
  };

  const uint32_t initial_credits =
      std::clamp(driver->RecommendedInitialCredits(queued_frames_), 1U, queued_frames_);
  auto ret = client_semaphore->Release(initial_credits, nullptr);
  assert_true(ret);
  REXAPU_DEBUG("AudioSystem::RegisterClient: client {} initialized with {} producer credits", index,
               initial_credits);

  if (out_index) {
    *out_index = index;
  }

  return X_STATUS_SUCCESS;
}

void AudioSystem::SubmitFrame(size_t index, uint32_t samples_ptr) {
  SCOPE_profile_cpu_f("apu");

  static uint32_t submit_count = 0;
  if (submit_count < 10) {
    REXAPU_DEBUG("AudioSystem::SubmitFrame called: index={} samples_ptr={:08X}", index,
                 samples_ptr);
    submit_count++;
  }

  std::shared_ptr<AudioDriver> driver;
  {
    auto global_lock = global_critical_region_.Acquire();
    assert_true(index < kMaximumClientCount);
    driver = clients_[index].driver;
  }
  if (!driver) {
    REXAPU_WARN("AudioSystem::SubmitFrame ignored for inactive client {}", index);
    return;
  }
  diagnostics::gta4_transition::Record(
      diagnostics::gta4_transition::EventSource::kAudio,
      diagnostics::gta4_transition::EventType::kAudioSubmit, 0, 0, 0,
      diagnostics::gta4_transition::kFlagBefore, index, samples_ptr);
  driver->SubmitFrame(samples_ptr);
#if defined(__ANDROID__)
  g_blocks_submitted.fetch_add(1, std::memory_order_relaxed);
#endif
}

void AudioSystem::UnregisterClient(size_t index) {
  handoff::Span handoff_unregister("audio-unregister", index);
  SCOPE_profile_cpu_f("apu");

  assert_true(index < kMaximumClientCount);
  std::shared_ptr<AudioDriver> driver;
  std::shared_ptr<ClientDispatchState> dispatch;
  uint32_t wrapped_callback_arg = 0;
  {
    auto global_lock = global_critical_region_.Acquire();
    driver = std::move(clients_[index].driver);
    dispatch = std::move(clients_[index].dispatch);
    wrapped_callback_arg = clients_[index].wrapped_callback_arg;
    clients_[index] = {};
  }

  // Do not allow guest teardown to continue until a callback that already
  // left the client-table lock has returned. The callback may submit audio,
  // so waiting under global_critical_region_ would deadlock.
  if (dispatch) {
    std::unique_lock dispatch_lock(dispatch->mutex);
    dispatch->accepting = false;
  }
  driver.reset();
  if (wrapped_callback_arg) {
    memory()->SystemHeapFree(wrapped_callback_arg);
  }

  // Drain the semaphore of its count.
  auto client_semaphore = client_semaphores_[index].get();
  rex::thread::WaitResult wait_result;
  do {
    wait_result = rex::thread::Wait(client_semaphore, false, std::chrono::milliseconds(0));
  } while (wait_result == rex::thread::WaitResult::kSuccess);
  assert_true(wait_result == rex::thread::WaitResult::kTimeout);
}

bool AudioSystem::Save(stream::ByteStream* stream) {
  stream->Write(kAudioSaveSignature);

  // Count the number of used clients first.
  // Any gaps should be handled gracefully.
  uint32_t used_clients = 0;
  for (size_t i = 0; i < kMaximumClientCount; i++) {
    if (clients_[i].in_use) {
      used_clients++;
    }
  }

  stream->Write(used_clients);
  for (uint32_t i = 0; i < kMaximumClientCount; i++) {
    auto& client = clients_[i];
    if (!client.in_use) {
      continue;
    }

    stream->Write(i);
    stream->Write(client.callback);
    stream->Write(client.callback_arg);
    stream->Write(client.wrapped_callback_arg);
  }

  return true;
}

bool AudioSystem::Restore(stream::ByteStream* stream) {
  if (stream->Read<uint32_t>() != kAudioSaveSignature) {
    REXAPU_ERROR("AudioSystem::Restore - Invalid magic value!");
    return false;
  }

  uint32_t num_clients = stream->Read<uint32_t>();
  for (uint32_t i = 0; i < num_clients; i++) {
    auto id = stream->Read<uint32_t>();
    assert_true(id < kMaximumClientCount);

    auto& client = clients_[id];

    // Reset the semaphore and recreate the driver ourselves.
    if (client.driver) {
      UnregisterClient(id);
    }

    client.callback = stream->Read<uint32_t>();
    client.callback_arg = stream->Read<uint32_t>();
    client.wrapped_callback_arg = stream->Read<uint32_t>();
    client.dispatch = std::make_shared<ClientDispatchState>(client.callback,
                                                            client.wrapped_callback_arg);

    client.in_use = true;

    auto* client_semaphore = client_semaphores_[id].get();
    AudioDriver* raw_driver = nullptr;
    auto status = CreateDriver(id, client_semaphore, &raw_driver);
    if (XFAILED(status)) {
      REXAPU_ERROR(
          "AudioSystem::Restore - Call to CreateDriver failed with status "
          "{:08X}",
          status);
      return false;
    }

    assert_not_null(raw_driver);
    client.driver = std::shared_ptr<AudioDriver>(
        raw_driver, [this](AudioDriver* value) { DestroyDriver(value); });
    const uint32_t initial_credits =
        std::clamp(client.driver->RecommendedInitialCredits(queued_frames_), 1U, queued_frames_);
    auto ret = client_semaphore->Release(initial_credits, nullptr);
    assert_true(ret);
  }

  return true;
}

void AudioSystem::Pause() {
  handoff::Record("audio-pause");
  if (paused_) {
    return;
  }
  paused_ = true;

  // Kind of a hack, but it works.
  shutdown_event_->Set();
  pause_fence_.Wait();

  std::array<std::shared_ptr<AudioDriver>, kMaximumClientCount> drivers;
  {
    auto global_lock = global_critical_region_.Acquire();
    for (size_t i = 0; i < kMaximumClientCount; ++i) {
      drivers[i] = clients_[i].driver;
    }
  }
  for (auto& driver : drivers) {
    if (driver) {
      driver->Pause();
    }
  }
  for (size_t i = 0; i < kMaximumClientCount; ++i) {
    while (rex::thread::Wait(client_semaphores_[i].get(), false, std::chrono::milliseconds(0)) ==
           rex::thread::WaitResult::kSuccess) {}
  }

  xma_decoder_->Pause();
}

void AudioSystem::Resume() {
  handoff::Record("audio-resume");
  if (!paused_) {
    return;
  }
  xma_decoder_->Resume();

  std::array<std::shared_ptr<AudioDriver>, kMaximumClientCount> drivers;
  {
    auto global_lock = global_critical_region_.Acquire();
    for (size_t i = 0; i < kMaximumClientCount; ++i) {
      drivers[i] = clients_[i].driver;
    }
  }
  for (size_t i = 0; i < kMaximumClientCount; ++i) {
    if (!drivers[i]) {
      continue;
    }
    drivers[i]->Resume();
    const uint32_t initial_credits =
        std::clamp(drivers[i]->RecommendedInitialCredits(queued_frames_), 1U, queued_frames_);
    const bool released = client_semaphores_[i]->Release(initial_credits, nullptr);
    assert_true(released);
  }

  paused_ = false;
  resume_event_->Set();
}

}  // namespace rex::audio
