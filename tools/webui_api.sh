#!/system/bin/sh
# FlowScale - KernelSU WebUI API
# 仅通过 allowlist 读写模块配置/状态，不执行任意 JS 传入的命令。
export PATH="/data/adb/ksu/bin:/data/adb/magisk:/system/bin:/system/xbin:$PATH"

SELF="$0"
case "$SELF" in
    */*) SELF_DIR="${SELF%/*}" ;;
    *) SELF_DIR="." ;;
esac
CFSS_MODULE_DIR=$(cd "$SELF_DIR/.." 2>/dev/null && pwd)
[ -n "$CFSS_MODULE_DIR" ] || CFSS_MODULE_DIR=/data/adb/modules/cfss_universal
. "$CFSS_MODULE_DIR/common/core.sh"

fail() {
    echo "ERR=$*"
    exit 1
}

service_running() {
    ps -A 2>/dev/null | grep -q '[c]fss_universal/service.sh'
}

start_service_bg() {
    if service_running; then
        return 0
    fi
    setsid sh "$CFSS_MODULE_DIR/service.sh" >/dev/null 2>&1 &
    sleep 1
}

emit_plugins() {
    _seen=" "
    for _d in "$CFSS_PLUGIN_OVERRIDE"/* "$CFSS_MODULE_DIR"/plugins/*; do
        [ -f "$_d/plugin.conf" ] || continue
        cfss_load_plugin "$_d"
        case "$_seen" in *" $PACKAGE "*) continue ;; esac
        _seen="$_seen$PACKAGE "
        _src="module"
        case "$_d" in "$CFSS_PLUGIN_OVERRIDE"/*) _src="override" ;; esac
        if [ "$PLUGIN_TYPE" = "video" ]; then
            _gm="video plugin (no GameManager baseline)"
            _cfg=""
        else
            _gm=$(cmd game list-modes "$PACKAGE" 2>/dev/null | head -1 | tr '\n' ' ')
            _cfg=$(cmd game list-configs "$PACKAGE" 2>/dev/null | grep -m1 'Modes:' | tr '\n' ' ')
        fi
        _active=0
        [ -f "$CFSS_STATE_DIR/$PACKAGE.baseline_applied" ] && _active=1
        _bes=""
        [ -f "$CFSS_STATE_DIR/$PACKAGE.backends" ] && _bes=$(tr '\n' ' ' < "$CFSS_STATE_DIR/$PACKAGE.backends")
        echo "PLUGIN_BEGIN"
        echo "PACKAGE=$PACKAGE"
        echo "DISPLAY_NAME=$DISPLAY_NAME"
        echo "SOURCE=$_src"
        echo "PLUGIN_TYPE=$PLUGIN_TYPE"
        echo "PLUGIN_ENABLED=$PLUGIN_ENABLED"
        echo "FEATURE_BASELINE=$FEATURE_BASELINE"
        echo "FEATURE_SUPERRES=$FEATURE_SUPERRES"
        echo "FEATURE_FRAMEGEN=$FEATURE_FRAMEGEN"
        echo "BASELINE_DOWNSCALE=$BASELINE_DOWNSCALE"
        echo "BASELINE_FPS=$BASELINE_FPS"
        echo "ADAPTIVE_ENABLED=$ADAPTIVE_ENABLED"
        _alv=$(cat "$CFSS_STATE_DIR/$PACKAGE.adaptive_level" 2>/dev/null || echo 0)
        echo "ADAPTIVE_LEVEL=${_alv:-0}"
        echo "FRAME_GEN_MULTIPLIER=$FRAME_GEN_MULTIPLIER"
        echo "FRAME_GEN_TARGET_FPS=$FRAME_GEN_TARGET_FPS"
        echo "SUPER_RES_TIER=$SUPER_RES_TIER"
        echo "TARGET_MODE=$TARGET_MODE"
        echo "RAY_TRACING_MODE=$RAY_TRACING_MODE"
        echo "VIDEO_FULLSCREEN_ONLY=$VIDEO_FULLSCREEN_ONLY"
        echo "VIDEO_KEEP_UI=$VIDEO_KEEP_UI"
        echo "REFRESH_RATE=$REFRESH_RATE"
        echo "REFRESH_TARGET=$(cfss_refresh_target "$PACKAGE")"
        if [ "$PLUGIN_TYPE" = "video" ]; then
            if sh "$CFSS_MODULE_DIR/tools/videobox.sh" check "$PACKAGE" >/dev/null 2>&1; then
                echo "VIDEOBOX_WHITELISTED=1"
            else
                echo "VIDEOBOX_WHITELISTED=0"
            fi
        else
            echo "VIDEOBOX_WHITELISTED=0"
        fi
        echo "ANTICHEAT_INJECTION=$ALLOW_ANTICHEAT_INJECTION"
        echo "ENGINE=$ENGINE"
        echo "GAME_MODE=$_gm"
        echo "GAME_CONFIG=$_cfg"
        echo "BASELINE_ACTIVE=$_active"
        echo "ACTIVE_BACKENDS=$_bes"
        echo "NOTES=$PLUGIN_NOTES"
        echo "PLUGIN_END"
    done
}

emit_backends() {
    for _be in "$CFSS_MODULE_DIR"/backends/*/backend.sh; do
        [ -f "$_be" ] || continue
        _bd=$(dirname "$_be")
        _id=$(basename "$_bd")
        _name=$(cfss_backend_cap "$_bd" NAME)
        _caps=$(cfss_backend_cap "$_bd" CAPABILITIES)
        _hook=$(cfss_backend_cap "$_bd" REQUIRES_GAME_HOOK)
        _inj=$(cfss_backend_cap "$_bd" ANTICHEAT_INJECTION)
        _avail=0
        sh "$_be" probe >/dev/null 2>&1 && _avail=1
        _perf=""
        if [ "$_avail" = "1" ] && [ "$_id" = "qcom_npu" ]; then
            _perf=$(sh "$_be" status 2>/dev/null | sed -n 's/.*perf_profile=\([a-z_]*\).*/\1/p' | head -1)
        fi
        echo "BACKEND_BEGIN"
        echo "ID=$_id"
        echo "NAME=$_name"
        echo "CAPS=$_caps"
        echo "REQUIRES_GAME_HOOK=$_hook"
        echo "ANTICHEAT_INJECTION=$_inj"
        echo "AVAILABLE=$_avail"
        echo "PERF_PROFILE=$_perf"
        echo "BACKEND_END"
    done
}

emit_daemons() {
    for _pf in /data/local/tmp/cfss_qnn_state/*/qnn_runner_*.pid; do
        [ -f "$_pf" ] || continue
        _pkg_dir=$(dirname "$_pf")
        _pkg=$(basename "$_pkg_dir")
        _pid=$(cat "$_pf" 2>/dev/null)
        _alive=0
        if [ -n "${_pid:-}" ] && [ -d "/proc/$_pid" ]; then _alive=1; fi
        echo "DAEMON_BEGIN"
        echo "PACKAGE=$_pkg"
        echo "PID=${_pid:-0}"
        echo "ALIVE=$_alive"
        echo "DAEMON_END"
    done
}

cmd_reboot_system() {
    _rm=$(sh "$CFSS_MODULE_DIR/tools/reboot.sh" --dry-run 2>/dev/null | sed -n 's/^MODE=//p' | head -1)
    if [ "$_rm" = "soft" ]; then
        # 临时 root：延迟 2 秒走 KernelSU 软重启，保留内核模块与 root
        setsid sh -c 'sleep 2; /data/adb/ksud soft-reboot' >/dev/null 2>&1 &
        echo "OK=soft-scheduled"
    else
        setsid sh -c 'sleep 2; svc power reboot' >/dev/null 2>&1 &
        echo "OK=hard-scheduled"
    fi
}

cmd_preset() {
    _pkg="$1"
    _mode="$2"
    case "$_pkg" in ''|*[!A-Za-z0-9._]*|.*) fail "invalid package" ;; esac
    _pdir=$(cfss_find_plugin_dir "$_pkg" 2>/dev/null) || fail "plugin not found"
    _file="$_pdir/plugin.conf"
    [ -f "$_file" ] || fail "plugin.conf missing"
    case "$_mode" in
        performance) _down=0.70; _fps=45 ;;
        balanced) _down=0.80; _fps=60 ;;
        quality) _down=0.90; _fps=60 ;;
        *) fail "invalid preset mode" ;;
    esac
    set_kv() {
        _k="$1"; _v="$2"
        if grep -q "^$_k=" "$_file" 2>/dev/null; then
            sed -i "s|^$_k=.*|$_k=$_v|" "$_file" || fail "write failed"
        else
            printf '\n%s=%s\n' "$_k" "$_v" >> "$_file" || fail "append failed"
        fi
    }
    set_kv TARGET_MODE "$_mode"
    if [ "$(sed -n 's/^PLUGIN_TYPE=//p' "$_file" | head -1)" != "video" ]; then
        set_kv BASELINE_DOWNSCALE "$_down"
        set_kv BASELINE_FPS "$_fps"
    fi
    echo "OK=preset $_mode downscale=$_down fps=$_fps"
}

cmd_videobox_apply() {
    _pkg="$1"
    case "$_pkg" in ''|*[!A-Za-z0-9._]*|.*) fail "invalid package" ;; esac
    _out=$(sh "$CFSS_MODULE_DIR/tools/videobox.sh" apply "$_pkg" 2>&1)
    _rc=$?
    echo "$_out"
    [ "$_rc" = "0" ] || fail "videobox apply failed"
}

cmd_videobox_revert() {
    _out=$(sh "$CFSS_MODULE_DIR/tools/videobox.sh" revert 2>&1)
    echo "$_out"
}

cmd_history() {
    cfss_thermal_history_get
}

# 一键低功耗模式：所有游戏插件切成 performance 预设并开启温控自适应；保存当前配置以便恢复
cmd_low_power() {
    cfss_ensure_dirs
    _mode="$1"
    case "$_mode" in on|off) ;; *) fail "usage: low-power on|off" ;; esac
    _bak="$CFSS_DATA/low_power_backup"
    if [ "$_mode" = "on" ]; then
        if [ ! -d "$_bak" ]; then
            mkdir -p "$_bak" || fail "backup dir failed"
            for _d in "$CFSS_PLUGIN_OVERRIDE"/* "$CFSS_MODULE_DIR"/plugins/*; do
                [ -f "$_d/plugin.conf" ] || continue
                _p=$(basename "$_d")
                cp -f "$_d/plugin.conf" "$_bak/$_p.conf" 2>/dev/null
            done
        fi
        for _d in "$CFSS_PLUGIN_OVERRIDE"/* "$CFSS_MODULE_DIR"/plugins/*; do
            [ -f "$_d/plugin.conf" ] || continue
            [ "$(basename "$_d")" = "com.miHoYo.Yuanshen" ] && continue
            if [ "$(sed -n 's/^PLUGIN_TYPE=//p' "$_d/plugin.conf" | head -1)" = "video" ]; then
                continue
            fi
            sed -i 's/^BASELINE_DOWNSCALE=.*/BASELINE_DOWNSCALE=0.70/; s/^BASELINE_FPS=.*/BASELINE_FPS=45/; s/^TARGET_MODE=.*/TARGET_MODE="performance"/' "$_d/plugin.conf" 2>/dev/null
        done
        echo "OK=low-power-on"
    else
        if [ -d "$_bak" ]; then
            for _d in "$CFSS_PLUGIN_OVERRIDE"/* "$CFSS_MODULE_DIR"/plugins/*; do
                [ -f "$_d/plugin.conf" ] || continue
                _p=$(basename "$_d")
                [ -f "$_bak/$_p.conf" ] && cp -f "$_bak/$_p.conf" "$_d/plugin.conf" 2>/dev/null
            done
            rm -rf "$_bak"
        fi
        echo "OK=low-power-off"
    fi
}

cmd_history_clear() {
    rm -f "$CFSS_DATA/thermal_history.log" 2>/dev/null
    echo "OK=history-cleared"
}

cmd_bench() {
    # 短时离线跑分：启动临时守护进程，跑一次 Flow + warp + SR，清理临时文件
    cfss_ensure_dirs
    _bin="$CFSS_MODULE_DIR/backends/qcom_npu/cfss_offline"
    [ -x "$_bin" ] || fail "cfss_offline missing; build it on the cloud first"
    sh "$CFSS_MODULE_DIR/backends/qcom_npu/backend.sh" probe com.cfss.bench >/dev/null 2>&1 || fail "NPU probe failed"
    _pkg=com.cfss.bench
    _rt=/data/local/tmp/cfss_qnn_state/$_pkg
    rm -rf "$_rt" /data/local/tmp/cfss_b_out* 2>/dev/null
    sh "$CFSS_MODULE_DIR/backends/qcom_npu/backend.sh" start "$_pkg" >/dev/null 2>&1 || fail "daemon start failed"
    _sock="$_rt/qnn_runner_$_pkg.sock"
    _i=0
    while [ ! -S "$_sock" ] && [ "$_i" -lt 40 ]; do sleep 0.2; _i=$((_i+1)); done
    [ -S "$_sock" ] || { sh "$CFSS_MODULE_DIR/backends/qcom_npu/backend.sh" stop "$_pkg" >/dev/null 2>&1; fail "socket not ready"; }
    sleep 2
    _out=$("$_bin" --ipc "$_sock" --synth --out /data/local/tmp/cfss_b_out 2>/dev/null)
    sh "$CFSS_MODULE_DIR/backends/qcom_npu/backend.sh" stop "$_pkg" >/dev/null 2>&1
    rm -rf "$_rt" /data/local/tmp/cfss_b_out* 2>/dev/null
    echo "BENCH_BEGIN"
    echo "$_out"
    echo "BENCH_END"
}

cmd_state() {
    cfss_ensure_dirs
    cfss_load_config
    echo "CFSS_VERSION=$CFSS_VERSION"
    echo "DEVICE=$(getprop ro.product.model)"
    echo "SOC=$(getprop ro.soc.model)"
    echo "ANDROID=$(getprop ro.build.version.release)"
    _os=$(getprop ro.mi.os.version.name 2>/dev/null)
    [ -n "$_os" ] && echo "OS=HyperOS $_os" || echo "OS=Android $(getprop ro.build.version.release)"
    echo "ROM=$CFSS_ROM_ID"
    echo "ROM_NAME=$CFSS_ROM_NAME"
    cfss_capabilities
    echo "CAP_REFRESH=$CAP_REFRESH"
    echo "CAP_VDISPLAY=$CAP_VDISPLAY"
    echo "CAP_OVERLAY=$CAP_OVERLAY"
    echo "CAP_GAMEMODE=$CAP_GAMEMODE"
    echo "CAP_THERMAL=$CAP_THERMAL"
    if [ -d /data/adb/ksu ] || [ "$(cut -d: -f3 /proc/self/attr/current 2>/dev/null)" = "ksu" ]; then
        echo "ROOT=KernelSU"
    elif [ -d /data/adb/magisk ]; then
        echo "ROOT=Magisk"
    else
        echo "ROOT=unknown"
    fi
    [ -f "$CFSS_DATA/disable" ] && echo "DISABLED=1" || echo "DISABLED=0"
    echo "ENABLE_BASELINE=$ENABLE_BASELINE"
    echo "ENABLE_BACKENDS=$ENABLE_BACKENDS"
    echo "ALLOW_INJECTION=$ALLOW_INJECTION"
    echo "OVERRIDE_EXISTING_GAME_MODE=$OVERRIDE_EXISTING_GAME_MODE"
    echo "POLL_INTERVAL=$POLL_INTERVAL"
    echo "VIDEOBOX_PATCH=$VIDEOBOX_PATCH"
    echo "FORCE_HIGH_REFRESH=$FORCE_HIGH_REFRESH"
    echo "ADAPTIVE_REFRESH=$ADAPTIVE_REFRESH"
    echo "REFRESH_TARGET=$(cfss_refresh_target "$(cfss_fg_pkg)")"
    echo "FOREGROUND=$(cfss_fg_pkg)"
    if service_running; then echo "SERVICE_RUNNING=1"; else echo "SERVICE_RUNNING=0"; fi
    _rm=$(sh "$CFSS_MODULE_DIR/tools/reboot.sh" --dry-run 2>/dev/null | sed -n 's/^MODE=//p' | head -1)
    if [ "$_rm" = "soft" ]; then
        echo "ROOT_MODE=temp"
        echo "REBOOT_MODE=soft"
    else
        echo "ROOT_MODE=permanent"
        echo "REBOOT_MODE=hard"
    fi
    cfss_thermal_read
    echo "THERMAL_STATUS=$THERMAL_STATUS"
    echo "SKIN_TEMP=$SKIN_TEMP"
    echo "CPU_TEMP=$CPU_TEMP"
    echo "GPU_TEMP=$GPU_TEMP"
    echo "NPU_TEMP=$NPU_TEMP"
    echo "BATTERY_TEMP=$BATTERY_TEMP"
    _rr=$(dumpsys display 2>/dev/null | sed -n 's/.*renderFrameRate \([0-9.]*\).*/\1/p' | head -1)
    echo "REFRESH_RATE=${_rr:-0}"
    # 功耗/频率指标
    _cur=$(cat /sys/class/power_supply/battery/current_now 2>/dev/null)
    _volt=$(cat /sys/class/power_supply/battery/voltage_now 2>/dev/null)
    _bat_status=$(dumpsys battery 2>/dev/null | sed -n 's/^[ \t]*status: \([0-9]*\).*/\1/p' | head -1)
    _pwr=0
    case "${_cur:-}" in ''|*[!0-9-]*) _cur=0 ;; esac
    case "${_volt:-}" in ''|*[!0-9]*) _volt=0 ;; esac
    abs_cur=${_cur#-}
    _pwr=$((abs_cur / 1000 * _volt / 1000000))
    [ "$_volt" -gt 10000000 ] && _pwr=$((abs_cur / 1000 * _volt / 10000000))
    echo "BATTERY_CURRENT_MA=$((abs_cur / 1000))"
    echo "BATTERY_POWER_MW=$_pwr"
    echo "BATTERY_CHARGING=$([ "${_bat_status:-1}" = "2" ] && echo 1 || echo 0)"
    _gclk=$(cat /sys/class/kgsl/kgsl-3d0/gpuclk 2>/dev/null)
    case "${_gclk:-}" in ''|*[!0-9]*) _gclk=0 ;; esac
    echo "GPU_FREQ_MHZ=$((_gclk / 1000000))"
    _gbusy=$(awk '{if ($1+$2>0) printf "%d", $1*100/($1+$2); else printf "0"}' /sys/class/kgsl/kgsl-3d0/gpubusy 2>/dev/null)
    [ -n "$_gbusy" ] || _gbusy=0
    echo "GPU_BUSY=$_gbusy"
    emit_plugins
    emit_backends
    emit_daemons
    echo "HISTORY_BEGIN"
    cfss_thermal_history_get | tail -n 40
    echo "HISTORY_END"
}

cmd_set_global() {
    _k="$1"
    _v="$2"
    case "$_k" in
        ENABLE_BASELINE|ENABLE_BACKENDS|ALLOW_INJECTION|OVERRIDE_EXISTING_GAME_MODE|VIDEOBOX_PATCH|FORCE_HIGH_REFRESH|ADAPTIVE_REFRESH)
            case "$_v" in 0|1) ;; *) fail "invalid $_k value" ;; esac
            ;;
        POLL_INTERVAL)
            case "$_v" in ''|*[!0-9]*) fail "invalid POLL_INTERVAL" ;; esac
            [ "$_v" -ge 1 ] && [ "$_v" -le 30 ] || fail "POLL_INTERVAL out of range"
            ;;
        *) fail "key not allowed" ;;
    esac
    cfss_ensure_dirs
    cfss_load_config
    case "$_k" in
        ENABLE_BASELINE) ENABLE_BASELINE="$_v" ;;
        ENABLE_BACKENDS) ENABLE_BACKENDS="$_v" ;;
        ALLOW_INJECTION) ALLOW_INJECTION="$_v" ;;
        OVERRIDE_EXISTING_GAME_MODE) OVERRIDE_EXISTING_GAME_MODE="$_v" ;;
        POLL_INTERVAL) POLL_INTERVAL="$_v" ;;
        VIDEOBOX_PATCH) VIDEOBOX_PATCH="$_v" ;;
        FORCE_HIGH_REFRESH) FORCE_HIGH_REFRESH="$_v" ;;
        ADAPTIVE_REFRESH) ADAPTIVE_REFRESH="$_v" ;;
    esac
    {
        echo "# FlowScale 全局配置（由 WebUI 或手动编辑，修改后下一轮轮询生效）"
        echo "ENABLE_BASELINE=$ENABLE_BASELINE"
        echo "ENABLE_BACKENDS=$ENABLE_BACKENDS"
        echo "ALLOW_INJECTION=$ALLOW_INJECTION"
        echo "OVERRIDE_EXISTING_GAME_MODE=$OVERRIDE_EXISTING_GAME_MODE"
        echo "POLL_INTERVAL=$POLL_INTERVAL"
        echo "VIDEOBOX_PATCH=$VIDEOBOX_PATCH"
        echo "FORCE_HIGH_REFRESH=$FORCE_HIGH_REFRESH"
        echo "ADAPTIVE_REFRESH=$ADAPTIVE_REFRESH"
    } > "$CFSS_CONFIG.tmp" && mv "$CFSS_CONFIG.tmp" "$CFSS_CONFIG"
    echo "OK=$_k=$_v"
}

cmd_toggle_module() {
    cfss_ensure_dirs
    cfss_load_config
    case "$1" in
        0)
            touch "$CFSS_DATA/disable"
            cfss_stop_all
            echo "OK=disabled"
            ;;
        1)
            rm -f "$CFSS_DATA/disable"
            start_service_bg
            echo "OK=enabled"
            ;;
        *) fail "usage: toggle-module 0|1" ;;
    esac
}

cmd_set_plugin() {
    _pkg="$1"
    _k="$2"
    _v="$3"
    case "$_pkg" in ''|*[!A-Za-z0-9._]*|.*) fail "invalid package" ;; esac
    _pdir=$(cfss_find_plugin_dir "$_pkg" 2>/dev/null) || fail "plugin not found"
    _file="$_pdir/plugin.conf"
    [ -f "$_file" ] || fail "plugin.conf missing"

    case "$_k" in
        PLUGIN_ENABLED|FEATURE_BASELINE|FEATURE_SUPERRES|FEATURE_FRAMEGEN|ADAPTIVE_ENABLED|VIDEO_FULLSCREEN_ONLY|VIDEO_KEEP_UI)
            case "$_v" in 0|1) ;; *) fail "invalid $_k value" ;; esac
            ;;
        PLUGIN_TYPE)
            case "$_v" in game|video) ;; *) fail "invalid PLUGIN_TYPE" ;; esac
            ;;
        BASELINE_DOWNSCALE)
            case "$_v" in disable) ;; *) cfss_valid_downscale "$_v" || fail "invalid BASELINE_DOWNSCALE" ;; esac
            ;;
        BASELINE_FPS)
            case "$_v" in
                disable) ;;
                ''|*[!0-9]*) fail "invalid BASELINE_FPS" ;;
                *) [ "$_v" -ge 24 ] && [ "$_v" -le 144 ] || fail "BASELINE_FPS out of range" ;;
            esac
            ;;
        FRAME_GEN_MULTIPLIER)
            case "$_v" in 1|2|3|4) ;; *) fail "invalid FRAME_GEN_MULTIPLIER" ;; esac
            ;;
        FRAME_GEN_TARGET_FPS)
            case "$_v" in 60|90|120|144) ;; *) fail "invalid FRAME_GEN_TARGET_FPS" ;; esac
            ;;
        SUPER_RES_TIER)
            case "$_v" in 960p|1080p|2k) ;; *) fail "invalid SUPER_RES_TIER" ;; esac
            ;;
        TARGET_MODE)
            case "$_v" in performance|balanced|quality) ;; *) fail "invalid TARGET_MODE" ;; esac
            ;;
        RAY_TRACING_MODE)
            case "$_v" in off|screen_space) ;; *) fail "invalid RAY_TRACING_MODE" ;; esac
            ;;
        REFRESH_RATE)
            case "$_v" in auto|auto_hz|AUTO|disable) ;; *[!0-9.]*) fail "invalid REFRESH_RATE" ;; esac
            ;;
        *) fail "key not allowed" ;;
    esac

    if grep -q "^$_k=" "$_file" 2>/dev/null; then
        sed -i "s|^$_k=.*|$_k=$_v|" "$_file" || fail "write failed"
    else
        printf '\n%s=%s\n' "$_k" "$_v" >> "$_file" || fail "append failed"
    fi
    echo "OK=$_k=$_v"
}

cmd_apply() {
    _pkg="$1"
    case "$_pkg" in ''|*[!A-Za-z0-9._]*|.*) fail "invalid package" ;; esac
    cfss_ensure_dirs
    cfss_load_config
    _pdir=$(cfss_find_plugin_dir "$_pkg" 2>/dev/null) || fail "plugin not found"
    cfss_apply_package "$_pkg" "$_pdir"
    echo "OK=applied"
}

cmd_revert() {
    _pkg="$1"
    case "$_pkg" in ''|*[!A-Za-z0-9._]*|.*) fail "invalid package" ;; esac
    cfss_ensure_dirs
    cfss_load_config
    cfss_stop_package "$_pkg"
    echo "OK=reverted"
}

cmd_delete_plugin() {
    _pkg="$1"
    case "$_pkg" in ''|*[!A-Za-z0-9._]*|.*) fail "invalid package" ;; esac
    _dir="$CFSS_PLUGIN_OVERRIDE/$_pkg"
    if [ ! -f "$_dir/plugin.conf" ]; then
        fail "only override plugins in data/plugins can be deleted"
    fi
    cfss_ensure_dirs
    cfss_load_config
    cfss_stop_package "$_pkg"
    rm -rf "$_dir" || fail "delete failed"
    rm -f "$CFSS_STATE_DIR/$_pkg.baseline_applied" "$CFSS_STATE_DIR/$_pkg.baseline_sig" "$CFSS_STATE_DIR/$_pkg.backends" 2>/dev/null
    echo "OK=deleted $_pkg"
}

cmd_list_packages() {
    pm list packages -3 2>/dev/null | sed -n 's/^package://p' | sort -u | while IFS= read -r _p; do
        [ -n "$_p" ] && echo "PKG=$_p"
    done
}

cmd_new_plugin() {
    _pkg="$1"
    _name="$2"
    _down="${3:-0.80}"
    _fps="${4:-60}"
    _type="${5:-game}"
    case "$_pkg" in ''|*[!A-Za-z0-9._]*|.*) fail "invalid package" ;; esac
    case "$_type" in game|video) ;; *) fail "invalid plugin type" ;; esac
    _name=$(printf '%s' "$_name" | tr -d '"$`\\\n\r' | cut -c1-40)
    [ -n "$_name" ] || _name="$_pkg"
    cfss_ensure_dirs
    _out=$(FORCE=1 sh "$CFSS_MODULE_DIR/tools/new_plugin.sh" "$_pkg" "$_name" "$_down" "$_fps" "$_type" 2>&1)
    _rc=$?
    echo "$_out"
    [ "$_rc" = "0" ] || fail "new-plugin failed"
}

cmd_collect() {
    _pkg="$1"
    case "$_pkg" in ''|*[!A-Za-z0-9._]*|.*) fail "invalid package" ;; esac
    sh "$CFSS_MODULE_DIR/tools/collect_game.sh" "$_pkg" 2>&1
}

cmd_export_logs() {
    # 一键采集设备环境/模块状态/后端日志 → /sdcard/Download/cfss_universal/logs/
    _out=$(sh "$CFSS_MODULE_DIR/tools/collect_logs.sh" "/sdcard/Download/cfss_universal/logs" 2>&1 | tail -1)
    echo "LOGS=$_out"
}

cmd_logs() {
    _n="${1:-80}"
    case "$_n" in ''|*[!0-9]*) _n=80 ;; esac
    [ "$_n" -gt 300 ] && _n=300
    [ -f "$CFSS_LOG_DIR/core.log" ] && tail -n "$_n" "$CFSS_LOG_DIR/core.log" || echo "(暂无日志)"
}

cmd_probe_npu() {
    sh "$CFSS_MODULE_DIR/tools/npu_probe.sh" "$CFSS_DATA/npu_report.txt" 2>&1
}

cmd_restart_service() {
    _svc="$CFSS_MODULE_DIR/service.sh"
    # 1) 优先按 pid 文件精确结束
    if [ -f "$CFSS_DATA/service.pid" ]; then
        _old=$(cat "$CFSS_DATA/service.pid" 2>/dev/null)
        if [ -n "${_old:-}" ] && [ "$_old" != "$$" ] && [ -d "/proc/$_old" ]; then
            kill "$_old" 2>/dev/null
        fi
    fi
    # 2) 兜底：ps 一次筛出以 service.sh 为最后一个参数的进程，避免误杀包含该字符串的命令行
    for _pid in $(ps -A 2>/dev/null | awk -v svc="$_svc" '$NF == svc {print $1}'); do
        [ -n "$_pid" ] || continue
        [ "$_pid" = "$$" ] && continue
        [ "$_pid" = "$PPID" ] && continue
        kill "$_pid" 2>/dev/null
    done
    _w=0
    while [ $_w -lt 10 ]; do
        _alive=0
        for _pid in $(ps -A 2>/dev/null | awk -v svc="$_svc" '$NF == svc {print $1}'); do
            [ "$_pid" != "$$" ] && [ "$_pid" != "$PPID" ] && _alive=1
        done
        [ "$_alive" = "0" ] && break
        sleep 0.3
        _w=$((_w+1))
    done
    rm -f "$CFSS_DATA/service.pid" 2>/dev/null
    setsid sh "$_svc" >/dev/null 2>&1 &
    _w=0
    while [ $_w -lt 20 ]; do
        if service_running; then echo "OK=restarted"; return 0; fi
        sleep 0.5
        _w=$((_w+1))
    done
    fail "service not running"
}

case "$1" in
    state) cmd_state ;;
    set-global) cmd_set_global "$2" "$3" ;;
    toggle-module) cmd_toggle_module "$2" ;;
    set-plugin) cmd_set_plugin "$2" "$3" "$4" ;;
    apply) cmd_apply "$2" ;;
    revert) cmd_revert "$2" ;;
    delete-plugin) cmd_delete_plugin "$2" ;;
    list-packages) cmd_list_packages ;;
    new-plugin) cmd_new_plugin "$2" "$3" "$4" "$5" "$6" ;;
    collect) cmd_collect "$2" ;;
    logs) cmd_logs "$2" ;;
    export-logs) cmd_export_logs ;;
    probe-npu) cmd_probe_npu ;;
    bench) cmd_bench ;;
    preset) cmd_preset "$2" "$3" ;;
    low-power) cmd_low_power "$2" ;;
    history) cmd_history ;;
    history-clear) cmd_history_clear ;;
    videobox-apply) cmd_videobox_apply "$2" ;;
    videobox-revert) cmd_videobox_revert ;;
    reboot-system) cmd_reboot_system ;;
    restart-service) cmd_restart_service ;;
    *) fail "unknown command" ;;
esac
