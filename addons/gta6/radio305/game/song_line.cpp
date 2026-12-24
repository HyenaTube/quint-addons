// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "song_line.hpp"

#include <cstddef>
#include <cstring>

#include "../platform/platform.hpp"
#include "no_track.hpp"
#include "wheel_text.hpp"

namespace sr {
namespace {
constexpr uint64_t kMagic = 0x31454E494C475253ull;  // "SRGLINE1"
constexpr double kPoll = 0.25;

bool sameMarker(const TrackInfo& a, const TrackInfo& b) {
  return a.stream == b.stream && a.marker == b.marker && a.status == b.status;
}
}  // namespace

void SongLine::setText(const std::string& title, const std::string& artist) {
  want_ = {wheelField(title, 80), wheelField(artist, 80)};
}

uint64_t SongLine::buffer(size_t field, unsigned slot) const {
  return block_ + kOffText + (field * 2 + slot) * kTextSize;
}

bool SongLine::isBuffer(size_t field, uint64_t pointer) const {
  return pointer == buffer(field, 0) || pointer == buffer(field, 1);
}

bool SongLine::inBuffers(uint64_t pointer) const {
  return pointer >= buffer(0, 0) && pointer < buffer(1, 1) + kTextSize;
}

bool SongLine::tunedTo(uint64_t station) {
  uint64_t mgr = 0, tuned = 0;
  return station && mem_.read(a_.mgrGlobal, &mgr, 8) && mgr && mem_.read(mgr + a_.tuned, &tuned, 8) &&
         station == tuned;
}

bool SongLine::getText(uint64_t object, uint64_t (&words)[2]) {
  return object && !(object & 7) && mem_.read(object, words, sizeof words);
}

bool SongLine::changePointer(uint64_t object, uint64_t before, uint64_t after) {
  uint64_t words[2]{}, back = 0;
  return getText(object, words) && words[0] == a_.textVtable && words[1] == before &&
         mem_.write(object + 8, &after, 8) && mem_.read(object + 8, &back, 8) && back == after;
}

bool SongLine::load() {
  if (loaded_) return true;
  Saved prev{};
  if (!mem_.read(block_ + kOffState, &prev, sizeof prev)) return false;
  if (prev.magic == kMagic) {
    saved_ = prev;
    store_ = prev.store;
  } else {
    saved_ = {};
  }
  return loaded_ = true;
}

bool SongLine::restore() {
  startLookup({});
  nextPoll_ = 0;
  return restorePointers();
}

void SongLine::recoverWhileDisabled(GameMemory& mem, uint64_t block, uint64_t textVtable) {
  SongLineAddrs a;
  a.textVtable = textVtable;
  SongLine recovery(mem, a, block);
  if (!recovery.load() || recovery.saved_.magic != kMagic) return;
  logf("takeover: song line disabled: %s",
       recovery.restorePointers() ? "recovered earlier song-line journal"
                                  : "song-line recovery incomplete; journal kept");
}

bool SongLine::restorePointers() {
  ours_ = false;
  shown_ = {};
  restoring_ = true;
  if (!load()) return false;
  if (saved_.magic == kMagic) {
    bool restored = true;
    for (size_t i = 0; i < saved_.texts.size(); ++i) {
      const auto& text = saved_.texts[i];
      if (!text.object) continue;
      uint64_t words[2]{};
      if (!getText(text.object, words)) {
        restored = false;
      } else if (words[0] == a_.textVtable && isBuffer(i, words[1])) {
        if (inBuffers(text.original) || !changePointer(text.object, words[1], text.original)) restored = false;
      }
    }
    // Keep the journal on any failure so a later step/run can retry. Only clear its magic.
    const uint64_t zero = 0;
    uint64_t magic = 0;
    if (!restored || !mem_.read(block_ + kOffState, &magic, 8) ||
        (magic && (magic != kMagic || !mem_.write(block_ + kOffState, &zero, 8))))
      return false;
    saved_ = {};
  }
  restoring_ = false;
  return true;
}

bool SongLine::adopt(uint64_t station) {
  if (saved_.magic == kMagic) return saved_.station == station && saved_.marker == marker_.marker;
  Saved next;
  next.magic = kMagic, next.station = station, next.marker = marker_.marker, next.store = store_;
  for (size_t i = 0; i < next.texts.size(); ++i) {
    if (!objects_[i]) continue;  // missing artist is OK; a missing title never reaches publication
    uint64_t words[2]{};
    if (!getText(objects_[i], words) || words[0] != a_.textVtable ||
        inBuffers(words[1]))
      return false;
    next.texts[i] = {objects_[i], words[1]};
  }
  uint64_t magic = 0;
  Saved back{};
  if (!tunedTo(station) || !mem_.read(block_ + kOffState, &magic, 8) || magic ||
      !mem_.write(block_ + kOffState, &next, sizeof next) ||
      !mem_.read(block_ + kOffState, &back, sizeof back) || std::memcmp(&back, &next, sizeof next)) {
    loaded_ = false;  // a partial journal write must be inspected before another attempt
    return false;
  }
  saved_ = next;
  return true;
}

bool SongLine::point(uint64_t station, unsigned slot, bool& changed) {
  for (size_t i = 0; i < saved_.texts.size(); ++i) {
    auto& text = saved_.texts[i];
    if (!text.object) continue;
    uint64_t words[2]{};
    if (!getText(text.object, words) || words[0] != a_.textVtable) return false;
    const uint64_t target = buffer(i, slot);
    if (words[1] == target) continue;
    if (!isBuffer(i, words[1]) && text.original != words[1]) {
      if (inBuffers(words[1])) return false;
      // The game reset the object. Journal the new original before pointing it back at us.
      const uint64_t journal = block_ + kOffState + offsetof(Saved, texts) + i * sizeof(Text);
      Text old;
      uint64_t magic = 0, back = 0;
      if (!tunedTo(station) || !mem_.read(journal, &old, sizeof old) ||
          old.object != text.object || old.original != text.original ||
          !mem_.read(block_ + kOffState, &magic, 8) || magic != kMagic ||
          !mem_.write(journal + offsetof(Text, original), &words[1], 8) ||
          !mem_.read(journal + offsetof(Text, original), &back, 8) || back != words[1])
        return false;
      text.original = words[1];
    }
    if (!tunedTo(station) || !changePointer(text.object, words[1], target)) return false;
    changed = true;
  }
  return true;
}

bool SongLine::publish(uint64_t station) {
  if (!adopt(station)) return false;
  const unsigned spare = 1 - slot_;
  for (size_t i = 0; i < saved_.texts.size(); ++i) {
    const auto& text = saved_.texts[i];
    if (!text.object) continue;
    uint64_t words[2]{};
    if (!tunedTo(station) || !getText(text.object, words) || words[0] != a_.textVtable ||
        words[1] == buffer(i, spare) ||
        !mem_.write(buffer(i, spare), want_[i].c_str(), want_[i].size() + 1))
      return false;
  }
  bool changed = false;
  if (!point(station, spare, changed)) return false;
  slot_ = spare;
  shown_ = want_;
  return true;
}

void SongLine::startLookup(const TrackInfo& info) {
  marker_ = info;
  objects_ = {};
  lookup_ = Lookup::Idle;
  if (info.status != TrackInfo::Status::Song) return;
  search_.begin(info.title, store_);
  lookup_ = Lookup::Title;
}

bool SongLine::step(double now, uint64_t station, NoTrackHook& hook) {
  const bool wasOurs = ours_;
  const bool poll = now >= nextPoll_;
  auto hide = [&] {
    hook.suppress(station, true);
    restorePointers();
  };
  if (restoring_) {
    if (!poll) return false;
    nextPoll_ = now + kPoll;
    hide();
    if (restoring_) return wasOurs;
  }
  if (poll) {
    nextPoll_ = now + kPoll;
    // Stand down on any tune-away, including a shared marker/artist on the other station.
    const auto info = tunedTo(station) ? readTrackInfo(mem_, a_.track, station, 16, 128) : TrackInfo{};
    if (!sameMarker(info, marker_)) {
      if (saved_.magic == kMagic) hide();
      startLookup(info);
      if (restoring_) return wasOurs;
    }
  }

  if (lookup_ == Lookup::Title || lookup_ == Lookup::Artist) {
    if (!search_.step(mem_, a_.text, a_.textVtable)) return wasOurs != ours_;
    if (lookup_ == Lookup::Title) {
      objects_[0] = search_.object();
      if (!objects_[0]) {
        lookup_ = Lookup::Missing;
      } else {
        store_ = search_.store();
        search_.begin(marker_.artist, store_);
        lookup_ = Lookup::Artist;
      }
      return wasOurs != ours_;
    }
    if (search_.object() != objects_[0]) objects_[1] = search_.object();
    lookup_ = Lookup::Ready;
  }

  if (lookup_ != Lookup::Ready || want_[0].empty()) {
    if (ours_) hide();
    return wasOurs != ours_;
  }
  const bool changed = !ours_ || shown_ != want_;
  if (!changed && !poll) return false;
  if (hook.entry() != NoTrackHook::Entry::Ours || !tunedTo(station) ||
      (changed && !sameMarker(marker_, readTrackInfo(mem_, a_.track, station, 16, 128)))) {
    hide();
    startLookup({});
    return wasOurs;
  }
  bool repointed = false;
  if (!(changed ? publish(station) : point(station, slot_, repointed)) ||
      (!ours_ && !hook.suppress(station, false))) {
    hide();
    startLookup({});
    return wasOurs;
  }
  ours_ = true;
  return changed || repointed;
}

}  // namespace sr
