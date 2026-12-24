#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds an addon with Rust in it. The steps for the console are those of librespot-ps5's build-receiver.sh (see NOTICE).
# Usage: build.sh pc|ps5 ADDON OUTPUT      (login shell, for PS5_PAYLOAD_SDK)
#   MORE holds more for the C++ compiler, such as object files.
#        build.sh check ADDON [ARGS]       (its tests; "-- --ignored" for those that ask real services)
# An addon has src/ (Rust), and either ADDON.cpp or, all in Rust, src/main.rs and console.c.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
kind=$1 name=$2 out=${3:-}
work=${QUINT_RUST:-$HOME/ps5-build/rust}
export PATH=$HOME/.cargo/bin:$PATH CARGO_TARGET_DIR=$work/target
export CARGO_TARGET_X86_64_UNKNOWN_LINUX_GNU_LINKER=clang-18 CC_x86_64_unknown_linux_gnu=clang-18
export RUSTUP_TOOLCHAIN=nightly-2026-10-03
mkdir -p "$work"
cd "$root/addons/$name"
read -ra more <<< "${MORE:-}"
warn=(-std=c++20 -Wall -Wextra -Wshadow -Wconversion -Werror)
case $kind in
check) exec nice cargo test --release --lib "${@:3}" ;;
pc)
    if [[ -f $name.cpp ]]; then
        nice cargo build --release --lib
        clang++-18 "${warn[@]}" -O1 -g "${more[@]}" "$root/core/json.cpp" "$name.cpp" "$work/target/release/libquint_$name.a" -lpthread -ldl -lm -o "$out"
    else
        nice cargo build --release --bin "addon-$name"
        cp "$work/target/release/addon-$name" "$out"
    fi ;;
ps5)
    bash "$root/addons/rust/patch-rust-src.sh"
    target=$root/addons/rust/x86_64-ps5-freebsd.json
    export CC_x86_64_ps5_freebsd=$PS5_PAYLOAD_SDK/bin/prospero-clang AR_x86_64_ps5_freebsd=llvm-ar-18
    # Without the remapping the paths of this PC end up in the program.
    RUSTFLAGS="--cfg libc_unstable_freebsd_version=\"11\" --cfg mio_unsupported_force_waker_pipe --remap-path-prefix=$root=. --remap-path-prefix=$HOME=/build" \
        nice cargo build --release --lib --target "$target" -Zbuild-std=std,panic_abort -Zjson-target-spec
    lib=$work/target/x86_64-ps5-freebsd/release/libquint_$name.a
    # The console exports these functions without FreeBSD's version names.
    "$PS5_PAYLOAD_SDK/bin/prospero-nm" -u "$lib" 2>/dev/null | awk '{print $NF}' | grep '@FBSD_' | sort -u | sed -E 's/^(.*)@FBSD_.*$/& \1/' > "$work/$name.syms"
    "$PS5_PAYLOAD_SDK/bin/prospero-objcopy" --redefine-syms="$work/$name.syms" "$lib" "$work/$name.a"
    cxx=(); [[ -f $name.cpp ]] && cxx=(-DWITH_CXX)
    for c in standins compat_socket; do "$PS5_PAYLOAD_SDK/bin/prospero-clang" -O2 -Wall "${cxx[@]}" -c "$root/addons/rust/$c.c" -o "$work/$c.o"; done
    if [[ -f $name.cpp ]]; then
        "$PS5_PAYLOAD_SDK/bin/prospero-clang++" "${warn[@]}" -O2 -s "${more[@]}" "$root/core/json.cpp" "$name.cpp" "$work/standins.o" "$work/compat_socket.o" "$work/$name.a" -lSceNet -lkernel_sys -lSceLibcInternal -o "$out"
    else
        "$PS5_PAYLOAD_SDK/bin/prospero-clang" -O2 -Wall -s console.c "$work/standins.o" "$work/compat_socket.o" "$work/$name.a" -lSceNet -lkernel_sys -lSceLibcInternal -lc++ -lc++abi -o "$out"
    fi
    rm -f "$work/$name.a" ;;
esac
