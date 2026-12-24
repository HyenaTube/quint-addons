#!/bin/bash
# dav1d.sh: builds the AV1 decoder for the console and for the tests on this computer. Needs meson, ninja, nasm.
set -e
V=1.5.1; OUT=${OUT:-$HOME/ps5-build/pip}; SDK=${PS5_PAYLOAD_SDK:-/opt/ps5-payload-sdk}; O="-Denable_tools=false -Denable_tests=false -Ddefault_library=static -Dbuildtype=release"
mkdir -p "$OUT/../src"; cd "$OUT/../src"; U=https://downloads.videolan.org/pub/videolan/dav1d/$V/dav1d-$V.tar.xz
[ -d dav1d-$V ] || { curl -sfLO $U; curl -sfL $U.sha256 | sha256sum -c -; tar xJf dav1d-$V.tar.xz; }
cd dav1d-$V
( rm -rf b-ps5; "$SDK/bin/prospero-meson" setup b-ps5 $O --prefix="$OUT/dav1d-ps5" --libdir=lib; ninja -C b-ps5 install ) > /tmp/dav1d-ps5.log 2>&1 & a=$!
( rm -rf b-host; CC=clang-18 meson setup b-host $O --prefix="$OUT/dav1d-host" --libdir=lib; ninja -C b-host install ) > /tmp/dav1d-host.log 2>&1 & b=$!
wait $a || { tail -25 /tmp/dav1d-ps5.log; exit 1; }; wait $b || { tail -25 /tmp/dav1d-host.log; exit 1; }
ls -la "$OUT"/dav1d-*/lib/libdav1d.a
