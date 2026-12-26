#!/system/bin/sh
# 离线验证 NPU Flow + CPU warp/blend + NPU SR 链路（需要云端编译的 cfss_offline）
M=/data/adb/modules/cfss_universal
B="$M/backends/qcom_npu"
OUT=/data/local/tmp/cfss_offline_out
BIN="$B/cfss_offline"

if [ ! -x "$BIN" ]; then
  echo "缺少 $BIN，请先用 for_cloud 里的 build 脚本编译 cfss_offline 并推回"
  exit 1
fi

# 先确保 qnn_runner 已有 sr_x2 上下文（probe 会 staging runtime）
sh "$B/backend.sh" probe com.miHoYo.Yuanshen || { echo "NPU probe 失败"; exit 1; }

# 启动一个临时守护进程（用不存在的包名避免和前台插件冲突）
PKG=com.cfss.selftest
RT_TMP=/data/local/tmp/cfss_qnn_state/$PKG
rm -rf "$RT_TMP" "$OUT"* 2>/dev/null
SHORT_OUT=/data/local/tmp/cfss_off
rm -rf "$SHORT_OUT"* 2>/dev/null

sh "$B/backend.sh" start "$PKG" || exit 1
SOCK="$RT_TMP/qnn_runner_$PKG.sock"
i=0
while [ ! -S "$SOCK" ] && [ $i -lt 30 ]; do sleep 0.2; i=$((i+1)); done
if [ ! -S "$SOCK" ]; then
  echo "qnn_runner socket 未创建: $SOCK"
  sh "$B/backend.sh" stop "$PKG"
  exit 1
fi

# 等守护进程完成模型加载（子进程 fork 后加载，稍微等一会）
sleep 2

CFSS_RUNTIME_DIR="$RT_TMP" "$BIN" --ipc "$SOCK" --synth --out "$SHORT_OUT"
rc=$?

# 移到最终目录便于查看
mkdir -p /sdcard/Download/cfss_universal/offline_out 2>/dev/null
cp -f "$SHORT_OUT"_prev.ppm "$SHORT_OUT"_mid.ppm "$SHORT_OUT"_sr.ppm /sdcard/Download/cfss_universal/offline_out/ 2>/dev/null

sh "$B/backend.sh" stop "$PKG" >/dev/null 2>&1
rm -rf "$RT_TMP" "$SHORT_OUT"* 2>/dev/null
exit $rc
