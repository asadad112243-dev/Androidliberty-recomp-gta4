// See sound_log.h. The sound threads only store into fixed rings; a low-priority
// writer thread does the file, the summaries and the symbol lookups.
#include <rex/audio/sound_log.h>

#if defined(__linux__)

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cxxabi.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <map>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <thread>
#include <ucontext.h>
#include <unistd.h>

#include <rex/logging.h>

#ifndef sigev_notify_thread_id
#define sigev_notify_thread_id _sigev_un._tid
#endif

namespace rex::audio::sound_log {
namespace {

constexpr size_t kRoles = 4;
constexpr const char* kRoleNames[kRoles] = {"mixer", "helper", "decoder", "output"};
constexpr long kFileLimit = 4 * 1024 * 1024;  // then it becomes <path>.1
constexpr int64_t kReportNs = 10'000'000'000LL;
constexpr int64_t kBlockUs = 5333;  // 256 samples at 48 kHz

int64_t Now(clockid_t clock = CLOCK_MONOTONIC) {
  timespec time{};
  clock_gettime(clock, &time);
  return int64_t(time.tv_sec) * 1'000'000'000LL + time.tv_nsec;
}

// One producer, one consumer. A full ring drops the row and counts it.
template <typename T, size_t N>
struct Ring {
  std::array<T, N> items{};
  std::atomic<uint32_t> head{0}, tail{0};
  std::atomic<uint32_t> dropped{0};

  void Push(const T& item) {
    const uint32_t at = head.load(std::memory_order_relaxed);
    if (at - tail.load(std::memory_order_acquire) >= N) {
      dropped.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    items[at % N] = item;
    head.store(at + 1, std::memory_order_release);
  }
  bool Pop(T& item) {
    const uint32_t at = tail.load(std::memory_order_relaxed);
    if (at == head.load(std::memory_order_acquire)) return false;
    item = items[at % N];
    tail.store(at + 1, std::memory_order_release);
    return true;
  }
};

struct Row {
  Work work;
  uint32_t kicks = 0, decode_us = 0;  // mixer rows: since the previous one
};
struct OutputRow {
  int64_t time_ns = 0;
  uint32_t queued = 0;
  bool silent = false;
};
struct Sample {
  uintptr_t pc = 0, lr = 0;
};

struct State {
  std::string path;
  std::function<HostFunctions()> functions;
  Ring<Row, 2048> mixer, helper;
  Ring<OutputRow, 2048> output;
  std::array<std::atomic<uint32_t>, kRoles> tids{};
  std::array<Ring<Sample, 1024>, kRoles> samples;
  std::atomic<uint64_t> kicks{0}, decode_ns{0};
  uint64_t seen_kicks = 0, seen_decode_ns = 0;  // the mixer's
  std::atomic<bool> stop{false};
  std::thread writer;
};

std::atomic<State*> g_state{nullptr};

State* Get() { return g_state.load(std::memory_order_acquire); }

void OnSample(int, siginfo_t* info, void* context) {
  if (info->si_code != SI_TIMER || !info->si_value.sival_ptr) return;
  auto* ring = static_cast<Ring<Sample, 1024>*>(info->si_value.sival_ptr);
  const auto* registers = static_cast<const ucontext_t*>(context);
  Sample sample;
#if defined(__aarch64__)
  sample.pc = registers->uc_mcontext.pc;
  sample.lr = registers->uc_mcontext.regs[30];
#elif defined(__x86_64__)
  sample.pc = uintptr_t(registers->uc_mcontext.gregs[REG_RIP]);
#endif
  ring->Push(sample);
}

// A timer on this thread's own CPU time, so it never wakes a sleeping thread.
void StartSampling(Ring<Sample, 1024>& ring) {
  static const bool installed = [] {
    struct sigaction previous{};
    if (sigaction(SIGPROF, nullptr, &previous) || previous.sa_handler != SIG_DFL) return false;
    struct sigaction action{};
    action.sa_sigaction = OnSample;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    return sigaction(SIGPROF, &action, nullptr) == 0;
  }();
  if (!installed) {
    REXAPU_WARN("sound-log: SIGPROF is taken, no CPU samples");
    return;
  }
  sigevent event{};
  event.sigev_notify = SIGEV_THREAD_ID;
  event.sigev_signo = SIGPROF;
  event.sigev_value.sival_ptr = &ring;
  event.sigev_notify_thread_id = int(syscall(SYS_gettid));
  timer_t timer;
  itimerspec period{};
  period.it_interval.tv_nsec = period.it_value.tv_nsec = 4'000'000;
  if (timer_create(CLOCK_THREAD_CPUTIME_ID, &event, &timer) ||
      timer_settime(timer, 0, &period, nullptr)) {
    REXAPU_WARN("sound-log: no CPU samples, errno {}", errno);
  }
}

std::string ReadFile(const char* path) {
  std::string text;
  if (const int file = open(path, O_RDONLY | O_CLOEXEC); file >= 0) {
    char buffer[512];
    const ssize_t size = read(file, buffer, sizeof(buffer));
    close(file);
    if (size > 0) text.assign(buffer, size_t(size));
  }
  while (!text.empty() && text.back() == '\n') text.pop_back();
  return text;
}

struct ThreadTimes {
  long long ran = 0, queued = 0;
};

ThreadTimes ReadTimes(uint32_t tid) {
  char path[64];
  std::snprintf(path, sizeof(path), "/proc/self/task/%u/schedstat", tid);
  ThreadTimes times;
  if (std::sscanf(ReadFile(path).c_str(), "%lld %lld", &times.ran, &times.queued) != 2) return {};
  return times;
}

// "name (tid 1, nice -16, may use cores 6,7)"
std::string Describe(uint32_t tid) {
  char path[64];
  std::snprintf(path, sizeof(path), "/proc/self/task/%u/comm", tid);
  std::string name = ReadFile(path);
  errno = 0;
  const int nice = getpriority(PRIO_PROCESS, tid);
  const bool known = errno == 0;
  std::string cores;
  cpu_set_t set;
  if (sched_getaffinity(pid_t(tid), sizeof(set), &set) == 0) {
    for (int i = 0; i < 16; ++i) {
      if (CPU_ISSET(i, &set)) cores += (cores.empty() ? "" : ",") + std::to_string(i);
    }
  }
  return (name.empty() ? "gone" : name) + " (tid " + std::to_string(tid) + ", nice " +
         (known ? std::to_string(nice) : "?") + ", may use cores " + cores + ")";
}

class Writer {
 public:
  explicit Writer(State& state) : state_(state) {}

  void Run() {
    setpriority(PRIO_PROCESS, int(syscall(SYS_gettid)), 10);
    pthread_setname_np(pthread_self(), "sound-log");
    Open();
    int64_t report = Now();
    while (!state_.stop.load(std::memory_order_relaxed)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      Drain();
      CoreSpeeds();
      if (const int64_t now = Now(); now - report >= kReportNs) {
        Report((now - report) / 1e9);
        report = now;
      }
      if (file_) std::fflush(file_);
      Rotate();
    }
    Drain();
    Report((Now() - report) / 1e9);
    if (file_) std::fclose(file_);
  }

 private:
  struct Spans {
    std::vector<uint32_t> wall;
    uint64_t cpu = 0, queued = 0, waited = 0, wake = 0, total = 0;

    void Add(const Work& work) {
      wall.push_back(work.wall_us);
      total += work.wall_us;
      cpu += work.cpu_us;
      queued += work.queued_us;
      waited += work.waited_us;
      wake += work.wake_us;
    }
  };

  void Open() {
    file_ = std::fopen(state_.path.c_str(), "w");
    if (!file_) {
      REXAPU_WARN("sound-log: cannot write {}, errno {}", state_.path, errno);
      return;
    }
    timespec real{};
    clock_gettime(CLOCK_REALTIME, &real);
    tm local{};
    localtime_r(&real.tv_sec, &local);
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%m-%d %H:%M:%S", &local);
    std::fprintf(
        file_,
        "# t_us counts from %s.%03ld + %lld us\n"
        "# M=mixer block, H=helper round: type,t_us,wall_us,cpu_us,core_wait_us,timed_waits_us,"
        "core,wake_us,xma_kicks,xma_us\n"
        "# O=output block: O,t_us,queued_blocks,silent\n"
        "# F=core speed in MHz: F,t_us,cpu0,cpu1,...\n",
        stamp, real.tv_nsec / 1'000'000, static_cast<long long>((Now() - start_) / 1000));
  }

  void Rotate() {
    if (!file_ || std::ftell(file_) < kFileLimit) return;
    std::fclose(file_);
    std::rename(state_.path.c_str(), (state_.path + ".1").c_str());
    Open();
  }

  long long Micro(int64_t time_ns) const { return (time_ns - start_) / 1000; }

  void Write(char type, const Row& row) {
    const Work& work = row.work;
    if (!file_) return;
    std::fprintf(file_, "%c,%lld,%u,%u,%u,%u,%d,%u,%u,%u\n", type, Micro(work.start_ns),
                 work.wall_us, work.cpu_us, work.queued_us, work.waited_us, work.core,
                 work.wake_us, row.kicks, row.decode_us);
  }

  void Drain() {
    Row row;
    while (state_.mixer.Pop(row)) {
      Write('M', row);
      mixer_.Add(row.work);
    }
    while (state_.helper.Pop(row)) {
      Write('H', row);
      helper_.Add(row.work);
    }
    OutputRow out;
    while (state_.output.Pop(out)) {
      if (file_) {
        std::fprintf(file_, "O,%lld,%u,%d\n", Micro(out.time_ns), out.queued, int(out.silent));
      }
      ++blocks_;
      silent_ += out.silent;
      queued_sum_ += out.queued;
      queued_low_ = std::min(queued_low_, out.queued);
      queued_high_ = std::max(queued_high_, out.queued);
      if (last_output_) longest_gap_ = std::max(longest_gap_, out.time_ns - last_output_);
      last_output_ = out.time_ns;
    }
    for (size_t i = 0; i < kRoles; ++i) {
      Sample sample;
      while (state_.samples[i].Pop(sample)) ++samples_[i][{sample.pc, sample.lr}];
    }
  }

  void CoreSpeeds() {
    std::string line;
    for (size_t i = 0; i < speeds_.size(); ++i) {
      char path[80];
      std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%zu/cpufreq/scaling_cur_freq",
                    i);
      const long mhz = std::strtol(ReadFile(path).c_str(), nullptr, 10) / 1000;
      line += "," + std::to_string(mhz);
      if (mhz > 0) {
        speeds_[i].sum += mhz;
        speeds_[i].lowest = speeds_[i].count ? std::min(speeds_[i].lowest, mhz) : mhz;
        ++speeds_[i].count;
      }
    }
    if (file_) std::fprintf(file_, "F,%lld%s\n", Micro(Now()), line.c_str());
  }

  void ReportSpans(const char* name, const char* unit, Spans& spans) {
    if (spans.wall.empty()) return;
    std::sort(spans.wall.begin(), spans.wall.end());
    const size_t count = spans.wall.size();
    const auto at = [&](size_t percent) {
      return spans.wall[std::min(count - 1, count * percent / 100)] / 1000.0;
    };
    const size_t late =
        spans.wall.end() - std::upper_bound(spans.wall.begin(), spans.wall.end(), kBlockUs);
    REXAPU_WARN(
        "sound-{}: {} {}s; ms each: average {:.2f}, half under {:.2f}, 95% under {:.2f}, 99% "
        "under {:.2f}, worst {:.1f}; {} over 5.3 ms; average on CPU {:.2f}, waiting for a core "
        "{:.2f}, in timed waits {:.2f}, woke after {:.2f}",
        name, count, unit, spans.total / 1000.0 / count, at(50), at(95), at(99),
        spans.wall.back() / 1000.0, late, spans.cpu / 1000.0 / count,
        spans.queued / 1000.0 / count, spans.waited / 1000.0 / count,
        spans.wake / 1000.0 / count);
    spans = Spans{};
  }

  void ReportThreads(double seconds) {
    std::map<uint32_t, ThreadTimes> now;
    if (DIR* directory = opendir("/proc/self/task")) {
      while (const dirent* entry = readdir(directory)) {
        const uint32_t tid = uint32_t(std::strtoul(entry->d_name, nullptr, 10));
        if (tid) now[tid] = ReadTimes(tid);
      }
      closedir(directory);
    }
    const double scale = seconds * 1e7;  // ns to percent of the interval
    std::vector<std::pair<long long, uint32_t>> others;
    for (const auto& [tid, times] : now) {
      const auto before = threads_.find(tid);
      if (before == threads_.end()) continue;
      const long long ran = times.ran - before->second.ran;
      const long long queued = times.queued - before->second.queued;
      size_t role = 0;
      while (role < kRoles && state_.tids[role].load(std::memory_order_relaxed) != tid) ++role;
      if (role < kRoles) {
        REXAPU_WARN("sound-thread {}: {}: ran {:.1f}% of the time, waited for a core {:.1f}%",
                    kRoleNames[role], Describe(tid), ran / scale, queued / scale);
      } else {
        others.emplace_back(ran, tid);
      }
    }
    std::sort(others.rbegin(), others.rend());
    std::string line;
    for (size_t i = 0; i < others.size() && i < 8; ++i) {
      char percent[16];
      std::snprintf(percent, sizeof(percent), " %.0f%%", others[i].first / scale);
      line += (line.empty() ? "" : "; ") + Describe(others[i].second) + percent;
    }
    if (!line.empty()) REXAPU_WARN("sound-other-threads: the busiest: {}", line);
    threads_ = std::move(now);
  }

  // "game sub_82191858", or "libc.so memcpy".
  std::string Name(uintptr_t address) const {
    Dl_info info{};
    if (!address || !dladdr(reinterpret_cast<void*>(address), &info) || !info.dli_fname) {
      return "unknown";
    }
    const char* slash = std::strrchr(info.dli_fname, '/');
    const std::string library = slash ? slash + 1 : info.dli_fname;
    const uintptr_t symbol = uintptr_t(info.dli_saddr);
    auto next = std::upper_bound(functions_.begin(), functions_.end(),
                                 std::pair<uintptr_t, uint32_t>{address, UINT32_MAX});
    if (next != functions_.begin()) {
      const auto& [host, guest] = *std::prev(next);
      Dl_info start{};
      if (dladdr(reinterpret_cast<void*>(host), &start) && start.dli_fbase == info.dli_fbase &&
          symbol <= host && address - host < 256 * 1024) {
        char text[24];
        std::snprintf(text, sizeof(text), "game sub_%08X", guest);
        return text;
      }
    }
    if (info.dli_sname) {
      int status = 0;
      char* readable = abi::__cxa_demangle(info.dli_sname, nullptr, nullptr, &status);
      std::string name = readable ? readable : info.dli_sname;
      std::free(readable);
      return library + " " + name.substr(0, 90);
    }
    char offset[24];
    std::snprintf(offset, sizeof(offset), "+0x%zx",
                  size_t(address - uintptr_t(info.dli_fbase)));
    return library + offset;
  }

  void ReportSamples() {
    bool any = false;
    for (const auto& role : samples_) any |= !role.empty();
    if (!any) return;
    // Once the game is loaded it does not change; copying it holds a lock.
    if (functions_.size() < 1000 && state_.functions) {
      functions_ = state_.functions();
      std::sort(functions_.begin(), functions_.end());
    }
    for (size_t i = 0; i < kRoles; ++i) {
      std::map<std::string, uint32_t> names;
      uint32_t total = 0;
      for (const auto& [sample, count] : samples_[i]) {
        std::string name = Name(sample.first);
        // Outside the game's code, the caller says why it ran.
        if (name.rfind("game ", 0) != 0 && sample.second) {
          name += " (from " + Name(sample.second) + ")";
        }
        names[name] += count;
        total += count;
      }
      samples_[i].clear();
      if (!total) continue;
      std::vector<std::pair<uint32_t, std::string>> order;
      for (const auto& [name, count] : names) order.emplace_back(count, name);
      std::sort(order.rbegin(), order.rend());
      REXAPU_WARN("sound-cpu {}: {} samples of its CPU time, {} places", kRoleNames[i], total,
                  order.size());
      for (size_t n = 0; n < order.size() && n < 15; ++n) {
        REXAPU_WARN("sound-cpu {} {}: {:.1f}% {}", kRoleNames[i], n + 1,
                    order[n].first * 100.0 / total, order[n].second);
      }
    }
  }

  void Report(double seconds) {
    ReportSpans("mixer", "block", mixer_);
    ReportSpans("helper", "round", helper_);
    if (blocks_) {
      REXAPU_WARN(
          "sound-out: {} blocks asked for in {:.1f} s, {} silent ({:.1f}%); blocks queued: lowest "
          "{}, average {:.1f}, highest {}; longest gap between blocks {:.1f} ms",
          blocks_, seconds, silent_, silent_ * 100.0 / blocks_, queued_low_,
          double(queued_sum_) / blocks_, queued_high_, longest_gap_ / 1e6);
      blocks_ = silent_ = queued_high_ = 0;
      queued_sum_ = 0;
      queued_low_ = UINT32_MAX;
      longest_gap_ = 0;
    }
    std::string speeds;
    for (size_t i = 0; i < speeds_.size(); ++i) {
      if (!speeds_[i].count) continue;
      speeds += " " + std::to_string(i) + ":" + std::to_string(speeds_[i].sum / speeds_[i].count) +
                "/" + std::to_string(speeds_[i].lowest);
      speeds_[i] = Speed{};
    }
    if (!speeds.empty()) REXAPU_WARN("sound-cores: MHz average/lowest per core:{}", speeds);
    ReportThreads(seconds);
    ReportSamples();
    const uint32_t dropped = state_.mixer.dropped.exchange(0) + state_.helper.dropped.exchange(0) +
                             state_.output.dropped.exchange(0);
    if (dropped) REXAPU_WARN("sound-log: {} rows lost, the writer was too slow", dropped);
  }

  struct Speed {
    long sum = 0, lowest = 0, count = 0;
  };

  State& state_;
  std::FILE* file_ = nullptr;
  const int64_t start_ = Now();
  Spans mixer_, helper_;
  uint32_t blocks_ = 0, silent_ = 0, queued_low_ = UINT32_MAX, queued_high_ = 0;
  uint64_t queued_sum_ = 0;
  int64_t longest_gap_ = 0, last_output_ = 0;
  std::array<Speed, 8> speeds_{};
  std::map<uint32_t, ThreadTimes> threads_;
  std::array<std::map<std::pair<uintptr_t, uintptr_t>, uint32_t>, kRoles> samples_;
  HostFunctions functions_;
};

}  // namespace

void Start(const std::string& path, std::function<HostFunctions()> functions) {
  if (Get() || path.empty()) return;
  // Never freed: sound threads may still be storing into it at exit.
  auto* state = new State;
  state->path = path;
  state->functions = std::move(functions);
  state->writer = std::thread([state] { Writer(*state).Run(); });
  g_state.store(state, std::memory_order_release);
  REXAPU_WARN("sound-log: recording to {}", path);
}

void Stop() {
  State* state = Get();
  if (!state || !state->writer.joinable()) return;
  state->stop.store(true);
  state->writer.join();
}

bool Active() { return Get() != nullptr; }

void Attach(Role role) {
  State* state = Get();
  if (!state) return;
  const size_t index = size_t(role);
  state->tids[index].store(uint32_t(syscall(SYS_gettid)), std::memory_order_relaxed);
  StartSampling(state->samples[index]);
}

void Mixer(const Work& work) {
  State* state = Get();
  if (!state) return;
  Row row;
  row.work = work;
  const uint64_t kicks = state->kicks.load(std::memory_order_relaxed);
  const uint64_t decode_ns = state->decode_ns.load(std::memory_order_relaxed);
  row.kicks = uint32_t(kicks - state->seen_kicks);
  row.decode_us = uint32_t((decode_ns - state->seen_decode_ns) / 1000);
  state->seen_kicks = kicks;
  state->seen_decode_ns = decode_ns;
  state->mixer.Push(row);
}

void Helper(const Work& work) {
  if (State* state = Get()) state->helper.Push(Row{work});
}

void Output(uint32_t queued, bool silent) {
  State* state = Get();
  if (!state) return;
  auto& tid = state->tids[size_t(Role::kOutput)];
  thread_local const uint32_t self = uint32_t(syscall(SYS_gettid));
  tid.store(self, std::memory_order_relaxed);
  state->output.Push({Now(), queued, silent});
}

void Decode(uint64_t ns) {
  if (State* state = Get()) {
    state->kicks.fetch_add(1, std::memory_order_relaxed);
    state->decode_ns.fetch_add(ns, std::memory_order_relaxed);
  }
}

}  // namespace rex::audio::sound_log

#endif  // defined(__linux__)
