#!/system/bin/sh
# FlowScale - cfss_tune (P4): A/B three modes of cfss_rt for <pkg> and recommend one.
#
#   cfss_tune.sh <pkg> [--seconds 8] [--modes off,lite,lite+smaa] [--write]
#
# Modes:
#   off        --sr off --aa off --overlay none
#   lite       --sr lite --sr-quality low --aa off --overlay none
#   lite+smaa  --sr lite --sr-quality low --aa smaa --overlay none     (needs r17 aa pass)
# Each run: stats file under data/log/tune_<pkg>_<mode>.txt, parses the summary line:
#   fps, draw_avg, sr_pass_avg, aa_pass_avg.
# Recommendation: highest mode whose fps >= 55 and sr/aa pass <= 3 / 1.5 ms; prefers
# lite+smaa when its fps is within 3 of lite and aa_pass <= 1.5ms.  --write stores
# data/profiles/<pkg>.json (merging into an existing probe skeleton when present).
SELF="$0"
case "$SELF" in */*) SELF_DIR="${SELF%/*}" ;; *) SELF_DIR="." ;; esac
CFSS_MODULE_DIR=$(cd "$SELF_DIR/.." 2>/dev/null && pwd)
[ -n "$CFSS_MODULE_DIR" ] || CFSS_MODULE_DIR=/data/adb/modules/cfss_universal
. "$CFSS_MODULE_DIR/common/core.sh"
cfss_ensure_dirs

PKG=""; SECS=8; MODES="off,lite,lite+smaa"; WRITE=0
while [ $# -gt 0 ]; do
    case "$1" in
        --seconds) SECS="$2"; shift ;;
        --modes) MODES="$2"; shift ;;
        --write) WRITE=1 ;;
        -*) echo "ERR=unknown option $1"; exit 2 ;;
        *) PKG="$1" ;;
    esac
    shift
done
case "$PKG" in ''|*[!A-Za-z0-9._]*|.*) echo "ERR=invalid package"; exit 2 ;; esac
case "$SECS" in ''|*[!0-9]*) echo "ERR=bad seconds"; exit 2 ;; esac

RT="$CFSS_MODULE_DIR/backends/qcom_npu/cfss_rt"
[ -x "$RT" ] || { echo "ERR=cfss_rt missing"; exit 1; }
if [ "$(dumpsys power 2>/dev/null | grep -c 'mWakefulness=Awake')" -eq 0 ]; then
    echo "ERR=screen is OFF (Doze); cfss_rt exits 3 -- wake the screen and rerun"; exit 3
fi

TUNE_DIR="/data/local/tmp/cfss_tune_$PKG"
mkdir -p "$TUNE_DIR" 2>/dev/null
RESULT="$TUNE_DIR/result.txt"
: > "$RESULT"
echo "tune $PKG seconds=$SECS modes=$MODES"

_run_mode() {
    _m="$1"
    _sf="$CFSS_LOG_DIR/tune_${PKG}_${_m}.txt"
    : > "$_sf" 2>/dev/null
    case "$_m" in
        off)       _a="--sr off --aa off" ;;
        lite)      _a="--sr lite --sr-quality low --aa off" ;;
        lite+smaa) _a="--sr lite --sr-quality low --aa smaa" ;;
        *) echo "  skip unknown mode $_m"; return 1 ;;
    esac
    # r16 compat: if --aa is unknown the binary just ignores it (args loop only matches known flags)
    timeout $((SECS + 12)) "$RT" --overlay none $_a --seconds "$SECS" --stats-every 60 \
        --stats-file "$_sf" > "$TUNE_DIR/run_${_m}.log" 2>&1
    _rc=$?
    _sum=$(grep -E 'summary:' "$_sf" 2>/dev/null | tail -1)
    [ -n "$_sum" ] || _sum=$(grep -E 'summary:' "$TUNE_DIR/run_${_m}.log" 2>/dev/null | tail -1)
    if [ -z "$_sum" ]; then
        echo "  $_m rc=$_rc NO_SUMMARY"
        echo "$_m rc=$_rc fps=0" >> "$RESULT"
        return 1
    fi
    _fps=$(echo "$_sum" | sed -n 's/.* fps=\([0-9.]*\).*/\1/p')
    _draw=$(echo "$_sum" | sed -n 's/.* draw_avg=\([0-9.]*\)ms.*/\1/p')
    _sr=$(echo "$_sum" | sed -n 's/.* sr_pass_avg=\([0-9.]*\)ms.*/\1/p')
    _aa=$(echo "$_sum" | sed -n 's/.* aa_pass_avg=\([0-9.]*\)ms.*/\1/p')
    [ -n "$_sr" ] || _sr=0
    [ -n "$_aa" ] || _aa=0
    echo "  $_m rc=$_rc fps=$_fps draw=$_draw sr=$_sr aa=$_aa"
    echo "$_m rc=$_rc fps=$_fps draw=$_draw sr=$_sr aa=$_aa" >> "$RESULT"
    return 0
}

OLDIFS="$IFS"; IFS=','
for m in $MODES; do
    IFS="$OLDIFS"
    [ -n "$m" ] && _run_mode "$m"
done
IFS="$OLDIFS"

# ---- recommend -------------------------------------------------------------
REC="off"
_fps_of() { sed -n "s/^$1 .* fps=\([0-9.]*\).*/\1/p" "$RESULT" | head -1; }
_aa_of()  { sed -n "s/^$1 .* aa=\([0-9.]*\).*/\1/p" "$RESULT" | head -1; }
_ok_fps() { awk -v f="${1:-0}" 'BEGIN{ exit !(f+0 >= 55) }'; }
_ok_lt()  { awk -v v="${1:-0}" -v lim="$2" 'BEGIN{ exit !(v+0 <= lim+0) }'; }
_f_off=$(_fps_of off); _f_lite=$(_fps_of lite); _f_smaa=$(_fps_of "lite+smaa"); _a_smaa=$(_aa_of "lite+smaa")
if [ -n "$_f_lite" ] && _ok_fps "$_f_lite"; then
    REC="lite"
    if [ -n "$_f_smaa" ] && _ok_fps "$_f_smaa" && _ok_lt "$_a_smaa" 1.5 && awk -v a="$_f_smaa" -v b="$_f_lite" 'BEGIN{ exit !(a+0 >= b+0-3) }'; then
        REC="lite+smaa"
    fi
fi
echo "REC=$REC fps_off=${_f_off:-0} fps_lite=${_f_lite:-0} fps_lite_smaa=${_f_smaa:-0} aa_pass_smaa=${_a_smaa:-0}"
echo "REC=$REC" >> "$RESULT"

if [ "$WRITE" = "1" ]; then
    PROF_DIR="$CFSS_MODULE_DIR/data/profiles"
    PROF="$PROF_DIR/$PKG.json"
    mkdir -p "$PROF_DIR"
    _aa="off"; case "$REC" in lite+smaa) _aa="smaa" ;; esac
    _sr="off";  case "$REC" in lite|lite+smaa) _sr="lite" ;; esac
    if [ -f "$PROF" ]; then
        sed -i -E "s|^([[:space:]]*\"aa\"[[:space:]]*:[[:space:]]*)\"[^\"]*\"|\1\"$_aa\"|; s|^([[:space:]]*\"sr\"[[:space:]]*:[[:space:]]*)\"[^\"]*\"|\1\"$_sr\"|; s|^([[:space:]]*\"tuned_at\"[[:space:]]*:[[:space:]]*)[0-9]+|\1$(date +%s)|" "$PROF"
        if ! grep -q '"tuned_at"' "$PROF" 2>/dev/null; then
            sed -i "s|^{\$|{\n  \"tuned_at\": $(date +%s),|" "$PROF" 2>/dev/null
        fi
    else
        cat > "$PROF" <<EOF
{
  "_comment": "Written by tools/cfss_tune.sh. 'source.engine' adapters only for single-player / Unity Mono / open-source engines (risk=high, disabled); online games must NOT have it.",
  "pkg": "$PKG",
  "name": "$(echo "$PKG" | tr '.' '_')",
  "sr": "$_sr",
  "sr_quality": "low",
  "aa": "$_aa",
  "aa_edge": 0.10,
  "tuned_at": $(date +%s)
}
EOF
    fi
    echo "WRITE=1 -> $PROF (sr=$_sr aa=$_aa)"
fi
echo "cfss_tune done"
