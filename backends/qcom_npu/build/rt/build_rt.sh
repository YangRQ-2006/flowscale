#!/bin/sh
# Build cfss_rt: native JNI lib (EGL/GLES3, HardwareBuffer -> EGLImage blit) + CfssRt.jar + wrapper.
# Needs NDK r27b and the Android SDK build-tools (d8) / JDK 17.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
NDK=${ANDROID_NDK:-/home/user/Doubao/chats/38459869272848130/toolchain/android-ndk-r27b}
CC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang
STRIP=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip
SDK=${ANDROID_SDK_ROOT:-/home/user/Doubao/chats/38459869272848130/android-sdk}
BT=${BUILD_TOOLS:-$SDK/build-tools/35.0.0}
JAR_ANDROID=${ANDROID_JAR:-$SDK/platforms/android-35/android.jar}
JAVAC=${JAVAC:-$SDK/jdk-17.0.21.1+2/bin/javac}
JAR=${JAR:-$SDK/jdk-17.0.21.1+2/bin/jar}
OUT=${1:-$HERE/build-arm64}
mkdir -p "$OUT/classes"

$CC -O2 -std=gnu11 -fPIC -I"$HERE" cfss_rt_jni.c -shared -fPIC -o "$OUT/libcfss_rt.so" -lEGL -lGLESv3 -landroid -lnativewindow -llog -lm
$STRIP "$OUT/libcfss_rt.so" || true

"$JAVAC" -source 8 -target 8 -bootclasspath "$JAR_ANDROID" -classpath "$JAR_ANDROID" -d "$OUT/classes" CfssRt.java
"$BT/d8" --lib "$JAR_ANDROID" --output "$OUT" $(find "$OUT/classes" -name '*.class')
(cd "$OUT" && "$JAR" cf cfss_rt.jar classes.dex)

cat > "$OUT/cfss_rt" <<'WRAP'
#!/system/bin/sh
# cfss_rt -- FlowScale minimal real-time loop (VirtualDisplay -> HardwareBuffer -> EGLImage -> GL blit -> overlay)
HERE=$(cd "$(dirname "$0")" && pwd)
CLASSPATH="$HERE/cfss_rt.jar" exec app_process /system/bin CfssRt --lib "$HERE/libcfss_rt.so" "$@"
WRAP
chmod 755 "$OUT/cfss_rt"
ls -l "$OUT/cfss_rt" "$OUT/cfss_rt.jar" "$OUT/libcfss_rt.so"
