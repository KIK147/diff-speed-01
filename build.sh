#!/usr/bin/env bash
set -euo pipefail

# Build freestanding Linux x86-64 N-API addon (zero libc dependencies, < 50 KB stripped).
CC="${CC:-gcc}"
"$CC" -O3 -fPIC -shared -nostdlib -ffreestanding -fno-builtin \
  -fno-stack-protector -fno-asynchronous-unwind-tables \
  -fno-ident -fvisibility=hidden -Wl,--gc-sections -Wl,-s -Wl,--build-id=none \
  -o diff.node native.c

ls -lh diff.node
readelf -d diff.node | grep NEEDED || echo "Zero dynamic library dependencies (freestanding)"
