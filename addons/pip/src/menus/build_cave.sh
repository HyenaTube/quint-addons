#!/bin/bash
# build_cave.sh OUT.h: the sound thread as bytes, after checking that nothing in it needs a loader
set -euo pipefail
cd "$(dirname "$0")"; B=$(mktemp -d); trap 'rm -rf "$B"' EXIT
/opt/ps5-payload-sdk/bin/prospero-clang -O2 -fPIE -fvisibility=hidden -fno-stack-protector -fno-asynchronous-unwind-tables -fno-vectorize -fno-slp-vectorize \
  -ffreestanding -fno-builtin -mno-red-zone -Wall -Wextra -Werror -c cave.c -o "$B/c.o"
if llvm-readelf-18 -rW "$B/c.o" | grep -E 'R_X86'; then echo "the cave has relocations" >&2; exit 1; fi
llvm-objcopy-18 -O binary --only-section=.entry "$B/c.o" "$B/c.bin"
{ echo "static const unsigned char pip_cave_bin[] = {"; xxd -i < "$B/c.bin"; echo "};"; } > "$1"
echo "cave: $(stat -c %s "$B/c.bin") bytes"
