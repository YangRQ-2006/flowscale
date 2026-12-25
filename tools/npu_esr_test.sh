#!/system/bin/sh
# 可选：实测本机 QNN/HTP Real-ESRGAN x4（512x512 -> 2048x2048）单次耗时。
# 仅使用 /data/local/tmp/qnn 现有资产，输出写到 /data/local/tmp/cfss_esr_test，不改系统。
QNN_DIR=/data/local/tmp/qnn
CLI="$QNN_DIR/bin/qnn_cli"
OUT=/data/local/tmp/cfss_esr_test

if [ ! -x "$CLI" ] || [ ! -f "$QNN_DIR/models/esrgan.bin" ] || [ ! -f "$QNN_DIR/esr/in.raw" ]; then
    echo "缺少 $QNN_DIR 下的 qnn_cli / models/esrgan.bin / esr/in.raw"
    echo "可参考 docs/CLOUD_BUILD_REQUIREMENTS.md 在云端构建轻量模型与 runner"
    exit 1
fi

mkdir -p "$OUT" || exit 1
cd "$QNN_DIR" || exit 1
export LD_LIBRARY_PATH="$QNN_DIR/lib"
export ADSP_LIBRARY_PATH="$QNN_DIR/skel:/vendor/lib/rfsa/adsp:/dsp"

up() { cut -d' ' -f1 /proc/uptime; }
s=$(up)
printf 'esr esr/in.raw %s/out.raw\nquit\n' "$OUT" | timeout 30 "$CLI" "$QNN_DIR/lib" "$QNN_DIR/models" "$QNN_DIR/skel" > "$OUT/run.log" 2>&1
rc=$?
e=$(up)
awk -v s="$s" -v e="$e" -v rc="$rc" 'BEGIN{printf "rc=%d elapsed_ms=%.1f\n", rc, (e-s)*1000}'
tail -n 5 "$OUT/run.log"
ls -lh "$OUT/out.raw" 2>/dev/null
echo "说明：这是 512x512->2048x2048 重模型，仅用于验证 NPU 可用性，不适合实时游戏插帧/超分。"
