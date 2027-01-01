#!/usr/bin/env bash
# Builds the unsigned, aligned Android app. Needs: Android SDK platform 36 and build tools 36,
# NDK r30, a JDK, SDL2 2.30.9 and TinyCC (arm64 shared libraries). See BUILDING.md.
set -euo pipefail
: "${SDK_PLATFORM:?folder holding android.jar}" "${BUILD_TOOLS:?}" "${NDK:?}" "${SDL2_DIR:?}" "${SDL2_LIB:?}" "${TCC_DIR:?}" "${TCC_LIB:?}"
ROOT=$(cd "$(dirname "$0")/.." && pwd); G=$ROOT/souledge/recomp; A=$G/android-byo
OUT=${OUT:-$ROOT/build}; rm -rf "$OUT/stage"; mkdir -p "$OUT/stage/obj" "$OUT/stage/classes" "$OUT/stage/dex" "$OUT/stage/lib/arm64-v8a"
CC=$(ls "$NDK"/toolchains/llvm/prebuilt/*/bin/clang | head -1); T=--target=aarch64-linux-android24
MAP=(); for p in "$ROOT=soul-edge" "$SDL2_DIR=SDL2" "$TCC_DIR=tinycc"; do MAP+=("-ffile-prefix-map=$p"); done
pids=()
for f in runtime/psx_{gpu,gte,mdec,overlay,runtime,audio,c352,m37710,memcard,sdl,launcher}.c runtime/khl/khl.c runtime/kh_game_folder.c runtime/ps1_lifter.c runtime/ps1_tcc.c src/main_android_byo.c; do
  "$CC" $T -O3 -g0 -fPIC -DPSX_USE_SDL "${MAP[@]}" -I"$G/runtime" -I"$G/runtime/khl" -I"$SDL2_DIR/include" -I"$TCC_DIR" -c "$G/$f" -o "$OUT/stage/obj/$(basename "$f" .c).o" & pids+=($!)
done
for p in "${pids[@]}"; do wait "$p"; done
L=$OUT/stage/lib/arm64-v8a; cp "$SDL2_LIB/libSDL2.so" "$TCC_LIB/libtcc.so" "$L/"
"$CC" $T -shared "$OUT"/stage/obj/*.o "$SDL2_LIB/SDL_android_main.o" -L"$L" -lSDL2 -ltcc -llog -lm -ldl -Wl,-soname,libmain.so -Wl,-z,max-page-size=16384 -Wl,-s '-Wl,-rpath,$ORIGIN' -o "$L/libmain.so"
find "$SDL2_DIR/android-project/app/src/main/java" "$A/java" -name '*.java' > "$OUT/stage/java.txt"
javac -nowarn -source 8 -target 8 -encoding UTF-8 -classpath "$SDK_PLATFORM/android.jar" -d "$OUT/stage/classes" @"$OUT/stage/java.txt"
jar cf "$OUT/stage/classes.jar" -C "$OUT/stage/classes" .
java -cp "$BUILD_TOOLS/lib/d8.jar" com.android.tools.r8.D8 --release --min-api 24 --lib "$SDK_PLATFORM/android.jar" --output "$OUT/stage/dex" "$OUT/stage/classes.jar"
"$BUILD_TOOLS/aapt2" compile --dir "$A/res" -o "$OUT/stage/res.zip"
"$BUILD_TOOLS/aapt2" link -o "$OUT/stage/app.apk" -I "$SDK_PLATFORM/android.jar" --manifest "$A/AndroidManifest.xml" --min-sdk-version 24 --target-sdk-version 34 "$OUT/stage/res.zip"
cp "$ROOT/tools/THIRD-PARTY-NOTICES-BYO.txt" "$OUT/stage/THIRD-PARTY-NOTICES.txt"
(cd "$OUT/stage/dex" && zip -qX ../app.apk classes.dex); (cd "$OUT/stage" && zip -qX app.apk THIRD-PARTY-NOTICES.txt && zip -qX0 app.apk lib/arm64-v8a/*.so)
"$BUILD_TOOLS/zipalign" -f -P 16 4 "$OUT/stage/app.apk" "$OUT/soul-edge-unsigned.apk"
"$BUILD_TOOLS/zipalign" -c -P 16 4 "$OUT/soul-edge-unsigned.apk" && echo "Built $OUT/soul-edge-unsigned.apk"
