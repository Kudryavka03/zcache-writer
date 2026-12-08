#!/system/bin/sh
MODDIR=${0%/*}
. "$MODDIR/common.sh"
: > "$LOG"

CORE_MODE="prebuilt"
VENDOR_MODE="prebuilt"
STOCK_MD5=""
[ -f "$MODDIR/core.state" ] && . "$MODDIR/core.state"

# ---- failsafe: two boots in a row that never reached boot_completed -> safe fallback
CNT=$(cat "$MODDIR/.bootcount" 2>/dev/null)
case "$CNT" in ''|*[!0-9]*) CNT=0 ;; esac
CNT=$((CNT + 1))
echo "$CNT" > "$MODDIR/.bootcount"
SAFE=0
[ "$CNT" -ge 3 ] && SAFE=1
[ -f "$MODDIR/safe_mode" ] && SAFE=1
log "bootcount=$CNT safe=$SAFE core_mode=$CORE_MODE vendor_mode=$VENDOR_MODE"

# ---- /system/lib64/libz.so : zcache shim (+ embedded core + whitelist)
if [ -f /system/lib64/libz.so ]; then
  if [ "$CORE_MODE" = "stock_on_boot" ] || [ "$CORE_MODE" = "stock" ]; then
    CUR_MD5=$(md5sum /system/lib64/libz.so 2>/dev/null | awk '{print $1}')
    if [ "$CORE_MODE" = "stock_on_boot" ] || [ "$CUR_MD5" != "$STOCK_MD5" ]; then
      if [ -x "$MODDIR/zcheck" ] \
         && "$MODDIR/zcheck" embed "$MODDIR/libz_shim.so" /system/lib64/libz.so "$MODDIR/libz_shim_stock.so" >> "$LOG" 2>&1 \
         && "$MODDIR/zcheck" probe "$MODDIR/libz_shim_stock.so" /system/lib64/libz.so >> "$LOG" 2>&1; then
        mv -f "$MODDIR/libz_shim_stock.so" "$MODDIR/libz_shim.so"
        chmod 0644 "$MODDIR/libz_shim.so"
        CORE_MODE="stock"
        STOCK_MD5="$CUR_MD5"
        cat > "$MODDIR/core.state" <<EOF
CORE_MODE=$CORE_MODE
VENDOR_MODE=$VENDOR_MODE
STOCK_MD5=$STOCK_MD5
EOF
        chmod 0644 "$MODDIR/core.state"
        log "refreshed stock system core (md5=$STOCK_MD5)"
      else
        rm -f "$MODDIR/libz_shim_stock.so"
        log "stock re-embed/probe FAILED -> forcing safe mode"
        SAFE=1
      fi
    fi
  fi

  if [ "$SAFE" = 0 ] && assemble "$MODDIR/libz_shim.so" "$MODDIR/zcache.conf" "$MODDIR/libz_system.so"; then
    bind_file "$MODDIR/libz_system.so" /system/lib64/libz.so u:object_r:system_lib_file:s0 \
      && log "system libz -> zcache shim (core=$CORE_MODE)" || log "bind shim FAILED"
  else
    if [ "$CORE_MODE" = "prebuilt" ]; then
      bind_file "$MODDIR/libz_plain.so" /system/lib64/libz.so u:object_r:system_lib_file:s0 \
        && log "system libz -> plain zlib-ng (safe mode)" || log "bind plain FAILED"
    else
      log "system libz -> stock untouched (safe mode, core=$CORE_MODE)"
    fi
  fi
fi

# ---- /vendor/lib64/libz.so : plain zlib-ng (only when compatible)
if [ -f /vendor/lib64/libz.so ]; then
  if [ "$VENDOR_MODE" = "prebuilt" ]; then
    bind_file "$MODDIR/libz_vendor.so" /vendor/lib64/libz.so u:object_r:same_process_hal_file:s0 \
      && log "vendor libz -> plain zlib-ng" || log "bind vendor FAILED"
  else
    log "vendor libz -> stock untouched (mode=$VENDOR_MODE)"
  fi
fi
