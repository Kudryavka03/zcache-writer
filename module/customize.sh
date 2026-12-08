#!/system/bin/sh
# KernelSU / Magisk installer hook
ui_print "- zlib-ng Oryon + zcache v1.3"
set_perm_recursive "$MODPATH" 0 0 0755 0644
for f in post-fs-data.sh service.sh action.sh uninstall.sh common.sh zcheck; do
  [ -e "$MODPATH/$f" ] && set_perm "$MODPATH/$f" 0 0 0755
done

ZCHECK="$MODPATH/zcheck"
TMP_SYS="$MODPATH/.stock_sys.so"
TMP_VND="$MODPATH/.stock_vnd.so"
rm -f "$TMP_SYS" "$TMP_VND" "$MODPATH/libz_shim_stock.so"

CORE_MODE="prebuilt"
VENDOR_MODE="prebuilt"
STOCK_MD5=""
SYS_REF=""

if [ -f /system/lib64/libz.so ]; then
  if "$ZCHECK" copy-stock /system/lib64/libz.so "$TMP_SYS" 2>/dev/null; then
    STOCK_MD5=$(md5sum "$TMP_SYS" 2>/dev/null | awk '{print $1}')
    SYS_REF="$TMP_SYS"
    ui_print "- extracted stock system libz (md5=${STOCK_MD5:-unknown})"
  else
    ui_print "! could not extract stock system libz (will probe prebuilt standalone)"
  fi

  PROBE_OK=1
  if ! P_OUT=$("$ZCHECK" probe "$MODPATH/libz_plain.so" $SYS_REF 2>&1); then
    PROBE_OK=0
    ui_print "! prebuilt libz_plain.so probe failed: $P_OUT"
  elif ! S_OUT=$("$ZCHECK" probe "$MODPATH/libz_shim.so" $SYS_REF 2>&1); then
    PROBE_OK=0
    ui_print "! prebuilt libz_shim.so probe failed: $S_OUT"
  fi

  if [ "$PROBE_OK" = 1 ]; then
    CORE_MODE="prebuilt"
    ui_print "- prebuilt zlib-ng probe PASSED"
  else
    ui_print "! prebuilt zlib-ng incompatible -> falling back to system libz.so"
    if [ -n "$SYS_REF" ]; then
      if E_OUT=$("$ZCHECK" embed "$MODPATH/libz_shim.so" "$TMP_SYS" "$MODPATH/libz_shim_stock.so" 2>&1) \
         && F_OUT=$("$ZCHECK" probe "$MODPATH/libz_shim_stock.so" "$TMP_SYS" 2>&1); then
        mv -f "$MODPATH/libz_shim_stock.so" "$MODPATH/libz_shim.so"
        chmod 0644 "$MODPATH/libz_shim.so"
        CORE_MODE="stock"
        ui_print "- stock fallback core ready ($E_OUT)"
      else
        rm -f "$TMP_SYS" "$TMP_VND" "$MODPATH/libz_shim_stock.so"
        abort "! Stock libz fallback probe failed ($E_OUT $F_OUT); aborting to prevent bootloop"
      fi
    else
      CORE_MODE="stock_on_boot"
      ui_print "- will embed stock system libz on next boot before mounting"
    fi
  fi
fi

if [ "$CORE_MODE" = "prebuilt" ] && [ -f /vendor/lib64/libz.so ]; then
  VND_REF=""
  if "$ZCHECK" copy-stock /vendor/lib64/libz.so "$TMP_VND" 2>/dev/null; then
    VND_REF="$TMP_VND"
  fi
  if V_OUT=$("$ZCHECK" probe "$MODPATH/libz_vendor.so" $VND_REF 2>&1); then
    VENDOR_MODE="prebuilt"
    ui_print "- vendor zlib-ng probe PASSED"
  else
    VENDOR_MODE="stock"
    ui_print "! vendor zlib-ng incompatible -> keeping stock /vendor/lib64/libz.so ($V_OUT)"
  fi
else
  VENDOR_MODE="stock"
  [ -f /vendor/lib64/libz.so ] && ui_print "- vendor libz -> keeping stock"
fi

rm -f "$TMP_SYS" "$TMP_VND"
cat > "$MODPATH/core.state" <<EOF
CORE_MODE=$CORE_MODE
VENDOR_MODE=$VENDOR_MODE
STOCK_MD5=$STOCK_MD5
EOF
chmod 0644 "$MODPATH/core.state"

ui_print "- core=$CORE_MODE vendor=$VENDOR_MODE"
ui_print "- whitelist: $MODPATH/zcache.conf (edit + reboot)"
ui_print "- note: disable zlib_ng_oryon, this module replaces it"
