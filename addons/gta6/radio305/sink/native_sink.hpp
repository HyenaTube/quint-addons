// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// sink=native: our own audio path into GTA VI's radio, without ever stopping the game (see
// docs/gta6-radio-re.md and docs/history/native-radio-plan.md).
//
// Once the game's radio is live, BlockMapper gives us an RWX block at a fixed address right after
// the image (made through a one-shot bootstrap the game's own audio thread runs; reused if an
// earlier run left it). Our mixer (src/game/mixer/mixer.c) goes into it, and the radio wave
// player's vtable slot 0 is pointed at it with one live 8-byte write. The mixer calls whatever
// slot 0 held before (GenerateFrame, or another mod's hook), then, for players
// of the target station, writes this mixer tick's 256 frames from the ring into their channel
// buffers. This sink keeps that ring fed from the pipeline (<= 0.3 s ahead), follows skips
// (flush), other mods re-hooking and game restarts. On stop it puts the old pointer back and
// disables the mixer; the block stays (the game's process owns it) for the next run.
//
// Target station: a hidden station (default Thrillbilly 0xFD094486; sound id read from the
// station list). With setTakeover(true) (always, in the payload) StationTakeover (src/game/)
// unlocks it, names it and shows the song, which this sink feeds (it is a MetadataSink too), and
// the wheel's triggers, the icon and the live label follow. Without it (unit tests): audio only.
//
// Changed for Quint: off air the stream waits instead of running on (onAir(), setHold(), queued()),
// a 256x256 picture goes in as it is, no hint file, no "no artwork" picture.
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../audio/leveler.hpp"
#include "../game/block_mapper.hpp"
#include "../game/game_kernel.hpp"
#include "../game/game_memory.hpp"
#include "../game/sig_values.hpp"
#include "../game/station_icon.hpp"
#include "../game/station_takeover.hpp"
#include "../game/trigger_gesture.hpp"
#include "../game/wheel_refresh.hpp"
#include "sinks.hpp"

namespace sr {

class NativeSink final : public PcmSink, public MetadataSink {
 public:
  static constexpr uint32_t kStationHash = 0xFD094486u;  // Thrillbilly Mud Club Radio
  static constexpr uint64_t kBlockSize = 0x40000;
  static constexpr uint64_t kOffState = 0x1000, kOffRing = 0x4000;
  static constexpr uint32_t kRingFrames = 16384;  // = mixer.c RING
  static constexpr uint32_t kHighWater = 48000 * 3 / 10;
  static constexpr uint64_t kModuleBase = 0x400000;  // the eboot's load address

  // Signature tables in order of preference (e.g. the console's gta6-sigs.txt, then the built-in
  // one). The first whose live checks match the running game is used; one without checks (an
  // older export) is allowed only by explicit opt-in if none matches.
  struct SigTable {
    std::string origin;  // for the log
    SigValues values;
  };
  NativeSink(GameMemory& mem, GameKernel& kern, std::vector<SigTable> tables, bool allowUnchecked = false)
      : mem_(mem), mapper_(mem, kern), tables_(std::move(tables)), allowUnchecked_(allowUnchecked) {}
  NativeSink(GameMemory& mem, GameKernel& kern, SigValues sigs)
      : NativeSink(mem, kern, std::vector<SigTable>{{"test", std::move(sigs)}}) {}
  const std::string& sigsOrigin() const { return sigsOrigin_; }  // the table in use; empty until chosen
  bool sigsRefused() const { return sigsRefused_; }  // no table fits the running game (already notified)
  ~NativeSink() override { stop(); }

  const char* name() const override { return "native"; }
  AudioFormat format() const override { return {48000, 2}; }
  bool start(PcmPipeline& pipe) override;
  void stop() override;
  bool handlesOffAir() const override { return true; }
  // Whether the game plays our station right now (its mixer asks us for sound).
  bool onAir() const { return onAir_; }
  // Nothing more goes to the game until it is taken back.
  void setHold(bool on) { hold_ = on; }
  uint32_t queued() const { return queued_; }  // frames in the game, not heard yet

  void setVolume(int v) { volume_ = v < 0 ? 0 : v > 100 ? 100 : v; gainDirty_ = true; }
  void setBoostDb(float db) { leveler_.setBoostDb(db); }
  // Our station takeover (unlock, name + song text, no game song line, triggers, icon). Set
  // before start().
  void setTakeover(bool on) { takeover_ = on; }
  void setSongLine(bool on) { songLineOn_ = on; }  // before start()
  void setStationHash(uint32_t h) { hash_ = h; }
  void setChannel(const std::string& name);  // first line of the station's name ("Spotify")
  // MetadataSink: the song shown under the channel name (takeover only).
  void onNowPlaying(const NowPlaying& np) override;
  StationTakeover::Status takeoverStatus() const { return tkStatus_; }
  // Wheel triggers on our station (takeover only): L2 previous, R2 next, L2+R2 next channel
  // (TriggerGesture). The handler runs on its own thread, never on the audio one.
  void setOnInput(std::function<void(TriggerGesture::Event)> h) { onInput_ = std::move(h); }
  // The trigger hint line (the game's button glyphs) under the song; off = plain text only.
  void setHint(bool on) { hint_ = on; ++textGen_; }
  // The hint line: L2 / R2 skip; L2+R2 together = the next input (Spotify, music folders).
  static constexpr const char* kHintSkip = "~INPUT_SCRIPT_LT~ ~INPUT_SCRIPT_RT~ Skip";
  static constexpr const char* kHintInputs = "~INPUT_SCRIPT_LT~ ~INPUT_SCRIPT_RT~ Skip   Both: Input";
  static constexpr const char* kHintInputOnly = "~INPUT_SCRIPT_LT~ ~INPUT_SCRIPT_RT~ Both: Input";  // nothing to skip
  // Rebuild the open wheel's label when our text changes (WheelRefresh): Off, Watch (log only), On.
  void setLiveLabel(WheelRefresh::Mode m) { liveLabel_ = m; }
  // Album art on our station's wheel icon (StationIcon); off = the station's own icon.
  void setIcon(bool on) { iconOn_ = on; }
  // The picture on the wheel, 256x256 RGBA. Any thread.
  void setPicture(const std::vector<uint8_t>& rgba) { queueArt(rgba); }
  // Channels behind the station (> 1 adds the L2+R2 hint to the station's text).
  void setChannelCount(int n) { channels_ = n; ++textGen_; }
  // Whether the input has something to skip (Spotify with nothing playing hasn't): the hint
  // then only offers the input switch, or nothing with a single input.
  void setSkippable(bool on) {
    std::lock_guard<std::mutex> l(textMu_);
    if (skippable_ != on) skippable_ = on, ++textGen_;
  }
  bool installed() const { return block_ != 0; }

  // start() without the thread (tests drive step() themselves).
  bool prepare(PcmPipeline& pipe);
  // One step of the sink thread (public for tests; start() runs it every 10 ms).
  void step(double nowSeconds);
  // Old pointer back into slot 0 and the mixer disabled (the sink thread does this on stop).
  void uninstall();
  BlockMapper& mapper() { return mapper_; }  // tests: fake clock

  // Where the bootstrap and the block go, from the end of the eboot's bss (sigscan export
  // image.bss_end): 0x800 into the free tail after it (2026-12-09: 0xE7C5D00), and the third
  // 256 KB slot after the image (0xE880000; VI-Patch's block takes the first), or, if something
  // else holds that one, one of the next kBlockChoices - 1 slots.
  // The bootstrap window: six candidates in the bss tail page first (live-tested; all statically
  // unreferenced and not in the patch set, docs/gta6-radio-re.md task C). A frame-generation mod
  // keeps its data and menu rows in that page too (issue #3: all six in use), so for the audited
  // image only, eight more sit in the RELRO segment's page padding (0xA3ED9E0..0xA3F0000, after the
  // process parameters: zero fill no code, pointer, relocation or patch refers to). The mapper
  // still checks every byte live and skips the rest of the tail once one tail window is in use.
  static constexpr int kBssGapChoices = 6;
  static constexpr int kGapChoices = kBssGapChoices + 8;
  static uint64_t gapFor(uint64_t bssEnd) { return gapFor(bssEnd, 0); }
  static constexpr uint64_t kAuditedBssEnd = 0xE7C54E8;
  static constexpr uint64_t kRelroFileEnd = 0xA3ED9E0, kRelroMapEnd = 0xA3F0000;
  static constexpr uint64_t kAuditedGotMprotect = 0xA3EA9A8, kAuditedGotError = 0xA3EA5F0;
  static uint64_t gapFor(uint64_t bssEnd, int i) {
    static constexpr uint64_t kOff[kBssGapChoices] = {0x800, 0x600, 0xA00, 0x300, 0x1B00, 0x1D00};
    static constexpr uint64_t kRelro[kGapChoices - kBssGapChoices] = {
        0xA3EDC40, 0xA3EDE80, 0xA3EE450, 0xA3EE5C0, 0xA3EEC00, 0xA3EEEC0, 0xA3EF240, 0xA3EE040};
    if (i < 0 || i >= kGapChoices || bssEnd > UINT64_MAX - 0x4000) return 0;
    if (i < kBssGapChoices) return ((bssEnd + 0xFF) & ~0xFFull) + kOff[i];
    return bssEnd == kAuditedBssEnd ? kRelro[i - kBssGapChoices] : 0;
  }
  static uint64_t blockFor(uint64_t bssEnd) { return ((((bssEnd + 0x3FFF) & ~0x3FFFull) + 0x3FFFF) & ~0x3FFFFull) + 0x80000; }
  static constexpr int kBlockChoices = 4;
  static uint64_t blockFor(uint64_t bssEnd, int i) { return blockFor(bssEnd) + uint64_t(i) * kBlockSize; }
  // Our mark in the block (+ the block's own address): a later run tells our block from
  // someone else's mapping at the same place.
  static constexpr uint64_t kOffTag = 0x3F000;
  static constexpr char kTag[8] = {'S', 'R', 'B', 'L', 'O', 'C', 'K', '1'};

 private:
  struct Addrs {  // module-relative values from the signature table
    uint64_t vt = 0, gen = 0, mixer = 0, pool = 0, engine = 0, tick = 0, mgr = 0, count = 0, list = 0, asset = 0;
    uint64_t bssEnd = 0, gotMprot = 0, gotErr = 0;
    uint64_t wheel = 0, callbacks = 0, currentTrack = 0, tCount = 0, tBitmap = 0, tPool = 0, tStride = 0;  // takeover
    uint64_t tuned = 0, textVtable = 0;
    uint64_t pad0 = 0, padHeld = 0, cbVtable = 0;                                                         // input
    uint64_t events = 0;  // live label (optional)
    uint64_t ui = 0, uiCount = 0, iconBuckets = 0, iconCounts = 0, iconPages = 0, iconSlots = 0, iconVt = 0;  // icon (optional)
  };
  void stepTakeover(double now);
  void pollInput(double now);
  bool wheelOnOurs();
  bool resolve();
  bool install(double now);
  bool isOurBlock(uint64_t b);  // our tag, or (a block from before the tag) our mixer state
  bool writeFrames(const int16_t* f, uint32_t n);
  int targetSoundId();
  void sleepS(double s);

  GameMemory& mem_;
  BlockMapper mapper_;
  std::vector<SigTable> tables_;
  bool allowUnchecked_;
  SigValues sigs_;           // the chosen table
  std::string sigsOrigin_;   // its origin; empty until chosen
  bool sigsRefused_ = false; // no table fits this game: never install
  bool chooseSigs();
  Addrs a_;
  bool resolved_ = false;
  int target_ = -1;  // the sound id our mixer serves (MixerState.target)
  std::vector<uint64_t> gaps_;  // bootstrap window candidates (absolute), from resolve()
  size_t sharedGaps_ = 0;       // how many of them lie in the bss tail (other mods use it too)
  uint32_t hash_ = kStationHash;
  bool takeover_ = false;
  bool songLineOn_ = false;
  SongLineAddrs songLineAddrs_;
  std::unique_ptr<StationTakeover> tk_;
  std::atomic<StationTakeover::Status> tkStatus_{StationTakeover::Status::Waiting};
  const char* tkWhy_ = nullptr;
  std::mutex textMu_;  // the track info, from the metadata threads
  std::string channel_ = "Spotify", title_, artist_;
  std::atomic<uint64_t> textGen_{1};
  uint64_t tkTextGen_ = 0;
  std::atomic<int> channels_{1};
  bool skippable_ = true;  // textMu_
  // input: polled from the sink thread, handled on inputThread_
  TriggerGesture gesture_;
  double nextPoll_ = 0;
  bool wasOpen_ = false;
  std::function<void(TriggerGesture::Event)> onInput_;
  std::atomic<bool> hint_{true};
  WheelRefresh::Mode liveLabel_ = WheelRefresh::Mode::On;
  std::unique_ptr<WheelRefresh> wr_;
  // icon: pictures are encoded on artThread_ (BC7, 256x256), handed to icon_ on the sink thread
  void stepIcon(double now);
  void queueArt(const std::vector<uint8_t>& rgba);
  bool iconOn_ = true;
  std::unique_ptr<StationIcon> icon_;
  const char* iconWhy_ = nullptr;
  std::thread artThread_;
  std::mutex artMu_;
  std::condition_variable artCv_;
  std::vector<uint8_t> artIn_;                         // guarded by artMu_
  bool artPending_ = false;                            // guarded by artMu_
  std::shared_ptr<const std::vector<uint8_t>> art_;    // guarded by artMu_ (null = the station's own icon)
  std::atomic<uint64_t> artGen_{0};
  uint64_t iconGen_ = 0;
  uint64_t pendGen_ = 0;  // the text generation waiting to settle, since pendSince_
  double pendSince_ = 0;
  std::thread inputThread_;
  std::mutex inputMu_;
  std::condition_variable inputCv_;
  std::deque<TriggerGesture::Event> inputQ_;
  PcmPipeline* pipe_ = nullptr;
  std::thread thread_;
  std::atomic<bool> running_{false};
  std::atomic<int> volume_{100};
  std::atomic<bool> gainDirty_{true}, onAir_{false}, hold_{false};
  std::atomic<uint32_t> queued_{0};
  uint32_t airTicks_ = 0;
  bool airSeen_ = false;
  double airT_ = -10;
  Leveler leveler_;

  // sink-thread state
  uint64_t block_ = 0, old_ = 0;
  int pid_ = -1;
  uint32_t w_ = 0, lastCalls_ = 0, lastTick_ = 0;
  bool behind_ = false;  // another hook in slot 0 calls us
  double nextStats_ = 0, nextSummary_ = 0;
  void meter(const int16_t* s, size_t frames, double now);
  double lvSum_ = 0, lvAvg_ = -999, lvMin_ = 999, lvMax_ = -999, lvNextLog_ = 0;
  size_t lvN_ = 0;
  uint32_t lvJumps_ = 0;
  std::string lastMapWhy_;  // the block mapper's last refusal (logged once)
  uint32_t statTicks_ = 0, statHits_ = 0, statUnder_ = 0, statSil_ = 0, statSw_ = 0;
  double nextTry_ = 0, nextCheck_ = 0;
  uint64_t seenFlushGen_ = 0;
  std::vector<int16_t> scratch_;
  const char* lastWhy_ = nullptr;
};

}  // namespace sr
