#!/system/bin/sh
# rt_ctl.sh {start|stop|status} [extra cfss_rt args...]
# 读取 context.env（CFSS_CONTEXT_FILE 或 /data/adb/modules/cfss_universal/data/runtime/<pkg>/context.env）
# 里的 CFSS_FEATURE_SUPERRES / CFSS_HUD_MASKS / CFSS_PLUGIN_DIR / CFSS_SUPER_RES_TIER，拼出 cfss_rt 的参数并后台启动。
# stats/log 落在 <module>/data/log/（cfss_rt.log / cfss_rt_stats.txt），pid 在 /data/local/tmp/cfss_rt.pid。
HERE=$(cd "$(dirname "$0")" && pwd)
MOD=$(cd "$HERE/../.." && pwd)
LOG_DIR="$MOD/data/log"; mkdir -p "$LOG_DIR" 2>/dev/null
LOG="$LOG_DIR/cfss_rt.log"; PIDF=/data/local/tmp/cfss_rt.pid
CTX="${CFSS_CONTEXT_FILE:-}"
if [ -z "$CTX" ]; then
  # 自动找：先按 CFSS_PACKAGE 找，否则取最近修改的 context.env
  if [ -n "${CFSS_PACKAGE:-}" ] && [ -f "$MOD/data/runtime/$CFSS_PACKAGE/context.env" ]; then
    CTX="$MOD/data/runtime/$CFSS_PACKAGE/context.env"
  else
    CTX=$(ls -t "$MOD"/data/runtime/*/context.env 2>/dev/null | head -1)
  fi
fi
if [ -n "$CTX" ] && [ -f "$CTX" ]; then
  # 只取需要的键，整体 source 会把 CFSS_RUNTIME_DIR 等也带进来，问题不大
  . "$CTX" 2>/dev/null
fi
case "${1:-}" in
  start)
    shift
    if [ -f "$PIDF" ] && kill -0 "$(cat "$PIDF" 2>/dev/null)" 2>/dev/null; then echo "already running pid=$(cat $PIDF)"; exit 0; fi
    ARGS="--stats-file $LOG_DIR/cfss_rt_stats.txt"
    case "${CFSS_FEATURE_SUPERRES:-0}" in 1|true|on) ARGS="$ARGS --sr lite";; esac
    HUD="${CFSS_HUD_MASKS:-}"
    # 相对名 -> 插件目录下
    case "$HUD" in
      ""|/*) ;;
      *) [ -n "${CFSS_PLUGIN_DIR:-}" ] && HUD="$CFSS_PLUGIN_DIR/$HUD" ;;
    esac
    if [ -n "$HUD" ] && [ -f "$HUD" ]; then
      # r11+ 原生支持 regions；若 cfss_rt 还是旧版（不认 regions）可用 hudmasks_rt.sh 转换
      ARGS="$ARGS --hud-masks $HUD"
    fi
    echo "=== $(date) rt_ctl start (ctx=$CTX): $ARGS $*" >> "$LOG"
    sh -c "\"$HERE/cfss_rt\" $ARGS $* >> \"$LOG\" 2>&1 & echo \$! > \"$PIDF\""
    sleep 0.2; echo "started pid=$(cat "$PIDF" 2>/dev/null)"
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
