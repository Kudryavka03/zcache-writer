#!/system/bin/sh
MODDIR=${0%/*}
. "$MODDIR/common.sh"
: > "$LOG"

# ---- failsafe: two boots in a row that never reached boot_completed -> safe mode
CNT=$(cat "$MODDIR/.bootcount" 2>/dev/null)
case "$CNT" in ''|*[!0-9]*) CNT=0 ;; esac
CNT=$((CNT + 1))
echo "$CNT" > "$MODDIR/.bootcount"
SAFE=0
[ "$CNT" -ge 3 ] && SAFE=1
[ -f "$MODDIR/safe_mode" ] && SAFE=1
log "bootcount=$CNT safe=$SAFE"

SYS_OK=0
VND_LABEL="未挂载"

if [ "$SAFE" = 0 ]; then
  if [ -f /system/lib64/libz.so ] && [ -f "$MODDIR/libz_zcache.so" ] \
     && assemble "$MODDIR/libz_zcache.so" "$MODDIR/zcache.conf" "$MODDIR/libz_system.so" \
     && bind_file "$MODDIR/libz_system.so" /system/lib64/libz.so u:object_r:system_lib_file:s0; then
    SYS_OK=1
    log "system libz -> merged libz_zcache.so + zcache.conf"
  else
    log "system libz -> mount failed"
  fi

  if [ -f /vendor/lib64/libz.so ] && [ -f "$MODDIR/libz_vendor.so" ] \
     && bind_file "$MODDIR/libz_vendor.so" /vendor/lib64/libz.so u:object_r:same_process_hal_file:s0; then
    VND_LABEL="自带 zlib-ng"
    log "vendor libz -> libz_vendor.so"
  fi
else
  log "safe mode active -> skipping bind-mounts"
fi

if [ "$SYS_OK" = 1 ]; then
  set_desc "$MODDIR" "[运行中] zlib-ng Oryon + zcache 单库纯内存 LRU 版 | vendor: $VND_LABEL"
elif [ "$SAFE" = 1 ]; then
  set_desc "$MODDIR" "[安全模式·未挂载] zlib-ng Oryon + zcache 单库纯内存 LRU 版"
else
  set_desc "$MODDIR" "[挂载失败] zlib-ng Oryon + zcache 单库纯内存 LRU 版"
fi
