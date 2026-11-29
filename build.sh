#!/usr/bin/env bash
set -euo pipefail
F="-O3 -fno-unroll-loops -march=x86-64-v3 -fPIC -shared -ffreestanding -fno-builtin -fno-stack-protector -fno-asynchronous-unwind-tables -fno-unwind-tables -fno-ident -fvisibility=hidden -nostdlib -Wl,--gc-sections -Wl,-s -Wl,--build-id=none -Wl,-z,noseparate-code -Wl,-z,norelro"
if command -v clang >/dev/null 2>&1; then clang $F -o d.node native.c; else gcc $F -flto -o d.node native.c; fi
strip --strip-all -R .comment -R '.note*' -R .eh_frame -R .eh_frame_hdr d.node
