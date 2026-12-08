#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="$ROOT/zlib-ng"

PROFILE="${ZNG_PROFILE:-generic}"
ARCH_FLAGS="${ZNG_ARCH_FLAGS:-}"
PROFDATA="${ZNG_PROFDATA_PATH:-}"
ENABLE_ZCACHE="${ENABLE_ZCACHE:-0}"
OUT_DIR="${OUT_DIR:-$ROOT/out/zlib-ng}"
BUILD_SUFFIX=""
if [ "$ENABLE_ZCACHE" = "1" ]; then
  BUILD_SUFFIX="-zcache"
fi
BUILD_DIR="${BUILD_DIR:-$ROOT/out/build-zlib-ng-$PROFILE$BUILD_SUFFIX}"

find_ndk() {
  for v in "${ANDROID_NDK_HOME:-}" "${ANDROID_NDK_ROOT:-}" "${ANDROID_NDK_LATEST_HOME:-}"; do
    if [ -n "$v" ] && [ -f "$v/build/cmake/android.toolchain.cmake" ]; then
      echo "$v"
      return 0
    fi
  done
  for base in "${ANDROID_HOME:-}" "${ANDROID_SDK_ROOT:-}" "$HOME/Android/Sdk" "$HOME/android-ndk-r29"; do
    if [ -n "$base" ] && [ -f "$base/build/cmake/android.toolchain.cmake" ]; then
      echo "$base"
      return 0
    fi
    if [ -n "$base" ] && [ -d "$base/ndk" ]; then
      local cand
      cand=$(find "$base/ndk" -maxdepth 1 -mindepth 1 -type d | sort -Vr | head -n 1 || true)
      if [ -n "$cand" ] && [ -f "$cand/build/cmake/android.toolchain.cmake" ]; then
        echo "$cand"
        return 0
      fi
    fi
  done
  return 1
}

NDK="$(find_ndk)" || { echo "Android NDK not found; set ANDROID_NDK_HOME" >&2; exit 1; }

if [ -z "${ANDROID_API:-}" ]; then
  case "$PROFILE" in
    generic)
      ANDROID_API=28
      ;;
    mtk-armv9)
      ANDROID_API=31
      ;;
    mtk-9300)
      ANDROID_API=34
      ;;
    *)
      ANDROID_API=35
      ;;
  esac
fi

HOST_TAG=""
for t in linux-x86_64 darwin-arm64 darwin-x86_64; do
  if [ -d "$NDK/toolchains/llvm/prebuilt/$t/bin" ]; then
    HOST_TAG="$t"
    break
  fi
done
[ -n "$HOST_TAG" ] || { echo "NDK llvm prebuilt bin not found under $NDK" >&2; exit 1; }
NDK_BIN="$NDK/toolchains/llvm/prebuilt/$HOST_TAG/bin"

CMAKE_ARGS=(
  -G Ninja
  "-DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake"
  -DANDROID_ABI=arm64-v8a
  "-DANDROID_PLATFORM=android-$ANDROID_API"
  -DCMAKE_BUILD_TYPE=Release
  -DBUILD_SHARED_LIBS=ON
  -DZLIB_COMPAT=ON
  -DBUILD_TESTING=OFF
  -DWITH_GZFILEOP=ON
  -DWITH_OPTIM=ON
  -DWITH_ARMV8=ON
  -DWITH_NEON=ON
  -DWITH_CRC32_CHORBA=ON
)

case "$PROFILE" in
  generic)
    CMAKE_ARGS+=(
      -DWITH_NATIVE_INSTRUCTIONS=OFF
      -DWITH_RUNTIME_CPU_DETECTION=ON
      -DZNG_LTO=OFF
    )
    ;;
  oryon)
    CMAKE_ARGS+=(
      -DWITH_NATIVE_INSTRUCTIONS=ON
      "-DNATIVE_ARCH_OVERRIDE=-mcpu=oryon-1"
      -DZNG_LTO=ON
      "-DZNG_EXTRA_CFLAGS=-falign-functions=32;-falign-loops=16"
    )
    ;;
  oryon-sve)
    CMAKE_ARGS+=(
      -DWITH_NATIVE_INSTRUCTIONS=ON
      "-DNATIVE_ARCH_OVERRIDE=-march=armv9.2-a+aes+sha2+sha3 -mtune=oryon-1"
      -DZNG_LTO=ON
      "-DZNG_EXTRA_CFLAGS=-falign-functions=32;-falign-loops=16"
    )
    ;;
  mtk-9400)
    CMAKE_ARGS+=(
      -DWITH_NATIVE_INSTRUCTIONS=ON
      "-DNATIVE_ARCH_OVERRIDE=-march=armv9.2-a+aes+sha2+sha3+nosve+nosve2 -mtune=cortex-x925"
      -DZNG_LTO=ON
      "-DZNG_EXTRA_CFLAGS=-falign-functions=32;-falign-loops=16"
    )
    ;;
  mtk-9300)
    CMAKE_ARGS+=(
      -DWITH_NATIVE_INSTRUCTIONS=ON
      "-DNATIVE_ARCH_OVERRIDE=-march=armv9.2-a+aes+sha2+sha3+nosve+nosve2 -mtune=cortex-x4"
      -DZNG_LTO=ON
      "-DZNG_EXTRA_CFLAGS=-falign-functions=32;-falign-loops=16"
    )
    ;;
  mtk-armv9)
    CMAKE_ARGS+=(
      -DWITH_NATIVE_INSTRUCTIONS=ON
      "-DNATIVE_ARCH_OVERRIDE=-march=armv9-a+aes+sha2+nosve+nosve2 -mtune=cortex-x3"
      -DZNG_LTO=ON
      "-DZNG_EXTRA_CFLAGS=-falign-functions=32;-falign-loops=16"
    )
    ;;
  custom)
    [ -n "$ARCH_FLAGS" ] || { echo "ZNG_PROFILE=custom requires ZNG_ARCH_FLAGS" >&2; exit 1; }
    CMAKE_ARGS+=(
      -DWITH_NATIVE_INSTRUCTIONS=ON
      "-DNATIVE_ARCH_OVERRIDE=$ARCH_FLAGS"
      -DZNG_LTO=ON
      "-DZNG_EXTRA_CFLAGS=-falign-functions=32;-falign-loops=16"
    )
    ;;
  *)
    echo "Unknown ZNG_PROFILE: $PROFILE (expected generic|oryon|oryon-sve|mtk-9400|mtk-9300|mtk-armv9|custom)" >&2
    exit 1
    ;;
esac

if [ -n "$PROFDATA" ]; then
  CMAKE_ARGS+=(-DZNG_PGO_MODE=USE "-DZNG_PROFDATA_PATH=$PROFDATA")
fi

if [ "$ENABLE_ZCACHE" = "1" ]; then
  CMAKE_ARGS+=(-DZNG_ENABLE_ZCACHE=ON "-DZNG_ZCACHE_ROOT=$ROOT")
fi

rm -rf "$BUILD_DIR"
cmake -S "$SRC" -B "$BUILD_DIR" "${CMAKE_ARGS[@]}"
cmake --build "$BUILD_DIR" --target zlib-ng -j"$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)"

mkdir -p "$OUT_DIR/include"
cp -f "$BUILD_DIR/libz.so" "$OUT_DIR/libz.unstripped.so"
cp -f "$BUILD_DIR/libz.so" "$OUT_DIR/libz.so"
"$NDK_BIN/llvm-strip" --strip-unneeded "$OUT_DIR/libz.so"
cp -f "$BUILD_DIR/zlib.h" "$BUILD_DIR/zconf.h" "$BUILD_DIR/zlib_name_mangling.h" "$OUT_DIR/include/"

echo "Built zlib-ng ($PROFILE, android-$ANDROID_API) -> $OUT_DIR/libz.so ($(wc -c < "$OUT_DIR/libz.so") bytes)"
