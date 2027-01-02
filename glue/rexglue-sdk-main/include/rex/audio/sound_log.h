// Android: a full recording of the sound path, to study after a test run. Every
// mixer block, helper round and output block becomes a row of a CSV file, and
// every 10 s summaries go to the log. Off unless the launcher names a file in the
// LIBERTY_SOUND_LOG environment variable.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace rex::audio::sound_log {

enum class Role : uint8_t { kMixer, kHelper, kDecoder, kOutput };

// One mixer block or one helper round.
struct Work {
  int64_t start_ns = 0;    // CLOCK_MONOTONIC
  uint32_t wall_us = 0;    // from start to end
  uint32_t cpu_us = 0;     // running on a core
  uint32_t queued_us = 0;  // ready to run, but no core free
  uint32_t waited_us = 0;  // inside the waits that wait_trace times
  uint32_t wake_us = 0;    // helper: from the mixer's signal until it ran
  int32_t core = -1;       // where it ended
};

// Every registered guest function: where its host code starts, and its guest address.
using HostFunctions = std::vector<std::pair<uintptr_t, uint32_t>>;

// Starts the writer thread. `functions` names the game code in the CPU samples.
void Start(const std::string& path, std::function<HostFunctions()> functions);
void Stop();
bool Active();

// On the sound thread itself, once: lists it in the thread summary and samples
// where its CPU time goes. Not for the output callback.
void Attach(Role role);

void Mixer(const Work& work);   // the mixer thread only
void Helper(const Work& work);  // the helper thread only
// The output callback only, once per block. Never blocks or allocates.
void Output(uint32_t queued, bool silent);
void Decode(uint64_t ns);  // any thread: one XMA decode request

}  // namespace rex::audio::sound_log
