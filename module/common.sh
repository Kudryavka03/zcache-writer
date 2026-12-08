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

# conf_get <conf_file> <key> <default>
conf_get() {
  _f="$1"; _k="$2"; _val="$3"
  [ -f "$_f" ] || { printf '%s\n' "$_val"; return 0; }
  while IFS= read -r _line || [ -n "$_line" ]; do
    _line=$(printf '%s' "$_line" | tr -d '\r' | sed 's/^[[:space:]]*//')
    case "$_line" in ''|'#'*) continue ;; esac
    case "$_line" in
      *=*)
        _lk=$(printf '%s' "${_line%%=*}" | tr -d ' \t')
        if [ "$_lk" = "$_k" ]; then
          _lv=$(printf '%s' "${_line#*=}" | sed 's/^[[:space:]]*//;s/[[:space:]]*$//')
          [ -n "$_lv" ] && _val="$_lv"
        fi
        ;;
    esac
  done < "$_f"
  printf '%s\n' "$_val"
}

# set_desc <moddir> <text>
set_desc() {
  _p="$1/module.prop"
  [ -f "$_p" ] || return 0
  grep -v '^description=' "$_p" > "$_p.tmp" 2>/dev/null || : > "$_p.tmp"
  printf 'description=%s\n' "$2" >> "$_p.tmp"
  mv -f "$_p.tmp" "$_p"
  chmod 0644 "$_p"
}
