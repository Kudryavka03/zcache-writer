#!/system/bin/sh
MODDIR=${0%/*}
. "$MODDIR/common.sh"
# boot reached the late_start stage: wait for boot_completed, then clear the failsafe counter
for i in $(seq 1 180); do
  [ "$(getprop sys.boot_completed)" = 1 ] && break
  sleep 2
done
if [ "$(getprop sys.boot_completed)" = 1 ]; then
  echo 0 > "$MODDIR/.bootcount"
  log "boot completed, failsafe counter reset"
fi
