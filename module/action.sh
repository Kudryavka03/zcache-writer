#!/system/bin/sh
MODDIR=${0%/*}
echo "=== zlib_ng_zcache status ==="
grep '^description=' "$MODDIR/module.prop" 2>/dev/null
echo
cat "$MODDIR/boot.log" 2>/dev/null
echo
if [ -f "$MODDIR/core.state" ]; then
  echo "--- core state"
  cat "$MODDIR/core.state"
  echo
fi
echo "--- mounts"
grep 'libz' /proc/1/mountinfo | awk '{print $4, "->", $5}'
echo
echo "--- whitelist (edit $MODDIR/zcache.conf, then reboot)"
grep -v '^#' "$MODDIR/zcache.conf" | grep -v '^$'
echo
for pkg in $(grep -v '^#' "$MODDIR/zcache.conf" | grep -v '=' | grep -v '^$' | cut -d: -f1); do
  pid=$(pidof "$pkg" | awk '{print $1}')
  echo "--- $pkg (pid ${pid:-not running})"
  if [ -n "$pid" ]; then
    grep -q 'libz.so' /proc/$pid/maps && echo "libz mapped: $(grep 'libz.so' /proc/$pid/maps | awk '{print $6}' | sort -u | tr '\n' ' ')"
    for t in /proc/$pid/task/*; do [ "$(cat $t/comm 2>/dev/null)" = zcache-writer ] && echo "writer thread: $(basename $t)"; done
  fi
  cat "/data/user/0/$pkg/zlib_ng_zcache_stats.log" 2>/dev/null || echo "(no zlib_ng_zcache_stats.log yet)"
done
