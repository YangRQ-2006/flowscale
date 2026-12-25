#!/bin/sh
# Build gen_seq8 (arm64-v8a) - synthetic 8-frame translation sequence + HR truth.
set -e
NDK=${ANDROID_NDK:-/home/user/Doubao/chats/38459869272848130/toolchain/android-ndk-r27b}
CC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang
OUT=${1:-build-arm64}
mkdir -p "$OUT"
"$CC" -O2 -std=gnu11 gen_seq8.c -o "$OUT/gen_seq8" -lm
"$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip" "$OUT/gen_seq8" || true
ls -l "$OUT/gen_seq8"
