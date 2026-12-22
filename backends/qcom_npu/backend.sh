#!/system/bin/sh
# CFSS NPU backend for the Weixuan QNN/HTP backend (HTP v81, fallback v79).
# Contract: backend.sh {probe|start|stop|status} [package]
#
# 说明：本机 FastRPC/CDSP 无法从 /data/adb/modules（adb_data_file）加载 Hexagon skel，
# 因此把 runtime 镜像到 /data/local/tmp（root:root, shell_data_file）后再加载。
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
PKG=${2:-com.miHoYo.Yuanshen}
DATA_ROOT="${CFSS_DATA:-/data/adb/modules/cfss_universal/data}"
CFSS_STATE_DIR="$DATA_ROOT/state"
RT=${CFSS_RUNTIME_DIR:-$DATA_ROOT/runtime/$PKG/qcom_npu}
CACHE="/data/local/tmp/cfss_universal_qnn_runtime"
MODELS_DIR="$HERE/models"
BIN="$HERE/qnn_runner"

cfss_find_plugin_dir() {
    _pdc="$1"
    for _d in "$DATA_ROOT/plugins/$_pdc" "$DATA_ROOT/../plugins/$_pdc"; do
        [ -f "$_d/plugin.conf" ] && { echo "$_d"; return 0; }
    done
    for _d in "$DATA_ROOT/plugins"/*; do
        [ -f "$_d/plugin.conf" ] || continue
        grep -q "^PACKAGE=$_pdc\$" "$_d/plugin.conf" 2>/dev/null && { echo "$_d"; return 0; }
    done
    return 1
}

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
    [ -f "$CACHE/libhtpextshim.so" ] || _need=1
    [ -f "$CACHE/$SKEL_REL/libQnnHtp${ARCH#v}Skel.so" ] || _need=1
    # 二进制更新后自动重新镜像（比较文件大小）
    if [ "$_need" = "0" ]; then
        for _pair in "$BIN:$CACHE/qnn_runner" "$HERE/runtime/libQnnHtp.so:$CACHE/libQnnHtp.so" "$HERE/libhtpextshim.so:$CACHE/libhtpextshim.so" "$HERE/runtime/libhtpextshim.so:$CACHE/libhtpextshim.so"; do
            _src=${_pair%%:*}; _dst=${_pair##*:}
            if [ -f "$_src" ]; then
                _a=$(wc -c < "$_src" 2>/dev/null); _b=$(wc -c < "$_dst" 2>/dev/null)
                [ "$_a" = "$_b" ] || _need=1
            fi
        done
    fi
    if [ "$_need" = "1" ]; then
        rm -rf "$CACHE"/* 2>/dev/null
        cp -a "$HERE/runtime/." "$CACHE/" 2>/dev/null || return 1
        cp -a "$BIN" "$CACHE/qnn_runner" 2>/dev/null || return 1
        [ -f "$HERE/libhtpextshim.so" ] && cp -a "$HERE/libhtpextshim.so" "$CACHE/libhtpextshim.so" 2>/dev/null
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

# NPU 功耗档：根据插件 TARGET_MODE / 温控档选择默认 profile（可用 CFSS_HTP_PERF_PROFILE 覆盖）
cfss_perf_profile_for_pkg() {
    _pkg="$1"
    if [ -n "${CFSS_HTP_PERF_PROFILE:-}" ]; then
        echo "$CFSS_HTP_PERF_PROFILE"; return 0
    fi
    _pdir=$(cfss_find_plugin_dir "$_pkg" 2>/dev/null)
    _tm=balanced
    if [ -n "$_pdir" ] && [ -f "$_pdir/plugin.conf" ]; then
        _tm=$(sed -n 's/^TARGET_MODE=//p' "$_pdir/plugin.conf" | head -1 | tr -d '"')
    fi
    _lvl=0
    [ -f "$CFSS_STATE_DIR/$_pkg.adaptive_level" ] && _lvl=$(cat "$CFSS_STATE_DIR/$_pkg.adaptive_level" 2>/dev/null)
    case "$_lvl" in 2) echo "power_saver" ;; 1) echo "balanced" ;; *)
        case "$_tm" in
            performance) echo "balanced" ;;
            quality) echo "sustained_high_performance" ;;
            *) echo "balanced" ;;
        esac
    ;; esac
}

PERF_PROFILE=$(cfss_perf_profile_for_pkg "$PKG")
COMMON="$COMMON --perf-profile $PERF_PROFILE"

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
        for _old in $(ps -A 2>/dev/null | awk -v pkg="$PKG" '/cfss_universal_qnn_runtime\/qnn_runner start/ && index($0, " start " pkg " ") > 0 {print $1}'); do
            [ -n "$_old" ] || continue
            kill "$_old" 2>/dev/null; sleep 0.3
            [ -d "/proc/$_old" ] && kill -9 "$_old" 2>/dev/null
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
        # 兜底：pid 文件丢失时用 ps 一次筛出该包对应的 qnn_runner 守护进程（避免遍历 /proc 逐个 fork）
        for _pid in $(ps -A 2>/dev/null | awk -v pkg="$PKG" '/cfss_universal_qnn_runtime\/qnn_runner start/ && index($0, " start " pkg " ") > 0 {print $1}'); do
            [ -n "$_pid" ] || continue
            kill "$_pid" 2>/dev/null
            sleep 1
            [ -d "/proc/$_pid" ] && kill -9 "$_pid" 2>/dev/null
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
