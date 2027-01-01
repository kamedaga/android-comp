#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
sdk=$(realpath "${ANDROID_HOME:?Set ANDROID_HOME to the Android SDK}")
tools="$sdk/build-tools/${ANDROID_BUILD_TOOLS:-36.0.0}"
api="$sdk/platforms/${ANDROID_PLATFORM:-android-36}/android.jar"
src="$PWD/tests/webview"
mkdir -p build/webview
cd build/webview
mkdir -p classes
java -m jdk.compiler/com.sun.tools.javac.Main -source 11 -target 11 -classpath "$api" -d classes "$src/Probe.java"
"$tools/d8" --lib "$api" --min-api 29 classes/org/capcomp/webprobe/*.class
"$tools/aapt2" link -I "$api" --manifest "$src/AndroidManifest.xml" --min-sdk-version 29 \
    --target-sdk-version 35 -o unsigned.apk
zip -q unsigned.apk classes.dex
"$tools/zipalign" -f 4 unsigned.apk aligned.apk
if [[ ! -f debug.jks ]]; then
    keytool -genkeypair -keystore debug.jks -storepass android -keypass android \
        -alias probe -dname CN=WebProbe -keyalg RSA -validity 1000
fi
"$tools/apksigner" sign --ks debug.jks --ks-pass pass:android --out probe.apk aligned.apk
