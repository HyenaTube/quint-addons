#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Usage: build.sh pc|ps5 OUTPUT      (login shell, for PS5_PAYLOAD_SDK)
# PIP_LIBS has the libraries: deps/ (libs/deps.sh), dav1d-ps5/ and dav1d-host/ (libs/dav1d.sh). The build for
# the PC takes FFmpeg, libass and OpenSSL from Ubuntu, and has a pretend screen and sound (test/host.c).
set -euo pipefail
kind=$1 out=$2 root=$(cd "$(dirname "$0")/../.." && pwd)
libs=${PIP_LIBS:-$HOME/ps5-build/pip} font=${FONT:-/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf}
cd "$root/addons/pip"
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
warn=(-Wall -Wextra -Werror -Wno-unused-parameter -Wno-unused-function -D_GNU_SOURCE)
cxx=(-std=c++20 -Wall -Wextra -Wshadow -Wconversion -Werror)
src=(player av1 subs web dlna cast start)
{ echo .section .rodata
  while read -r name file; do printf '.balign 16\n.global %s, %s_end\n%s: .incbin "%s"\n%s_end: .byte 0\n' $name $name $name "$file" $name; done <<L
pip_page $PWD/web/index.html
pip_font $font
L
} > "$work/data.S"
all() { local p; for p in "${pids[@]}"; do wait "$p"; done; }
pids=()
case $kind in
pc)
    for f in "${src[@]}"; do clang-18 -g -O1 "${warn[@]}" -Isrc -I"$libs/dav1d-host/include" -c "src/$f.c" -o "$work/$f.o" & pids+=($!); done
    clang-18 -g -O1 "${warn[@]}" -Isrc -c test/host.c -o "$work/host.o" & pids+=($!)
    clang-18 -c "$work/data.S" -o "$work/data.o" & pids+=($!)
    all
    clang++-18 "${cxx[@]}" -g -O1 "$root/core/json.cpp" pip.cpp "$work"/*.o "$libs/dav1d-host/lib/libdav1d.a" \
        -lavformat -lavcodec -lswscale -lswresample -lavutil -lass -lssl -lcrypto -lm -lpthread -o "$out" ;;
ps5)
    cc=$PS5_PAYLOAD_SDK/bin/prospero-clang
    bash src/menus/build_cave.sh "$work/cave_embed.h"
    for f in "${src[@]}" plane menus/sound; do
        "$cc" -O2 "${warn[@]}" -D__PROSPERO__ -Isrc -I"$work" -I"$root/console/inject" -I"$libs/deps/include" -I"$libs/dav1d-ps5/include" -c "src/$f.c" -o "$work/$(basename "$f").o" & pids+=($!)
    done
    "$cc" -c "$work/data.S" -o "$work/data.o" & pids+=($!)
    all
    "$cc++" "${cxx[@]}" -O2 -s "$root/core/json.cpp" pip.cpp "$work"/*.o "$libs/dav1d-ps5/lib/libdav1d.a" -L"$libs/deps/lib" \
        -lavformat -lavcodec -lswscale -lswresample -lavutil -lass -lharfbuzz -lfreetype -lfribidi -lfontconfig -lexpat -lpng16 \
        -lopus -lmp3lame -lx264 -lssl -lcrypto -lxml2 -lz -lbz2 -llzma -lzstd -liconv -lcharset -lm -lpthread -lkernel_sys -lSceVideoOut -o "$out" ;;
esac
