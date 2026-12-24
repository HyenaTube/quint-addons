#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# deps.sh TARBALL: unpacks the pacbrew PS5 libraries (github.com/ps5-payload-dev/pacbrew-repo) into our own folder
set -e
D=~/ps5-build/pip/deps; mkdir -p $D; cd $D
H=opt/ps5-payload-sdk/target/user/homebrew
tar xzf "$1" --strip-components=5 --wildcards "$H/include/*" "$H/lib/*.a" "$H/lib/pkgconfig/*"
du -sh lib include; ls lib | tr '\n' ' '; echo
cat include/libavutil/ffversion.h | tail -3
/opt/ps5-payload-sdk/bin/prospero-nm lib/libavcodec.a 2>/dev/null | grep -cE 'avx2|_sse4' || true
/opt/ps5-payload-sdk/bin/prospero-nm lib/libavcodec.a 2>/dev/null | grep -E ' T .*(hevc|h264).*avx2' | head -5
strings lib/libavutil.a | grep -m1 -- '--prefix'
