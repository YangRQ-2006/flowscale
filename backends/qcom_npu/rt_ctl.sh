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
    ARGS="--stats-file $LOG_DIR/cfss_rt_stats.txt"
    case "${CFSS_FEATURE_SUPERRES:-0}" in 1|true|on) ARGS="$ARGS --sr lite";; esac
    HUD="${CFSS_HUD_MASKS:-}"
    # cfss_rt 只认 {"masks":[[x0,y0,x1,y1],...]}；模块插件的是 {"regions":[{x1,y1,x2,y2,enabled}]} → 转换
    if [ -n "$HUD" ] && [ -f "$HUD" ]; then
        _conv="$LOG_DIR/hud_masks_rt.json"
        if sh "$MOD/tools/hudmasks_rt.sh" "$HUD" "$_conv" 2>/dev/null && [ -s "$_conv" ]; then
            HUD="$_conv"
        fi
    fi
    if [ -n "$HUD" ] && [ -f "$HUD" ]; then ARGS="$ARGS --hud-masks $HUD"; fi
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
