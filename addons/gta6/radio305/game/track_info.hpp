// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once

#include <cstdint>
#include <functional>
#include <vector>

#include "game_memory.hpp"

namespace sr {

struct TrackInfoAddrs {
  uint64_t audioEngine = 0;  // addresses include the module base
  uint64_t vtable = 0, clockFn = 0;
  uint64_t handleBanks = 0, soundStride = 0;
  uint64_t streamCount = 0, streams = 0, kind = 0, state = 0;  // member offsets
  uint64_t readySlot = 0, readyFlag = 0, readyEntries = 0, tick = 0;
  uint64_t clockSlot = 0, markerCount = 0, markers = 0;
  uint64_t clockStart = 0, clockStation = 0, clockStride = 0;
  uint64_t clockActive = 0, clockTime = 0, clockOffset = 0;
  uint64_t handleRef = 0, handleId = 0, soundFlags = 0, soundTime = 0;
  uint64_t bankStride = 0, bankKeys = 0, bankOtherKeys = 0, bankSounds = 0;
};

struct TrackInfo {
  enum class Status { ReadFailed, NoStream, UnknownClock, NoSong, Song };
  enum class Clock { None, Station, Sound, Offset };
  Status status = Status::ReadFailed;
  Clock clock = Clock::None;
  uint64_t stream = 0, vtable = 0;
  uint32_t millis = 0;
  int32_t marker = 0;
  uint32_t title = 0, artist = 0;
};

struct TrackMarker {
  uint32_t start;
  int32_t id;
};

bool loadTrackInfoAddrs(TrackInfoAddrs& a, uint64_t base,
                        const std::function<bool(const char*, uint64_t&)>& get);
bool readTrackMarkers(GameMemory& mem, const TrackInfoAddrs& a, uint64_t stream,
                      std::vector<TrackMarker>& markers, uint32_t limit = 65536);
uint32_t trackMarkerHash(int32_t marker, char suffix);  // lowercase 's' (song) or 'a' (artist)

// Read-only snapshot of the station's stream and the two radio script natives' results.
// No game lock is taken: a concurrent station or marker change can invalidate a sample.
TrackInfo readTrackInfo(GameMemory& mem, const TrackInfoAddrs& a, uint64_t station,
                        uint32_t streamLimit = 512, uint32_t markerLimit = 65536);

}  // namespace sr
