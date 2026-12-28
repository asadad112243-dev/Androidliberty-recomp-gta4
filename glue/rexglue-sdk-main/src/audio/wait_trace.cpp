#include <rex/audio/wait_trace.h>

namespace rex::audio::wait_trace {

std::atomic<bool> g_enabled{false};
constinit thread_local Recorder* t_recorder = nullptr;

}  // namespace rex::audio::wait_trace
