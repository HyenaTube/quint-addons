// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Quint: only the two interfaces native_sink.hpp needs, from Radio 305's sinks.hpp.
#include <cstdint>
#include <vector>

#include "../audio/pcm_pipeline.hpp"
#include "../spotify/now_playing.hpp"

namespace sr {

class PcmSink {
 public:
  virtual ~PcmSink() = default;
  virtual const char* name() const = 0;
  virtual AudioFormat format() const = 0;
  virtual bool start(PcmPipeline& pipe) = 0;
  virtual void stop() = 0;
  virtual bool handlesOffAir() const { return false; }
};

class MetadataSink {
 public:
  virtual ~MetadataSink() = default;
  virtual void onNowPlaying(const NowPlaying& np) = 0;
};

}  // namespace sr
