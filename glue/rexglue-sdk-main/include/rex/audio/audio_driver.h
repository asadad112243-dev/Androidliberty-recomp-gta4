/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <atomic>
#include <cstdint>

#include <rex/kernel.h>
#include <rex/memory.h>

namespace rex::audio {

// What the output saw since the last report. Its real-time callback only stores
// here; the audio worker reads and logs, so the callback never logs.
struct AudioOutputStats {
  std::atomic<uint32_t> filled{0};
  std::atomic<uint32_t> silent{0};  // underruns: no guest block was ready
  std::atomic<uint32_t> queued{0};  // blocks waiting at the latest request
  std::atomic<uint32_t> lowest_queued{UINT32_MAX};
  std::atomic<uint64_t> longest_gap_ns{0};  // between two callbacks
};
inline AudioOutputStats g_audio_output_stats;

class AudioDriver {
 public:
  explicit AudioDriver(memory::Memory* memory);
  virtual ~AudioDriver();

  virtual void SubmitFrame(uint32_t samples_ptr) = 0;
  virtual uint32_t RecommendedInitialCredits(uint32_t configured_maximum) const {
    return configured_maximum;
  }
  virtual void Pause() {}
  virtual void Resume() {}
  virtual void Flush() {}

 protected:
  inline uint8_t* TranslatePhysical(uint32_t guest_address) const {
    return memory_->TranslatePhysical(guest_address);
  }

  memory::Memory* memory_ = nullptr;
};

}  // namespace rex::audio
