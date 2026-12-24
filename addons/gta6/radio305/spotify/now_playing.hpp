// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
#include <cstdint>
#include <string>

namespace sr {

// The song on the air, from any source (Soloist, a local file, a test source). Empty title =
// nothing playing (the wheel shows just the input's name).
struct NowPlaying {
  std::string title;
  std::string artist;
  std::string album;
  std::string imageUrl;  // Spotify: https://i.scdn.co/image/<hex>
  std::string trackId;   // Spotify: the track URI; local files: the path
  uint32_t durationMs = 0;
};

// Whether the Spotify side can play at all (SoloistLink): still connecting to Soloist, Soloist
// unreachable for a while, Soloist signed out of Spotify, or ready (then playing / paused /
// nothing loaded is up to Spotify).
enum class SourceLink { Connecting, Offline, SignedOut, Ready };

}  // namespace sr
