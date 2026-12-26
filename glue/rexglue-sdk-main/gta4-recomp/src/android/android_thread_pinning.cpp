// Keeps the busiest threads of the process on dedicated big cores.
//
// Six threads carry the frame (guest render thread, recorder, command worker,
// and three lighter ones) and the scheduler moves them freely: the guest
// render thread was seen on a little core while the prime core idled, and the
// recorder spent ~30% of each frame off-CPU. Every two seconds this ranks the
// process's threads by CPU time over the last interval, gives the top ones a
// big core each (fastest first) and confines every other thread to the
// remaining cores. Threads are re-ranked continuously, so roles that move
// between threads (loading, cutscenes) follow.
//
// Audio threads (known by name, or realtime) are never confined: on the
// leftover cores they compete with streaming and loading, and the little cores
// alone cannot decode XMA through a load spike.
//
// The same pass puts any other thread found at audio priority (nice -16 or
// more urgent) back to -4. Priority is inherited by new threads, and busy game
// threads at audio priority were skipped here as audio and competed with the
// sound threads as equals. This part runs with pinning off too.
#include <dirent.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <android/log.h>

#include <rex/cvar.h>

REXCVAR_DEFINE_UINT32(gta4_thread_pinning, 0, "GTA IV/Performance",
                      "Give the N busiest threads a big core each and keep the others off them "
                      "(0 = leave scheduling to Android)")
    .range(0, 4);

namespace {

struct ThreadStat {
  uint64_t ticks = 0;
  bool audio = false;  // a sound thread or realtime: left on every core
  bool too_urgent = false;  // not a sound thread, yet at audio priority
  long nice = 0;
  long core = -1;      // the core it last ran on
};

ThreadStat ReadThreadStat(pid_t tid) {
  char path[64];
  std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
  FILE* file = std::fopen(path, "r");
  if (!file) return {};
  char buffer[512];
  const size_t length = std::fread(buffer, 1, sizeof(buffer) - 1, file);
  std::fclose(file);
  buffer[length] = 0;
  const char* open = std::strchr(buffer, '(');
  // Fields after the parenthesized name: state is field 3, utime 14, stime 15.
  const char* p = std::strrchr(buffer, ')');
  if (!p || !open || open > p) return {};
  std::string name(open + 1, p);
  for (char& c : name) c = char(std::tolower(static_cast<unsigned char>(c)));
  const bool sound = name.find("audio") != std::string::npos ||
                     name.find("xma") != std::string::npos;
  // Field 19 is nice, 39 the core, 41 the scheduling policy (1 FIFO, 2 RR).
  unsigned long long utime = 0, stime = 0;
  long nice = 0, policy = 0, core = -1;
  int field = 2;
  for (const char* c = p + 1; *c && field < 41; ++c) {
    if (*c == ' ') {
      ++field;
      if (field == 14) utime = std::strtoull(c + 1, nullptr, 10);
      if (field == 15) stime = std::strtoull(c + 1, nullptr, 10);
      if (field == 19) nice = std::strtol(c + 1, nullptr, 10);
      if (field == 39) core = std::strtol(c + 1, nullptr, 10);
      if (field == 41) policy = std::strtol(c + 1, nullptr, 10);
    }
  }
  const bool realtime = policy == 1 || policy == 2;
  return {utime + stime, sound || realtime, !sound && !realtime && nice <= -16, nice, core};
}

long ReadSysfsLong(const char* format, int cpu) {
  char path[96];
  std::snprintf(path, sizeof(path), format, cpu);
  long value = 0;
  if (FILE* file = std::fopen(path, "r")) {
    if (std::fscanf(file, "%ld", &value) != 1) value = 0;
    std::fclose(file);
  }
  return value;
}

// The cores /proc/cpuinfo names as small ARM designs (A53, A35, A55, A510,
// A520). Used when the sysfs speed files are closed to apps, where sorting by
// them alone would put the little cores 0 and 1 first.
std::vector<bool> LittleCores(long count) {
  std::vector<bool> little(count > 0 ? count : 0, false);
  FILE* file = std::fopen("/proc/cpuinfo", "r");
  if (!file) return little;
  char line[256];
  long cpu = -1;
  while (std::fgets(line, sizeof(line), file)) {
    const char* colon = std::strchr(line, ':');
    if (!colon) continue;
    if (std::strncmp(line, "processor", 9) == 0) {
      cpu = std::strtol(colon + 1, nullptr, 10);
    } else if (std::strncmp(line, "CPU part", 8) == 0 && cpu >= 0 && cpu < count) {
      const long part = std::strtol(colon + 1, nullptr, 0);
      little[cpu] = part == 0xd03 || part == 0xd04 || part == 0xd05 || part == 0xd46 ||
                    part == 0xd80;
    }
  }
  std::fclose(file);
  return little;
}

// Fastest core first. The kernel's cpu_capacity (normalized per-core performance)
// ranks first: on mid-range SoCs such as the Helio G200 (2x A76 at 2.2 GHz,
// 6x A55 at 2.0 GHz) the clock difference alone is too small to tell big from
// little reliably. Max frequency breaks ties, then the core's design, then the
// lower core number.
std::vector<int> CoresByMaxFrequency() {
  struct Core {
    long capacity;
    long frequency;
    bool little;
    int cpu;
  };
  std::vector<Core> cores;
  const long count = sysconf(_SC_NPROCESSORS_CONF);
  const std::vector<bool> little = LittleCores(count);
  for (int cpu = 0; cpu < count && cpu < CPU_SETSIZE; ++cpu) {
    cores.push_back(
        {ReadSysfsLong("/sys/devices/system/cpu/cpu%d/cpu_capacity", cpu),
         ReadSysfsLong("/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu),
         little[cpu], cpu});
  }
  std::stable_sort(cores.begin(), cores.end(), [](const Core& a, const Core& b) {
    if (a.capacity != b.capacity) return a.capacity > b.capacity;
    if (a.frequency != b.frequency) return a.frequency > b.frequency;
    return !a.little && b.little;
  });
  std::vector<int> result;
  for (const Core& core : cores) result.push_back(core.cpu);
  return result;
}

void SetAffinity(pid_t tid, const cpu_set_t& set) {
  static bool reported = false;
  if (syscall(__NR_sched_setaffinity, tid, sizeof(set), &set) != 0 && !reported &&
      errno != ESRCH) {  // ESRCH: the thread has ended
    reported = true;
    __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                        "thread-pinning: the system refused (errno %d)", errno);
  }
}

// Whether a pinned thread is still on only its own core. Some phones move the
// threads back on their own, which makes pinning do nothing.
bool StillOn(pid_t tid, int cpu) {
  cpu_set_t set;
  CPU_ZERO(&set);
  if (syscall(__NR_sched_getaffinity, tid, sizeof(set), &set) < 0) return true;
  return CPU_COUNT(&set) == 1 && CPU_ISSET(cpu, &set);
}

void LowerToDisplayPriority(pid_t tid, long nice) {
  static unsigned reported = 0;
  const int result = setpriority(PRIO_PROCESS, tid, -4);
  if (reported >= 32) return;
  ++reported;
  char path[64], name[32] = "?";
  std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
  if (FILE* file = std::fopen(path, "r")) {
    if (std::fgets(name, sizeof(name), file)) name[std::strcspn(name, "\n")] = 0;
    std::fclose(file);
  }
  __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                      "game-priority %s tid=%d nice %ld -> -4 result=%d", name, int(tid), nice,
                      result);
}

// First line of a /proc or /sys file, "?" when it is closed to apps.
std::string ReadLine(const std::string& path) {
  char line[128] = {};
  if (FILE* file = std::fopen(path.c_str(), "r")) {
    if (!std::fgets(line, sizeof(line), file)) line[0] = 0;
    std::fclose(file);
  }
  line[std::strcspn(line, "\n")] = 0;
  return line[0] ? line : "?";
}

std::string CoreList(const cpu_set_t& set) {
  std::string list;
  for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
    if (!CPU_ISSET(cpu, &set)) continue;
    if (!list.empty()) list += ',';
    list += std::to_string(cpu);
  }
  return list.empty() ? "?" : list;
}

// What was asked for one of the busiest threads, checked two seconds later.
struct Watched {
  pid_t tid;
  cpu_set_t asked;
};

// Writes to the log why pinning does or does not hold: for each watched thread
// the cores asked for, the cores the system now allows, the core it last ran on
// and its core group (cpuset).
void ReportWatched(const std::vector<Watched>& watched, unsigned checks, unsigned outside) {
  utsname system{};
  uname(&system);
  __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                      "thread-pinning check: ran outside the asked cores %u of %u times; "
                      "cores online %s; kernel %s",
                      outside, checks, ReadLine("/sys/devices/system/cpu/online").c_str(),
                      system.release);
  for (const Watched& thread : watched) {
    const std::string task = "/proc/self/task/" + std::to_string(thread.tid) + "/";
    const ThreadStat stat = ReadThreadStat(thread.tid);
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (syscall(__NR_sched_getaffinity, thread.tid, sizeof(allowed), &allowed) < 0) continue;
    __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                        "thread-pinning check: %s asked %s allowed %s ran on %ld nice %ld group %s",
                        ReadLine(task + "comm").c_str(), CoreList(thread.asked).c_str(),
                        CoreList(allowed).c_str(), stat.core, stat.nice,
                        ReadLine(task + "cpuset").c_str());
  }
}

void PinningLoop() {
  const std::vector<int> cores = CoresByMaxFrequency();
  if (cores.size() < 6) return;
  std::unordered_map<pid_t, uint64_t> previous;
  uint32_t applied = 0;
  std::vector<std::pair<pid_t, int>> held;  // pinned threads and their cores
  bool reported_reset = false;
  std::vector<Watched> watched;
  unsigned passes = 0, checks = 0, outside = 0;
  for (;;) {
    std::this_thread::sleep_for(std::chrono::seconds(2));
    const uint32_t pinned = std::min<uint32_t>(REXCVAR_GET(gta4_thread_pinning), 4);
    std::vector<std::pair<uint64_t, pid_t>> usage;
    std::vector<pid_t> audio;
    std::unordered_map<pid_t, uint64_t> current;
    if (DIR* directory = opendir("/proc/self/task")) {
      while (dirent* entry = readdir(directory)) {
        const pid_t tid = pid_t(std::atoi(entry->d_name));
        if (tid <= 0) continue;
        const ThreadStat stat = ReadThreadStat(tid);
        if (stat.too_urgent) LowerToDisplayPriority(tid, stat.nice);
        const uint64_t ticks = stat.ticks;
        current[tid] = ticks;
        if (stat.audio) {
          audio.push_back(tid);
          continue;
        }
        // A thread not seen last time started since then, so all its time is
        // recent. Counting it as idle put new busy threads on the slow cores.
        const auto old = previous.find(tid);
        usage.emplace_back(
            old != previous.end() && ticks >= old->second ? ticks - old->second : ticks, tid);
      }
      closedir(directory);
    }
    previous.swap(current);
    for (const auto& [tid, cpu] : held) {
      if (!reported_reset && !StillOn(tid, cpu)) {
        reported_reset = true;
        __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                            "thread-pinning: the system moved a pinned thread off core %d", cpu);
      }
    }
    held.clear();
    for (const Watched& thread : watched) {
      const long core = ReadThreadStat(thread.tid).core;
      if (core < 0 || core >= CPU_SETSIZE) continue;  // the thread has ended
      ++checks;
      if (!CPU_ISSET(core, &thread.asked)) ++outside;
    }
    // Every ten seconds while pinning is on.
    if (!watched.empty() && ++passes % 5 == 0) {
      ReportWatched(watched, checks, outside);
      checks = outside = 0;
    }
    watched.clear();
    if (!pinned && !applied) continue;
    std::sort(usage.rbegin(), usage.rend());
    cpu_set_t rest;
    CPU_ZERO(&rest);
    for (size_t i = pinned; i < cores.size(); ++i) CPU_SET(cores[i], &rest);
    for (size_t i = 0; i < usage.size(); ++i) {
      cpu_set_t set;
      CPU_ZERO(&set);
      if (!pinned) {
        for (int cpu : cores) CPU_SET(cpu, &set);
      } else if (i < pinned) {
        CPU_SET(cores[i], &set);
        held.emplace_back(usage[i].second, cores[i]);
      } else {
        set = rest;
      }
      SetAffinity(usage[i].second, set);
      if (pinned && i < 4) watched.push_back({usage[i].second, set});
    }
    cpu_set_t all;
    CPU_ZERO(&all);
    for (int cpu : cores) CPU_SET(cpu, &all);
    for (pid_t tid : audio) SetAffinity(tid, all);
    if (pinned != applied) {
      __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp", "thread-pinning: %u threads on cores %d,%d,%d",
                          pinned, cores[0], cores[1], cores[2]);
    }
    applied = pinned;
  }
}

const bool g_pinning_started = [] {
  std::thread(PinningLoop).detach();
  return true;
}();

}  // namespace
