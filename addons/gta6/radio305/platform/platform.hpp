// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Quint: the same functions, written in gta6.cpp: the log is the addon's, the folder too.
#include <string>

namespace sr {

const std::string& dataDir();
void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void notify(const std::string& msg);
bool readFile(const std::string& path, std::string& out);
bool writeFilePrivate(const std::string& path, const std::string& data);

}  // namespace sr
