#!/system/bin/sh
MODDIR=${0%/*}
. "$MODDIR/common.sh"
: > "$LOG"

# ---- failsafe: two boots in a row that never reached boot_completed -> plain zlib-ng only
CNT=$(cat "$MODDIR/.bootcount" 2>/dev/null)
case "$CNT" in ''|*[!0-9]*) CNT=0 ;; esac
CNT=$((CNT + 1))
echo "$CNT" > "$MODDIR/.bootcount"
SAFE=0
[ "$CNT" -ge 3 ] && SAFE=1
[ -f "$MODDIR/safe_mode" ] && SAFE=1
log "bootcount=$CNT safe=$SAFE"

# ---- /system/lib64/libz.so : zcache shim (+ embedded zlib-ng core + whitelist)
if [ -f /system/lib64/libz.so ]; then
  if [ "$SAFE" = 0 ] && assemble "$MODDIR/libz_shim.so" "$MODDIR/zcache.conf" "$MODDIR/libz_system.so"; then
    bind_file "$MODDIR/libz_system.so" /system/lib64/libz.so u:object_r:system_lib_file:s0 \
      && log "system libz -> zcache shim" || log "bind shim FAILED"
  else
    bind_file "$MODDIR/libz_plain.so" /system/lib64/libz.so u:object_r:system_lib_file:s0 \
      && log "system libz -> plain zlib-ng (safe mode)" || log "bind plain FAILED"
  fi
fi

# ---- /vendor/lib64/libz.so : plain zlib-ng (same as zlib_ng_oryon v2.5)
if [ -f /vendor/lib64/libz.so ]; then
  bind_file "$MODDIR/libz_vendor.so" /vendor/lib64/libz.so u:object_r:same_process_hal_file:s0 \
    && log "vendor libz -> plain zlib-ng" || log "bind vendor FAILED"
fi
