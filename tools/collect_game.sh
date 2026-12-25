#!/system/bin/sh
# 在游戏前台时采集一帧截图 + 设备/分辨率/版本元数据，用于校准 HUD 掩码和插件参数
SELF="$0"
case "$SELF" in
    */*) SELF_DIR="${SELF%/*}" ;;
    *) SELF_DIR="." ;;
esac
CFSS_MODULE_DIR=$(cd "$SELF_DIR/.." 2>/dev/null && pwd)
[ -n "$CFSS_MODULE_DIR" ] || CFSS_MODULE_DIR=/data/adb/modules/cfss_universal
. "$CFSS_MODULE_DIR/common/core.sh"

PKG="$1"
FORCE="$2"
if [ -z "$PKG" ]; then
    echo "usage: collect_game.sh <package> [--force]"
    echo "先在游戏中打开游戏，再运行本命令"
    exit 1
fi

FG=$(cfss_fg_pkg)
if [ "$FG" != "$PKG" ] && [ "$FORCE" != "--force" ]; then
    echo "当前前台不是 $PKG（实际: ${FG:-unknown}）。请先进入游戏；或追加 --force 强制截图。"
    exit 2
fi

DIR="$CFSS_DATA/collected/$PKG"
mkdir -p "$DIR" || exit 1
TS=$(date '+%Y%m%d-%H%M%S')
OUT="$DIR/$TS.png"

if ! screencap -p "$OUT"; then
    echo "screencap 失败"
    exit 1
fi

META="$DIR/$TS.meta.txt"
{
    echo "package=$PKG"
    echo "captured_at=$TS"
    echo "foreground=$FG"
    echo "wm_size=$(wm size 2>/dev/null | tr '\n' ' ')"
    echo "wm_density=$(wm density 2>/dev/null | tr '\n' ' ')"
    echo "version=$(dumpsys package "$PKG" 2>/dev/null | grep -m1 versionName | tr -d ' ')"
    echo "rotation=$(dumpsys input 2>/dev/null | grep -m1 -E 'SurfaceOrientation' | tr -d ' ')"
    echo "display_info=$(dumpsys window displays 2>/dev/null | grep -m1 -E 'mCurrentRotation|init=' | tr -d '\n')"
    echo "soc=$(getprop ro.soc.model)"
    echo "android=$(getprop ro.build.version.release)"
} > "$META" 2>/dev/null

echo "已保存截图: $OUT"
echo "元数据: $META"
echo "下一步：按截图校准 $CFSS_DATA/plugins/$PKG/hud_masks.json（或模块 plugins/$PKG/hud_masks.json）"
echo "归一化坐标 x1,y1,x2,y2 范围 0-1；常驻 HUD 设 static=true，动态 UI 设 dynamic=true/enabled=false。"
