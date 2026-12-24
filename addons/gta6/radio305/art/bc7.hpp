// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// BC7 for GTA VI's streamed radio-wheel icons (see docs/gta6-radio-re.md, "Album art").
// Icons are 256x256 BC7 = 64 KB, stored as 16 tiles of 64x64 px (4 KB) in row order; inside a
// tile the 16x16 blocks are swizzled: block index bits = y0 y1 x0 x1 y2 x2 y3 x3 (low to high).
// Found from the game's own AfroBank FM icon, which decodes cleanly with exactly this layout.
//
// The encoder uses BC7 mode 6 only (one RGBA line per block, 7-bit endpoints + p-bit, 16 levels):
// simple, and good for album art at icon size.
#include <cstddef>
#include <cstdint>
#include <vector>

namespace sr::bc7 {

inline constexpr int kIconSide = 256;
inline constexpr size_t kIconBc7Bytes = size_t(kIconSide / 4) * (kIconSide / 4) * 16;  // 64 KB

// 16 RGBA pixels (row by row) -> one 16-byte mode-6 block.
void encodeBlockMode6(const uint8_t px[64], uint8_t out[16]);
// Mode-6 block -> 16 RGBA pixels (for tests; other modes are not decoded).
bool decodeBlockMode6(const uint8_t in[16], uint8_t px[64]);

// Byte offset of block (bx, by), 0..63 each, in the game's icon layout.
size_t iconBlockOffset(int bx, int by);

// 256x256 RGBA (row by row) -> 64 KB in the game's icon layout.
std::vector<uint8_t> encodeIcon(const uint8_t* rgba256);

}  // namespace sr::bc7
