/**
 * @file        rex/perf/time_report.h
 * @brief       Full time report (--gta4_time_report, Android).
 *
 * Writes to the log where every thread's time goes: running, waiting for a free
 * core, or asleep; which function it runs in; and where it sleeps.
 */
#pragma once

#include <rex/platform.h>

#if REX_PLATFORM_ANDROID
#include <atomic>
#include <cstdint>
#endif

namespace rex::time_report {

#if REX_PLATFORM_ANDROID

extern std::atomic<bool> g_active;

// Called once per presented frame; the first call starts the report.
void CountFrame();

uint64_t WaitBegin();
void WaitEnd(uint64_t begin);

// Put around a place where a thread can sleep.
struct WaitSpan {
  explicit WaitSpan(bool waiting = true)
      : begin(waiting && g_active.load(std::memory_order_relaxed) ? WaitBegin() : 0) {}
  ~WaitSpan() {
    if (begin) WaitEnd(begin);
  }
  WaitSpan(const WaitSpan&) = delete;
  WaitSpan& operator=(const WaitSpan&) = delete;
  const uint64_t begin;
};

#else

inline void CountFrame() {}

struct WaitSpan {
  explicit WaitSpan(bool = true) {}
  ~WaitSpan() {}
};

#endif

}  // namespace rex::time_report
