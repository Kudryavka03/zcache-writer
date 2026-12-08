#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
OUT="${OUT_DIR:-$ROOT/out}"
ZLIB_MODE="${ZLIB_MODE:-generic}"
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
export LLVM_READELF="$NDK_BIN/llvm-readelf"

if [ "$ZLIB_MODE" = "prebuilt" ]; then
  CORE_LIB="$ROOT/prebuilt/libz_plain.so"
  VENDOR_LIB="$ROOT/prebuilt/libz_vendor.so"
  INC_DIR="$ROOT/include"
else
  ZNG_OUT="$OUT/zlib-ng-$ZLIB_MODE"
  ZNG_PROFILE="$ZLIB_MODE" OUT_DIR="$ZNG_OUT" "$ROOT/scripts/build_zlib_ng.sh"
  CORE_LIB="$ZNG_OUT/libz.so"
  VENDOR_LIB="$ZNG_OUT/libz.so"
  INC_DIR="$ZNG_OUT/include"
fi

# 1. core
cp -f "$CORE_LIB" "$OUT/libzcore.so"
python3 "$ROOT/scripts/patch_soname.py" "$OUT/libzcore.so" "libzcor"
cp -f "$VENDOR_LIB" "$OUT/libz_vendor.so"
cp -f "$CORE_LIB" "$OUT/libz_plain.so"

# 2. trampolines / map
python3 "$ROOT/scripts/gen_tramp.py" "$OUT/libzcore.so" "$ROOT"

# 3. shim
INC_FLAGS=("-I$INC_DIR" "-I$ROOT/third_party" "-I$ROOT")
"$CC" -O3 -march=armv8-a -fPIC -shared -fvisibility=hidden -fno-semantic-interposition \
  -DXXH_NAMESPACE=ZS_ -DNDEBUG -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare \
  "${INC_FLAGS[@]}" \
  "$ROOT/zshim.c" "$ROOT/third_party/xxhash.c" "$ROOT/tramp.S" \
  "-Wl,--version-script=$ROOT/libz.map" -Wl,-soname,libz.so -Wl,-z,max-page-size=16384 -Wl,-z,now \
  -Wl,--no-undefined -Wl,--gc-sections -Wl,--build-id=sha1 -ldl -o "$OUT/libz.so"
cp -f "$OUT/libz.so" "$OUT/libz.unstripped.so"
"$NDK_BIN/llvm-strip" --strip-unneeded "$OUT/libz.so"
python3 "$ROOT/scripts/embed.py" "$OUT/libz.so" "$OUT/libzcore.so" "$OUT/libz.so"

# 4. zcheck
"$CC" -O2 -march=armv8-a -fPIE -pie -DNDEBUG -Wall -Wextra -Wno-unused-parameter \
  "${INC_FLAGS[@]}" \
  "$ROOT/zcheck.c" -Wl,-z,max-page-size=16384 -Wl,--gc-sections -ldl -o "$OUT/zcheck"
"$NDK_BIN/llvm-strip" --strip-unneeded "$OUT/zcheck"

# 5. test
"$CC" -O2 -march=armv8-a -fPIE -pie -DXXH_NAMESPACE=ZT_ \
  "${INC_FLAGS[@]}" \
  "$ROOT/zcache_test.c" "$ROOT/third_party/xxhash.c" -Wl,-z,max-page-size=16384 -ldl -o "$OUT/zcache_test"

# 6. package zip
OUT_ZIP="${OUT_ZIP:-$OUT/zlib_ng_zcache_ksu_${ZLIB_MODE}_v1.4.zip}"
python3 "$ROOT/scripts/package.py" "$OUT_ZIP" --shim "$OUT/libz.so" --zcheck "$OUT/zcheck" --plain "$OUT/libz_plain.so" --vendor "$OUT/libz_vendor.so"
ls -lh "$OUT_ZIP" "$OUT/libz.so" "$OUT/zcheck"
