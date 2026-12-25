#!/system/bin/sh
# FlowScale doctor: one-shot health check
M=${0%/*}
case "$M" in */*) M=$(cd "$M/.." 2>/dev/null && pwd) ;; *) M=/data/adb/modules/cfss_universal ;; esac
[ -d "$M" ] || M=/data/adb/modules/cfss_universal
OUT=/data/adb/modules/cfss_universal/data/doctor_report.txt
mkdir -p "${OUT%/*}" 2>/dev/null

ok()   { echo "[ OK ] $*"; }
warn() { echo "[WARN] $*"; }
bad()  { echo "[FAIL] $*"; }

{
echo "=== FlowScale Doctor ==="
echo "time=$(date '+%Y-%m-%d %H:%M:%S')"
echo "device=$(getprop ro.product.model) soc=$(getprop ro.soc.model) android=$(getprop ro.build.version.release)"
echo "uid=$(id -u) ctx=$(cat /proc/self/attr/current 2>/dev/null)"
echo

echo "--- Root / module ---"
if [ "$(id -u)" = "0" ]; then ok "running as root"; else bad "not root (uid=$(id -u))"; fi
if [ -d /data/adb/ksu ] || [ "$(cut -d: -f3 /proc/self/attr/current 2>/dev/null)" = "ksu" ]; then ok "KernelSU detected"; elif [ -d /data/adb/magisk ]; then ok "Magisk detected"; else warn "unknown root manager"; fi
[ -f "$M/module.prop" ] && ok "module.prop present" || bad "module.prop missing"
grep -E '^(id|name|version|author)=' "$M/module.prop" 2>/dev/null | sed 's/^/       /'

echo
echo "--- Service / state ---"
if ps -A 2>/dev/null | grep -q '[c]fss_universal/service.sh'; then ok "background service running"; else warn "background service not running (re-root or run service.sh)"; fi
if [ -f "$M/data/disable" ]; then warn "module disabled marker present ($M/data/disable)"; else ok "module enabled"; fi
ls -la "$M/data/state" 2>/dev/null | sed 's/^/       /'

echo
echo "--- Plugins ---"
for d in "$M"/plugins/* "$M"/data/plugins/*; do
  [ -f "$d/plugin.conf" ] || continue
  pkg=$(sed -n 's/^PACKAGE=//p' "$d/plugin.conf" | head -1)
  typ=$(sed -n 's/^PLUGIN_TYPE=//p' "$d/plugin.conf" | head -1)
  en=$(sed -n 's/^PLUGIN_ENABLED=//p' "$d/plugin.conf" | head -1)
  echo "       $pkg type=${typ:-game} enabled=${en:-?} dir=$(basename "$d")"
done

echo
echo "--- Backend qcom_npu ---"
B="$M/backends/qcom_npu"
[ -x "$B/qnn_runner" ] && ok "qnn_runner present" || bad "qnn_runner missing"
[ -x "$B/cfss_offline" ] && ok "cfss_offline present" || warn "cfss_offline missing (offline pipeline test unavailable)"
[ -f "$B/models/sr_x2.bin" ] && ok "SR model present" || bad "SR model missing"
[ -f "$B/models/flow.bin" ] && ok "Flow model present" || warn "Flow model missing"
if sh "$B/backend.sh" probe com.miHoYo.Yuanshen >/dev/null 2>&1; then ok "NPU probe READY"; else bad "NPU probe failed (check runtime/QNN/HTP)"; fi
ls -la /data/local/tmp/cfss_qnn_state/*/*.pid 2>/dev/null | sed 's/^/       /' || true
ps -A 2>/dev/null | grep 'cfss_universal_qnn_runtime/qnn_runner start' | grep -v grep | sed 's/^/       /' | head -5

echo
echo "--- FastRPC / QNN runtime ---"
ls -la /dev/fastrpc-cdsp 2>/dev/null | sed 's/^/       /'
ls -la "$B/runtime/libQnnHtp.so" "$B/runtime/skel/hexagon-v81/libQnnHtpV81Skel.so" 2>/dev/null | sed 's/^/       /'
[ -f /data/local/tmp/cfss_universal_qnn_runtime/qnn_runner ] && ok "runtime cache staged at /data/local/tmp/cfss_universal_qnn_runtime" || warn "runtime cache not staged yet"

echo
echo "--- Game mode baseline ---"
cmd game list-modes com.miHoYo.Yuanshen 2>/dev/null | sed 's/^/       /' || true

echo
echo "--- Disk ---"
df -h /data 2>/dev/null | tail -1 | sed 's/^/       /'
} > "$OUT" 2>&1

cat "$OUT"
echo
echo "报告已保存: $OUT"
