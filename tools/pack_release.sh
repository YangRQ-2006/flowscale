#!/system/bin/sh
# Build a release zip of the module (without runtime data, logs, secrets, proprietary libs)
set -u
M=${0%/*}
case "$M" in */*) M=$(cd "$M/.." 2>/dev/null && pwd) ;; *) M=/data/adb/modules/cfss_universal ;; esac
[ -d "$M" ] || M=/data/adb/modules/cfss_universal
VER=$(sed -n 's/^version=//p' "$M/module.prop" | head -1)
OUTDIR="${1:-/storage/emulated/0/Download/cfss_universal/releases}"
STAGE=/data/local/tmp/cfss_release_stage
ZIPNAME="flowscale-v${VER}.zip"
mkdir -p "$OUTDIR" || exit 1
if ! command -v zip >/dev/null 2>&1; then
    echo "未找到 zip 命令。请在云主机/Termux 中运行本脚本，或先把暂存目录打包。"
    echo "（模块设备上通常只有 unzip，没有 zip）"
    exit 2
fi
rm -rf "$STAGE" "$OUTDIR/$ZIPNAME"
mkdir -p "$STAGE/cfss_universal"

copy_item() {
    [ -e "$1" ] || return 0
    cp -a "$1" "$STAGE/cfss_universal/" || exit 1
}

# core module files
for f in module.prop service.sh uninstall.sh action.sh README.md README_en.md LICENSE .gitignore; do
    copy_item "$M/$f"
done
for d in common tools webroot plugins; do copy_item "$M/$d"; done
mkdir -p "$STAGE/cfss_universal/backends"
copy_item "$M/backends/README.md"
copy_item "$M/backends/example"
mkdir -p "$STAGE/cfss_universal/backends/qcom_npu"
for f in backend.sh backend.conf backend_vendor.sh README.md BUILD_README.md; do
    copy_item "$M/backends/qcom_npu/$f"
done
for d in build models pipeline tools weights; do copy_item "$M/backends/qcom_npu/$d"; done

# optional binaries / models if present (exclude proprietary runtime .so)
[ -f "$M/backends/qcom_npu/qnn_runner" ] && copy_item "$M/backends/qcom_npu/qnn_runner"
[ -f "$M/backends/qcom_npu/cfss_offline" ] && copy_item "$M/backends/qcom_npu/cfss_offline"
[ -f "$M/backends/qcom_npu/models/sr_x2.bin" ] && copy_item "$M/backends/qcom_npu/models/sr_x2.bin"
[ -f "$M/backends/qcom_npu/models/flow.bin" ] && copy_item "$M/backends/qcom_npu/models/flow.bin"
[ -f "$M/backends/qcom_npu/models/sr_x2_v79.bin" ] && copy_item "$M/backends/qcom_npu/models/sr_x2_v79.bin"
[ -f "$M/backends/qcom_npu/models/flow_v79.bin" ] && copy_item "$M/backends/qcom_npu/models/flow_v79.bin"
[ -f "$M/backends/qcom_npu/weights/sr_x2.npz" ] && copy_item "$M/backends/qcom_npu/weights/sr_x2.npz"
[ -f "$M/backends/qcom_npu/weights/flow.npz" ] && copy_item "$M/backends/qcom_npu/weights/flow.npz"

# clean
rm -rf "$STAGE/cfss_universal/data" "$STAGE/cfss_universal/docs" 2>/dev/null
find "$STAGE/cfss_universal" -name '*.pyc' -delete 2>/dev/null
find "$STAGE/cfss_universal" -name '__pycache__' -type d -exec rm -rf {} + 2>/dev/null
find "$STAGE/cfss_universal" -name '*.log' -o -name '*.pid' -o -name '*.sock' | while read -r x; do rm -f "$x"; done 2>/dev/null

cd "$STAGE" || exit 1
zip -r -q "$OUTDIR/$ZIPNAME" cfss_universal 2>/dev/null || {
    # busybox zip may be unavailable: use tar? prefer zip
    busybox zip -r -q "$OUTDIR/$ZIPNAME" cfss_universal 2>/dev/null || {
        echo "zip command unavailable; staged at $STAGE"
        exit 1
    }
}
echo "release: $OUTDIR/$ZIPNAME"
ls -lh "$OUTDIR/$ZIPNAME"
rm -rf "$STAGE"
