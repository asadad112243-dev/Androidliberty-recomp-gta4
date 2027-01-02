// Keeps the threads that carry the frame on the fast cores.
//
// The scheduler moves them freely: the guest render thread was seen on a little
// core while the prime core idled. Every two seconds this finds the threads by
// their job, not by how busy they are (a ranking by processor time picked
// loading and sound threads and left the recorder on the little cores):
//
//   1. the guest thread that presents frames (see NoteFrameThread),
//   2. the recorder ("GtaRecorder"), or the command worker ("GtaWorker") when
//      there is no recorder,
//   3. the game's main thread ("Main XThread"),
//   4. the command worker.
//
// gta4_thread_pinning says how many of them, in that order, may only run on the
// two fastest cores. They share both cores rather than holding one each, and no
// other thread is confined: keeping the rest on the little cores cost frames.
//
// Audio threads (known by name, or realtime) are never confined: on the
// leftover cores they compete with streaming and loading, and the little cores
// alone cannot decode XMA through a load spike.
// They are recognised by name, not priority: a phone can run every thread of
// the app at nice -20.
#include <dirent.h>
#include <sched.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <android/log.h>

#include <rex/cvar.h>

#include "android_thread_pinning.h"

REXCVAR_DEFINE_UINT32(gta4_thread_pinning, 0, "GTA IV/Performance",
                      "Keep this many of the frame's threads (render, recorder, main, worker) "
                      "on the two fast cores (0 = leave scheduling to Android)")
    .range(0, 4);

REXCVAR_DEFINE_BOOL(gta4_audio_big_cores, false, "GTA IV/Performance",
                    "Keep the sound mixer, helper and decoder threads on the two fast cores");

namespace {

// The thread that last presented a frame.
std::atomic<pid_t> g_frame_thread{0};

struct ThreadStat {
  std::string name;    // lower case
  bool audio = false;  // a sound thread or realtime: left on every core
  bool mixer = false;  // the game's mixer, its helper or the XMA decoder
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
  // Fields after the parenthesized name: state is field 3.
  const char* p = std::strrchr(buffer, ')');
  if (!p || !open || open > p) return {};
  std::string name(open + 1, p);
  for (char& c : name) c = char(std::tolower(static_cast<unsigned char>(c)));
  const bool sound = name.find("audio") != std::string::npos ||
                     name.find("xma") != std::string::npos;
  const bool mixer = name.find("audio worker") != std::string::npos ||
                     name.find("audio helper") != std::string::npos ||
                     name.find("xma") != std::string::npos;
  // Field 19 is nice, 39 the core, 41 the scheduling policy (1 FIFO, 2 RR).
  long nice = 0, policy = 0, core = -1;
  int field = 2;
  for (const char* c = p + 1; *c && field < 41; ++c) {
    if (*c == ' ') {
      ++field;
      if (field == 19) nice = std::strtol(c + 1, nullptr, 10);
      if (field == 39) core = std::strtol(c + 1, nullptr, 10);
      if (field == 41) policy = std::strtol(c + 1, nullptr, 10);
    }
  }
  const bool realtime = policy == 1 || policy == 2;
  return {std::move(name), sound || realtime, mixer, nice, core};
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

// Whether a pinned thread may still only run on the cores asked for. Some
// phones move threads back on their own, which makes pinning do nothing.
bool StillOn(pid_t tid, const cpu_set_t& asked) {
  cpu_set_t set;
  CPU_ZERO(&set);
  if (syscall(__NR_sched_getaffinity, tid, sizeof(set), &set) < 0) return true;
  return CPU_EQUAL(&set, &asked);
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

// What was asked for one of the frame threads, checked two seconds later.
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

// Threads recognised by name. A new thread inherits its creator's name, so the
// lowest thread id wins: that is the one that named itself.
void Claim(pid_t& role, pid_t tid) {
  if (!role || tid < role) role = tid;
}

void PinningLoop() {
  const std::vector<int> cores = CoresByMaxFrequency();
  if (cores.size() < 6) return;
  cpu_set_t all, fast;
  CPU_ZERO(&all);
  for (int cpu : cores) CPU_SET(cpu, &all);
  CPU_ZERO(&fast);
  CPU_SET(cores[0], &fast);
  CPU_SET(cores[1], &fast);
  uint32_t applied = 0;
  std::vector<pid_t> held;  // the threads kept on the fast cores
  bool reported_reset = false;
  bool reported_mixer = false;
  std::vector<Watched> watched;
  unsigned passes = 0, checks = 0, outside = 0;
  for (;;) {
    std::this_thread::sleep_for(std::chrono::seconds(2));
    const uint32_t pinned = std::min<uint32_t>(REXCVAR_GET(gta4_thread_pinning), 4);
    const bool mixer_on_big = REXCVAR_GET(gta4_audio_big_cores);
    const pid_t presenting = g_frame_thread.load(std::memory_order_relaxed);
    pid_t render = 0, recorder = 0, main_thread = 0, worker = 0;
    std::vector<pid_t> other;
    std::vector<pid_t> audio;
    std::vector<pid_t> mixer;  // held on the fast cores, when asked
    if (DIR* directory = opendir("/proc/self/task")) {
      while (dirent* entry = readdir(directory)) {
        const pid_t tid = pid_t(std::atoi(entry->d_name));
        if (tid <= 0) continue;
        const ThreadStat stat = ReadThreadStat(tid);
        if (stat.audio) {
          (mixer_on_big && stat.mixer ? mixer : audio).push_back(tid);
          continue;
        }
        other.push_back(tid);
        if (tid == presenting) render = tid;
        if (stat.name == "gtarecorder") Claim(recorder, tid);
        if (stat.name == "gtaworker") Claim(worker, tid);
        if (stat.name.starts_with("main xthread")) Claim(main_thread, tid);
      }
      closedir(directory);
    }
    for (pid_t tid : held) {
      if (!reported_reset && !StillOn(tid, fast)) {
        reported_reset = true;
        __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                            "thread-pinning: the system moved a pinned thread off the fast cores");
      }
    }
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
    if (!mixer.empty()) {
      for (pid_t tid : mixer) SetAffinity(tid, fast);
      if (!reported_mixer) {
        reported_mixer = true;
        __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                            "thread-pinning: sound threads on cores %d,%d", cores[0], cores[1]);
      }
    }
    if (!pinned && !applied) continue;

    std::vector<pid_t> roles;
    const pid_t drawing = recorder ? recorder : worker;
    for (pid_t tid : {render, drawing, main_thread, worker}) {
      if (roles.size() >= pinned) break;
      if (tid && std::find(roles.begin(), roles.end(), tid) == roles.end()) roles.push_back(tid);
    }
    // Every thread is set on each pass: a new one inherits its creator's cores.
    for (pid_t tid : other) {
      const bool chosen = std::find(roles.begin(), roles.end(), tid) != roles.end();
      SetAffinity(tid, chosen ? fast : all);
      if (chosen) watched.push_back({tid, fast});
    }
    for (pid_t tid : audio) SetAffinity(tid, all);
    if (roles != held || pinned != applied) {
      std::string names;
      for (pid_t tid : roles) {
        if (!names.empty()) names += ", ";
        names += ReadLine("/proc/self/task/" + std::to_string(tid) + "/comm");
      }
      __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                          "thread-pinning: cores %d,%d for %s", cores[0], cores[1],
                          names.empty() ? "no thread" : names.c_str());
    }
    held = std::move(roles);
    applied = pinned;
  }
}

const bool g_pinning_started = [] {
  std::thread(PinningLoop).detach();
  return true;
}();

}  // namespace

namespace gta4 {

void NoteFrameThread() {
  g_frame_thread.store(gettid(), std::memory_order_relaxed);
}

}  // namespace gta4
