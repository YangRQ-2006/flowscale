#!/system/bin/sh
# 为新应用生成插件骨架，写入 /data/adb/modules/cfss_universal/data/plugins/<pkg>/
# usage: new_plugin.sh <package> [显示名] [降采样 0.3-0.9] [fps] [game|video]
SELF="$0"
case "$SELF" in
    */*) SELF_DIR="${SELF%/*}" ;;
    *) SELF_DIR="." ;;
esac
CFSS_MODULE_DIR=$(cd "$SELF_DIR/.." 2>/dev/null && pwd)
[ -n "$CFSS_MODULE_DIR" ] || CFSS_MODULE_DIR=/data/adb/modules/cfss_universal
. "$CFSS_MODULE_DIR/common/core.sh"

PKG="$1"
NAME="${2:-$PKG}"
DOWN="${3:-0.80}"
FPS="${4:-60}"
TYPE="${5:-game}"

if [ -z "$PKG" ]; then
    echo "usage: new_plugin.sh <package> [显示名] [降采样 0.3-0.9] [fps] [game|video]"
    exit 1
fi
case "$PKG" in
    *[!A-Za-z0-9._]*|.*) echo "非法包名: $PKG"; exit 1 ;;
esac
case "$TYPE" in
    game|video) ;;
    *) echo "非法类型: $TYPE（可用 game / video）"; exit 1 ;;
esac

PDIR="$CFSS_PLUGIN_OVERRIDE/$PKG"
if [ -f "$PDIR/plugin.conf" ] && [ "$FORCE" != "1" ]; then
    echo "插件已存在: $PDIR（如需覆盖请 FORCE=1 运行）"
    exit 1
fi
mkdir -p "$PDIR" || exit 1

if [ "$TYPE" = "video" ]; then
cat > "$PDIR/plugin.conf" <<EOF
PACKAGE=$PKG
DISPLAY_NAME="$NAME"
PLUGIN_ENABLED=1
PLUGIN_TYPE=video
ENGINE="video"

# 视频应用不使用 GameManager 降采样基线
FEATURE_BASELINE=0
FEATURE_SUPERRES=1
FEATURE_FRAMEGEN=1

BASELINE_DOWNSCALE=disable
BASELINE_FPS=disable

# 超分档位：960p / 1080p / 2k
SUPER_RES_TIER="1080p"
# 插帧目标帧率：60 / 90 / 120；倍率 1-4（1 表示关闭）
FRAME_GEN_TARGET_FPS=60
FRAME_GEN_MULTIPLIER=2

TARGET_MODE="balanced"
RAY_TRACING_MODE="off"
HUD_MASKS="hud_masks.json"
# 进入本应用时锁定的屏幕刷新率（60/90/120...；auto 或留空 = 屏幕支持的最高帧率）
REFRESH_RATE="auto"
ALLOW_ANTICHEAT_INJECTION=0

# 1=仅全屏播放时生效；0=信息流/非全屏也尝试生效
VIDEO_FULLSCREEN_ONLY=1
# 1=保留应用 UI 层（文字/按钮/弹幕），后端需做掩码保护
VIDEO_KEEP_UI=1
PLUGIN_NOTES="视频应用：不启用游戏降采样；超分/插帧需可用视频后端。信息流场景建议开启 VIDEO_KEEP_UI 并为文字/控件区域配置 hud_masks.json。"
EOF
else
    if ! cfss_valid_downscale "$DOWN"; then
        echo "非法降采样值: $DOWN（可用 0.3/0.35/0.4/0.45/0.5/0.55/0.6/0.65/0.7/0.75/0.8/0.85/0.9）"
        exit 1
    fi
    case "$FPS" in
        ''|*[!0-9]*) echo "非法 fps: $FPS"; exit 1 ;;
    esac
cat > "$PDIR/plugin.conf" <<EOF
PACKAGE=$PKG
DISPLAY_NAME="$NAME"
PLUGIN_ENABLED=1
PLUGIN_TYPE=game
ENGINE="unknown"

# 功能开关（单个游戏可独立设置）
FEATURE_BASELINE=1
FEATURE_SUPERRES=0
FEATURE_FRAMEGEN=0

BASELINE_DOWNSCALE=$DOWN
BASELINE_FPS=$FPS
ADAPTIVE_ENABLED=1

# 超分档位：960p / 1080p / 2k
SUPER_RES_TIER="1080p"
# 插帧目标帧率：60 / 90 / 120；倍率 1-4（1 表示关闭）
FRAME_GEN_TARGET_FPS=60
FRAME_GEN_MULTIPLIER=1

TARGET_MODE="balanced"
RAY_TRACING_MODE="off"
HUD_MASKS="hud_masks.json"
# 进入本应用时锁定的屏幕刷新率（60/90/120...；auto 或留空 = 屏幕支持的最高帧率）
REFRESH_RATE="auto"
ALLOW_ANTICHEAT_INJECTION=0
PLUGIN_NOTES="由 WebUI/new_plugin.sh 生成：请先进入游戏运行截图采集，再校准 hud_masks.json；有反作弊的在线游戏保持注入禁止。"
EOF
fi

WM=$(wm size 2>/dev/null | tail -1 | sed -E 's/.*: ([0-9]+)x([0-9]+).*/\1 \2/')
WW=$(echo "$WM" | awk '{print $1}')
HH=$(echo "$WM" | awk '{print $2}')
[ -n "$WW" ] || WW=1220
[ -n "$HH" ] || HH=2656
LW="$HH"
LH="$WW"

if [ "$TYPE" = "video" ]; then
cat > "$PDIR/hud_masks.json" <<EOF
{
  "_comment": "视频应用 UI/字幕掩码。用 tools/collect_game.sh $PKG 截图后校准；坐标归一化到当前画面 0-1。static=true 区域后端应跳过超分/插帧或原样合成；dynamic=true 为信息流文字/按钮等随时间变化区域。",
  "screen": {"reference": "auto", "width": $WW, "height": $HH},
  "regions": [
    {"name": "top_tabs", "x1": 0.0, "y1": 0.0, "x2": 1.0, "y2": 0.10, "static": true, "enabled": false, "note": "顶部导航/状态区"},
    {"name": "right_actions", "x1": 0.80, "y1": 0.45, "x2": 1.0, "y2": 0.92, "static": false, "dynamic": true, "enabled": false, "note": "抖音/视频流右侧头像、点赞、评论按钮"},
    {"name": "bottom_caption", "x1": 0.0, "y1": 0.78, "x2": 0.80, "y2": 1.0, "static": false, "dynamic": true, "enabled": false, "note": "底部文案、账号名、音乐信息、进度条"},
    {"name": "subtitle_area", "x1": 0.10, "y1": 0.78, "x2": 0.90, "y2": 0.92, "static": false, "dynamic": true, "enabled": false, "note": "视频字幕区"}
  ]
}
EOF
cat > "$PDIR/notes.md" <<EOF
# $NAME ($PKG) - 视频应用插件

- 类型：video（不启用 GameManager 降采样基线）
- 默认开启超分 1080p、插帧 60fps（2×），实际生效需可用视频后端
- \`VIDEO_FULLSCREEN_ONLY=0\` 时信息流也会尝试处理；信息流 UI 多，建议保持 \`VIDEO_KEEP_UI=1\` 并校准 hud_masks.json
- 截图校准：\`sh $CFSS_MODULE_DIR/tools/collect_game.sh $PKG\`
- 后端只需读取 context.env 中的 CFSS_PLUGIN_TYPE=video、CFSS_VIDEO_FULLSCREEN_ONLY、CFSS_VIDEO_KEEP_UI 与超分/插帧档位
EOF
else
cat > "$PDIR/hud_masks.json" <<EOF
{
  "_comment": "请用 tools/collect_game.sh $PKG 截图后按实际画面校准。坐标归一化到横屏画面 0-1。",
  "screen": {"reference": "landscape", "width": $LW, "height": $LH},
  "regions": [
    {"name": "hud_top_left", "x1": 0.02, "y1": 0.02, "x2": 0.20, "y2": 0.25, "static": true, "enabled": false, "note": "示例：左上角常驻 UI"},
    {"name": "hud_bottom_right", "x1": 0.75, "y1": 0.65, "x2": 0.99, "y2": 0.99, "static": true, "enabled": false, "note": "示例：右下角按钮区"},
    {"name": "dynamic_overlay", "x1": 0.02, "y1": 0.40, "x2": 0.35, "y2": 0.70, "static": false, "dynamic": true, "enabled": false, "note": "示例：动态/半透明 UI"}
  ]
}
EOF
cat > "$PDIR/notes.md" <<EOF
# $NAME ($PKG)

1. 进入游戏后截图校准 HUD：
   \`sh $CFSS_MODULE_DIR/tools/cfss.sh collect $PKG\`
2. 编辑 \`$PDIR/hud_masks.json\`，开启实际存在的常驻 UI 区域。
3. 如需 NPU/GPU 插帧超分后端，把后端放到 \`$CFSS_MODULE_DIR/backends/<id>/\`，
   参考 Download/cfss_universal/docs/BACKEND_API.md。
4. 有反作弊的在线游戏，保持 \`ALLOW_ANTICHEAT_INJECTION=0\` 与全局 \`ALLOW_INJECTION=0\`。
EOF
fi

echo "已生成插件: $PDIR（类型 $TYPE）"
echo "下一步: 根据实际画面校准 hud_masks.json；视频应用可由后端按信息流/全屏自动切换。"
