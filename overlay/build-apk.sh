#!/usr/bin/env bash
# Builds overlay/bloodframe-overlay.apk from source, without Gradle.
#
#   ./overlay/build-apk.sh --library /path/to/libbloodframe.so [--ndk DIR] [--sdk DIR] [--out DIR]
#
# Needs the Android NDK (r27+), an Android SDK with platforms/android-34 and build-tools 34, a JDK 17,
# cmake, ninja and zip. The NDK/SDK/JDK default to $ANDROID_NDK_HOME, $ANDROID_SDK_ROOT and
# $JAVA_HOME. --library is the libbloodframe.so built by build-android.sh (the app dlopen()s it).
#
# The APK is signed with a generated debug key unless --keystore is given; side-load it.
set -euo pipefail
cd -- "$(dirname -- "$0")"
src=$PWD
root=$(cd "$src/.." && pwd)
ndk=${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}
sdk=${ANDROID_SDK_ROOT:-${ANDROID_HOME:-}}
jdk=${JAVA_HOME:-}
library=
out=$src/out
keystore=
jobs=$(nproc)
while (($#)); do
    case $1 in
        --ndk) ndk=$2; shift 2 ;;
        --sdk) sdk=$2; shift 2 ;;
        --jdk) jdk=$2; shift 2 ;;
        --library) library=$2; shift 2 ;;
        --out) out=$2; shift 2 ;;
        --keystore) keystore=$2; shift 2 ;;
        --jobs|-j) jobs=$2; shift 2 ;;
        -h|--help) sed -n '2,14p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "Unknown argument: $1" >&2; exit 2 ;;
    esac
done
[[ -n $ndk && -f $ndk/build/cmake/android.toolchain.cmake ]] ||
    { echo "No NDK: pass --ndk or set ANDROID_NDK_HOME" >&2; exit 1; }
[[ -n $sdk && -f $sdk/platforms/android-34/android.jar ]] ||
    { echo "No Android SDK with platforms/android-34: pass --sdk or set ANDROID_SDK_ROOT" >&2; exit 1; }
[[ -n $jdk && -x $jdk/bin/javac ]] || { echo "No JDK 17: pass --jdk or set JAVA_HOME" >&2; exit 1; }
export JAVA_HOME=$jdk
export PATH=$jdk/bin:$PATH
[[ -n $library && -f $library ]] || { echo "No libbloodframe.so: pass --library" >&2; exit 1; }
build_tools=$(ls -d "$sdk"/build-tools/* | sort -V | tail -1)
android_jar=$sdk/platforms/android-34/android.jar
llvm=$ndk/toolchains/llvm/prebuilt/linux-x86_64

rm -rf "$out"
mkdir -p "$out"/native "$out"/jni "$out"/classes "$out"/dex "$out"/stage/lib/arm64-v8a \
    "$out"/assets "$out"/gen

# The pinned MAKO-FG manifest, kept in step with the library's downloader.
cp "$root/mako/release.json" "$out/assets/release.json"

# Native half: libbhoverlay.so, which dlopen()s the released libbloodframe.so.
"$jdk/bin/java" -version >/dev/null 2>&1
cmake=$(command -v cmake)
"$cmake" -S "$src/src/main/cpp" -B "$out/native" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$ndk/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-29 -DANDROID_STL=c++_shared \
    -DCMAKE_BUILD_TYPE=Release > "$out/cmake.log" 2>&1 ||
    { tail -40 "$out/cmake.log" >&2; exit 1; }
"$cmake" --build "$out/native" -j "$jobs" >> "$out/cmake.log" 2>&1 ||
    { grep -E "error|FAILED" "$out/cmake.log" | tail -40 >&2; exit 1; }

cp "$out/native/libbhoverlay.so" "$out/jni/"
cp "$library" "$out/jni/libbloodframe.so"
cp "$llvm/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so" "$out/jni/"
cp "$out/jni"/*.so "$out"/stage/lib/arm64-v8a/

# Resources: none. The manifest and the assets are the whole app.
"$build_tools/aapt2" link -o "$out/unsigned.apk" \
    --manifest "$src/AndroidManifest.xml" -I "$android_jar" \
    --min-sdk-version 29 --target-sdk-version 34 \
    -A "$out/assets" --auto-add-overlay

"$jdk/bin/javac" -nowarn -source 17 -target 17 -encoding UTF-8 \
    -classpath "$android_jar" -d "$out/classes" \
    $(find "$src/src/main/java" -name '*.java')
"$build_tools/d8" --release --min-api 29 --lib "$android_jar" --output "$out/dex" \
    $(find "$out/classes" -name '*.class')
cp "$out/dex/classes.dex" "$out/stage/"

cp "$out/unsigned.apk" "$out/unaligned.apk"
(cd "$out/stage" && zip -q -r "$out/unaligned.apk" classes.dex lib)
"$build_tools/zipalign" -f 4 "$out/unaligned.apk" "$out/aligned.apk"

if [[ -z $keystore ]]; then
    keystore=$out/debug.keystore
fi
if [[ ! -f $keystore ]]; then
    "$jdk/bin/keytool" -genkeypair -keystore "$keystore" -storepass android -keypass android \
        -alias androiddebugkey -dname "CN=Bloodframe Overlay, O=Bloodframe, C=US" \
        -keyalg RSA -keysize 2048 -validity 10000 >/dev/null 2>&1
fi
"$build_tools/apksigner" sign --ks "$keystore" --ks-pass pass:android --key-pass pass:android \
    --min-sdk-version 29 --v1-signing-enabled true --v2-signing-enabled true --v3-signing-enabled true \
    --out "$out/bloodframe-overlay.apk" "$out/aligned.apk"
"$build_tools/apksigner" verify "$out/bloodframe-overlay.apk"
echo "Built $out/bloodframe-overlay.apk"
"$build_tools/aapt2" dump badging "$out/bloodframe-overlay.apk" | head -5
