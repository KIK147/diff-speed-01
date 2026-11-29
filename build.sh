#!/usr/bin/env bash
set -euo pipefail

# Build freestanding Linux x86-64 AVX2/CRC32C/BMI1 N-API v1 addon with 2-stage GCC PGO.
CC="${CC:-gcc}"
PGO_IN="${PGO_INPUT_DIR:-/home/antigravity/diff-speed-01-run-20261126-kit/practice/input}"
FLAGS="-O3 -fno-unroll-loops -fno-peel-loops -fno-tree-loop-distribute-patterns -flto -march=x86-64-v3 -fPIC -shared -ffreestanding -fno-builtin -fno-stack-protector -fno-asynchronous-unwind-tables -fno-ident -fvisibility=hidden"
LINK_FLAGS="-nostdlib -Wl,--gc-sections -Wl,-s -Wl,--build-id=none -Wl,-z,noseparate-code"

if [ -f "$PGO_IN/cases.json" ]; then
  PDIR="$(mktemp -d)"
  trap 'rm -rf "$PDIR"' EXIT
  "$CC" $FLAGS -DPROFILE_GEN -fprofile-generate="$PDIR" -o d.node native.c
  for _ in 1 2 3 4 5; do
    MAKEFUN_INPUT_DIR="$PGO_IN" MAKEFUN_OUTPUT_DIR="$PDIR" node main.ts
  done
  "$CC" $FLAGS $LINK_FLAGS -fprofile-use="$PDIR" -fprofile-correction -Wno-coverage-mismatch -o d.node native.c
else
  "$CC" $FLAGS $LINK_FLAGS -o d.node native.c
fi

strip --strip-all -R .comment -R '.note*' d.node
ls -lh d.node
readelf -d d.node | grep NEEDED || echo "Zero dynamic library dependencies (freestanding)"
