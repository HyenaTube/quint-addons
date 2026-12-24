// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// One line of text for the radio wheel (a channel name, a song title, an artist), from whatever
// a tag, a file name or Spotify gave us:
//  - valid UTF-8 only: a broken byte (a Latin-1 file name, a cut-off tag) becomes '?', so the
//    game's text renderer never sees a malformed sequence;
//  - '~' becomes '-' (it starts the game's markup: "~n~" is a line break, "~r~" a colour);
//  - control characters become spaces, runs of spaces become one, both ends are trimmed;
//  - too long: cut at a character boundary, at a word when one ends near the limit, and "..."
//    added (within `max` bytes).
#include <cstddef>
#include <cstdint>
#include <string>

namespace sr {

inline std::string wheelField(const std::string& in, size_t max) {
  std::string s;
  s.reserve(in.size());
  bool space = true;  // the last thing added was a space (or nothing yet)
  for (size_t i = 0; i < in.size();) {
    const auto c = static_cast<unsigned char>(in[i]);
    const size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
    bool ok = len && i + len <= in.size();
    uint32_t cp = len == 1 ? c : len == 2 ? c & 0x1F : len == 3 ? c & 0x0F : c & 0x07;
    for (size_t k = 1; ok && k < len; ++k) {
      const auto t = static_cast<unsigned char>(in[i + k]);
      ok = (t & 0xC0) == 0x80;
      cp = cp << 6 | (t & 0x3F);
    }
    if (ok && len > 1)  // no overlong forms, no UTF-16 surrogates, nothing past U+10FFFF
      ok = cp >= (len == 2 ? 0x80u : len == 3 ? 0x800u : 0x10000u) && cp <= 0x10FFFF && (cp < 0xD800 || cp > 0xDFFF);
    if (!ok) {
      s += '?', space = false, ++i;
      continue;
    }
    if (len == 1 && (c <= 0x20 || c == 0x7F)) {
      if (!space) s += ' ', space = true;
      ++i;
      continue;
    }
    if (len == 1) s += c == '~' ? '-' : char(c);
    else s.append(in, i, len);
    space = false, i += len;
  }
  if (!s.empty() && s.back() == ' ') s.pop_back();
  if (s.size() <= max) return s;
  if (max < 4) return std::string();
  size_t n = max - 3;
  while (n && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;  // not inside a character
  const size_t sp = s.rfind(' ', n);
  if (sp != std::string::npos && sp >= n * 2 / 3) n = sp;  // at a word, unless that loses too much
  while (n && (s[n - 1] == ' ' || s[n - 1] == ',' || s[n - 1] == '-' || s[n - 1] == '(')) --n;
  return s.substr(0, n) + "...";
}

}  // namespace sr
