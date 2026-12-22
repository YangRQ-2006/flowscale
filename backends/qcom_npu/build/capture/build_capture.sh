#!/bin/sh
# Build CfssCapture (app_process dex jar) on a machine with Android SDK build-tools.
# Needs: javac (JDK 17), d8, android.jar (platform 34+)
set -e
SDK=${ANDROID_SDK_ROOT:-${ANDROID_HOME:-/opt/android-sdk}}
BT=${BUILD_TOOLS:-$SDK/build-tools/35.0.0}
ANDROID_JAR=${ANDROID_JAR:-$SDK/platforms/android-35/android.jar}
OUT=${1:-build-arm64}
mkdir -p "$OUT/classes"
javac -source 8 -target 8 -bootclasspath "$ANDROID_JAR" -classpath "$ANDROID_JAR" \
  -d "$OUT/classes" CfssCapture.java
"$BT/d8" --lib "$ANDROID_JAR" --output "$OUT" $(find "$OUT/classes" -name '*.class')
# d8 outputs classes.dex; wrap into a jar for app_process CLASSPATH
(cd "$OUT" && jar cf cfss_capture.jar classes.dex)
ls -l "$OUT/cfss_capture.jar"
