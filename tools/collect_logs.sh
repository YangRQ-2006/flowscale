#!/system/bin/sh
# FlowScale 日志采集：一键打包设备环境 + 模块状态 + 后端日志，供 GitHub issue / PR 分析
# 用法: collect_logs.sh [输出目录] [--with-screenshot]
# 输出: /sdcard/Download/cfss_universal/logs/cfss_logs_<时间>.tar.gz（设备无 tar 时为目录）
SELF="$0"
case "$SELF" in
    */*) SELF_DIR="${SELF%/*}" ;;
    *) SELF_DIR="." ;;
esac
CFSS_MODULE_DIR=$(cd "$SELF_DIR/.." 2>/dev/null && pwd)
[ -n "$CFSS_MODULE_DIR" ] || CFSS_MODULE_DIR=/data/adb/modules/cfss_universal
. "$CFSS_MODULE_DIR/common/core.sh"

OUTBASE="${1:-/sdcard/Download/cfss_universal/logs}"
WITH_SHOT=0
[ "${2:-}" = "--with-screenshot" ] && WITH_SHOT=1
TS=$(date '+%Y%m%d-%H%M%S')
D="$OUTBASE/cfss_logs_$TS"
mkdir -p "$D" "$D/plugins" "$D/dumps" "$D/backends" 2>/dev/null

# 1) 元数据 / 设备 / ROM
{
  echo "=== meta ==="
  echo "collected_at=$TS"
  echo "module_version=$(sed -n 's/^version=//p' "$CFSS_MODULE_DIR/module.prop" 2>/dev/null | head -1)"
  echo "model=$(getprop ro.product.model)"
  echo "brand=$(getprop ro.product.brand) manufacturer=$(getprop ro.product.manufacturer)"
  echo "device=$(getprop ro.product.device) -board=$(getprop ro.product.board)"
  echo "soc=$(getprop ro.soc.model)"
  echo "android=$(getprop ro.build.version.release) sdk=$(getprop ro.build.version.sdk)"
  echo "rom=$(getprop ro.mi.os.version.name 2>/dev/null)[$(getprop ro.mi.os.version.incremental 2>/dev/null)] $(getprop ro.build.version.oplusrom 2>/dev/null)"
  echo "build_display=$(getprop ro.build.display.id)"
  echo "kernel=$(uname -a)"
  echo "root_uid=$(id -u) secontext=$(cat /proc/self/attr/current 2>/dev/null)"
  echo "bootloader_locked=$(getprop ro.boot.vbmeta.device_state) verifiedboot=$(getprop ro.boot.verifiedbootstate)"
  echo "abl=$(getprop ro.bootloader)"
  echo
  echo "=== 显示/刷新率（本机关键） ==="
  echo "settings peak_refresh_rate=$(settings get system peak_refresh_rate 2>/dev/null)"
  echo "settings min_refresh_rate=$(settings get system min_refresh_rate 2>/dev/null)"
  echo "settings miui_refresh_rate=$(settings get secure miui_refresh_rate 2>/dev/null)"
  echo "settings user_refresh_rate=$(settings get secure user_refresh_rate 2>/dev/null)"
  echo "settings is_smart_fps=$(settings get system is_smart_fps 2>/dev/null)"
  echo "user_preferred_display_mode=$(cmd display get-user-preferred-display-mode 0 2>/dev/null | head -1)"
  echo "supportedRefreshRates:"
  dumpsys display 2>/dev/null | sed -n 's/.*supportedRefreshRates \[\([^]]*\)\].*/  [\1]/p' | head -4
  echo "display mode:"
  dumpsys display 2>/dev/null | grep -o 'modeId [0-9]*, renderFrameRate [0-9.]*' | head -4
  echo "specs:"
  dumpsys display 2>/dev/null | grep -o 'mDisplayModeSpecs=.*' | head -1
  echo
  echo "=== 温度/功耗 ==="
  dumpsys thermalservice 2>/dev/null | head -40
  echo "battery=$(dumpsys battery 2>/dev/null | head -12)"
} > "$D/meta.txt" 2>&1

# 2) 模块状态快照（state/status/config/plugins 列表）
cp -f "$CFSS_DATA/config.conf" "$D/config.conf" 2>/dev/null
cp -f "$CFSS_DATA/thermal_history.log" "$D/thermal_history.log" 2>/dev/null
sh "$CFSS_MODULE_DIR/tools/cfss.sh" status > "$D/status.txt" 2>&1
sh "$CFSS_MODULE_DIR/tools/doctor.sh" > "$D/doctor.txt" 2>&1
ls -la "$CFSS_MODULE_DIR/plugins" "$CFSS_DATA/plugins" > "$D/plugins_list.txt" 2>&1
for f in "$CFSS_MODULE_DIR"/plugins/*/plugin.conf "$CFSS_DATA"/plugins/*/plugin.conf; do
  [ -f "$f" ] || continue
  cp -f "$f" "$D/plugins/$(echo "$f" | sed 's#.*/plugins/##; s#/#_#g')" 2>/dev/null
done

# 3) 日志
cp -f "$CFSS_LOG_DIR"/*.log "$D" 2>/dev/null

# 4) dumpsys 关键段落（可能很大，做有界截取）
for k in activity window power display thermalservice battery SurfaceFlinger; do
  timeout 10 dumpsys "$k" 2>/dev/null | head -c 400000 > "$D/dumps/$k.txt" 2>/dev/null
done
timeout 10 dumpsys SurfaceFlinger --list 2>/dev/null | head -100 > "$D/dumps/sf_layers.txt" 2>/dev/null
timeout 10 dumpsys activity activities 2>/dev/null | grep -m3 -E "topResumedActivity|mResumedActivity|mCurrentFocus" > "$D/dumps/focus.txt" 2>/dev/null

# 5) 后端日志/状态
B="$CFSS_MODULE_DIR/backends"
for d in "$B"/*; do
  [ -d "$d" ] || continue
  id=$(basename "$d")
  sh "$d/backend.sh" status 2>&1 | head -60 > "$D/backends/$id.status.txt" 2>/dev/null
  ls -la "$d" > "$D/backends/$id.ls.txt" 2>/dev/null
done
ls -la /data/local/tmp/cfss_qnn_state/* 2>/dev/null > "$D/backends/qnn_state.txt"
ls -la /data/local/tmp/cfss_universal_qnn_runtime 2>/dev/null > "$D/backends/qnn_runtime_cache.txt"
ps -A 2>/dev/null | grep -E 'cfss|qnn_runner|CfssRt|app_process' > "$D/processes.txt"

# 6) 可选截图
if [ "$WITH_SHOT" = "1" ]; then
  timeout 15 screencap -p "$D/screenshot.png" 2>/dev/null
fi

# 7) 压缩（设备有 tar 则打 tar.gz，否则留目录）
if command -v tar >/dev/null 2>&1; then
  (cd "$OUTBASE" && tar -czf "cfss_logs_$TS.tar.gz" "cfss_logs_$TS" 2>/dev/null) && rm -rf "$D"
  echo "logs: $OUTBASE/cfss_logs_$TS.tar.gz"
else
  echo "logs: $D"
fi
