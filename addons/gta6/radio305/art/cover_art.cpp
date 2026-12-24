// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "cover_art.hpp"

#include <algorithm>
#include <cmath>

// Same stb configuration VI-Patch uses on the console: no stdio, no TLS
// (avoids pthread_key_* imports), no SIMD paths, asserts compiled out.
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_NO_SIMD
#define STBI_NO_THREAD_LOCALS
#define STBI_ASSERT(x) ((void)0)
#define STBI_MAX_DIMENSIONS 4096
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#endif
#include "../third_party/stb_image.h"
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace sr {

void squareResample(const uint8_t* src, int w, int h, uint8_t* dst, int out) {
  const int side = std::min(w, h);
  const int x0 = (w - side) / 2, y0 = (h - side) / 2;
  const double scale = double(side) / out;
  for (int y = 0; y < out; ++y) {
    for (int x = 0; x < out; ++x) {
      double acc[3] = {0, 0, 0};
      if (scale >= 1.0) {
        // Area average over the source box that maps onto this pixel.
        const int sx0 = x0 + int(x * scale), sx1 = std::max(sx0 + 1, x0 + int((x + 1) * scale));
        const int sy0 = y0 + int(y * scale), sy1 = std::max(sy0 + 1, y0 + int((y + 1) * scale));
        int n = 0;
        for (int sy = sy0; sy < sy1; ++sy)
          for (int sx = sx0; sx < sx1; ++sx, ++n)
            for (int c = 0; c < 3; ++c) acc[c] += src[(size_t(sy) * w + sx) * 4 + c];
        for (double& a : acc) a /= n;
      } else {
        // Upscale: bilinear.
        const double fx = x0 + (x + 0.5) * scale - 0.5, fy = y0 + (y + 0.5) * scale - 0.5;
        const int ix = std::clamp(int(std::floor(fx)), x0, x0 + side - 1);
        const int iy = std::clamp(int(std::floor(fy)), y0, y0 + side - 1);
        const int jx = std::min(ix + 1, x0 + side - 1), jy = std::min(iy + 1, y0 + side - 1);
        const double ax = std::clamp(fx - ix, 0.0, 1.0), ay = std::clamp(fy - iy, 0.0, 1.0);
        for (int c = 0; c < 3; ++c) {
          auto p = [&](int px, int py) { return double(src[(size_t(py) * w + px) * 4 + c]); };
          acc[c] = (p(ix, iy) * (1 - ax) + p(jx, iy) * ax) * (1 - ay) +
                   (p(ix, jy) * (1 - ax) + p(jx, jy) * ax) * ay;
        }
      }
      uint8_t* o = dst + (size_t(y) * out + x) * 4;
      for (int c = 0; c < 3; ++c) o[c] = uint8_t(std::clamp(std::lround(acc[c]), 0L, 255L));
      o[3] = 255;
    }
  }
}

bool decodeCover(const uint8_t* data, size_t size, std::vector<uint8_t>& rgba, std::string& err, int side) {
  if (!data || size < 8 || size > 8u * 1024 * 1024) {
    err = "bad image size";
    return false;
  }
  int w = 0, h = 0, comp = 0;
  stbi_uc* px = stbi_load_from_memory(data, int(size), &w, &h, &comp, 4);
  if (!px || w < 1 || h < 1) {
    err = std::string("decode failed: ") + (stbi_failure_reason() ? stbi_failure_reason() : "?");
    if (px) stbi_image_free(px);
    return false;
  }
  rgba.assign(size_t(side) * side * 4, 0);
  squareResample(px, w, h, rgba.data(), side);
  stbi_image_free(px);
  return true;
}

}  // namespace sr
