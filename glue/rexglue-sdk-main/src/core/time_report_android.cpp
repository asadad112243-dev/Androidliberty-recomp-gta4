/**
 * @file        core/time_report_android.cpp
 * @brief       Full time report: where every thread's time goes (Android).
 *
 * Every thread gets a timer on its own processor clock. Each time it has run for
 * 4 ms the signal records the function it is in and its callers, so sleeping
 * threads are never interrupted. The kernel's per-thread counters give the time
 * spent running, waiting for a free core and asleep; WaitSpan says where the
 * sleeping happens. Every 20 seconds a report thread names the functions from
 * the libraries' symbol tables and prints everything under the LibertyTime tag.
 */
#include <rex/perf/time_report.h>

#if REX_PLATFORM_ANDROID

#include <android/log.h>
#include <cxxabi.h>
#include <dirent.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <rex/cvar.h>

REXCVAR_DEFINE_BOOL(gta4_time_report, false, "GTA IV/Diagnostics",
                    "Write where every thread's time goes to the log every 20 seconds");

namespace rex::time_report {

std::atomic<bool> g_active{false};

namespace {

constexpr int kDepth = 20;
constexpr int kWaitDepth = 18;
constexpr size_t kRing = size_t(1) << 14;  // drained four times a second
constexpr long kSamplePeriodNs = 4'000'000;
constexpr uint64_t kReportNs = 20'000'000'000ull;
constexpr uint64_t kShortWaitNs = 100'000;  // counted, but not traced to a place
constexpr uintptr_t kAddressMask = 0x0000ffffffffffffull;

struct Sample {
  std::atomic<uint64_t> sequence{0};
  int32_t tid;
  uint8_t depth;
  uint8_t cpu;
  uintptr_t pc[kDepth];
};

Sample* g_ring = nullptr;
std::atomic<uint64_t> g_head{0};
std::atomic<uint32_t> g_frames{0};
std::atomic<uintptr_t> g_other_sampler{0};  // the sound recording's SIGPROF handler
pid_t g_pid = 0;

// A realtime signal of its own: thread suspension uses the first few, and the
// sound recording samples with SIGPROF.
int SampleSignal() {
  return SIGRTMIN + 8;
}

uint64_t NowNs() {
  timespec now{};
  clock_gettime(CLOCK_MONOTONIC, &now);
  return uint64_t(now.tv_sec) * 1'000'000'000ull + uint64_t(now.tv_nsec);
}

// Follows the chain of frame records {caller's frame, return address}. Reads
// through the kernel, so a bad pointer ends the walk instead of crashing.
int Walk(uintptr_t frame, uintptr_t* pc, int count, int max) {
  while (count < max && frame && !(frame & 7)) {
    uintptr_t record[2];
    iovec local{record, sizeof(record)};
    iovec remote{reinterpret_cast<void*>(frame), sizeof(record)};
    if (syscall(SYS_process_vm_readv, g_pid, &local, 1, &remote, 1, 0) != long(sizeof(record))) {
      break;
    }
    if (!record[1]) break;
    pc[count++] = record[1] & kAddressMask;
    if (record[0] <= frame || record[0] - frame > (uintptr_t(16) << 20)) break;
    frame = record[0];
  }
  return count;
}

void OnSample(int, siginfo_t* info, void* context) {
  if (info->si_code != SI_TIMER || !g_ring) return;
  const int saved_errno = errno;
  const ucontext_t* state = static_cast<ucontext_t*>(context);
  // Two samplers' timers can run out on the same clock tick. The kernel then
  // enters the other handler first, and this one interrupts its first
  // instruction. The code really interrupted is in the context that handler was
  // given, its third argument.
  const uintptr_t other = g_other_sampler.load(std::memory_order_relaxed);
  if (other && uintptr_t(state->uc_mcontext.pc) == other && state->uc_mcontext.regs[2]) {
    state = reinterpret_cast<const ucontext_t*>(state->uc_mcontext.regs[2]);
  }
  const auto& machine = state->uc_mcontext;
  const uint64_t index = g_head.fetch_add(1, std::memory_order_relaxed);
  Sample& sample = g_ring[index % kRing];
  sample.sequence.store(0, std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_release);
  sample.tid = int32_t(syscall(SYS_gettid));
  sample.cpu = uint8_t(sched_getcpu());
  sample.pc[0] = uintptr_t(machine.pc) & kAddressMask;
  // The link register names the caller of a function without its own frame.
  sample.pc[1] = uintptr_t(machine.regs[30]) & kAddressMask;
  sample.depth = uint8_t(Walk(uintptr_t(machine.regs[29]), sample.pc, 2, kDepth));
  sample.sequence.store(index + 1, std::memory_order_release);
  errno = saved_errno;
}

// ---------------------------------------------------------------- waits

struct WaitSite {
  int32_t tid;
  int depth;
  uintptr_t pc[kWaitDepth];
  uint64_t ns;
  uint32_t count;
};

// The chain of the calling thread, read straight from its own stack: a wait is
// recorded thousands of times a second, and reading through the kernel cost a
// tenth of a core. A frame outside the stack ends the walk.
int WalkOwnStack(uintptr_t frame, uintptr_t* pc, int max) {
  thread_local uintptr_t low = 0, high = 0;
  if (!high) {
    pthread_attr_t attributes;
    void* stack = nullptr;
    size_t size = 0;
    if (pthread_getattr_np(pthread_self(), &attributes)) return 0;
    if (!pthread_attr_getstack(&attributes, &stack, &size)) {
      low = uintptr_t(stack);
      high = low + size;
    }
    pthread_attr_destroy(&attributes);
  }
  // A fiber or signal stack is not this one: those go through the kernel.
  if (frame < low || frame >= high) return Walk(frame, pc, 0, max);
  int count = 0;
  while (count < max && !(frame & 7) && frame >= low && frame + 2 * sizeof(uintptr_t) <= high) {
    const uintptr_t* record = reinterpret_cast<const uintptr_t*>(frame);
    if (!record[1]) break;
    pc[count++] = record[1] & kAddressMask;
    if (record[0] <= frame) break;
    frame = record[0];
  }
  return count;
}

std::mutex g_wait_mutex;
std::unordered_map<uint64_t, WaitSite> g_wait_sites;
std::unordered_map<int32_t, uint64_t> g_wait_totals;

// ---------------------------------------------------------------- names

struct Symbol {
  uintptr_t address;
  uint32_t size;
  uint32_t name;  // offset into Module::strings
};

struct Module {
  uintptr_t begin = 0, end = 0, base = 0;
  std::string path, file;
  bool loaded = false;
  std::vector<Symbol> symbols;
  std::string strings;
};

enum class Kind : uint8_t {
  kGameCode,
  kGameApp,
  kConsole,
  kRenderer,
  kDriver,
  kCLibrary,
  kCppLibrary,
  kSdl,
  kSound,
  kJava,
  kOther,
  kCount
};

const char* KindName(Kind kind) {
  static const char* const names[] = {
      "game's own code", "game app code", "console emulation", "renderer",
      "graphics driver", "C library",     "C++ library",       "SDL",
      "Android sound",   "Java",          "other"};
  return names[size_t(kind)];
}

bool Ours(Kind kind) {
  return kind == Kind::kGameCode || kind == Kind::kGameApp || kind == Kind::kConsole ||
         kind == Kind::kRenderer || kind == Kind::kSdl;
}

struct Place {
  std::string name;
  Kind kind = Kind::kOther;
};

std::vector<std::unique_ptr<Module>> g_modules;
std::unordered_map<uintptr_t, Place> g_places;

int AddModule(dl_phdr_info* info, size_t, void*) {
  if (!info->dlpi_name || !info->dlpi_name[0]) return 0;
  for (int i = 0; i < info->dlpi_phnum; ++i) {
    const auto& header = info->dlpi_phdr[i];
    if (header.p_type != PT_LOAD || !(header.p_flags & PF_X)) continue;
    const uintptr_t begin = info->dlpi_addr + header.p_vaddr;
    bool known = false;
    for (const auto& module : g_modules) known |= module->begin == begin;
    if (known) continue;
    auto module = std::make_unique<Module>();
    module->begin = begin;
    module->end = begin + header.p_memsz;
    module->base = info->dlpi_addr;
    module->path = info->dlpi_name;
    const size_t slash = module->path.rfind('/');
    module->file = slash == std::string::npos ? module->path : module->path.substr(slash + 1);
    g_modules.push_back(std::move(module));
  }
  return 0;
}

void LoadSymbols(Module& module) {
  module.loaded = true;
  const int file = open(module.path.c_str(), O_RDONLY | O_CLOEXEC);
  if (file < 0) return;
  struct stat status{};
  if (fstat(file, &status) || status.st_size < off_t(sizeof(Elf64_Ehdr))) {
    close(file);
    return;
  }
  const size_t size = size_t(status.st_size);
  void* mapped = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, file, 0);
  close(file);
  if (mapped == MAP_FAILED) return;
  const auto* data = static_cast<const uint8_t*>(mapped);
  const auto* header = reinterpret_cast<const Elf64_Ehdr*>(data);
  const auto inside = [size](uint64_t offset, uint64_t length) {
    return offset <= size && length <= size - offset;
  };
  if (!std::memcmp(header->e_ident, ELFMAG, SELFMAG) && header->e_ident[EI_CLASS] == ELFCLASS64 &&
      inside(header->e_shoff, uint64_t(header->e_shnum) * sizeof(Elf64_Shdr))) {
    const auto* sections = reinterpret_cast<const Elf64_Shdr*>(data + header->e_shoff);
    const Elf64_Shdr* table = nullptr;
    for (int i = 0; i < header->e_shnum; ++i) {
      if (sections[i].sh_type == SHT_SYMTAB) table = &sections[i];
      if (sections[i].sh_type == SHT_DYNSYM && !table) table = &sections[i];
    }
    if (table && table->sh_link < header->e_shnum && inside(table->sh_offset, table->sh_size)) {
      const Elf64_Shdr& names = sections[table->sh_link];
      if (inside(names.sh_offset, names.sh_size)) {
        const auto* symbols = reinterpret_cast<const Elf64_Sym*>(data + table->sh_offset);
        for (size_t i = 0; i < table->sh_size / sizeof(Elf64_Sym); ++i) {
          const Elf64_Sym& symbol = symbols[i];
          if (ELF64_ST_TYPE(symbol.st_info) != STT_FUNC || symbol.st_shndx == SHN_UNDEF ||
              !symbol.st_value || symbol.st_name >= names.sh_size) {
            continue;
          }
          const char* name = reinterpret_cast<const char*>(data + names.sh_offset) + symbol.st_name;
          const size_t length = strnlen(name, size_t(names.sh_size - symbol.st_name));
          module.symbols.push_back({module.base + symbol.st_value, uint32_t(symbol.st_size),
                                    uint32_t(module.strings.size())});
          module.strings.append(name, length);
          module.strings.push_back('\0');
        }
        std::sort(module.symbols.begin(), module.symbols.end(),
                  [](const Symbol& a, const Symbol& b) { return a.address < b.address; });
      }
    }
  }
  munmap(mapped, size);
}

// A C++ name without its arguments and template arguments, short enough to read.
std::string ShortName(const char* mangled) {
  std::string name = mangled;
  if (const size_t llvm = name.find(".llvm."); llvm != std::string::npos) name.resize(llvm);
  int status = 0;
  if (char* plain = abi::__cxa_demangle(name.c_str(), nullptr, nullptr, &status)) {
    name = plain;
    std::free(plain);
  }
  for (const char* drop : {"(anonymous namespace)::", "rex::graphics::gta4_native::",
                           "rex::graphics::", "__ndk1::"}) {
    const size_t length = std::strlen(drop);
    for (size_t at; (at = name.find(drop)) != std::string::npos;) name.erase(at, length);
  }
  std::string result;
  int angle = 0;
  for (size_t i = 0; i < name.size(); ++i) {
    const char c = name[i];
    const bool after_operator = result.size() >= 8 && !result.compare(result.size() - 8, 8, "operator");
    if (c == '<' && !after_operator) {
      ++angle;
    } else if (c == '>' && angle) {
      --angle;
    } else if (!angle) {
      if (c == '(' && !after_operator && !result.empty()) break;
      result += c;
    }
  }
  if (result.size() > 90) result = "..." + result.substr(result.size() - 87);
  return result;
}

const Place& Lookup(uintptr_t pc) {
  if (auto found = g_places.find(pc); found != g_places.end()) return found->second;
  Place place;
  Module* module = nullptr;
  for (const auto& candidate : g_modules) {
    if (pc >= candidate->begin && pc < candidate->end) {
      module = candidate.get();
      break;
    }
  }
  if (!module) {
    place.name = "[unknown]";
  } else {
    if (!module->loaded) LoadSymbols(*module);
    const std::string& file = module->file;
    const auto has = [&file](const char* part) { return file.find(part) != std::string::npos; };
    if (has("libmain")) place.kind = Kind::kGameApp;
    else if (has("rexruntime")) place.kind = Kind::kConsole;
    else if (has("rexgpu")) place.kind = Kind::kRenderer;
    else if (has("mali") || has("GLES") || has("vulkan") || has("gralloc")) place.kind = Kind::kDriver;
    else if (file == "libc.so" || file == "libm.so") place.kind = Kind::kCLibrary;
    else if (has("libc++")) place.kind = Kind::kCppLibrary;
    else if (has("SDL3")) place.kind = Kind::kSdl;
    else if (has("audio") || has("aaudio") || has("OpenSL")) place.kind = Kind::kSound;
    else if (has("libart") || has(".oat") || has(".odex")) place.kind = Kind::kJava;
    auto next = std::upper_bound(module->symbols.begin(), module->symbols.end(), pc,
                                 [](uintptr_t value, const Symbol& s) { return value < s.address; });
    if (next != module->symbols.begin() &&
        (!(next - 1)->size || pc < (next - 1)->address + (next - 1)->size)) {
      place.name = ShortName(module->strings.c_str() + (next - 1)->name);
      if (place.kind == Kind::kGameApp &&
          (!place.name.compare(0, 5, "sub_8") || !place.name.compare(0, 12, "__imp__sub_8"))) {
        place.kind = Kind::kGameCode;
      }
    } else {
      place.name = "[" + file + ", no names]";
    }
  }
  return g_places.emplace(pc, std::move(place)).first->second;
}

// Where the time is: the function itself, and for library code also which of
// our functions asked for it.
std::string OwnPlace(const uintptr_t* pc, int depth) {
  const Place& leaf = Lookup(pc[0]);
  if (Ours(leaf.kind)) return leaf.name;
  std::string text = leaf.name + " {" + KindName(leaf.kind) + "}";
  for (int i = 1; i < depth; ++i) {
    // A return address points after the call.
    const Place& caller = Lookup(pc[i] - 4);
    if (Ours(caller.kind)) return text + " <- " + caller.name;
  }
  return text;
}

// ---------------------------------------------------------------- threads

struct Thread {
  std::string name;
  timer_t timer{};
  bool has_timer = false;
  bool alive = true;
  bool seen = false;
  uint64_t run_ns = 0, wait_ns = 0;            // latest kernel counters
  uint64_t run_start = 0, wait_start = 0;      // at the start of this window
  uint32_t samples = 0, fast_samples = 0;
  std::unordered_map<std::string, uint32_t> own;
  std::unordered_map<std::string, uint32_t> whole;  // with everything it calls
};

bool ReadText(const char* path, char* out, size_t size) {
  const int file = open(path, O_RDONLY | O_CLOEXEC);
  if (file < 0) return false;
  const ssize_t length = read(file, out, size - 1);
  close(file);
  if (length <= 0) return false;
  out[length] = 0;
  return true;
}

void ReadThreadTimes(pid_t tid, Thread& thread) {
  char path[64], text[512];
  std::snprintf(path, sizeof(path), "/proc/self/task/%d/schedstat", tid);
  unsigned long long run = 0, wait = 0;
  if (ReadText(path, text, sizeof(text)) && std::sscanf(text, "%llu %llu", &run, &wait) == 2 &&
      run) {
    thread.run_ns = run;
    thread.wait_ns = wait;
    return;
  }
  // Kernels without those counters: processor time in clock ticks, no wait time.
  std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
  if (!ReadText(path, text, sizeof(text))) return;
  const char* fields = std::strrchr(text, ')');
  unsigned long long user = 0, system = 0;
  if (fields && std::sscanf(fields + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu",
                            &user, &system) == 2) {
    thread.run_ns = (user + system) * (1'000'000'000ull / uint64_t(sysconf(_SC_CLK_TCK)));
  }
}

void StartTimer(pid_t tid, Thread& thread) {
  // The kernel's clock id for another thread's processor time.
  const clockid_t clock = clockid_t((~uint32_t(tid) << 3) | 6u);
  sigevent event{};
  event.sigev_notify = SIGEV_THREAD_ID;
  event.sigev_signo = SampleSignal();
  event.sigev_notify_thread_id = tid;
  if (timer_create(clock, &event, &thread.timer)) return;
  const itimerspec period{{0, kSamplePeriodNs}, {0, kSamplePeriodNs}};
  if (timer_settime(thread.timer, 0, &period, nullptr)) {
    timer_delete(thread.timer);
    return;
  }
  thread.has_timer = true;
}

void ScanThreads(std::map<pid_t, Thread>& threads, pid_t reporter) {
  DIR* directory = opendir("/proc/self/task");
  if (!directory) return;
  for (auto& [tid, thread] : threads) thread.seen = false;
  while (const dirent* entry = readdir(directory)) {
    const pid_t tid = pid_t(std::strtol(entry->d_name, nullptr, 10));
    if (tid <= 0) continue;
    const bool added = !threads.count(tid);
    Thread& thread = threads[tid];
    thread.seen = true;
    ReadThreadTimes(tid, thread);
    char path[64], name[32];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
    if (ReadText(path, name, sizeof(name))) {
      thread.name.assign(name, std::strcspn(name, "\n"));
    }
    if (added) {
      thread.run_start = thread.run_ns;
      thread.wait_start = thread.wait_ns;
      if (tid != reporter) StartTimer(tid, thread);
    }
  }
  closedir(directory);
  for (auto& [tid, thread] : threads) {
    if (!thread.seen && thread.alive) {
      thread.alive = false;
      if (thread.has_timer) timer_delete(thread.timer);
      thread.has_timer = false;
    }
  }
}

// ---------------------------------------------------------------- report

struct CpuSpeed {
  int count = 0;
  long max_khz[16] = {};
  double sum_khz[16] = {};
  uint32_t reads = 0;
  bool Fast(int cpu) const {
    long best = 0;
    for (int i = 0; i < count; ++i) best = std::max(best, max_khz[i]);
    return cpu >= 0 && cpu < count && best && max_khz[cpu] == best;
  }
};

long ReadNumber(const char* format, int cpu) {
  char path[96], text[32];
  std::snprintf(path, sizeof(path), format, cpu);
  return ReadText(path, text, sizeof(text)) ? std::strtol(text, nullptr, 10) : 0;
}

struct Disk {
  uint64_t read_bytes = 0, major_faults = 0;
};

Disk ReadDisk() {
  Disk disk;
  char text[1024];
  if (ReadText("/proc/self/io", text, sizeof(text))) {
    if (const char* line = std::strstr(text, "\nread_bytes:")) {
      disk.read_bytes = std::strtoull(line + 12, nullptr, 10);
    }
  }
  if (ReadText("/proc/self/stat", text, sizeof(text))) {
    const char* fields = std::strrchr(text, ')');
    unsigned long long faults = 0;
    if (fields && std::sscanf(fields + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %llu", &faults) == 1) {
      disk.major_faults = faults;
    }
  }
  return disk;
}

__attribute__((format(printf, 1, 2))) void Line(const char* format, ...) {
  va_list arguments;
  va_start(arguments, format);
  __android_log_vprint(ANDROID_LOG_WARN, "LibertyTime", format, arguments);
  va_end(arguments);
  usleep(300);  // a burst of hundreds of lines can overflow the log buffer
}

std::vector<std::pair<std::string, uint32_t>> Top(
    const std::unordered_map<std::string, uint32_t>& counts, size_t limit) {
  std::vector<std::pair<std::string, uint32_t>> list(counts.begin(), counts.end());
  std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) {
    return a.second != b.second ? a.second > b.second : a.first < b.first;
  });
  if (list.size() > limit) list.resize(limit);
  return list;
}

struct Window {
  uint64_t begin = 0;
  uint32_t frames_start = 0;
  uint64_t lost = 0;
  Disk disk;
  std::unordered_map<std::string, uint32_t> own;
  uint32_t kinds[size_t(Kind::kCount)] = {};
  uint32_t samples = 0;
  double gpu_ms_sum = 0;  // one reading a second
  uint32_t gpu_reads = 0;
};

void Print(std::map<pid_t, Thread>& threads, Window& window, CpuSpeed& speed, uint64_t now,
           pid_t reporter) {
  const double seconds = double(now - window.begin) / 1e9;
  const uint32_t frames = g_frames.load(std::memory_order_relaxed) - window.frames_start;
  const double per = frames ? double(frames) : seconds;
  const char* unit = frames ? "frame" : "second";

  std::unordered_map<uint64_t, WaitSite> sites;
  std::unordered_map<int32_t, uint64_t> asleep_known;
  {
    std::lock_guard lock(g_wait_mutex);
    sites.swap(g_wait_sites);
    asleep_known.swap(g_wait_totals);
  }

  Line("==================== full time report ====================");
  Line("%.1f s, %u frames, %.1f ms each (%.1f fps). Every 'ms' below is per %s.", seconds, frames,
       frames ? seconds * 1000.0 / frames : 0.0, double(frames) / seconds, unit);
  if (window.gpu_reads) {
    Line("graphics chip works %.1f ms per frame (its parts: the gpu-passes and gpu-work lines)",
         window.gpu_ms_sum / window.gpu_reads);
  }
  if (speed.reads) {
    std::string text;
    char part[64];
    for (int i = 0; i < speed.count; ++i) {
      std::snprintf(part, sizeof(part), " %d%s:%.2f/%.2f", i, speed.Fast(i) ? "*" : "",
                    speed.sum_khz[i] / speed.reads / 1e6, double(speed.max_khz[i]) / 1e6);
      text += part;
    }
    Line("core speed average/top GHz (* = fast core):%s", text.c_str());
  }
  if (char text[4096]; ReadText("/proc/meminfo", text, sizeof(text))) {
    const auto mb = [&text](const char* name) {
      const char* line = std::strstr(text, name);
      return line ? std::strtoul(line + std::strlen(name), nullptr, 10) / 1024 : 0ul;
    };
    char status[4096];
    const char* rss =
        ReadText("/proc/self/status", status, sizeof(status)) ? std::strstr(status, "VmRSS:") : nullptr;
    Line("memory: phone has %lu MB free for apps, %lu MB free swap; this game holds %lu MB",
         mb("MemAvailable:"), mb("SwapFree:"),
         rss ? std::strtoul(rss + 6, nullptr, 10) / 1024 : 0ul);
  }
  const Disk disk = ReadDisk();
  Line("read from storage %.1f MB, waits for a memory page from storage %llu",
       double(disk.read_bytes - window.disk.read_bytes) / 1048576.0,
       static_cast<unsigned long long>(disk.major_faults - window.disk.major_faults));
  if (window.lost) Line("samples lost: %llu", static_cast<unsigned long long>(window.lost));

  struct Row {
    pid_t tid;
    Thread* thread;
    double run, wait, asleep, known;
  };
  std::vector<Row> rows;
  double small_run = 0, small_wait = 0;
  int small = 0;
  const double window_ms = seconds * 1000.0;
  for (auto& [tid, thread] : threads) {
    const double run = double(thread.run_ns - thread.run_start) / 1e6;
    const double wait = double(thread.wait_ns - thread.wait_start) / 1e6;
    if ((run + wait) / per < 0.2) {
      small_run += run;
      small_wait += wait;
      ++small;
      continue;
    }
    rows.push_back({tid, &thread, run / per, wait / per,
                    std::max(0.0, window_ms - run - wait) / per,
                    double(asleep_known[tid]) / 1e6 / per});
  }
  std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.run > b.run; });
  Line("-- threads: running | waiting for a free core | asleep (of it, place known) | on fast cores"
       " | where it runs most");
  for (const Row& row : rows) {
    // Threads often share a name; this says which one this is.
    const auto most = Top(row.thread->own, 1);
    Line("thread %-15s %5d: %6.2f | %5.2f | %6.2f (%6.2f) | %3u%% | %s", row.thread->name.c_str(),
         row.tid, row.run, row.wait, row.asleep, std::min(row.known, row.asleep),
         row.thread->samples ? row.thread->fast_samples * 100 / row.thread->samples : 0,
         row.tid == reporter ? "writes this report" : most.empty() ? "" : most[0].first.c_str());
  }
  Line("thread and %d small ones together: %.2f running, %.2f waiting for a core", small,
       small_run / per, small_wait / per);

  if (window.samples) {
    Line("-- all processor time by part of the app");
    for (size_t i = 0; i < size_t(Kind::kCount); ++i) {
      if (window.kinds[i] * 200 < window.samples) continue;
      Line("part %-18s %3u%%", KindName(Kind(i)), window.kinds[i] * 100 / window.samples);
    }
    double total_run = small_run;
    for (const Row& row : rows) total_run += row.run * per;
    Line("-- busiest functions, all threads together (own work only)");
    for (const auto& [name, count] : Top(window.own, 30)) {
      Line("all  %6.2f ms  %s", total_run / per * count / window.samples, name.c_str());
    }
  }

  size_t detailed = 0;
  for (const Row& row : rows) {
    const Thread& thread = *row.thread;
    if (detailed >= 10 || row.run < 0.5 || row.tid == reporter) continue;
    ++detailed;
    Line("-- %s %d: %.2f ms running, %u samples", thread.name.c_str(), row.tid, row.run,
         thread.samples);
    if (!thread.samples) continue;
    for (const auto& [name, count] : Top(thread.own, 18)) {
      const double ms = row.run * count / thread.samples;
      if (ms < 0.05) break;
      Line("own  %6.2f ms  %s", ms, name.c_str());
    }
    for (const auto& [name, count] : Top(thread.whole, 14)) {
      const double ms = row.run * count / thread.samples;
      if (ms < 0.3) break;
      Line("job  %6.2f ms  %s", ms, name.c_str());
    }
  }

  Line("-- where threads sleep: ms | times | who is waiting, then who called it");
  std::vector<const WaitSite*> waits;
  for (const auto& [key, site] : sites) waits.push_back(&site);
  std::sort(waits.begin(), waits.end(),
            [](const WaitSite* a, const WaitSite* b) { return a->ns > b->ns; });
  for (const Row& row : rows) {
    int printed = 0;
    for (const WaitSite* site : waits) {
      if (site->tid != row.tid) continue;
      const double ms = double(site->ns) / 1e6 / per;
      if (ms < 0.3 || printed >= 4) break;
      ++printed;
      std::string chain;
      int named = 0;
      for (int i = 0; i < site->depth && named < 7; ++i) {
        const Place& place = Lookup(site->pc[i] - 4);
        if (!Ours(place.kind) || place.name.find("time_report::") != std::string::npos ||
            place.name.find("WaitSpan") != std::string::npos ||
            place.name.find("PosixConditionBase") != std::string::npos) {
          continue;
        }
        if (named++) chain += " <- ";
        chain += place.name;
      }
      Line("sleep %-15s %6.2f ms x%.1f  %s", row.thread->name.c_str(), ms, site->count / per,
           chain.c_str());
    }
  }
  Line("==================== end of report ====================");
}

void FindOtherSampler() {
  struct sigaction sampler{};
  if (!sigaction(SIGPROF, nullptr, &sampler) && sampler.sa_handler != SIG_DFL &&
      sampler.sa_handler != SIG_IGN) {
    g_other_sampler.store(reinterpret_cast<uintptr_t>(sampler.sa_sigaction),
                          std::memory_order_relaxed);
  }
}

void Report() {
  pthread_setname_np(pthread_self(), "TimeReport");
  const pid_t reporter = pid_t(syscall(SYS_gettid));
  std::map<pid_t, Thread> threads;
  CpuSpeed speed;
  speed.count = int(std::min(16l, std::max(1l, sysconf(_SC_NPROCESSORS_CONF))));
  for (int i = 0; i < speed.count; ++i) {
    speed.max_khz[i] = ReadNumber("/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
  }
  Window window;
  window.begin = NowNs();
  window.frames_start = g_frames.load();
  window.disk = ReadDisk();
  uint64_t tail = 0;
  uint32_t ticks = 0;
  Line("full time report on: the first one comes in %llu seconds",
       static_cast<unsigned long long>(kReportNs / 1'000'000'000ull));
  ScanThreads(threads, reporter);
  while (true) {
    FindOtherSampler();
    usleep(250'000);
    // Name the samples.
    dl_iterate_phdr(AddModule, nullptr);
    const uint64_t head = g_head.load(std::memory_order_acquire);
    if (head - tail > kRing) {
      window.lost += head - tail - kRing;
      tail = head - kRing;
    }
    for (; tail < head; ++tail) {
      const Sample& slot = g_ring[tail % kRing];
      if (slot.sequence.load(std::memory_order_acquire) != tail + 1) {
        ++window.lost;
        continue;
      }
      uintptr_t pc[kDepth];
      const int32_t tid = slot.tid;
      const int cpu = slot.cpu;
      const int depth = std::min<int>(slot.depth, kDepth);
      std::memcpy(pc, slot.pc, sizeof(pc));
      std::atomic_thread_fence(std::memory_order_acquire);
      if (slot.sequence.load(std::memory_order_relaxed) != tail + 1 || depth < 1) {
        ++window.lost;
        continue;
      }
      const auto found = threads.find(tid);
      if (found == threads.end()) continue;
      Thread& thread = found->second;
      const std::string own = OwnPlace(pc, depth);
      ++thread.samples;
      thread.fast_samples += speed.Fast(cpu) ? 1 : 0;
      ++thread.own[own];
      ++window.own[own];
      ++window.samples;
      ++window.kinds[size_t(Lookup(pc[0]).kind)];
      const std::string* seen[kDepth];
      int count = 0;
      for (int i = 0; i < depth; ++i) {
        const Place& place = Lookup(i ? pc[i] - 4 : pc[0]);
        if (!Ours(place.kind)) continue;
        bool repeat = false;
        for (int j = 0; j < count; ++j) repeat |= *seen[j] == place.name;
        if (repeat) continue;
        seen[count++] = &place.name;
        ++thread.whole[place.name];
      }
    }
    if (++ticks % 4) continue;
    ScanThreads(threads, reporter);
    if (const long busy = std::strtol(
            rex::cvar::GetFlagByName("gta4_hud_gpu_busy_x10").c_str(), nullptr, 10);
        busy > 0) {
      window.gpu_ms_sum += double(busy) / 10.0;
      ++window.gpu_reads;
    }
    for (int i = 0; i < speed.count; ++i) {
      speed.sum_khz[i] +=
          double(ReadNumber("/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", i));
    }
    ++speed.reads;
    const uint64_t now = NowNs();
    if (now - window.begin < kReportNs) continue;
    Print(threads, window, speed, now, reporter);
    for (auto it = threads.begin(); it != threads.end();) {
      Thread& thread = it->second;
      if (!thread.alive) {
        it = threads.erase(it);
        continue;
      }
      thread.run_start = thread.run_ns;
      thread.wait_start = thread.wait_ns;
      thread.samples = thread.fast_samples = 0;
      thread.own.clear();
      thread.whole.clear();
      ++it;
    }
    window = Window{};
    window.begin = NowNs();
    window.frames_start = g_frames.load();
    window.disk = ReadDisk();
    std::fill(std::begin(speed.sum_khz), std::end(speed.sum_khz), 0.0);
    speed.reads = 0;
  }
}

bool Start() {
  g_pid = getpid();
  g_ring = new Sample[kRing];
  struct sigaction previous{};
  if (sigaction(SampleSignal(), nullptr, &previous) || previous.sa_handler != SIG_DFL) {
    Line("full time report: the sampling signal is taken, no report");
    return false;
  }
  struct sigaction action{};
  action.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
  action.sa_sigaction = OnSample;
  sigemptyset(&action.sa_mask);
  if (sigaction(SampleSignal(), &action, nullptr)) return false;
  FindOtherSampler();
  g_active.store(true, std::memory_order_release);
  std::thread(Report).detach();
  return true;
}

}  // namespace

void CountFrame() {
  static const bool wanted = REXCVAR_GET(gta4_time_report);
  if (!wanted) return;
  g_frames.fetch_add(1, std::memory_order_relaxed);
  static const bool started = Start();
  (void)started;
}

uint64_t WaitBegin() {
  return NowNs();
}

void WaitEnd(uint64_t begin) {
  const uint64_t ns = NowNs() - begin;
  thread_local const int32_t tid = int32_t(syscall(SYS_gettid));
  WaitSite site{};
  if (ns >= kShortWaitNs) {
    site.depth = WalkOwnStack(uintptr_t(__builtin_frame_address(0)), site.pc, kWaitDepth);
  }
  uint64_t key = 1469598103934665603ull ^ uint32_t(tid);
  for (int i = 0; i < site.depth; ++i) key = (key ^ site.pc[i]) * 1099511628211ull;
  std::lock_guard lock(g_wait_mutex);
  g_wait_totals[tid] += ns;
  if (!site.depth) return;
  WaitSite& entry = g_wait_sites.try_emplace(key, site).first->second;
  entry.tid = tid;
  entry.ns += ns;
  ++entry.count;
}

}  // namespace rex::time_report

#endif  // REX_PLATFORM_ANDROID
