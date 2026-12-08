#!/system/bin/sh
# KernelSU / Magisk installer hook
ui_print "- zlib-ng Oryon + zcache v2.1-ramlru (single-lib, 256MiB RAM LRU)"
MODDIR="$MODPATH"
. "$MODPATH/common.sh"

set_perm_recursive "$MODPATH" 0 0 0755 0644
for f in post-fs-data.sh service.sh action.sh uninstall.sh common.sh zcheck; do
  [ -e "$MODPATH/$f" ] && set_perm "$MODPATH/$f" 0 0 0755
done

ZCHECK="$MODPATH/zcheck"

if [ -f /system/lib64/libz.so ]; then
  if P_OUT=$("$ZCHECK" probe "$MODPATH/libz_zcache.so" 2>&1); then
    ui_print "- merged libz_zcache.so probe PASSED"
  else
    abort "! libz_zcache.so probe failed ($P_OUT); aborting"
  fi
fi

if [ -f /vendor/lib64/libz.so ]; then
  if V_OUT=$("$ZCHECK" probe "$MODPATH/libz_vendor.so" 2>&1); then
    ui_print "- vendor zlib-ng probe PASSED"
  else
    abort "! libz_vendor.so probe failed ($V_OUT); aborting"
  fi
fi

set_desc "$MODPATH" "[待重启生效] zlib-ng Oryon + zcache 单库纯内存 LRU 版（256MiB 上限，无后台线程/无临时文件）"
ui_print "- config: $MODPATH/zcache.conf (edit + reboot)"
ui_print "- note: disable zlib_ng_oryon, this module replaces it"
