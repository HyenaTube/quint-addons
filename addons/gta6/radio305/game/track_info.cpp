// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "track_info.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

namespace sr {
namespace {

template <class T>
bool read(GameMemory& mem, uint64_t addr, T& value) {
  return mem.read(addr, &value, sizeof value);
}

// 0x1B482B0: last music stream whose state passes the ready checks.
bool selectStream(GameMemory& mem, const TrackInfoAddrs& a, uint64_t station, uint32_t limit, uint64_t& stream) {
  uint32_t count = 0;
  if (!read(mem, station + a.streamCount, count) || count > limit) return false;
  if (!count) return true;
  uint64_t array = 0;
  if (!read(mem, station + a.streams, array) || !array) return false;
  std::vector<uint64_t> streams(count);
  if (!mem.read(array, streams.data(), streams.size() * sizeof streams[0])) return false;

  for (auto it = streams.rbegin(); it != streams.rend(); ++it) {
    const uint64_t candidate = *it;
    uint32_t kind = 0, state = 0;
    if (!candidate || !read(mem, candidate + a.kind, kind)) return false;
    if ((kind & 0x1F) != 1) continue;
    if (!read(mem, candidate + a.state, state)) return false;
    if (state < 2 || state > 5) continue;
    bool ready = state == 5;
    if (state == 4) {
      uint16_t slot = 0;
      if (!read(mem, candidate + a.readySlot, slot)) return false;
      if (slot <= 0x2FF) {
        uint64_t engine = 0;
        uint32_t entry[2]{};  // ready tick, then flags
        if (!read(mem, a.audioEngine, engine) || !engine ||
            !read(mem, engine + a.readyEntries + slot * sizeof entry, entry))
          return false;
        if ((entry[1] & 0x7FFF) != 0x7FFF) {
          uint32_t tick = 0;
          if (!read(mem, engine + a.tick, tick)) return false;
          ready = tick >= entry[0];
        }
      }
    }
    if (!ready) {
      uint8_t flag = 0;
      if (!read(mem, candidate + a.readyFlag, flag)) return false;
      ready = flag != 0;
    }
    if (ready) {
      stream = candidate;
      return true;
    }
  }
  return true;
}

// 0xE66EE0: a reference selects a bank and slot, and the slot must hold the same ID.
bool lookupSound(GameMemory& mem, const TrackInfoAddrs& a, uint32_t id, uint16_t ref, uint64_t& sound) {
  const uint32_t slot = ref & 0x7FF;
  const uint32_t bank = (ref >> 11) & 0xF;
  if (!id || slot == 0x7FF || bank == 0xF) return true;
  uint64_t banks = 0;
  if (!read(mem, a.handleBanks, banks)) return false;
  if (!banks) return true;
  const uint64_t bankAddr = banks + bank * a.bankStride;
  const uint64_t keys = (ref & 0x8000) ? a.bankOtherKeys : a.bankKeys;
  uint32_t key = 0;
  if (!read(mem, bankAddr + keys + slot * sizeof key, key)) return false;
  if (key != id) return true;
  uint32_t stride = 0;
  uint64_t base = 0;
  if (!read(mem, a.soundStride, stride) || !stride ||
      !read(mem, bankAddr + a.bankSounds, base) || !base)
    return false;
  sound = base + slot * uint64_t(stride);
  return true;
}

// The music stream's virtual clock at 0xF5FB60, without calling into the game.
bool streamTime(GameMemory& mem, const TrackInfoAddrs& a, TrackInfo& result, double& seconds) {
  const uint64_t stream = result.stream;
  double start = 0, offset = 0;
  if (!read(mem, stream + a.clockStart, start) || !read(mem, stream + a.clockOffset, offset)) return false;
  if (start >= 0) {
    uint64_t station = 0;
    uint16_t id = 0;
    if (!read(mem, stream + a.clockStation, station) || !station || !read(mem, station + 8, id)) return false;
    if (id <= 0xCC) {
      uint64_t engine = 0;
      uint8_t active = 0;
      if (!read(mem, a.audioEngine, engine) || !engine) return false;
      const uint64_t entry = engine + id * a.clockStride;
      if (!read(mem, entry + a.clockActive, active)) return false;
      if (active == 1) {
        double clock = 0;
        if (!read(mem, entry + a.clockTime, clock)) return false;
        seconds = std::max(clock - start + offset, 0.0);
        result.clock = TrackInfo::Clock::Station;
        return true;
      }
    }
  }

  uint32_t id = 0;
  uint16_t ref = 0;
  uint64_t sound = 0;
  if (!read(mem, stream + a.handleId, id) || !read(mem, stream + a.handleRef, ref) ||
      !lookupSound(mem, a, id, ref, sound))
    return false;
  if (sound) {
    uint16_t flags = 0;
    if (!read(mem, sound + a.soundFlags, flags)) return false;
    if ((flags & 0x600) == 0x400) {
      double clock = 0;
      if (!read(mem, sound + a.soundTime, clock)) return false;
      seconds = std::trunc(clock * 1000.0) * 0.001;
      result.clock = TrackInfo::Clock::Sound;
      return true;
    }
  }
  seconds = offset;
  result.clock = TrackInfo::Clock::Offset;
  return true;
}

}  // namespace

uint32_t trackMarkerHash(int32_t marker, char suffix) {
  // 0x6AD400B/0x6AD4064: case-folded Jenkins one-at-a-time (ASCII decimal and suffix).
  std::string key = std::to_string(marker);
  key += suffix;
  uint32_t hash = 0;
  for (unsigned char c : key) {
    hash += c;
    hash += hash << 10;
    hash ^= hash >> 6;
  }
  hash += hash << 3;
  hash ^= hash >> 11;
  return hash + (hash << 15);
}

bool loadTrackInfoAddrs(TrackInfoAddrs& a, uint64_t base,
                        const std::function<bool(const char*, uint64_t&)>& get) {
  const struct {
    const char* name;
    uint64_t& value;
  } fields[] = {
      {"audio_engine", a.audioEngine}, {"audio_engine.tick", a.tick},
      {"track_info.stream_count", a.streamCount}, {"track_info.streams", a.streams},
      {"track_info.stream_kind", a.kind}, {"track_info.stream_state", a.state},
      {"track_info.ready_slot", a.readySlot}, {"track_info.ready_flag", a.readyFlag},
      {"track_info.ready_entries", a.readyEntries}, {"track_info.clock_slot", a.clockSlot},
      {"track_info.marker_count", a.markerCount}, {"track_info.markers", a.markers},
      {"track_info.stream_vtable", a.vtable}, {"track_info.clock_fn", a.clockFn},
      {"track_info.clock_start", a.clockStart}, {"track_info.clock_station", a.clockStation},
      {"track_info.clock_stride", a.clockStride}, {"track_info.clock_active", a.clockActive},
      {"track_info.clock_time", a.clockTime}, {"track_info.clock_offset", a.clockOffset},
      {"track_info.handle_id", a.handleId}, {"track_info.handle_ref", a.handleRef},
      {"track_info.sound_flags", a.soundFlags}, {"track_info.sound_time", a.soundTime},
      {"track_info.handle_banks", a.handleBanks}, {"track_info.bank_stride", a.bankStride},
      {"track_info.bank_keys", a.bankKeys}, {"track_info.bank_other_keys", a.bankOtherKeys},
      {"track_info.sound_stride", a.soundStride}, {"track_info.bank_sounds", a.bankSounds},
  };
  for (const auto& field : fields)
    if (!get(field.name, field.value)) return false;
  a.audioEngine += base;
  a.vtable += base;
  a.clockFn += base;
  a.handleBanks += base;
  a.soundStride += base;
  return true;
}

bool readTrackMarkers(GameMemory& mem, const TrackInfoAddrs& a, uint64_t stream,
                      std::vector<TrackMarker>& markers, uint32_t limit) {
  static_assert(sizeof(TrackMarker) == 8);
  markers.clear();
  uint32_t count = 0;
  if (!stream || !read(mem, stream + a.markerCount, count) || count > limit) return false;
  if (!count) return true;
  uint64_t array = 0;
  if (!read(mem, stream + a.markers, array) || !array) return false;
  markers.resize(count);
  return mem.read(array, markers.data(), markers.size() * sizeof markers[0]);
}

TrackInfo readTrackInfo(GameMemory& mem, const TrackInfoAddrs& a, uint64_t station,
                        uint32_t streamLimit, uint32_t markerLimit) {
  TrackInfo result;
  if (!station || !selectStream(mem, a, station, streamLimit, result.stream)) return result;
  if (!result.stream) {
    result.status = TrackInfo::Status::NoStream;
    return result;
  }

  uint64_t clockFn = 0;
  if (!read(mem, result.stream, result.vtable)) return result;
  if (result.vtable != a.vtable) {
    result.status = TrackInfo::Status::UnknownClock;
    return result;
  }
  if (!read(mem, result.vtable + a.clockSlot, clockFn)) return result;
  if (clockFn != a.clockFn) {
    result.status = TrackInfo::Status::UnknownClock;
    return result;
  }

  double seconds = 0;
  if (!streamTime(mem, a, result, seconds)) return result;
  const double millis = std::trunc(seconds * 1000.0);
  if (!std::isfinite(millis) || millis < 0 || millis > std::numeric_limits<uint32_t>::max()) return result;
  result.millis = static_cast<uint32_t>(millis);

  // 0x6AD3E54–0x6AD3EA6: choose the last marker whose start is <= playback time.
  std::vector<TrackMarker> markers;
  if (!readTrackMarkers(mem, a, result.stream, markers, markerLimit)) return result;
  for (const auto& marker : markers) {
    if (marker.start > result.millis) break;
    result.marker = marker.id;
  }
  if (!result.marker || result.marker == 1) {
    result.status = TrackInfo::Status::NoSong;
    return result;
  }
  result.title = trackMarkerHash(result.marker, 's');
  result.artist = trackMarkerHash(result.marker, 'a');
  result.status = TrackInfo::Status::Song;
  return result;
}

}  // namespace sr
