#!/system/bin/sh
# KernelSU / Magisk installer hook
ui_print "- zlib-ng Oryon + zcache v1.2"
set_perm_recursive "$MODPATH" 0 0 0755 0644
for f in post-fs-data.sh service.sh action.sh uninstall.sh common.sh; do
  set_perm "$MODPATH/$f" 0 0 0755
done
ui_print "- whitelist: $MODPATH/zcache.conf (edit + reboot)"
ui_print "- note: disable zlib_ng_oryon, this module replaces it"
