#!/bin/sh
# Build cfss_offline (arm64-v8a) with NDK r27b.
set -e
NDK=${ANDROID_NDK:-/home/user/Doubao/chats/38459869272848130/toolchain/android-ndk-r27b}
CC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang
OUT=${1:-build-arm64}
mkdir -p "$OUT"
"$CC" -O2 -std=gnu11 cfss_offline.c -o "$OUT/cfss_offline" -lm
"$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip" "$OUT/cfss_offline" || true
ls -l "$OUT/cfss_offline"
