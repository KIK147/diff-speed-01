#!/usr/bin/env bash
set -euo pipefail

# Build freestanding Linux x86-64 N-API v1 addon (zero libc dependencies, < 35 KB stripped).
CC="${CC:-gcc}"
"$CC" -Os -flto -fPIC -shared -nostdlib -ffreestanding -fno-builtin \
  -fno-stack-protector -fno-asynchronous-unwind-tables \
  -fno-ident -fvisibility=hidden -Wl,--gc-sections -Wl,-s -Wl,--build-id=none -Wl,-z,noseparate-code \
  -o diff.node native.c
strip --strip-all -R .comment -R '.note*' diff.node

ls -lh diff.node
readelf -d diff.node | grep NEEDED || echo "Zero dynamic library dependencies (freestanding)"
