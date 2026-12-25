#!/system/bin/sh
# rt_ctl.sh {start|stop|status} [extra cfss_rt args...]
# Thin lifecycle helper for cfss_rt (stage 0/1): reads the module context.env variables
# (CFSS_FEATURE_SUPERRES / CFSS_SUPER_RES_TIER / CFSS_HUD_MASKS / CFSS_FRAME_GEN ...) and
# launches cfss_rt in the background with its stats/log under <module>/data/log/.
# Intended to be called from common/core.sh cfss_apply_package when the foreground pkg matches.
HERE=$(cd "$(dirname "$0")" && pwd)
MOD=$(cd "$HERE/../.." && pwd)
LOG_DIR="$MOD/data/log"; mkdir -p "$LOG_DIR" 2>/dev/null
LOG="$LOG_DIR/cfss_rt.log"; PIDF=/data/local/tmp/cfss_rt.pid
case "${1:-}" in
  start)
    shift
    if [ -f "$PIDF" ] && kill -0 "$(cat "$PIDF" 2>/dev/null)" 2>/dev/null; then echo "already running pid=$(cat $PIDF)"; exit 0; fi
    ARGS="--stats-file $LOG_DIR/cfss_rt_stats.txt --seconds ${CFSS_RT_SECONDS:-86400}"
    case "${CFSS_FEATURE_SUPERRES:-0}" in 1|true|on) ARGS="$ARGS --sr lite";; esac
    HUD="${CFSS_HUD_MASKS:-}"
    # HUD 掩码：插件 plugin.conf 里 HUD_MASKS 写的是相对文件名（hud_masks.json），
    # 直接 [ -f "$HUD" ] 在当前目录找不到 → 之前 --hud-masks 从未生效（日志 hud=0）。
    # 这里解析为绝对路径：绝对路径 → $CFSS_PLUGIN_DIR/$HUD → $MOD/plugins/<pkg>/$HUD。
    if [ -n "$HUD" ]; then
      case "$HUD" in
        /*) ;;
        *) if [ -n "${CFSS_PLUGIN_DIR:-}" ] && [ -f "$CFSS_PLUGIN_DIR/$HUD" ]; then HUD="$CFSS_PLUGIN_DIR/$HUD"
           elif [ -n "${CFSS_PACKAGE:-}" ] && [ -f "$MOD/plugins/$CFSS_PACKAGE/$HUD" ]; then HUD="$MOD/plugins/$CFSS_PACKAGE/$HUD"
           fi ;;
      esac
    fi
    if [ -n "$HUD" ] && [ -f "$HUD" ]; then ARGS="$ARGS --hud-masks $HUD"; fi
    # round 17: optional SMAA post AA (CFSS_AA=off|smaa ; CFSS_AA_QUALITY=low|high ; CFSS_AA_EDGE=0.10)
    AA="${CFSS_AA:-off}"
    case "$AA" in
      smaa|smaa-low|smaa-high)
        AQ="${CFSS_AA_QUALITY:-low}"
        [ "$AA" = "smaa-high" ] && AQ=high
        [ "$AA" = "smaa-low" ] && AQ=low
        ARGS="$ARGS --aa smaa --aa-quality $AQ"
        [ -n "${CFSS_AA_EDGE:-}" ] && ARGS="$ARGS --aa-edge $CFSS_AA_EDGE"
        ;;
    esac
    [ -n "${CFSS_OVERLAY_TRUSTED:-}" ] && ARGS="$ARGS --overlay-trusted $CFSS_OVERLAY_TRUSTED"
    # round 20: overlay layer votes for the display refresh rate (default 120 Hz; 0 = do not vote)
    FPS="${CFSS_OVERLAY_FPS:-120}"
    [ -n "$FPS" ] && ARGS="$ARGS --overlay-fps $FPS"
    # r21: compat 1 = FIXED_SOURCE（默认由 cfss_rt 内置：1）
    [ -n "${CFSS_OVERLAY_FPS_COMPAT:-}" ] && ARGS="$ARGS --overlay-fps-compat $CFSS_OVERLAY_FPS_COMPAT"
    # round 18: frame generation (mid-frame synthesis) -- needs NPU flow; CFSS_FG=on (default on; CFSS_FG=off to disable)
    FG="${CFSS_FG:-on}"
    case "${CFSS_FEATURE_FRAMEGEN:-0}" in 1|true|on)
      if [ "$FG" != "off" ] && [ "$FG" != "0" ]; then
        ARGS="$ARGS --fg on --fg-maxflow ${CFSS_FG_MAXFLOW:-64}"
        # 默认不自动关 fg：cfss_rt 内置的 --fg-off-if-slow 默认 30 会在冷启动前 2 s（fps 14）误触发把 fg 关掉。
        # 需要的话用 CFSS_FG_OFF_IF_SLOW=<fps> 显式开启。
        ARGS="$ARGS --fg-off-if-slow ${CFSS_FG_OFF_IF_SLOW:-0}"
      fi
      ;;
    esac
    echo "=== $(date) rt_ctl start: $ARGS $*" >> "$LOG"
    sh -c "\"$HERE/cfss_rt\" $ARGS $* >> \"$LOG\" 2>&1 & echo \$! > \"$PIDF\""
    sleep 0.2; echo "started pid=$(cat $PIDF 2>/dev/null)"
    ;;
  stop)
    if [ -f "$PIDF" ]; then p=$(cat "$PIDF" 2>/dev/null); [ -n "$p" ] && kill "$p" 2>/dev/null && echo "stopped pid=$p"; rm -f "$PIDF"; else echo "not running"; fi
    ;;
  status)
    if [ -f "$PIDF" ] && kill -0 "$(cat "$PIDF" 2>/dev/null)" 2>/dev/null; then echo "running pid=$(cat $PIDF)"; else echo "stopped"; fi
    tail -5 "$LOG_DIR/cfss_rt_stats.txt" 2>/dev/null
    ;;
  *) echo "usage: $0 {start|stop|status} [cfss_rt args]"; exit 2;;
esac
