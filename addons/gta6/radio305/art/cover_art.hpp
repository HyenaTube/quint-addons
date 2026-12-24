// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Album art -> a 128x128 RGBA picture (the wheel icon is made from it: 256x256 BC7).
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sr {

inline constexpr int kIconSize = 128;
inline constexpr size_t kIconBytes = size_t(kIconSize) * kIconSize * 4;

// Decodes JPEG/PNG bytes, centre-crops to a square and resamples to RGBA, 128x128 or `side`
// (alpha forced to 255). Input is untrusted (CDN/user file): dimensions are capped
// and failures only return false.
bool decodeCover(const uint8_t* data, size_t size, std::vector<uint8_t>& rgba, std::string& err, int side = kIconSize);

// Exposed for tests: centre-crop + area-average/bilinear resample of RGBA pixels.
void squareResample(const uint8_t* src, int w, int h, uint8_t* dst, int out);

}  // namespace sr
