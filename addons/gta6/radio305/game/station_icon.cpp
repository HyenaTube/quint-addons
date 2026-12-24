// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "station_icon.hpp"

#include <cstddef>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

#include "../platform/platform.hpp"

namespace sr {

namespace {
constexpr uint32_t kMaxUi = 64, kMaxBucket = 64;
constexpr double kFast = 0.1, kSlow = 1.0;
}  // namespace

void StationIcon::setPicture(std::shared_ptr<const std::vector<uint8_t>> bc7) {
  if (bc7 && bc7->size() != kBytes) return;
  std::lock_guard<std::mutex> l(mu_);
  want_ = std::move(bc7);
  ++wantGen_;
}

void StationIcon::save() {
  std::memcpy(s_.magic, "ICON", 4);
  s_.hash = hash_;
  m_.write(block_ + kOffState, &s_, sizeof s_);
}

// UI entry (by station hash) -> icon key -> row, as the game's lookup 0x2917FA0 does it.
bool StationIcon::findRow() {
  uint64_t mgr = 0, tab = 0;
  uint16_t cnt = 0;
  if (!m_.read(a_.mgrGlobal, &mgr, 8) || !mgr || !m_.read(mgr + a_.ui, &tab, 8) || !tab ||
      !m_.read(mgr + a_.uiCount, &cnt, 2) || !cnt || cnt > kMaxUi)
    return wait("the radio's UI table isn't there yet"), false;
  struct Ui {
    uint32_t hash, text;
    uint64_t icon, extra;
  } ui[kMaxUi];
  if (!m_.read(tab, ui, sizeof(Ui) * cnt)) return false;
  uint64_t key = 0;
  for (uint16_t i = 0; i < cnt && !key; ++i)
    if (ui[i].hash == hash_) key = ui[i].icon;
  if (!key) return wait("our station has no icon key in the UI table"), false;
  uint64_t bucket = 0;
  uint16_t n = 0;
  const bool rb = m_.read(a_.buckets + (key & 0xFFF) * 8, &bucket, 8), rn = m_.read(a_.counts + (key & 0xFFF) * 2, &n, 2);
  if (!rb || !rn || !bucket || !n) {
    if (++misses_ % 30 == 1)
      logf("icon: key %016llx: index bucket %#llx (read %d), %u entries (read %d): not indexed yet", (unsigned long long)key,
           (unsigned long long)bucket, rb, n, rn);
    return wait("the icon's asset row isn't indexed yet (open the radio wheel)"), false;
  }
  // a bucket holds every key with the same low 12 bits: read it in chunks
  uint64_t v[kMaxBucket];
  for (uint32_t j0 = 0; j0 < n; j0 += kMaxBucket) {
    const uint32_t k = std::min<uint32_t>(kMaxBucket, n - j0);
    if (!m_.read(bucket + 8ull * j0, v, 8 * size_t(k))) return wait("the icon index bucket is unreadable"), false;
    for (uint32_t j = 0; j < k; ++j) {
      if ((v[j] & ((1ull << 41) - 1)) != (key >> 23)) continue;
      uint64_t pg = 0, base = 0;
      if (!m_.read(a_.pages + ((v[j] >> 41) & 0xFF) * 8, &pg, 8) || !pg || !m_.read(pg, &base, 8) || !base)
        return wait("the icon's index page isn't there"), false;
      row_ = base + (v[j] >> 49) * 8;
      logf("icon: station %08x icon key %016llx -> asset row %#llx (entry %u of %u)", hash_, (unsigned long long)key,
           (unsigned long long)row_, j0 + j, n);
      return true;
    }
  }
  if (++misses_ % 30 == 1)
    logf("icon: key %016llx not among the %u entries of its index bucket %#llx", (unsigned long long)key, n,
         (unsigned long long)bucket);
  return wait("the icon key isn't in its index bucket"), false;
}

bool StationIcon::resident(Res& r) {
  uint16_t idx = 0;
  uint64_t slots = 0;
  struct {
    uint64_t tex;
    uint32_t pad;
    uint8_t use0, pad1, use2, pad2;
  } sl{};
  struct {
    uint64_t vt;
    uint32_t tileSize;
    uint16_t tiles, pad;
    uint64_t pad2, px;
    uint8_t pad3[0x54 - 0x20];
    uint32_t bytes;
  } t{};
  static_assert(sizeof(sl) == 16 && offsetof(decltype(t), px) == 0x18 && offsetof(decltype(t), bytes) == 0x54, "layout");
  if (!m_.read(row_ + 6, &idx, 2) || !m_.read(a_.slots, &slots, 8) || !slots) return false;
  r.slot = slots + (uint64_t(idx) << 4);
  if (!m_.read(r.slot, &sl, sizeof sl) || !sl.tex || !sl.use0 || !sl.use2) return wait("the icon isn't streamed in"), false;
  if (!m_.read(sl.tex, &t, sizeof t)) return false;
  if (t.vt != a_.texVtable || t.tileSize != kTile || t.tiles != kTiles || t.bytes != kBytes || !t.px)
    return wait("the icon isn't a 256x256 streamed icon (left alone)"), false;
  r.tex = sl.tex, r.px = t.px;
  return true;
}

namespace {
struct OrigHeader {
  char magic[4];
  uint32_t hash;
  int32_t pid;
  uint32_t len;
};
constexpr uint32_t kJobSeq = 0x5C, kJobFields = 0x60, kJobDone = 0x84;  // mixer.c's state
constexpr double kJobTimeout = 0.5;
}  // namespace

// The original from this game session (the file names its pid), so a payload restart keeps it.
bool StationIcon::loadOrig() {
  FILE* f = origPath_.empty() ? nullptr : std::fopen(origPath_.c_str(), "rb");
  if (!f) return false;
  OrigHeader h{};
  orig_.assign(kBytes, 0);
  const bool ok = std::fread(&h, sizeof h, 1, f) == 1 && !std::memcmp(h.magic, "ICOR", 4) && h.hash == hash_ &&
                  h.pid == m_.pid() && h.len == kBytes && std::fread(orig_.data(), 1, kBytes, f) == kBytes;
  std::fclose(f);
  return ok;
}
bool StationIcon::saveOrigFile() {
  if (origPath_.empty()) return true;  // (tests) kept in memory only
  FILE* f = std::fopen(origPath_.c_str(), "wb");
  if (!f) return false;
  OrigHeader h{{'I', 'C', 'O', 'R'}, hash_, int32_t(m_.pid()), uint32_t(kBytes)};
  const bool ok = std::fwrite(&h, sizeof h, 1, f) == 1 && std::fwrite(orig_.data(), 1, kBytes, f) == kBytes;
  return std::fclose(f) == 0 && ok;
}

void StationIcon::finish(bool ours, const char* how, double ms) {
  shownGen_ = writingGen_;
  s_.ours = ours ? 1 : 0;
  save();
  stage_ = Stage::Idle;
  ++written_;
  logf("icon: %s in the wheel icon (%s, %.1f ms)", ours ? "our picture" : "the station's own icon", how, ms);
}

void StationIcon::step(double now, bool fast) {
  switch (stage_) {
    case Stage::Start: {
      Saved prev{};
      if (m_.read(block_ + kOffState, &prev, sizeof prev) && !std::memcmp(prev.magic, "ICON", 4) && prev.hash == hash_) s_ = prev;
      orig_.assign(kBytes, 0);
      if (s_.haveOrig && !loadOrig()) {
        s_.haveOrig = 0;
        logf("icon: the original icon saved by an earlier run isn't there (or is from another game session)");
      } else if (s_.haveOrig) {
        logf("icon: the original icon from an earlier run of this game session is kept");
      }
      if (s_.ours && !s_.haveOrig) logf("icon: our picture may be in the icon, without its original: it isn't restored this session");
      if (a_.job) {  // pick up where the mixer's job counter is
        uint32_t v[2] = {};
        if (m_.read(a_.job + kJobSeq, &v[0], 4)) jobSeq_ = v[0];
      }
      tile_ = 0;
      stage_ = Stage::Idle;
      return;
    }
    case Stage::SaveOrig: {
      if (!still(res_) || !m_.read(res_.px + tile_ * kTile, &orig_[tile_ * kTile], kTile)) {
        stage_ = Stage::Idle;
        return;
      }
      if (++tile_ == kTiles) {
        if (!saveOrigFile()) logf("icon: couldn't keep the original in %s (it is kept in memory)", origPath_.c_str());
        s_.haveOrig = 1;
        save();
        stage_ = Stage::Idle;
        logf("icon: the station's own icon saved (64 KB)");
      }
      return;
    }
    case Stage::Write: {
      const std::vector<uint8_t>& src = writing_ ? *writing_ : orig_;
      const uint64_t id = writing_ ? writingGen_ : kOrigId;
      const auto t0 = std::chrono::steady_clock::now();
      auto ms = [&] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(); };
      if (a_.job && !jobLate_) {
        // stage it in our block (slow, invisible), then the mixer copies it in the game
        if (staged_ != id) {
          if (!m_.write(block_ + kOffStaging, src.data(), kBytes)) return void(stage_ = Stage::Idle);
          staged_ = id;
          return;  // the post goes out on the next step, right after a fresh check
        }
        if (!still(res_)) return void((stage_ = Stage::Idle, shownGen_ = ~0ull));
        struct {
          uint64_t src, dst, slot, tex;
          uint32_t len;
        } job{block_ + kOffStaging, res_.px, res_.slot, res_.tex, uint32_t(kBytes)};
        uint32_t cnt[4] = {};  // done, ok, refused, busy
        m_.read(a_.job + kJobDone, cnt, sizeof cnt);
        jobOk0_ = cnt[1], jobRef0_ = cnt[2];
        const uint32_t seq = jobSeq_ + 1;
        if (!m_.write(a_.job + kJobFields, &job, 0x24) || !m_.write(a_.job + kJobSeq, &seq, 4))
          return void(stage_ = Stage::Idle);
        jobSeq_ = seq, jobStart_ = now, jobT_ = now;
        stage_ = Stage::JobWait;
        return;
      }
      if (!still(res_) || !m_.write(res_.px, src.data(), kBytes)) {
        stage_ = Stage::Idle, shownGen_ = ~0ull;  // streamed out (or moved) under us: start over when it's back
        return;
      }
      finish(writing_ != nullptr, "direct write, check + 64 KB", ms());
      return;
    }
    case Stage::JobWait: {
      uint32_t cnt[3] = {};  // done, ok, refused
      if (!m_.read(a_.job + kJobDone, cnt, sizeof cnt)) return;
      if (cnt[0] == jobSeq_) {
        if (cnt[1] != jobOk0_) {
          jobLate_ = false;
          return finish(writing_ != nullptr, "copied in the game by our mixer", (now - jobStart_) * 1000);
        }
        stage_ = Stage::Idle, shownGen_ = ~0ull;  // refused: the texture changed; looked at again
        return;
      }
      if (now - jobT_ < kJobTimeout) return;
      // the mixer isn't being called (no radio playing): write it directly this time
      logf("icon: our mixer didn't take the copy within %.1f s: writing directly", kJobTimeout);
      jobLate_ = true;
      stage_ = Stage::Write;
      return;
    }
    case Stage::Idle:
      break;
  }
  if (now < next_) return;
  next_ = now + (fast ? kFast : kSlow);
  if (!row_ && !findRow()) return;
  Res r;
  if (!resident(r)) {
    res_ = {}, shownGen_ = ~0ull;
    return;
  }
  why_ = nullptr;
  if (!(r == res_)) res_ = r, shownGen_ = ~0ull;  // (re)loaded: its content is checked below
  if (!s_.haveOrig) {
    if (s_.ours) return;  // can't tell the original from ours this session: never saved as the original
    stage_ = Stage::SaveOrig, tile_ = 0;
    return;
  }
  std::shared_ptr<const std::vector<uint8_t>> want;
  uint64_t gen;
  {
    std::lock_guard<std::mutex> l(mu_);
    want = want_, gen = wantGen_;
  }
  if (!want && !s_.ours) {
    shownGen_ = gen;  // the game's own icon is there and wanted
    return;
  }
  const std::vector<uint8_t>& d = want ? *want : orig_;
  if (shownGen_ == gen) {  // in place: has the game reloaded the original over it?
    std::vector<uint8_t> t(kTile);
    if (!m_.read(r.px + kCheckTile * kTile, t.data(), kTile) || !std::memcmp(t.data(), &d[kCheckTile * kTile], kTile)) return;
    logf("icon: the game reloaded the icon: writing ours again");
  }
  if (want && !s_.ours) s_.ours = 1, save();  // before the first write: a crash mid-write is known to the next run
  writing_ = want, writingGen_ = gen, tile_ = 0;
  if (a_.job) jobLate_ = false;  // each picture tries the fast path first
  stage_ = Stage::Write;
}

void StationIcon::restore() {
  if (!s_.ours || !s_.haveOrig || !row_ || orig_.size() != kBytes) return;
  Res r;
  if (resident(r) && still(r)) {
    const bool ok = m_.write(r.px, orig_.data(), kBytes);
    logf("icon: the station's own icon %s", ok ? "put back" : "not put back (the game reloads it)");
  }
  // not streamed in: the game loads its own icon the next time
  s_.ours = 0;
  save();
}

}  // namespace sr
