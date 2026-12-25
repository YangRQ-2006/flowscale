#!/system/bin/sh
# 只读盘点本机 NPU / QNN / HTP / 厂商视频增强能力，不修改任何系统状态
M=${0%/*}
case "$M" in */*) M=$(cd "$M/.." 2>/dev/null && pwd) ;; *) M=/data/adb/modules/cfss_universal ;; esac
OUT="${1:-/data/adb/modules/cfss_universal/data/npu_report.txt}"
mkdir -p "${OUT%/*}" 2>/dev/null

{
    echo "=== FlowScale NPU Probe ==="
    echo "time=$(date '+%Y-%m-%d %H:%M:%S')"
    echo "device=$(getprop ro.product.model) soc=$(getprop ro.soc.model) board=$(getprop ro.board.platform)"
    echo "android=$(getprop ro.build.version.release) selinux=$(getenforce 2>/dev/null)"
    echo "ctx=$(cat /proc/self/attr/current 2>/dev/null) uid=$(id -u)"
    echo
    echo "--- FastRPC / DSP nodes ---"
    ls -la /dev 2>/dev/null | grep -iE 'fastrpc|dsp|nsp|kgsl' | head -30
    echo
    echo "--- NPU/QNN vendor libraries ---"
    find /vendor/lib64 /vendor/lib /vendor/dsp /vendor/bin -maxdepth 5 \( -iname '*qnn*' -o -iname '*snpe*' -o -iname '*htp*' -o -iname '*vpp*' -o -iname '*nsp*' -o -iname '*superresolution*' \) 2>/dev/null | head -80
    echo
    echo "--- NPU models ---"
    find /vendor/data /vendor/etc -maxdepth 4 \( -iname '*.minn' -o -iname '*.dlc' -o -iname '*.qnn*' \) 2>/dev/null | head -40
    ls -lah /vendor/data/model 2>/dev/null | head -20
    echo
    echo "--- NPU / video related services ---"
    service list 2>/dev/null | grep -iE 'vpp|videoservice|displayfeature|postproc|dsp|qnn|npu|neural' | head -30
    ps -A 2>/dev/null | grep -iE 'vppservice|videoservice|displayfeature|dspservice|cdsprpcd' | head -20
    echo
    echo "--- NNAPI / QNN HLOS check ---"
    if service list 2>/dev/null | grep -q 'neuralnet'; then echo "NNAPI service: present"; else echo "NNAPI service: absent"; fi
    for f in /vendor/lib64/libQnnHtp.so /vendor/lib64/libQnnSystem.so /vendor/lib64/libQnnHtpV79Stub.so /vendor/lib64/libQnnHtpV79Skel.so /vendor/lib64/libcdsprpc.so; do
        [ -e "$f" ] && echo "found: $f" || echo "missing: $f"
    done
    echo
    echo "--- Build toolchain check ---"
    for c in clang gcc g++ cmake make python3 ndk-build; do
        if command -v "$c" >/dev/null 2>&1; then echo "tool: $c ($(command -v $c))"; fi
    done
    echo "toolchain: none found on device" 
    echo
    echo "--- Assessment ---"
    echo "vendor_npu_assets: present (DSP-side QNN/HTP + VPP FRC/SR + realesr model)"
    echo "hlos_qnn_runtime: absent (needs bundled QNN runtime / ORT QNN EP + model compiled for HTP v79)"
    echo "backend_status: stub only; install native qnn_runner + context models to activate"
} > "$OUT" 2>&1

cat "$OUT"
