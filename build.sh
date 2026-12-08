#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
OUT="${OUT_DIR:-$ROOT/out}"
ZLIB_MODE="${ZLIB_MODE:-oryon}"
PROFDATA="${ZNG_PROFDATA_PATH:-}"
mkdir -p "$OUT"

find_ndk() {
  for v in "${ANDROID_NDK_HOME:-}" "${ANDROID_NDK_ROOT:-}" "${ANDROID_NDK_LATEST_HOME:-}"; do
    if [ -n "$v" ] && [ -d "$v/toolchains/llvm/prebuilt" ]; then
      echo "$v"
      return 0
    fi
  done
  for base in "${ANDROID_HOME:-}" "${ANDROID_SDK_ROOT:-}" "$HOME/Android/Sdk" "$HOME/android-ndk-r29"; do
    if [ -n "$base" ] && [ -d "$base/toolchains/llvm/prebuilt" ]; then
      echo "$base"
      return 0
    fi
    if [ -n "$base" ] && [ -d "$base/ndk" ]; then
      local cand
      cand=$(find "$base/ndk" -maxdepth 1 -mindepth 1 -type d | sort -Vr | head -n 1 || true)
      if [ -n "$cand" ] && [ -d "$cand/toolchains/llvm/prebuilt" ]; then
        echo "$cand"
        return 0
      fi
    fi
  done
  return 1
}

NDK="$(find_ndk)" || { echo "Android NDK not found; set ANDROID_NDK_HOME" >&2; exit 1; }
HOST_TAG=""
for t in linux-x86_64 darwin-arm64 darwin-x86_64; do
  if [ -d "$NDK/toolchains/llvm/prebuilt/$t/bin" ]; then
    HOST_TAG="$t"
    break
  fi
done
[ -n "$HOST_TAG" ] || { echo "NDK llvm prebuilt bin not found under $NDK" >&2; exit 1; }
NDK_BIN="$NDK/toolchains/llvm/prebuilt/$HOST_TAG/bin"
CC="$NDK_BIN/aarch64-linux-android28-clang"

# 1. merged zlib-ng + zcache
ZNG_ZCACHE_OUT="$OUT/zlib-ng-$ZLIB_MODE-zcache"
ZNG_PROFILE="$ZLIB_MODE" ZNG_PROFDATA_PATH="$PROFDATA" ENABLE_ZCACHE=1 OUT_DIR="$ZNG_ZCACHE_OUT" \
  "$ROOT/scripts/build_zlib_ng.sh"
cp -f "$ZNG_ZCACHE_OUT/libz.so" "$OUT/libz_zcache.so"
cp -f "$ZNG_ZCACHE_OUT/libz.unstripped.so" "$OUT/libz_zcache.unstripped.so"

# 2. plain zlib-ng for vendor
ZNG_VENDOR_OUT="$OUT/zlib-ng-$ZLIB_MODE"
ZNG_PROFILE="$ZLIB_MODE" ZNG_PROFDATA_PATH="$PROFDATA" ENABLE_ZCACHE=0 OUT_DIR="$ZNG_VENDOR_OUT" \
  "$ROOT/scripts/build_zlib_ng.sh"
cp -f "$ZNG_VENDOR_OUT/libz.so" "$OUT/libz_vendor.so"

# 3. zcheck
INC_FLAGS=("-I$ZNG_ZCACHE_OUT/include" "-I$ROOT/third_party" "-I$ROOT")
"$CC" -O2 -march=armv8-a -fPIE -pie -DNDEBUG -Wall -Wextra -Wno-unused-parameter \
  "${INC_FLAGS[@]}" \
  "$ROOT/zcheck.c" -Wl,-z,max-page-size=16384 -Wl,--gc-sections -ldl -o "$OUT/zcheck"
"$NDK_BIN/llvm-strip" --strip-unneeded "$OUT/zcheck"

# 4. test
"$CC" -O2 -march=armv8-a -fPIE -pie -DXXH_NAMESPACE=ZT_ \
  "${INC_FLAGS[@]}" \
  "$ROOT/zcache_test.c" "$ROOT/third_party/xxhash.c" -Wl,-z,max-page-size=16384 -ldl -o "$OUT/zcache_test"

# 5. package + verify
OUT_ZIP="${OUT_ZIP:-$OUT/zlib_ng_zcache_merged_${ZLIB_MODE}_ksu_v2.0.zip}"
python3 "$ROOT/scripts/package.py" "$OUT_ZIP" --zcache "$OUT/libz_zcache.so" --zcheck "$OUT/zcheck" --vendor "$OUT/libz_vendor.so"
python3 "$ROOT/scripts/verify_release.py" "$OUT_ZIP"
ls -lh "$OUT_ZIP" "$OUT/libz_zcache.so" "$OUT/libz_vendor.so" "$OUT/zcheck"
