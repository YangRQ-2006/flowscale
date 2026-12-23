#!/system/bin/sh
# CFSS Universal CLI
SELF="$0"
case "$SELF" in
    */*) SELF_DIR="${SELF%/*}" ;;
    *) SELF_DIR="." ;;
esac
CFSS_MODULE_DIR=$(cd "$SELF_DIR/.." 2>/dev/null && pwd)
[ -n "$CFSS_MODULE_DIR" ] || CFSS_MODULE_DIR=/data/adb/modules/cfss_universal
. "$CFSS_MODULE_DIR/common/core.sh"

print_status() {
    cfss_ensure_dirs
    cfss_load_config
    echo "===== FlowScale v$CFSS_VERSION ====="
    _os="Android $(getprop ro.build.version.release) / SDk $(getprop ro.build.version.sdk)"
    [ -n "$(getprop ro.mi.os.version.name 2>/dev/null)" ] && _os="HyperOS $(getprop ro.mi.os.version.name) ($(getprop ro.build.version.release))"
    [ -n "$(getprop ro.build.version.oplusrom 2>/dev/null)" ] && _os="ColorOS ($(getprop ro.build.version.release))"
    echo "OS: $_os"
    echo "Device: $(getprop ro.product.model) | SoC: $(getprop ro.soc.model) | ABI: $(getprop ro.product.cpu.abi)"
    echo "Display: $(wm size 2>/dev/null | tail -1) density $(wm density 2>/dev/null | tail -1)"
    _rm_mode=$(sh "$CFSS_MODULE_DIR/tools/reboot.sh" --dry-run 2>/dev/null | sed -n 's/^MODE=//p' | head -1)
    if [ "$_rm_mode" = "soft" ]; then _root_hint="临时 root，重启请用 cfss.sh reboot（KernelSU soft-reboot）"; else _root_hint="永久 root，重启用 cfss.sh reboot（普通重启）"; fi
    if [ -d /data/adb/ksu ] || [ "$(cat /proc/self/attr/current 2>/dev/null | cut -d: -f3)" = "ksu" ]; then
        echo "Root: KernelSU (uid=$(id -u)) — $_root_hint"
    elif [ -d /data/adb/magisk ]; then
        echo "Root: Magisk (uid=$(id -u))"
    elif [ -d /data/adb/ap ]; then
        echo "Root: APatch (uid=$(id -u))"
    else
        echo "Root: uid=$(id -u)"
    fi
    echo "Safety: 仅写 /data/adb/modules/cfss_universal/data 与模块目录；不修改 /system /vendor /boot /props"
    echo
    echo "--- 配置 ($CFSS_CONFIG) ---"
    echo "ENABLE_BASELINE=$ENABLE_BASELINE ENABLE_BACKENDS=$ENABLE_BACKENDS ALLOW_INJECTION=$ALLOW_INJECTION OVERRIDE_EXISTING_GAME_MODE=$OVERRIDE_EXISTING_GAME_MODE POLL_INTERVAL=$POLL_INTERVAL"
    [ -f "$CFSS_DATA/disable" ] && echo "!! 总开关已关闭（$CFSS_DATA/disable 存在）"
    echo
    echo "--- 已安装插件 ---"
    for _d in "$CFSS_PLUGIN_OVERRIDE"/* "$CFSS_MODULE_DIR"/plugins/*; do
        [ -f "$_d/plugin.conf" ] || continue
        cfss_load_plugin "$_d"
        _src="module"
        case "$_d" in "$CFSS_PLUGIN_OVERRIDE"/*) _src="override" ;; esac
        echo "- $PACKAGE ($DISPLAY_NAME) [$_src] enabled=$PLUGIN_ENABLED baseline=$FEATURE_BASELINE downscale=$BASELINE_DOWNSCALE fps=$BASELINE_FPS sr=$FEATURE_SUPERRES/$SUPER_RES_TIER fg=$FEATURE_FRAMEGEN/${FRAME_GEN_TARGET_FPS}fps/${FRAME_GEN_MULTIPLIER}x rt=$RAY_TRACING_MODE hook=$ALLOW_ANTICHEAT_INJECTION"
        if [ "$PLUGIN_TYPE" = "video" ]; then
            echo "    mode: video plugin (no GameManager baseline)"
        else
            _modes=$(cmd game list-modes "$PACKAGE" 2>/dev/null | head -1)
            echo "    game-mode: $_modes"
        fi
        [ -f "$CFSS_STATE_DIR/$PACKAGE.baseline_applied" ] && echo "    baseline: APPLIED (游戏退出时自动还原)"
        [ -f "$CFSS_STATE_DIR/$PACKAGE.backends" ] && echo "    backends: $(tr '\n' ' ' < "$CFSS_STATE_DIR/$PACKAGE.backends")"
    done
    echo
    echo "--- 当前前台 ---"
    _fg=$(cfss_fg_pkg)
    echo "foreground: ${_fg:-unknown}"
    if [ -f "$CFSS_LOG_DIR/core.log" ]; then
        echo
        echo "--- 最近日志 ---"
        tail -n 12 "$CFSS_LOG_DIR/core.log"
    fi
    echo
    echo "用法: sh $SELF {status|apply <pkg>|revert <pkg>|collect <pkg>|new-plugin <pkg> [名称] [降采样] [fps]|backend-list|disable|enable|logs [n]}"
}

case "$1" in
    status|"")
        print_status
        ;;
    apply)
        [ -n "$2" ] || { echo "usage: cfss.sh apply <package>"; exit 1; }
        cfss_ensure_dirs; cfss_load_config
        _pdir=$(cfss_find_plugin_dir "$2") || { echo "no plugin for $2; run: cfss.sh new-plugin $2"; exit 1; }
        cfss_apply_package "$2" "$_pdir"
        echo "applied: $2 (plugin $_pdir)"
        ;;
    revert)
        [ -n "$2" ] || { echo "usage: cfss.sh revert <package>"; exit 1; }
        cfss_ensure_dirs; cfss_load_config
        cfss_stop_package "$2"
        echo "reverted: $2"
        ;;
    collect)
        shift
        sh "$CFSS_MODULE_DIR/tools/collect_game.sh" "$@"
        ;;
    new-plugin)
        shift
        sh "$CFSS_MODULE_DIR/tools/new_plugin.sh" "$@"
        ;;
    backend-list)
        echo "--- Backends ---"
        for _be in "$CFSS_MODULE_DIR"/backends/*/backend.sh; do
            [ -f "$_be" ] || continue
            _d=$(dirname "$_be"); _id=$(basename "$_d")
            _caps=$(cfss_backend_cap "$_d" CAPABILITIES)
            _hook=$(cfss_backend_cap "$_d" REQUIRES_GAME_HOOK)
            _inj=$(cfss_backend_cap "$_d" ANTICHEAT_INJECTION)
            if sh "$_be" probe >/dev/null 2>&1; then _p="available"; else _p="unavailable"; fi
            echo "- $_id: $_p | caps=$_caps | requires_hook=$_hook | anticheat_injection=$_inj"
        done
        ;;
    disable)
        cfss_ensure_dirs; cfss_load_config
        touch "$CFSS_DATA/disable"
        cfss_stop_all
        echo "已关闭 CFSS（$CFSS_DATA/disable）。重新启用: cfss.sh enable"
        ;;
    enable)
        cfss_ensure_dirs
        rm -f "$CFSS_DATA/disable"
        echo "已移除禁用标记。请重新进入游戏；若要让后台服务立即恢复，可重新获取一次临时 root 或重跑 service.sh。"
        ;;
    logs)
        _n="${2:-50}"
        [ -f "$CFSS_LOG_DIR/core.log" ] && tail -n "$_n" "$CFSS_LOG_DIR/core.log" || echo "no log yet"
        ;;
    export-logs)
        sh "$CFSS_MODULE_DIR/tools/collect_logs.sh" "/sdcard/Download/cfss_universal/logs" "${2:-}"
        ;;
    doctor)
        sh "$CFSS_MODULE_DIR/tools/doctor.sh"
        ;;
    bench)
        sh "$CFSS_MODULE_DIR/tools/webui_api.sh" bench
        ;;
    reboot)
        shift
        sh "$CFSS_MODULE_DIR/tools/reboot.sh" "$@"
        ;;
    videobox)
        shift
        sh "$CFSS_MODULE_DIR/tools/videobox.sh" "$@"
        ;;
    help|-h|--help)
        print_status
        ;;
    *)
        echo "unknown command: $1"
        echo "usage: cfss.sh {status|apply <pkg>|revert <pkg>|collect <pkg>|new-plugin <pkg> [名称] [降采样] [fps]|backend-list|disable|enable|logs [n]}"
        exit 1
        ;;
esac
