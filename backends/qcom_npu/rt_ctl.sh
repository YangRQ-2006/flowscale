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
    # ⚠️ cfss_rt 的 --seconds 默认 10 秒后自动退出（devel 调试用）。常驻运行必须显式给一个长时长，
    #    否则增强只生效 10 秒就没了。CFSS_RT_SECONDS 可覆盖（测试时给 8 之类）。
    ARGS="--stats-file $LOG_DIR/cfss_rt_stats.txt --seconds ${CFSS_RT_SECONDS:-86400}"
    case "${CFSS_FEATURE_SUPERRES:-0}" in 1|true|on) ARGS="$ARGS --sr lite";; esac
    # round 18: frame generation (mid-frame synthesis) when the plugin's FEATURE_FRAMEGEN=1
    # CFSS_FG=off 可在全局配置里强制关掉（默认跟插件走）。CFSS_FG_MAXFLOW 默认 64。
    if [ "${CFSS_FEATURE_FRAMEGEN:-0}" = "1" ] && [ "${CFSS_FG:-on}" != "off" ]; then
      ARGS="$ARGS --fg on --fg-maxflow ${CFSS_FG_MAXFLOW:-64}"
    fi
    HUD="${CFSS_HUD_MASKS:-}"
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
