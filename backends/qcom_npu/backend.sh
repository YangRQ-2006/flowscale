#!/system/bin/sh
# CFSS NPU backend for the Weixuan QNN/HTP backend (HTP v81, fallback v79).
# Contract: backend.sh {probe|start|stop|status} [package]
#
# 说明：本机 FastRPC/CDSP 无法从 /data/adb/modules（adb_data_file）加载 Hexagon skel，
# 因此把 runtime 镜像到 /data/local/tmp（root:root, shell_data_file）后再加载。
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
PKG=${2:-com.miHoYo.Yuanshen}
RT=${CFSS_RUNTIME_DIR:-/data/adb/modules/cfss_universal/data/runtime/$PKG/qcom_npu}
CACHE="/data/local/tmp/cfss_universal_qnn_runtime"
MODELS_DIR="$HERE/models"
BIN="$HERE/qnn_runner"

ARCH="${CFSS_HTP_ARCH:-v81}"
MODEL_SR="sr_x2.bin"
MODEL_FLOW="flow.bin"
if [ "$ARCH" = "v79" ]; then
    MODEL_SR="sr_x2_v79.bin"
    MODEL_FLOW="flow_v79.bin"
fi
SKEL_REL="skel/hexagon-$ARCH"
if [ ! -d "$HERE/runtime/$SKEL_REL" ]; then
    ARCH="v79"
    SKEL_REL="skel/hexagon-v79"
    MODEL_SR="sr_x2_v79.bin"
    MODEL_FLOW="flow_v79.bin"
fi

# 短路径运行目录：Unix socket 路径有 108 字节上限，不能放在较长的模块数据路径下
QRT="/data/local/tmp/cfss_qnn_state/$PKG"
mkdir -p "$RT" "$QRT" 2>/dev/null

stage_runtime() {
    [ -x "$BIN" ] || return 1
    [ -f "$HERE/runtime/libQnnHtp.so" ] || return 1
    mkdir -p "$CACHE" 2>/dev/null || return 1
    # 只在缺失或大小不一致时同步，避免每次 probe 复制 24MB
    _need=0
    [ -f "$CACHE/libQnnHtp.so" ] || _need=1
    [ -f "$CACHE/libQnnSystem.so" ] || _need=1
    [ -f "$CACHE/qnn_runner" ] || _need=1
    [ -f "$CACHE/$SKEL_REL/libQnnHtp${ARCH#v}Skel.so" ] || _need=1
    # 二进制更新后自动重新镜像（比较文件大小）
    if [ "$_need" = "0" ]; then
        _a=$(wc -c < "$BIN" 2>/dev/null)
        _b=$(wc -c < "$CACHE/qnn_runner" 2>/dev/null)
        [ "$_a" = "$_b" ] || _need=1
        _a=$(wc -c < "$HERE/runtime/libQnnHtp.so" 2>/dev/null)
        _b=$(wc -c < "$CACHE/libQnnHtp.so" 2>/dev/null)
        [ "$_a" = "$_b" ] || _need=1
    fi
    if [ "$_need" = "1" ]; then
        rm -rf "$CACHE"/* 2>/dev/null
        cp -a "$HERE/runtime/." "$CACHE/" 2>/dev/null || return 1
        cp -a "$BIN" "$CACHE/qnn_runner" 2>/dev/null || return 1
        chown -R 0:0 "$CACHE" 2>/dev/null
        chmod 755 "$CACHE" 2>/dev/null
    fi
    # skel 文件名：LibQnnHtpV81Skel.so
    _skel="$CACHE/$SKEL_REL/libQnnHtpV${ARCH#v}Skel.so"
    [ -f "$_skel" ] || return 1
    RUN_BIN="$CACHE/qnn_runner"
    return 0
}

stage_runtime || { echo "qcom_npu: runtime staging failed"; exit 1; }

export LD_LIBRARY_PATH="$CACHE${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
# 本机 FastRPC 的 ADSP_LIBRARY_PATH 必须用分号分隔（冒号会导致 skel 加载失败）
export ADSP_LIBRARY_PATH="$CACHE/$SKEL_REL;$CACHE;/vendor/lib/rfsa/adsp;/vendor/dsp/cdsp;/dsp"
export DSP_LIBRARY_PATH="$CACHE/$SKEL_REL"
export CFSS_RUNTIME_DIR="$QRT"

COMMON="--qnn-lib-dir $CACHE --models-dir $MODELS_DIR --log warn"

case "${1:-}" in
    probe)
        [ -f "$MODELS_DIR/$MODEL_SR" ] || { echo "qcom_npu: model $MODEL_SR missing"; exit 1; }
        "$RUN_BIN" probe "$PKG" $COMMON --model "$MODEL_SR" >/dev/null 2>&1 || exit 1
        exit 0
        ;;
    start)
        # 幂等：先清理同包已有守护进程，避免重复 start 留下多个 qnn_runner
        for pf in "$QRT/qnn_runner_$PKG.pid" "$RT/qnn_runner_$PKG.pid"; do
            [ -f "$pf" ] || continue
            _old=$(cat "$pf" 2>/dev/null)
            if [ -n "${_old:-}" ] && [ -d "/proc/$_old" ]; then
                kill "$_old" 2>/dev/null; sleep 0.3
                [ -d "/proc/$_old" ] && kill -9 "$_old" 2>/dev/null
            fi
            rm -f "$pf"
        done
        for _p in /proc/[0-9]*; do
            [ -r "$_p/cmdline" ] || continue
            _c=$(tr '\0' ' ' < "$_p/cmdline" 2>/dev/null)
            case "$_c" in
                *cfss_universal_qnn_runtime/qnn_runner\ start\ "$PKG"*)
                    _old=${_p#/proc/}; kill "$_old" 2>/dev/null; sleep 0.3
                    [ -d "/proc/$_old" ] && kill -9 "$_old" 2>/dev/null
                    ;;
            esac
        done
        "$RUN_BIN" start "$PKG" $COMMON --model "$MODEL_SR" --ipc "$QRT/qnn_runner_$PKG.sock"
        rc=$?
        [ "$rc" = "0" ] || exit "$rc"
        # 兜底：把运行 pid 也记录到模块状态目录，便于排查
        cp -f "$QRT/qnn_runner_$PKG.pid" "$RT/qnn_runner_$PKG.pid" 2>/dev/null
        exit 0
        ;;
    stop)
        "$RUN_BIN" stop "$PKG" $COMMON --model "$MODEL_SR" >/dev/null 2>&1
        # 双保险：按 pid 文件强制结束，避免 socket 路径问题导致残留
        for pf in "$QRT/qnn_runner_$PKG.pid" "$RT/qnn_runner_$PKG.pid"; do
            [ -f "$pf" ] || continue
            _pid=$(cat "$pf" 2>/dev/null)
            if [ -n "${_pid:-}" ] && [ -d "/proc/$_pid" ]; then
                kill "$_pid" 2>/dev/null
                sleep 1
                [ -d "/proc/$_pid" ] && kill -9 "$_pid" 2>/dev/null
            fi
            rm -f "$pf"
        done
        # 兜底：pid 文件丢失时按 cmdline 查找该包对应的 qnn_runner 守护进程
        for _p in /proc/[0-9]*; do
            [ -r "$_p/cmdline" ] || continue
            _c=$(tr '\0' ' ' < "$_p/cmdline" 2>/dev/null)
            case "$_c" in
                *cfss_universal_qnn_runtime/qnn_runner\ start\ "$PKG"*)
                    _pid=${_p#/proc/}
                    kill "$_pid" 2>/dev/null
                    sleep 1
                    [ -d "/proc/$_pid" ] && kill -9 "$_pid" 2>/dev/null
                    ;;
            esac
        done
        rm -f "$QRT/qnn_runner_$PKG.sock" "$RT/qnn_runner_$PKG.sock" "$RT"/qnn_runner_*.sock 2>/dev/null
        exit 0
        ;;
    status)
        echo "bin: $RUN_BIN"
        echo "runtime_cache: $CACHE"
        echo "skel: $CACHE/$SKEL_REL"
        echo "models: $MODELS_DIR ($MODEL_SR / $MODEL_FLOW)"
        echo "arch: $ARCH"
        echo "state_dir: $QRT"
        "$RUN_BIN" probe "$PKG" $COMMON --model "$MODEL_SR" 2>&1 | tail -n 6
        for f in "$QRT"/qnn_runner_*.pid; do
            [ -f "$f" ] || continue
            pid=$(cat "$f" 2>/dev/null)
            if [ -n "${pid:-}" ] && [ -d "/proc/$pid" ]; then
                echo "running: $f pid=$pid"
            else
                echo "stale: $f (pid ${pid:-?})"
            fi
        done
        exit 0
        ;;
    *)
        echo "usage: $0 {probe|start|stop|status} [package]"
        exit 2
        ;;
esac
