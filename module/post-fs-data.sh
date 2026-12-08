#!/system/bin/sh
MODDIR=${0%/*}
. "$MODDIR/common.sh"
: > "$LOG"

PREBUILT_OK=1
VENDOR_PREBUILT_OK=1
STOCK_SHIM_OK=0
STOCK_MD5=""
[ -f "$MODDIR/core.state" ] && . "$MODDIR/core.state"

[ ! -f "$MODDIR/libz_shim_prebuilt.so" ] && [ -f "$MODDIR/libz_shim.so" ] && mv -f "$MODDIR/libz_shim.so" "$MODDIR/libz_shim_prebuilt.so"

REQ_CORE=$(conf_get "$MODDIR/zcache.conf" core auto)
case "$REQ_CORE" in
  auto|prebuilt|stock) ;;
  *) REQ_CORE="auto" ;;
esac

CORE_FALLBACK=0
if [ "$REQ_CORE" = "stock" ]; then
  ACTIVE_CORE="stock"
  ACTIVE_VENDOR="stock"
elif [ "$REQ_CORE" = "prebuilt" ]; then
  ACTIVE_CORE="prebuilt"
  [ "$VENDOR_PREBUILT_OK" = 1 ] && ACTIVE_VENDOR="prebuilt" || ACTIVE_VENDOR="stock"
else
  if [ "$PREBUILT_OK" = 1 ]; then
    ACTIVE_CORE="prebuilt"
    [ "$VENDOR_PREBUILT_OK" = 1 ] && ACTIVE_VENDOR="prebuilt" || ACTIVE_VENDOR="stock"
  else
    ACTIVE_CORE="stock"
    ACTIVE_VENDOR="stock"
    CORE_FALLBACK=1
  fi
fi

# ---- failsafe: two boots in a row that never reached boot_completed -> safe fallback
CNT=$(cat "$MODDIR/.bootcount" 2>/dev/null)
case "$CNT" in ''|*[!0-9]*) CNT=0 ;; esac
CNT=$((CNT + 1))
echo "$CNT" > "$MODDIR/.bootcount"
SAFE=0
[ "$CNT" -ge 3 ] && SAFE=1
[ -f "$MODDIR/safe_mode" ] && SAFE=1
log "bootcount=$CNT safe=$SAFE req_core=$REQ_CORE active_core=$ACTIVE_CORE active_vendor=$ACTIVE_VENDOR fallback=$CORE_FALLBACK"

SYS_STATE="fallback"
FINAL_CORE="系统原生 libz"
VND_LABEL="无"

# ---- /system/lib64/libz.so : zcache shim (+ embedded core + whitelist)
if [ -f /system/lib64/libz.so ]; then
  if [ "$ACTIVE_CORE" = "stock" ] && [ "$SAFE" = 0 ]; then
    CUR_MD5=$(md5sum /system/lib64/libz.so 2>/dev/null | awk '{print $1}')
    if [ ! -f "$MODDIR/libz_shim_stock.so" ] || [ "$STOCK_SHIM_OK" != 1 ] || [ "$CUR_MD5" != "$STOCK_MD5" ]; then
      if [ -x "$MODDIR/zcheck" ] \
         && "$MODDIR/zcheck" embed "$MODDIR/libz_shim_prebuilt.so" /system/lib64/libz.so "$MODDIR/libz_shim_stock.new" >> "$LOG" 2>&1 \
         && "$MODDIR/zcheck" probe "$MODDIR/libz_shim_stock.new" /system/lib64/libz.so >> "$LOG" 2>&1; then
        mv -f "$MODDIR/libz_shim_stock.new" "$MODDIR/libz_shim_stock.so"
        chmod 0644 "$MODDIR/libz_shim_stock.so"
        STOCK_SHIM_OK=1
        STOCK_MD5="$CUR_MD5"
        cat > "$MODDIR/core.state" <<EOF
PREBUILT_OK=$PREBUILT_OK
VENDOR_PREBUILT_OK=$VENDOR_PREBUILT_OK
STOCK_SHIM_OK=$STOCK_SHIM_OK
STOCK_MD5=$STOCK_MD5
EOF
        chmod 0644 "$MODDIR/core.state"
        log "refreshed stock system core (md5=$STOCK_MD5)"
      else
        rm -f "$MODDIR/libz_shim_stock.new"
        log "stock re-embed/probe FAILED -> forcing safe mode"
        SAFE=1
      fi
    fi
  fi

  SHIM_SRC="$MODDIR/libz_shim_prebuilt.so"
  [ "$ACTIVE_CORE" = "stock" ] && SHIM_SRC="$MODDIR/libz_shim_stock.so"

  if [ "$SAFE" = 0 ] && [ -f "$SHIM_SRC" ] && assemble "$SHIM_SRC" "$MODDIR/zcache.conf" "$MODDIR/libz_system.so" \
     && bind_file "$MODDIR/libz_system.so" /system/lib64/libz.so u:object_r:system_lib_file:s0; then
    SYS_STATE="cache"
    log "system libz -> zcache shim (req=$REQ_CORE active=$ACTIVE_CORE)"
  else
    SYS_STATE="fallback"
    if [ "$ACTIVE_CORE" = "prebuilt" ] && [ "$PREBUILT_OK" = 1 ] \
       && bind_file "$MODDIR/libz_plain.so" /system/lib64/libz.so u:object_r:system_lib_file:s0; then
      FINAL_CORE="自带 zlib-ng"
      log "system libz -> plain zlib-ng (safe fallback)"
    else
      FINAL_CORE="系统原生 libz"
      log "system libz -> stock untouched (safe fallback)"
    fi
  fi
fi

# ---- /vendor/lib64/libz.so : plain zlib-ng (only when enabled & compatible)
if [ -f /vendor/lib64/libz.so ]; then
  if [ "$ACTIVE_VENDOR" = "prebuilt" ] \
     && bind_file "$MODDIR/libz_vendor.so" /vendor/lib64/libz.so u:object_r:same_process_hal_file:s0; then
    VND_LABEL="自带 zlib-ng"
    log "vendor libz -> plain zlib-ng"
  else
    VND_LABEL="系统原生"
    log "vendor libz -> stock untouched (mode=$ACTIVE_VENDOR)"
  fi
fi

if [ "$SYS_STATE" = "cache" ]; then
  if [ "$ACTIVE_CORE" = "prebuilt" ]; then
    CORE_LABEL="自带 zlib-ng"
    STATUS_TAG="缓存运行中"
  else
    CORE_LABEL="系统原生 libz"
    if [ "$CORE_FALLBACK" = 1 ]; then
      STATUS_TAG="缓存运行中·已自动回退系统核心"
    else
      STATUS_TAG="缓存运行中·手动指定系统核心"
    fi
  fi
  DESC="[$STATUS_TAG] 当前zlib: $CORE_LABEL | vendor: $VND_LABEL | core=$REQ_CORE"
else
  DESC="[已回退·无缓存(安全模式)] 当前zlib: $FINAL_CORE | vendor: $VND_LABEL | core=$REQ_CORE"
fi
set_desc "$MODDIR" "$DESC"
