#!/usr/bin/env bash
set -euo pipefail

# Build freestanding Linux x86-64 AVX2/CRC32C/BMI1/BMI2 N-API v1 addon (2-PT_LOAD, -z norelro, zero NEEDED).
if command -v clang >/dev/null 2>&1; then
  clang -O3 -march=x86-64-v3 -fPIC -shared -ffreestanding -fno-builtin \
    -fno-stack-protector -fno-asynchronous-unwind-tables -fno-ident -fvisibility=hidden \
    -nostdlib -Wl,--gc-sections -Wl,-s -Wl,--build-id=none -Wl,-z,noseparate-code -Wl,-z,norelro \
    -o d.node native.c
else
  gcc -O3 -fno-tree-loop-distribute-patterns -flto -march=x86-64-v3 -fPIC -shared \
    -ffreestanding -fno-builtin -fno-stack-protector -fno-asynchronous-unwind-tables \
    -fno-ident -fvisibility=hidden -nostdlib -Wl,--gc-sections -Wl,-s \
    -Wl,--build-id=none -Wl,-z,noseparate-code -Wl,-z,norelro -o d.node native.c
fi

strip --strip-all -R .comment -R '.note*' d.node
ls -lh d.node
readelf -d d.node | grep NEEDED || echo "Zero dynamic library dependencies (freestanding)"
