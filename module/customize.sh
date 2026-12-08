#!/system/bin/sh
# KernelSU / Magisk installer hook
ui_print "- zlib-ng Oryon + zcache v1.8"
MODDIR="$MODPATH"
. "$MODPATH/common.sh"

set_perm_recursive "$MODPATH" 0 0 0755 0644
for f in post-fs-data.sh service.sh action.sh uninstall.sh common.sh zcheck; do
  [ -e "$MODPATH/$f" ] && set_perm "$MODPATH/$f" 0 0 0755
done

if [ -f "$MODPATH/libz_shim.so" ]; then
  mv -f "$MODPATH/libz_shim.so" "$MODPATH/libz_shim_prebuilt.so"
  chmod 0644 "$MODPATH/libz_shim_prebuilt.so"
fi

ZCHECK="$MODPATH/zcheck"
TMP_SYS="$MODPATH/.stock_sys.so"
TMP_VND="$MODPATH/.stock_vnd.so"
rm -f "$TMP_SYS" "$TMP_VND" "$MODPATH/libz_shim_stock.so"

PREBUILT_OK=1
VENDOR_PREBUILT_OK=1
STOCK_SHIM_OK=0
STOCK_MD5=""
SYS_REF=""

if [ -f /system/lib64/libz.so ]; then
  if "$ZCHECK" copy-stock /system/lib64/libz.so "$TMP_SYS" 2>/dev/null; then
    STOCK_MD5=$(md5sum "$TMP_SYS" 2>/dev/null | awk '{print $1}')
    SYS_REF="$TMP_SYS"
    ui_print "- extracted stock system libz (md5=${STOCK_MD5:-unknown})"
    if E_OUT=$("$ZCHECK" embed "$MODPATH/libz_shim_prebuilt.so" "$TMP_SYS" "$MODPATH/libz_shim_stock.so" 2>&1) \
       && F_OUT=$("$ZCHECK" probe "$MODPATH/libz_shim_stock.so" "$TMP_SYS" 2>&1); then
      chmod 0644 "$MODPATH/libz_shim_stock.so"
      STOCK_SHIM_OK=1
      ui_print "- stock system libz SONAME patched & verified (libz_shim_stock.so ready)"
    else
      rm -f "$MODPATH/libz_shim_stock.so"
      STOCK_SHIM_OK=0
      ui_print "! stock system libz embed/probe failed: $E_OUT $F_OUT"
    fi
  else
    ui_print "! could not extract stock system libz (will probe prebuilt standalone)"
  fi

  if ! P_OUT=$("$ZCHECK" probe "$MODPATH/libz_plain.so" $SYS_REF 2>&1); then
    PREBUILT_OK=0
    ui_print "! prebuilt libz_plain.so probe failed: $P_OUT"
  elif ! S_OUT=$("$ZCHECK" probe "$MODPATH/libz_shim_prebuilt.so" $SYS_REF 2>&1); then
    PREBUILT_OK=0
    ui_print "! prebuilt libz_shim_prebuilt.so probe failed: $S_OUT"
  else
    PREBUILT_OK=1
    ui_print "- prebuilt zlib-ng probe PASSED"
  fi

  if [ "$PREBUILT_OK" = 0 ] && [ "$STOCK_SHIM_OK" = 0 ] && [ -n "$SYS_REF" ]; then
    rm -f "$TMP_SYS" "$TMP_VND"
    abort "! Both prebuilt zlib-ng and stock libz fallback failed; aborting to prevent bootloop"
  fi
fi

if [ -f /vendor/lib64/libz.so ]; then
  VND_REF=""
  if "$ZCHECK" copy-stock /vendor/lib64/libz.so "$TMP_VND" 2>/dev/null; then
    VND_REF="$TMP_VND"
  fi
  if V_OUT=$("$ZCHECK" probe "$MODPATH/libz_vendor.so" $VND_REF 2>&1); then
    VENDOR_PREBUILT_OK=1
    ui_print "- vendor zlib-ng probe PASSED"
  else
    VENDOR_PREBUILT_OK=0
    ui_print "! vendor zlib-ng incompatible -> will keep stock /vendor/lib64/libz.so ($V_OUT)"
  fi
else
  VENDOR_PREBUILT_OK=0
fi

rm -f "$TMP_SYS" "$TMP_VND"
cat > "$MODPATH/core.state" <<EOF
PREBUILT_OK=$PREBUILT_OK
VENDOR_PREBUILT_OK=$VENDOR_PREBUILT_OK
STOCK_SHIM_OK=$STOCK_SHIM_OK
STOCK_MD5=$STOCK_MD5
EOF
chmod 0644 "$MODPATH/core.state"

if [ "$PREBUILT_OK" = 1 ] && [ "$STOCK_SHIM_OK" = 1 ]; then
  set_desc "$MODPATH" "[待重启生效] 自带 zlib-ng 可用，系统原生 libz 已同步备妥（可在 zcache.conf 用 core= 切换）"
elif [ "$PREBUILT_OK" = 1 ]; then
  set_desc "$MODPATH" "[待重启生效] 自带 zlib-ng 可用（系统原生核心将在需要时于开机准备）"
else
  set_desc "$MODPATH" "[待重启生效·将自动回退] 自带 zlib-ng 不兼容，已准备系统原生 libz 核心"
fi

ui_print "- state: prebuilt_ok=$PREBUILT_OK vendor_ok=$VENDOR_PREBUILT_OK stock_shim_ok=$STOCK_SHIM_OK"
ui_print "- config: $MODPATH/zcache.conf (core=auto|prebuilt|stock, edit + reboot)"
ui_print "- note: disable zlib_ng_oryon, this module replaces it"
