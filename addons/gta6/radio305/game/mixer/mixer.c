// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
/* Our mixer, run inside GTA VI as slot 0 of the radio wave player's vtable (see
 * docs/gta6-radio-re.md). It lives in a block the probe allocates in the game (remote mmap),
 * linked flat: code at +0, state at +0x1000, float block at +0x2000, ring at +0x4000.
 *
 * Each call: run the slot's previous function (GenerateFrame, or another mod's hook) with all
 * arguments untouched, then, if this player plays our station, replace its channel buffers
 * with this mixer tick's 256 frames.
 *
 * One player only: the game sometimes runs a second wave player of the same station (live
 * 2026-12-09: the idle camera, 1.6 players per tick for ~10 s). Giving both our audio made the
 * game sum it: a level spike of up to +6 dB. So the player that has been playing ours keeps it
 * (the owner); any other player of the station gets silence (neither a second copy nor the
 * station's own music). If the owner isn't called for 3 ticks, the next player takes over.
 *
 * Copy jobs: the payload stages 64 KB (the station's wheel icon) in our block and asks for it to
 * be copied into the game's texture here, in the game, where it takes microseconds instead of the
 * ~40 ms a kernel write of 64 KB takes (which the wheel showed as tiles appearing). The texture is
 * checked right before the copy: the slot still holds it, it's in use, its pixels are still there.
 *
 * Gaps (a skip or an input switch empties the ring, or the stream is late): the first silent
 * block fades from the last sample to zero and the first block after silence fades in, each over
 * one tick (256 frames, 5 ms), so a gap never clicks.
 * Freestanding: no imports; everything it needs is in the state the probe writes. */
typedef unsigned long long u64;
typedef unsigned int u32;
typedef unsigned short u16;

struct St {
  u64 old;           /* +0x00 previous slot 0 */
  u64 mixer;         /* +0x08 VA of the mixer global      ([[mixer]+poolOff] = buffer pool) */
  u64 engine;        /* +0x10 VA of the audio engine global ([[engine]+tickOff] = mixer tick) */
  u32 poolOff;       /* +0x18 */
  u32 tickOff;       /* +0x1C */
  u32 target;        /* +0x20 station sound id */
  u32 wpos;          /* +0x24 frames written by the payload */
  u32 rpos;          /* +0x28 frames consumed here */
  u32 lastTick;      /* +0x2C */
  float gain;        /* +0x30 s16 -> float scale (volume / 32768) */
  u32 calls, hits, ticks, under; /* +0x34 +0x38 +0x3C +0x40 counters */
  u32 enabled;       /* +0x44 0 = pass-through only */
  u64 owner;         /* +0x48 the wave player that gets our audio (0 = none yet) */
  u32 ownerTick;     /* +0x50 the last tick the owner was called in */
  u32 silenced;      /* +0x54 calls of other players of the station, given silence */
  u32 switches;      /* +0x58 owner changes */
  u32 jobSeq;        /* +0x5C payload: +1 = copy the job below (written after the job's fields) */
  u64 jobSrc;        /* +0x60 our staging buffer */
  u64 jobDst;        /* +0x68 the texture's pixels */
  u64 jobSlot;       /* +0x70 the streaming slot that must still hold jobTex, in use */
  u64 jobTex;        /* +0x78 the texture (its +0x18 must still be jobDst) */
  u32 jobLen;        /* +0x80 bytes, a multiple of 8, at most 64 KB */
  u32 jobDone;       /* +0x84 here: = jobSeq once handled */
  u32 jobOk;         /* +0x88 copies done */
  u32 jobRefused;    /* +0x8C jobs refused (the texture changed) */
  u32 jobBusy;       /* +0x90 one thread at a time */
  float lastL, lastR; /* +0x94 +0x98 the last frame given out (the fade-out starts there) */
  u32 quiet;         /* +0x9C 1 = the last block was silence (the next audio fades in) */
};
#define RING 16384u /* frames, power of two */

extern struct St st __attribute__((visibility("hidden")));
extern float blk[512] __attribute__((visibility("hidden")));     /* L[256], R[256] */
extern short ring[2 * RING] __attribute__((visibility("hidden"))); /* s16 stereo */

typedef u64 (*fn6)(u64, u64, u64, u64, u64, u64);

static void copyJob(void) {
  const u64 slot = st.jobSlot, tex = st.jobTex, dst = st.jobDst;
  const u32 len = st.jobLen;
  if (slot && tex && dst && st.jobSrc && len && len <= 0x10000 && !(len & 7) && *(volatile const u64*)slot == tex &&
      *(volatile const unsigned char*)(slot + 0xC) && *(volatile const unsigned char*)(slot + 0xE) &&
      *(volatile const u64*)(tex + 0x18) == dst) {
    const volatile u64* s = (const volatile u64*)st.jobSrc;
    volatile u64* d = (volatile u64*)dst;
    for (u32 i = 0; i < len / 8; ++i) d[i] = s[i];
    st.jobOk++;
  } else {
    st.jobRefused++;
  }
}

__attribute__((section(".text.hook"))) u64 hook(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f) {
  const u64 r = ((fn6)st.old)(a, b, c, d, e, f);
  st.calls++;
  if (!st.enabled) return r;
  {
    const u32 seq = __atomic_load_n(&st.jobSeq, __ATOMIC_ACQUIRE);
    u32 z = 0;
    if (seq != __atomic_load_n(&st.jobDone, __ATOMIC_ACQUIRE) &&
        __atomic_compare_exchange_n(&st.jobBusy, &z, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      if (seq != st.jobDone) copyJob(), __atomic_store_n(&st.jobDone, seq, __ATOMIC_RELEASE);
      __atomic_store_n(&st.jobBusy, 0, __ATOMIC_RELEASE);
    }
  }
  const unsigned char* self = (const unsigned char*)a;
  if (st.target == 0xFFFF || *(const u16*)(self + 0x34) != st.target) return r;  /* 0xFFFF: no id */
  st.hits++;
  const u64 eng = *(const u64*)st.engine;
  const u64 mx = *(const u64*)st.mixer;
  if (!eng || !mx) return r;
  const u32 tick = *(const u32*)(eng + st.tickOff);
  const u64 pool = *(const u64*)(mx + st.poolOff);
  if (!pool) return r;
  const u32 n = *(const u16*)(self + 0x78);
  /* one player only (see the top) */
  u64 own = __atomic_load_n(&st.owner, __ATOMIC_ACQUIRE);
  if (own != a) {
    const int busy = own && tick - __atomic_load_n(&st.ownerTick, __ATOMIC_ACQUIRE) < 3;
    if (busy || !__atomic_compare_exchange_n(&st.owner, &own, a, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      st.silenced++;  /* someone else's: silence, never a second copy or the station's own music */
      for (u32 ch = 0; ch < n && ch < 8; ++ch) {
        const u32 id = *(const u16*)(self + 0x8 + 2 * ch);
        if (id == 0xFFFF) continue;
        volatile float* out = (volatile float*)(pool + ((u64)id << 10));
        for (u32 i = 0; i < 256; ++i) out[i] = 0.0f;
      }
      return r;
    }
    st.switches++;
  }
  __atomic_store_n(&st.ownerTick, tick, __ATOMIC_RELEASE);
  u32 last = __atomic_load_n(&st.lastTick, __ATOMIC_ACQUIRE);
  if (tick != last && __atomic_compare_exchange_n(&st.lastTick, &last, tick, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    /* first source this tick: the next 256 frames, or silence on underrun */
    st.ticks++;
    const u32 w = __atomic_load_n(&st.wpos, __ATOMIC_ACQUIRE);
    u32 rp = st.rpos;
    if (w - rp >= 256 && w - rp <= RING) {
      const float g = st.gain;
      const int in = st.quiet != 0;
      for (u32 i = 0; i < 256; ++i) {
        const u32 k = ((rp + i) & (RING - 1)) * 2;
        const float f = in ? (float)(i + 1) * (1.0f / 256.0f) : 1.0f;
        blk[i] = (float)ring[k] * g * f;
        blk[256 + i] = (float)ring[k + 1] * g * f;
      }
      st.lastL = blk[255], st.lastR = blk[511], st.quiet = 0;
      __atomic_store_n(&st.rpos, rp + 256, __ATOMIC_RELEASE);
    } else {
      st.under++;
      const float l = st.quiet ? 0.0f : st.lastL, r = st.quiet ? 0.0f : st.lastR;
      for (u32 i = 0; i < 256; ++i) {
        const float f = (float)(255 - i) * (1.0f / 256.0f);
        ((volatile float*)blk)[i] = l * f;
        ((volatile float*)blk)[256 + i] = r * f;
      }
      st.lastL = st.lastR = 0.0f, st.quiet = 1;
    }
  }
  for (u32 ch = 0; ch < n && ch < 8; ++ch) {
    const u32 id = *(const u16*)(self + 0x8 + 2 * ch);
    if (id == 0xFFFF) continue;
    volatile float* out = (volatile float*)(pool + ((u64)id << 10));
    if (n == 1) {
      for (u32 i = 0; i < 256; ++i) out[i] = (blk[i] + blk[256 + i]) * 0.5f;
    } else {
      const float* src = blk + (ch & 1) * 256;
      for (u32 i = 0; i < 256; ++i) out[i] = src[i];
    }
  }
  return r;
}
