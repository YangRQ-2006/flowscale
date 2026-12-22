#!/system/bin/sh
# CFSS Universal core library
# 安全边界：只写 /data/adb/modules/cfss_universal/data 与模块自身目录；不触碰 /system /vendor /boot /props。

CFSS_VERSION="0.0.2"
CFSS_DATA="${CFSS_DATA:-/data/adb/modules/cfss_universal/data}"
CFSS_LOG_DIR="$CFSS_DATA/log"
CFSS_STATE_DIR="$CFSS_DATA/state"
CFSS_RUNTIME_ROOT="$CFSS_DATA/runtime"
CFSS_PLUGIN_OVERRIDE="$CFSS_DATA/plugins"
CFSS_CONFIG="$CFSS_DATA/config.conf"

cfss_log() {
    mkdir -p "$CFSS_LOG_DIR" 2>/dev/null
    printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*" >> "$CFSS_LOG_DIR/core.log"
    _sz=$(wc -c < "$CFSS_LOG_DIR/core.log" 2>/dev/null || echo 0)
    if [ "${_sz:-0}" -gt 262144 ]; then
        tail -n 1500 "$CFSS_LOG_DIR/core.log" > "$CFSS_LOG_DIR/core.log.tmp" 2>/dev/null \
            && mv "$CFSS_LOG_DIR/core.log.tmp" "$CFSS_LOG_DIR/core.log"
    fi
}

cfss_ensure_dirs() {
    mkdir -p "$CFSS_DATA" "$CFSS_LOG_DIR" "$CFSS_STATE_DIR" "$CFSS_RUNTIME_ROOT" \
             "$CFSS_PLUGIN_OVERRIDE" "$CFSS_DATA/collected" 2>/dev/null
    if [ ! -f "$CFSS_CONFIG" ]; then
        cat > "$CFSS_CONFIG" <<'EOF'
# FlowScale 全局配置（由 WebUI 或手动编辑，修改后下一轮轮询生效）
ENABLE_BASELINE=1
ENABLE_BACKENDS=1
ALLOW_INJECTION=0
OVERRIDE_EXISTING_GAME_MODE=0
POLL_INTERVAL=3
EOF
    fi
}

cfss_load_config() {
    ENABLE_BASELINE=1
    ENABLE_BACKENDS=1
    ALLOW_INJECTION=0
    OVERRIDE_EXISTING_GAME_MODE=0
    POLL_INTERVAL=3
    VIDEOBOX_PATCH=1
    [ -f "$CFSS_CONFIG" ] && . "$CFSS_CONFIG"
    case "$POLL_INTERVAL" in
        ''|*[!0-9]*) POLL_INTERVAL=3 ;;
    esac
    [ "$POLL_INTERVAL" -lt 1 ] && POLL_INTERVAL=1
    [ "$POLL_INTERVAL" -gt 30 ] && POLL_INTERVAL=30
}

cfss_fg_pkg() {
    _line=$(dumpsys activity activities 2>/dev/null | grep -m1 -E 'topResumedActivity=|mResumedActivity=' | head -1)
    if [ -z "$_line" ]; then
        _line=$(dumpsys window windows 2>/dev/null | grep -m1 -E 'mCurrentFocus=' | head -1)
    fi
    echo "$_line" | sed -n -E 's/.* u[0-9]+ ([^ \/]+)\/.*/\1/p' | head -1
}

cfss_find_plugin_dir() {
    _pkg="$1"
    if [ -f "$CFSS_PLUGIN_OVERRIDE/$_pkg/plugin.conf" ]; then
        echo "$CFSS_PLUGIN_OVERRIDE/$_pkg"
        return 0
    fi
    if [ -f "$CFSS_MODULE_DIR/plugins/$_pkg/plugin.conf" ]; then
        echo "$CFSS_MODULE_DIR/plugins/$_pkg"
        return 0
    fi
    for _d in "$CFSS_PLUGIN_OVERRIDE"/* "$CFSS_MODULE_DIR"/plugins/*; do
        [ -f "$_d/plugin.conf" ] || continue
        if grep -q "^PACKAGE=$_pkg\$" "$_d/plugin.conf" 2>/dev/null; then
            echo "$_d"
            return 0
        fi
    done
    return 1
}

cfss_reset_plugin_vars() {
    PACKAGE=""
    DISPLAY_NAME=""
    PLUGIN_ENABLED=1
    PLUGIN_TYPE="game"
    ENGINE=""
    FEATURE_BASELINE=1
    FEATURE_SUPERRES=0
    FEATURE_FRAMEGEN=0
    BASELINE_DOWNSCALE="0.80"
    BASELINE_FPS="60"
    FRAME_GEN_MULTIPLIER="1"
    FRAME_GEN_TARGET_FPS="60"
    SUPER_RES_TIER="1080p"
    TARGET_MODE="balanced"
    RAY_TRACING_MODE="off"
    VIDEO_FULLSCREEN_ONLY=1
    VIDEO_KEEP_UI=1
    HUD_MASKS="hud_masks.json"
    ALLOW_ANTICHEAT_INJECTION=0
    PLUGIN_NOTES=""
}

cfss_load_plugin() {
    _pdir="$1"
    cfss_reset_plugin_vars
    [ -f "$_pdir/plugin.conf" ] && . "$_pdir/plugin.conf"
    [ -n "$PACKAGE" ] || PACKAGE=$(basename "$_pdir")
    CURRENT_PLUGIN_DIR="$_pdir"
}

cfss_valid_downscale() {
    case "$1" in
        0.3|0.30|0.35|0.4|0.40|0.45|0.5|0.50|0.55|0.6|0.60|0.65|0.7|0.70|0.75|0.8|0.80|0.85|0.9|0.90) return 0 ;;
        *) return 1 ;;
    esac
}

cfss_plugin_sig() {
    echo "$PLUGIN_TYPE|$PLUGIN_ENABLED|$FEATURE_BASELINE|$FEATURE_SUPERRES|$FEATURE_FRAMEGEN|$BASELINE_DOWNSCALE|$BASELINE_FPS|$FRAME_GEN_MULTIPLIER|$FRAME_GEN_TARGET_FPS|$SUPER_RES_TIER|$TARGET_MODE|$RAY_TRACING_MODE|$VIDEO_FULLSCREEN_ONLY|$VIDEO_KEEP_UI|$ALLOW_ANTICHEAT_INJECTION"
}

cfss_write_context() {
    _rt="$1"
    _pdir="$2"
    {
        echo "CFSS_VERSION=$CFSS_VERSION"
        echo "CFSS_PACKAGE=$PACKAGE"
        echo "CFSS_PLUGIN_DIR=$_pdir"
        echo "CFSS_RUNTIME_DIR=$_rt"
        echo "CFSS_PLUGIN_TYPE=$PLUGIN_TYPE"
        echo "CFSS_ENGINE=$ENGINE"
        echo "CFSS_FEATURE_BASELINE=$FEATURE_BASELINE"
        echo "CFSS_FEATURE_SUPERRES=$FEATURE_SUPERRES"
        echo "CFSS_FEATURE_FRAMEGEN=$FEATURE_FRAMEGEN"
        echo "CFSS_FRAME_GEN=$FRAME_GEN_MULTIPLIER"
        echo "CFSS_FRAME_GEN_TARGET_FPS=$FRAME_GEN_TARGET_FPS"
        echo "CFSS_SUPER_RES_TIER=$SUPER_RES_TIER"
        echo "CFSS_TARGET_MODE=$TARGET_MODE"
        echo "CFSS_RAY_TRACING=$RAY_TRACING_MODE"
        echo "CFSS_VIDEO_FULLSCREEN_ONLY=$VIDEO_FULLSCREEN_ONLY"
        echo "CFSS_VIDEO_KEEP_UI=$VIDEO_KEEP_UI"
        echo "CFSS_HUD_MASKS=$HUD_MASKS"
        echo "CFSS_BASELINE_DOWNSCALE=$BASELINE_DOWNSCALE"
        echo "CFSS_BASELINE_FPS=$BASELINE_FPS"
        echo "CFSS_SCREEN_SIZE=$(wm size 2>/dev/null | tail -1)"
        echo "CFSS_ANDROID=$(getprop ro.build.version.release)"
        echo "CFSS_SOC=$(getprop ro.soc.model)"
    } > "$_rt/context.env" 2>/dev/null
}

cfss_backend_cap() {
    _be_dir="$1"
    _key="$2"
    _val=""
    if [ -f "$_be_dir/backend.conf" ]; then
        _val=$(sed -n -E "s/^[[:space:]]*${_key}=(.*)$/\1/p" "$_be_dir/backend.conf" 2>/dev/null | head -1)
        _val=$(echo "$_val" | sed -E 's/^"//; s/"$//')
    fi
    echo "$_val"
}

cfss_revert_baseline() {
    _pkg="$1"
    [ -f "$CFSS_STATE_DIR/$_pkg.baseline_applied" ] || return 0
    _out=$(cmd game reset "$_pkg" 2>&1)
    _rc=$?
    if [ "$_rc" != "0" ]; then
        sleep 1
        _out=$(cmd game reset "$_pkg" 2>&1)
        _rc=$?
    fi
    if [ "$_rc" = "0" ]; then
        rm -f "$CFSS_STATE_DIR/$_pkg.baseline_applied" "$CFSS_STATE_DIR/$_pkg.baseline_sig"
        cfss_log "baseline reverted for $_pkg"
    else
        cfss_log "baseline revert failed for $_pkg rc=$_rc: $_out"
    fi
}

cfss_apply_baseline() {
    _pkg="$1"

    # 功能级 / 全局级开关：关闭时撤销已应用的基线
    if [ "$ENABLE_BASELINE" != "1" ] || [ "$FEATURE_BASELINE" != "1" ]; then
        cfss_revert_baseline "$_pkg"
        return 0
    fi

    _want=0
    if cfss_valid_downscale "$BASELINE_DOWNSCALE"; then
        _want=1
    elif [ -n "$BASELINE_FPS" ] && [ "$BASELINE_FPS" != "disable" ]; then
        _want=1
    fi
    if [ "$_want" != "1" ]; then
        cfss_revert_baseline "$_pkg"
        return 0
    fi

    _sig="$BASELINE_DOWNSCALE|$BASELINE_FPS"
    if [ -f "$CFSS_STATE_DIR/$_pkg.baseline_applied" ]; then
        _old_sig=""
        [ -f "$CFSS_STATE_DIR/$_pkg.baseline_sig" ] && _old_sig=$(cat "$CFSS_STATE_DIR/$_pkg.baseline_sig" 2>/dev/null)
        [ "$_old_sig" = "$_sig" ] && return 0
        # 参数变化：重新设置
        cfss_log "baseline config changed for $_pkg ($_old_sig -> $_sig), re-applying"
    else
        _cur_modes=$(cmd game list-modes "$_pkg" 2>/dev/null)
        if echo "$_cur_modes" | grep -q 'current mode: custom'; then
            if [ "$OVERRIDE_EXISTING_GAME_MODE" != "1" ]; then
                cfss_log "skip baseline for $_pkg: existing custom game mode preserved"
                return 0
            fi
        fi
    fi

    _did=0
    if cfss_valid_downscale "$BASELINE_DOWNSCALE"; then
        if [ -n "$BASELINE_FPS" ] && [ "$BASELINE_FPS" != "disable" ]; then
            _out=$(cmd game set --downscale "$BASELINE_DOWNSCALE" --fps "$BASELINE_FPS" "$_pkg" 2>&1)
            _rc=$?
            cfss_log "cmd game set rc=$_rc: $_out"
            [ "$_rc" = "0" ] && _did=1
        else
            _out=$(cmd game set --downscale "$BASELINE_DOWNSCALE" "$_pkg" 2>&1)
            _rc=$?
            cfss_log "cmd game set rc=$_rc: $_out"
            [ "$_rc" = "0" ] && _did=1
        fi
    elif [ -n "$BASELINE_FPS" ] && [ "$BASELINE_FPS" != "disable" ]; then
        _out=$(cmd game set --fps "$BASELINE_FPS" "$_pkg" 2>&1)
        _rc=$?
        cfss_log "cmd game set rc=$_rc: $_out"
        [ "$_rc" = "0" ] && _did=1
    fi

    _cfg=$(cmd game list-configs "$_pkg" 2>/dev/null)
    if [ "$_did" = "1" ] && echo "$_cfg" | grep -q 'Modes:'; then
        touch "$CFSS_STATE_DIR/$_pkg.baseline_applied"
        echo "$_sig" > "$CFSS_STATE_DIR/$_pkg.baseline_sig"
        cfss_log "baseline applied for $_pkg: downscale=$BASELINE_DOWNSCALE fps=$BASELINE_FPS"
    else
        cfss_log "baseline apply failed for $_pkg"
    fi
}

cfss_apply_backends() {
    _pkg="$1"
    _pdir="$2"
    _rt="$CFSS_RUNTIME_ROOT/$_pkg"
    mkdir -p "$_rt"
    cfss_write_context "$_rt" "$_pdir"
    [ -f "$CFSS_STATE_DIR/$_pkg.backends" ] && rm -f "$CFSS_STATE_DIR/$_pkg.backends"

    [ "$ENABLE_BACKENDS" = "1" ] || return 0

    # 没有开启任何增强功能时不必启动后端
    if [ "$FEATURE_SUPERRES" != "1" ] && [ "$FEATURE_FRAMEGEN" != "1" ] && [ "$RAY_TRACING_MODE" = "off" ]; then
        return 0
    fi

    for _be in "$CFSS_MODULE_DIR"/backends/*/backend.sh; do
        [ -f "$_be" ] || continue
        _be_dir=$(dirname "$_be")
        _be_id=$(basename "$_be_dir")
        _req_hook=$(cfss_backend_cap "$_be_dir" REQUIRES_GAME_HOOK)
        _ac_inj=$(cfss_backend_cap "$_be_dir" ANTICHEAT_INJECTION)

        if [ "$_req_hook" = "1" ] || [ "$_ac_inj" = "1" ]; then
            if [ "$ALLOW_INJECTION" != "1" ] || [ "$ALLOW_ANTICHEAT_INJECTION" != "1" ]; then
                cfss_log "backend $_be_id skipped: game-hook/injection blocked by policy"
                continue
            fi
        fi

        if ! sh "$_be" probe "$_pkg" >/dev/null 2>&1; then
            continue
        fi

        _be_rt="$_rt/$_be_id"
        mkdir -p "$_be_rt"
        CFSS_PACKAGE="$_pkg" \
        CFSS_PLUGIN_DIR="$_pdir" \
        CFSS_RUNTIME_DIR="$_be_rt" \
        CFSS_MODULE_DIR="$CFSS_MODULE_DIR" \
        CFSS_PLUGIN_TYPE="$PLUGIN_TYPE" \
        CFSS_ENGINE="$ENGINE" \
        CFSS_FEATURE_BASELINE="$FEATURE_BASELINE" \
        CFSS_FEATURE_SUPERRES="$FEATURE_SUPERRES" \
        CFSS_FEATURE_FRAMEGEN="$FEATURE_FRAMEGEN" \
        CFSS_FRAME_GEN="$FRAME_GEN_MULTIPLIER" \
        CFSS_FRAME_GEN_TARGET_FPS="$FRAME_GEN_TARGET_FPS" \
        CFSS_SUPER_RES_TIER="$SUPER_RES_TIER" \
        CFSS_TARGET_MODE="$TARGET_MODE" \
        CFSS_RAY_TRACING="$RAY_TRACING_MODE" \
        CFSS_VIDEO_FULLSCREEN_ONLY="$VIDEO_FULLSCREEN_ONLY" \
        CFSS_VIDEO_KEEP_UI="$VIDEO_KEEP_UI" \
        CFSS_HUD_MASKS="$HUD_MASKS" \
        sh "$_be" start "$_pkg" >> "$CFSS_LOG_DIR/backend-$_be_id.log" 2>&1
        if [ $? -eq 0 ]; then
            echo "$_be_id" >> "$CFSS_STATE_DIR/$_pkg.backends"
            cfss_log "backend $_be_id started for $_pkg"
        else
            cfss_log "backend $_be_id failed for $_pkg"
        fi
    done
}

cfss_apply_package() {
    _pkg="$1"
    _pdir="$2"
    cfss_load_plugin "$_pdir"
    if [ "$PLUGIN_ENABLED" != "1" ]; then
        cfss_log "plugin $PACKAGE disabled, reverting"
        cfss_stop_package "$_pkg"
        return 0
    fi
    if [ "$PLUGIN_TYPE" = "video" ]; then
        # 视频应用不使用 GameManager 降采样基线；若之前残留则还原
        FEATURE_BASELINE=0
        cfss_revert_baseline "$_pkg"
        # 把视频应用加入 HyperOS 视频增强白名单（VPP FRC/AIS/DVE），让系统视频超帧/超分对其生效
        if [ "$VIDEOBOX_PATCH" = "1" ] && [ "$FEATURE_SUPERRES" = "1" -o "$FEATURE_FRAMEGEN" = "1" ]; then
            if ! sh "$CFSS_MODULE_DIR/tools/videobox.sh" check "$_pkg" >/dev/null 2>&1; then
                sh "$CFSS_MODULE_DIR/tools/videobox.sh" apply "$_pkg" >/dev/null 2>&1 \
                    && cfss_log "videobox whitelist updated for $_pkg" \
                    || cfss_log "videobox whitelist update failed for $_pkg"
            fi
        fi
    else
        cfss_apply_baseline "$_pkg"
    fi
    cfss_apply_backends "$_pkg" "$_pdir"
}

cfss_stop_package() {
    _pkg="$1"
    if [ -f "$CFSS_STATE_DIR/$_pkg.backends" ]; then
        while IFS= read -r _be_id; do
            [ -n "$_be_id" ] || continue
            _be="$CFSS_MODULE_DIR/backends/$_be_id/backend.sh"
            if [ -f "$_be" ]; then
                CFSS_PACKAGE="$_pkg" CFSS_RUNTIME_DIR="$CFSS_RUNTIME_ROOT/$_pkg/$_be_id" \
                sh "$_be" stop "$_pkg" >> "$CFSS_LOG_DIR/backend-$_be_id.log" 2>&1
            fi
        done < "$CFSS_STATE_DIR/$_pkg.backends"
        rm -f "$CFSS_STATE_DIR/$_pkg.backends"
    fi
    cfss_revert_baseline "$_pkg"
}

cfss_cleanup_stale() {
    _keep="$1"
    for _f in "$CFSS_STATE_DIR"/*.baseline_applied "$CFSS_STATE_DIR"/*.backends; do
        [ -e "$_f" ] || continue
        _p=$(basename "$_f")
        _p=${_p%.baseline_applied}
        _p=${_p%.backends}
        [ "$_p" = "$_keep" ] && continue
        cfss_stop_package "$_p"
    done
}

cfss_stop_all() {
    for _f in "$CFSS_STATE_DIR"/*.baseline_applied "$CFSS_STATE_DIR"/*.backends; do
        [ -e "$_f" ] || continue
        _p=$(basename "$_f")
        _p=${_p%.baseline_applied}
        _p=${_p%.backends}
        cfss_stop_package "$_p"
    done
}

cfss_uninstall() {
    cfss_ensure_dirs
    cfss_stop_all
    rm -rf "$CFSS_DATA" 2>/dev/null
}

core_main() {
    CFSS_MODULE_DIR="$1"
    cfss_ensure_dirs
    cfss_load_config

    _i=0
    while [ "$(getprop sys.boot_completed 2>/dev/null)" != "1" ] && [ "$_i" -lt 60 ]; do
        sleep 2
        _i=$((_i + 1))
    done
    sleep 1

    if [ -f "$CFSS_DATA/disable" ]; then
        cfss_log "core disabled by $CFSS_DATA/disable, exiting"
        return 0
    fi

    cfss_log "service started (module=$CFSS_MODULE_DIR)"
    cfss_cleanup_stale ""
    CURRENT_PKG=""
    LAST_SIG=""

    _cleanup() {
        cfss_log "service stopping, restoring current package"
        [ -n "$CURRENT_PKG" ] && cfss_stop_package "$CURRENT_PKG"
    }
    trap '_cleanup; exit 0' INT TERM HUP

    while true; do
        if [ -f "$CFSS_DATA/disable" ]; then
            [ -n "$CURRENT_PKG" ] && cfss_stop_package "$CURRENT_PKG"
            CURRENT_PKG=""
            LAST_SIG=""
            sleep 5
            continue
        fi
        cfss_load_config
        _fg=$(cfss_fg_pkg)
        if [ "$_fg" != "$CURRENT_PKG" ]; then
            if [ -n "$CURRENT_PKG" ]; then
                cfss_stop_package "$CURRENT_PKG"
                CURRENT_PKG=""
                LAST_SIG=""
            fi
            if [ -n "$_fg" ]; then
                _pdir=$(cfss_find_plugin_dir "$_fg" 2>/dev/null)
                if [ -n "$_pdir" ]; then
                    cfss_load_plugin "$_pdir"
                    if [ "$PLUGIN_ENABLED" = "1" ]; then
                        cfss_log "enter foreground: $_fg ($_pdir)"
                        cfss_apply_package "$_fg" "$_pdir"
                        CURRENT_PKG="$_fg"
                        LAST_SIG=$(cfss_plugin_sig)
                    else
                        cfss_log "foreground $_fg has disabled plugin"
                    fi
                fi
            fi
        elif [ -n "$CURRENT_PKG" ]; then
            # 同一前台内配置变更时热应用（例如 WebUI 修改档位/开关）
            _pdir=$(cfss_find_plugin_dir "$CURRENT_PKG" 2>/dev/null)
            if [ -z "$_pdir" ]; then
                cfss_stop_package "$CURRENT_PKG"
                CURRENT_PKG=""
                LAST_SIG=""
            else
                cfss_load_plugin "$_pdir"
                _sig=$(cfss_plugin_sig)
                if [ "$_sig" != "$LAST_SIG" ]; then
                    cfss_log "plugin config changed for $CURRENT_PKG, re-applying"
                    cfss_apply_package "$CURRENT_PKG" "$_pdir"
                    LAST_SIG="$_sig"
                fi
            fi
        fi
        sleep "$POLL_INTERVAL"
    done
}
