// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "sig_values.hpp"

#include <cstdlib>

#include "../platform/platform.hpp"
#include "game_memory.hpp"

namespace sr {

bool SigValues::parse(const std::string& text) {
  v_.clear();
  checks_.clear();
  size_t p = 0;
  while (p < text.size()) {
    size_t e = text.find('\n', p);
    if (e == std::string::npos) e = text.size();
    std::string l = text.substr(p, e - p);
    p = e + 1;
    if (!l.empty() && l.back() == '\r') l.pop_back();
    const size_t eq = l.find('=');
    if (eq == std::string::npos || !eq || l[0] == '#') continue;
    char* end = nullptr;
    const uint64_t v = std::strtoull(l.c_str() + eq + 1, &end, 0);
    if (end == l.c_str() + eq + 1) continue;
    const std::string name = l.substr(0, eq);
    if (name.rfind("check.", 0) == 0) {
      char* vaEnd = nullptr;
      const uint64_t va = std::strtoull(name.c_str() + 6, &vaEnd, 0);
      if (vaEnd != name.c_str() + 6 && !*vaEnd && va) checks_.emplace_back(va, v);
      continue;
    }
    v_[name] = v;
  }
  return !v_.empty();
}

bool SigValues::load(const std::string& path) {
  std::string text;
  return readFile(path, text) && parse(text);
}

bool SigValues::get(const std::string& name, uint64_t& out) const {
  auto it = v_.find(name);
  if (it == v_.end()) return false;
  out = it->second;
  return true;
}

SigValues::Verdict SigValues::verify(GameMemory& mem, uint64_t base) const {
  Verdict r;
  r.total = int(checks_.size());
  if (checks_.empty()) return r;  // NoChecks
  int readable = 0;
  for (const auto& [va, want] : checks_) {
    uint64_t got = 0;
    if (!mem.read(base + va, &got, 8)) continue;
    ++readable;
    if (got == base + want) ++r.matched;
  }
  if (!readable) r.kind = Verdict::Kind::Unreadable;
  else r.kind = r.matched * 4 >= r.total * 3 ? Verdict::Kind::Match : Verdict::Kind::Mismatch;
  return r;
}

}  // namespace sr
