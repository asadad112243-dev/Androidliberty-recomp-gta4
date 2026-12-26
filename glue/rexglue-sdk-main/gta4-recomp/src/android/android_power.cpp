// Power and heat: Android's performance hint (ADPF) and thermal headroom.
//
// Left alone, the CPU governor sees busy threads and raises the clocks of
// their cores toward the maximum, although a frame only has to be ready every
// 33 ms: the extra speed turns into idle time and heat. A performance hint
// session tells the system how long each frame's work took against its
// target, so it can pick the lowest clocks that still meet the target (and
// boost early when a frame runs long). The session holds the busiest threads
// of the process, re-ranked every two seconds like the thread pinning, and
// once per frame period it reports the largest CPU time any of them used.
//
// Thermal headroom (0 = cool, 1 = the device starts throttling) is read every
// two seconds and logged. With android_thermal_guard the draw distance is
// lowered before the device throttles and restored once it has cooled down,
// trading distant detail for steady clocks instead of a throttled frame rate.
// Devices without a thermal HAL report no headroom (the Retroid Pocket 5, for
// one); the guard then follows the GPU temperature instead.
//
// Both APIs are looked up at run time (performance hints need Android 13,
// thermal headroom Android 11) and need the device's power and thermal HALs;
// without them the hints are skipped.
#include <dirent.h>
#include <dlfcn.h>
#include <jni.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include <android/log.h>

#include <rex/cvar.h>

REXCVAR_DEFINE_BOOL(android_perf_hint, true, "GTA IV/Performance",
                    "Report each frame's work to Android's performance hint API so the CPU "
                    "clocks follow the frame budget instead of running at the maximum");
REXCVAR_DEFINE_DOUBLE(android_perf_hint_target_ms, 30.0, "GTA IV/Performance",
                      "Work time per frame the performance hint asks for (a margin below the "
                      "33.3 ms of 30 FPS)")
    .range(8.0, 33.0);
REXCVAR_DEFINE_BOOL(android_perf_hint_boost, false, "GTA IV/Performance",
                    "While frames take longer than 1/30 s, report the whole frame time to the "
                    "performance hint API so the system raises the clocks");
REXCVAR_DEFINE_BOOL(android_thermal_guard, false, "GTA IV/Performance",
                    "Lower the draw distance when Android forecasts thermal throttling and "
                    "restore it after the device has cooled down");
REXCVAR_DEFINE_DOUBLE(android_thermal_guard_hot_c, 78.0, "GTA IV/Performance",
                      "Thermal guard without thermal headroom: GPU temperature (C) that lowers "
                      "the draw distance")
    .range(50.0, 110.0);
REXCVAR_DEFINE_DOUBLE(android_thermal_guard_cool_c, 68.0, "GTA IV/Performance",
                      "Thermal guard without thermal headroom: GPU temperature (C) that restores "
                      "the draw distance")
    .range(40.0, 100.0);

REXCVAR_DECLARE(double, gta4_draw_distance_scale);

extern std::atomic<uint64_t> g_liberty_render_extent;  // gta4_native_hooks.cpp

// PerformanceHud.nativeStats(): {frames per second x10, render width, height,
// then per frame in ms x10: draw thread total, its processor time, its GPU wait,
// its screen wait, its GPU send wait, and the GPU's own time}.
extern "C" JNIEXPORT jintArray JNICALL
Java_com_libertyrecomp_PerformanceHud_nativeStats(JNIEnv* env, jclass) {
  const uint64_t extent = g_liberty_render_extent.load(std::memory_order_relaxed);
  const auto flag = [](const char* name) {
    return jint(std::strtoul(rex::cvar::GetFlagByName(name).c_str(), nullptr, 10));
  };
  const jint values[9] = {flag("gta4_hud_fps_x10"),
                          jint(extent >> 48),
                          jint((extent >> 32) & 0xFFFF),
                          flag("gta4_hud_draw_total_x10"),
                          flag("gta4_hud_draw_cpu_x10"),
                          flag("gta4_hud_gpu_wait_x10"),
                          flag("gta4_hud_screen_wait_x10"),
                          flag("gta4_hud_submit_wait_x10"),
                          flag("gta4_hud_gpu_busy_x10")};
  jintArray result = env->NewIntArray(9);
  if (result) env->SetIntArrayRegion(result, 0, 9, values);
  return result;
}

namespace {

using APerformanceHintManager = struct APerformanceHintManager;
using APerformanceHintSession = struct APerformanceHintSession;
using AThermalManager = struct AThermalManager;

struct Api {
  APerformanceHintManager* (*get_manager)() = nullptr;
  APerformanceHintSession* (*create_session)(APerformanceHintManager*, const int32_t*, size_t,
                                             int64_t) = nullptr;
  int (*update_target)(APerformanceHintSession*, int64_t) = nullptr;
  int (*report_actual)(APerformanceHintSession*, int64_t) = nullptr;
  void (*close_session)(APerformanceHintSession*) = nullptr;
  AThermalManager* (*thermal_acquire)() = nullptr;
  float (*thermal_headroom)(AThermalManager*, int) = nullptr;
};

Api LoadApi() {
  Api api;
  void* library = dlopen("libandroid.so", RTLD_NOW);
  if (!library) return api;
  const auto find = [library](auto& function, const char* name) {
    function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(dlsym(library, name));
  };
  find(api.get_manager, "APerformanceHint_getManager");
  find(api.create_session, "APerformanceHint_createSession");
  find(api.update_target, "APerformanceHint_updateTargetWorkDuration");
  find(api.report_actual, "APerformanceHint_reportActualWorkDuration");
  find(api.close_session, "APerformanceHint_closeSession");
  find(api.thermal_acquire, "AThermal_acquireManager");
  find(api.thermal_headroom, "AThermal_getThermalHeadroom");
  return api;
}

// CPU time a thread of this process has used (CPUCLOCK_SCHED, per thread).
int64_t ThreadCpuNanoseconds(pid_t tid) {
  const clockid_t clock = clockid_t((~unsigned(tid) << 3) | 6u);
  timespec time{};
  if (clock_gettime(clock, &time) != 0) return -1;
  return int64_t(time.tv_sec) * 1000000000 + time.tv_nsec;
}

// The busiest threads over the last interval, by CPU time.
// Adreno GPU temperature in degrees C (kgsl reports millidegrees); NaN if absent.
float ReadTemperature(const char* path) {
  float value = __builtin_nanf("");
  if (FILE* file = std::fopen(path, "r")) {
    long raw = 0;
    if (std::fscanf(file, "%ld", &raw) == 1) value = raw > 1000 ? float(raw) / 1000.0f : float(raw);
    std::fclose(file);
  }
  return value;
}

// Thermal zone of a non-Adreno SoC (Mali, MediaTek...), found once by name: a GPU
// zone if there is one, otherwise the CPU/SoC zone that heats up with the game.
// Empty when the device exposes none to apps.
std::string FindThermalZonePath() {
  static const char* const kPreferred[] = {"gpu", "mali", "soc", "cpu", "mtktscpu", "tsens"};
  std::string best;
  int best_rank = 99;
  for (int zone = 0; zone < 64; ++zone) {
    char path[96];
    std::snprintf(path, sizeof(path), "/sys/class/thermal/thermal_zone%d/type", zone);
    FILE* file = std::fopen(path, "r");
    if (!file) continue;
    char type[64] = {};
    if (!std::fgets(type, sizeof(type), file)) type[0] = 0;
    std::fclose(file);
    std::string name(type);
    for (char& c : name) c = char(std::tolower(static_cast<unsigned char>(c)));
    for (int rank = 0; rank < int(sizeof(kPreferred) / sizeof(kPreferred[0])); ++rank) {
      if (name.find(kPreferred[rank]) == std::string::npos || rank >= best_rank) continue;
      std::snprintf(path, sizeof(path), "/sys/class/thermal/thermal_zone%d/temp", zone);
      if (!std::isnan(ReadTemperature(path))) {  // readable by apps?
        best = path;
        best_rank = rank;
      }
      break;
    }
  }
  return best;
}

float GpuTemperature() {
  const float adreno = ReadTemperature("/sys/class/kgsl/kgsl-3d0/temp");
  if (adreno == adreno) return adreno;
  static const std::string zone = FindThermalZonePath();
  return zone.empty() ? __builtin_nanf("") : ReadTemperature(zone.c_str());
}

std::vector<pid_t> BusiestThreads(std::unordered_map<pid_t, int64_t>& previous, size_t count) {
  std::vector<std::pair<int64_t, pid_t>> usage;
  std::unordered_map<pid_t, int64_t> current;
  if (DIR* directory = opendir("/proc/self/task")) {
    while (dirent* entry = readdir(directory)) {
      const pid_t tid = pid_t(std::atoi(entry->d_name));
      if (tid <= 0) continue;
      const int64_t time = ThreadCpuNanoseconds(tid);
      if (time < 0) continue;
      current[tid] = time;
      const auto old = previous.find(tid);
      if (old != previous.end() && time > old->second) usage.emplace_back(time - old->second, tid);
    }
    closedir(directory);
  }
  previous.swap(current);
  std::sort(usage.rbegin(), usage.rend());
  std::vector<pid_t> result;
  for (size_t i = 0; i < usage.size() && i < count; ++i) {
    // Threads that used under 5% of the interval carry no frame work.
    if (usage[i].first < 100'000'000) break;
    result.push_back(usage[i].second);
  }
  std::sort(result.begin(), result.end());
  return result;
}

void PowerLoop() {
  const Api api = LoadApi();
  const bool hints = api.get_manager && api.create_session && api.update_target &&
                     api.report_actual && api.close_session;
  // AThermal_acquireManager is API 30, AThermal_getThermalHeadroom API 31:
  // Android 11 has the manager without the headroom (issue #58).
  AThermalManager* thermal =
      api.thermal_acquire && api.thermal_headroom ? api.thermal_acquire() : nullptr;
  APerformanceHintManager* manager = hints ? api.get_manager() : nullptr;
  __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp", "power: performance hints %s, thermal headroom %s",
                      manager ? "available" : "unavailable", thermal ? "available" : "unavailable");

  using Clock = std::chrono::steady_clock;
  constexpr auto kPeriod = std::chrono::microseconds(33333);
  constexpr auto kRankInterval = std::chrono::seconds(2);
  APerformanceHintSession* session = nullptr;
  std::vector<pid_t> threads;
  std::vector<int64_t> thread_times;
  std::unordered_map<pid_t, int64_t> rank_times;
  int64_t target_ns = 0;
  auto next_rank = Clock::now();
  auto next_tick = Clock::now() + kPeriod;
  auto next_log = Clock::now() + std::chrono::seconds(10);
  float headroom = __builtin_nanf("");
  float gpu_temperature = __builtin_nanf("");
  double guard_saved_scale = 0.0;  // the draw distance the guard lowered; 0 = not lowered
  double guard_lowered_scale = 0.0;  // what the guard set it to
  // Puts the old draw distance back, unless the player has chosen another one
  // since the guard lowered it.
  const auto restore_draw_distance = [&] {
    if (std::abs(REXCVAR_GET(gta4_draw_distance_scale) - guard_lowered_scale) < 0.001)
      rex::cvar::SetFlagByName("gta4_draw_distance_scale", std::to_string(guard_saved_scale));
    guard_saved_scale = 0.0;
  };
  double reported_sum_ms = 0.0;
  uint32_t reported = 0;

  for (;;) {
    std::this_thread::sleep_until(next_tick);
    const auto now = Clock::now();
    next_tick += kPeriod;
    if (next_tick < now) next_tick = now + kPeriod;  // fell behind (suspended): resynchronize

    const bool enabled = manager && REXCVAR_GET(android_perf_hint);
    if (!enabled && session) {
      api.close_session(session);
      session = nullptr;
    }

    if (now >= next_rank) {
      next_rank = now + kRankInterval;
      const std::vector<pid_t> busiest = BusiestThreads(rank_times, 4);
      if (enabled && busiest != threads) {
        if (session) api.close_session(session);
        session = nullptr;
        threads = busiest;
        thread_times.assign(threads.size(), -1);
        if (!threads.empty()) {
          std::vector<int32_t> ids(threads.begin(), threads.end());
          target_ns = int64_t(REXCVAR_GET(android_perf_hint_target_ms) * 1e6);
          session = api.create_session(manager, ids.data(), ids.size(), target_ns);
        }
      }
      headroom = thermal ? api.thermal_headroom(thermal, 10) : __builtin_nanf("");  // 10 s ahead
      gpu_temperature = GpuTemperature();
      bool hot = false, cool = false;
      if (headroom == headroom) {
        hot = headroom >= 0.95f;
        cool = headroom <= 0.75f;
      } else if (gpu_temperature == gpu_temperature) {
        hot = gpu_temperature >= REXCVAR_GET(android_thermal_guard_hot_c);
        cool = gpu_temperature <= REXCVAR_GET(android_thermal_guard_cool_c);
      }
      {
        if (REXCVAR_GET(android_thermal_guard) && (hot || cool || guard_saved_scale)) {
          if (!guard_saved_scale && hot) {
            guard_saved_scale = REXCVAR_GET(gta4_draw_distance_scale);
            // Never above the current value: it can already be under 0.5.
            const double lowered =
                std::min(guard_saved_scale, std::max(0.5, guard_saved_scale * 0.7));
            guard_lowered_scale = lowered;
            rex::cvar::SetFlagByName("gta4_draw_distance_scale", std::to_string(lowered));
            __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                                "thermal-guard: headroom %.2f gpu %.1fC, draw distance %.2f -> %.2f",
                                headroom, gpu_temperature, guard_saved_scale, lowered);
          } else if (guard_saved_scale && cool) {
            restore_draw_distance();
            __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                                "thermal-guard: headroom %.2f gpu %.1fC, cooled, draw distance %.2f",
                                headroom, gpu_temperature,
                                double(REXCVAR_GET(gta4_draw_distance_scale)));
          }
        } else if (guard_saved_scale && !REXCVAR_GET(android_thermal_guard)) {
          restore_draw_distance();
        }
      }
    }

    if (session) {
      const int64_t wanted = int64_t(REXCVAR_GET(android_perf_hint_target_ms) * 1e6);
      if (wanted != target_ns) {
        target_ns = wanted;
        api.update_target(session, target_ns);
      }
      // The frame's critical path is the busiest of the session's threads.
      int64_t work = 0;
      for (size_t i = 0; i < threads.size(); ++i) {
        const int64_t time = ThreadCpuNanoseconds(threads[i]);
        if (time >= 0 && thread_times[i] >= 0) work = std::max(work, time - thread_times[i]);
        thread_times[i] = time;
      }
      if (work > 0) {
        // The work is measured per 33 ms tick, not per frame: a 100 ms frame
        // still reads as about 20 ms of work, which tells the system it may
        // lower the clocks. While frames are late, report the frame time.
        if (REXCVAR_GET(android_perf_hint_boost)) {
          const uint64_t fps_x10 = std::strtoul(
              rex::cvar::GetFlagByName("gta4_hud_fps_x10").c_str(), nullptr, 10);
          if (fps_x10 && fps_x10 < 280)
            work = std::max(work, int64_t(10'000'000'000ull / fps_x10));
        }
        api.report_actual(session, work);
        reported_sum_ms += double(work) / 1e6;
        ++reported;
      }
    }

    if (now >= next_log) {
      next_log = now + std::chrono::seconds(10);
      std::string ids;
      for (pid_t tid : threads) ids += (ids.empty() ? "" : ",") + std::to_string(tid);
      __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                          "power: headroom=%.2f gpu=%.1fC hint=%s boost=%s work=%.1fms/target %.1fms "
                          "threads=%s%s",
                          headroom, gpu_temperature, session ? "on" : "off",
                          REXCVAR_GET(android_perf_hint_boost) ? "on" : "off",
                          reported ? reported_sum_ms / reported : 0.0, double(target_ns) / 1e6,
                          ids.c_str(), guard_saved_scale ? " guard=lowered" : "");
      reported_sum_ms = 0.0;
      reported = 0;
    }
  }
}

const bool g_power_started = [] {
  std::thread(PowerLoop).detach();
  return true;
}();

}  // namespace
