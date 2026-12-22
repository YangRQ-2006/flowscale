#!/bin/sh
# Build qnn_runner (arm64-v8a, Android) against the QAIRT SDK headers with NDK r27b.
set -e
SDK=${QAIRT_SDK_ROOT:-/home/user/Doubao/chats/38459869272848130/qairt/qairt/2.50.0.260828}
NDK=${ANDROID_NDK:-/home/user/Doubao/chats/38459869272848130/toolchain/android-ndk-r27b}
CC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang
OUT=${1:-build-arm64}
mkdir -p "$OUT"
$CC -O2 -fPIE -pie -std=gnu11 \
  -I"$SDK/include/QNN" -I"$SDK/include/QNN/System" \
  qnn_runner.c -o "$OUT/qnn_runner" -ldl -llog -lm
"$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip" "$OUT/qnn_runner" || true
ls -l "$OUT/qnn_runner"
