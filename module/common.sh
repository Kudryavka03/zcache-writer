#!/system/bin/sh
# zlib_ng_zcache common helpers (sourced)
MODDIR=${MODDIR:-${0%/*}}
LOG="$MODDIR/boot.log"

log() { echo "[$(date '+%m-%d %H:%M:%S')] $*" >> "$LOG"; }

# assemble <base shim+core> <config> <out>: append config + ASCII trailer
assemble() {
  _b="$1"; _c="$2"; _o="$3"
  _off=$(wc -c < "$_b" | tr -d ' ')
  _len=$(wc -c < "$_c" | tr -d ' ')
  cat "$_b" "$_c" > "$_o.tmp" || return 1
  printf 'ZSHIMCONF:%010d:%010d\n' "$_off" "$_len" >> "$_o.tmp" || return 1
  mv -f "$_o.tmp" "$_o"
}

bind_file() { # <src> <dst> <selinux context>
  chown 0:0 "$1"; chmod 0644 "$1"; chcon "$3" "$1"
  mount -o bind,ro "$1" "$2"
}
