#!/system/bin/sh
# CFSS Universal core library
# 安全边界：只写 /data/adb/modules/cfss_universal/data 与模块自身目录；不触碰 /system /vendor /boot /props。

CFSS_VERSION="0.0.6"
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
    FORCE_HIGH_REFRESH=0
    ADAPTIVE_REFRESH=1
    REFRESH_DEFAULT=auto
    AA_MODE=off
    AA_QUALITY=low
    AA_EDGE=0.10
    CFSS_RT_OVERLAY=layer
    CFSS_OVERLAY_TRUSTED=both
    [ -f "$CFSS_CONFIG" ] && . "$CFSS_CONFIG"
    case "$POLL_INTERVAL" in
        ''|*[!0-9]*) POLL_INTERVAL=3 ;;
    esac
    [ "$POLL_INTERVAL" -lt 1 ] && POLL_INTERVAL=1
    [ "$POLL_INTERVAL" -gt 30 ] && POLL_INTERVAL=30
    if [ -z "${CFSS_ROM_LOADED:-}" ]; then cfss_rom_load; CFSS_ROM_LOADED=1; fi
}

# ---- 多 ROM 适配（roms/<id>/rom.profile + profile.conf） ------------------------
cfss_rom_defaults() {
    CFSS_ROM_ID="default"
    CFSS_ROM_NAME="Default"
    REFRESH_SETTINGS="system:peak_refresh_rate system:min_refresh_rate"
    REFRESH_DISPLAY_CMD=""
    REFRESH_NEEDS_NUDGE=0
    REFRESH_SMART_FPS_SETTING=""
    REFRESH_LOCK_TO_MAX_ON_ENTER=1
    GAMEMODE_SUPPORTED=0
    VIDEOBOX_PATH=""
    THERMAL_SOURCE=thermalservice
    HAS_VDISPLAY=1
    HAS_SURFACECONTROL_LAYER=0
    HAS_USER_PREFERRED_MODE=0
    HAS_APPOP_OVERLAY=1
}

# 按 rom.profile 的 MATCH_PROP / MATCH_PROP_CONTAINS / MATCH_ANDROID / PRIORITY 匹配
cfss_rom_load() {
    cfss_rom_defaults
    _base="$CFSS_MODULE_DIR/roms"
    [ -d "$_base" ] || return 0
    _best="" ; _best_pri=-1
    for _d in "$_base"/*; do
        [ -f "$_d/rom.profile" ] || continue
        _id=$(basename "$_d")
        MP=""; MC=""; MA=""; PR=0; MATCH_PROP=""; MATCH_PROP_CONTAINS=""; MATCH_ANDROID=""; PRIORITY=0
        . "$_d/rom.profile" 2>/dev/null || true
        MP="${MATCH_PROP:-}"; MC="${MATCH_PROP_CONTAINS:-}"; MA="${MATCH_ANDROID:-}"; PR="${PRIORITY:-0}"
        [ "$_id" = "default" ] && continue
        _ok=1
        if [ -n "${MP:-}" ]; then
            _v=$(getprop "$MP" 2>/dev/null)
            [ -n "$_v" ] || _ok=0
            if [ "$_ok" = "1" ] && [ -n "${MC:-}" ]; then
                case "$_v" in *"$MC"*) ;; *) _ok=0 ;; esac
            fi
        fi
        if [ "$_ok" = "1" ] && [ -n "${MA:-}" ]; then
            _sdk=$(getprop ro.build.version.sdk 2>/dev/null)
            _want=$(echo "$MA" | sed 's/>=//')
            case "$MA" in ">="*) [ "${_sdk:-0}" -ge "${_want:-0}" ] 2>/dev/null || _ok=0 ;; esac
        fi
        [ "$_ok" = "1" ] || continue
        [ "${PR:-0}" -gt "$_best_pri" ] 2>/dev/null && { _best_pri=${PR:-0}; _best="$_id"; }
    done
    [ -n "$_best" ] || _best="default"
    if [ -f "$_base/$_best/rom.profile" ]; then
        . "$_base/$_best/rom.profile" 2>/dev/null || true
    fi
    [ -f "$_base/$_best/profile.conf" ] && . "$_base/$_best/profile.conf" 2>/dev/null || true
    CFSS_ROM_ID="$_best"
    cfss_log "rom profile: $CFSS_ROM_ID (${CFSS_ROM_NAME:-$CFSS_ROM_ID})"
}

# 能力探测：CAP_* 0/1（供 state/WebUI/后端 context 使用）
cfss_capabilities() {
    CAP_REFRESH=0; CAP_VDISPLAY=0; CAP_OVERLAY=0; CAP_GAMEMODE=0; CAP_THERMAL=0; CAP_NPU=0
    settings get system peak_refresh_rate >/dev/null 2>&1 && CAP_REFRESH=1
    [ -x /system/bin/cmd ] && CAP_REFRESH=1
    _sdk=$(getprop ro.build.version.sdk 2>/dev/null); [ "${_sdk:-0}" -ge 33 ] 2>/dev/null && CAP_VDISPLAY=1
    [ -x /system/bin/app_process ] && CAP_VDISPLAY=1
    [ "${HAS_SURFACECONTROL_LAYER:-0}" = "1" ] && CAP_OVERLAY=1
    [ "${GAMEMODE_SUPPORTED:-0}" = "1" ] && { cmd game list-modes com.miHoYo.Yuanshen >/dev/null 2>&1 && CAP_GAMEMODE=1; }
    dumpsys thermalservice 2>/dev/null | grep -q 'Thermal Status:' && CAP_THERMAL=1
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
    ADAPTIVE_ENABLED="0"
    FRAME_GEN_MULTIPLIER="1"
    FRAME_GEN_TARGET_FPS="60"
    SUPER_RES_TIER="1080p"
    TARGET_MODE="balanced"
    RAY_TRACING_MODE="off"
    VIDEO_FULLSCREEN_ONLY=1
    VIDEO_KEEP_UI=1
    HUD_MASKS="hud_masks.json"
    ALLOW_ANTICHEAT_INJECTION=0
    REFRESH_RATE="auto"
    PLUGIN_NOTES=""
}

cfss_load_plugin() {
    _pdir="$1"
    cfss_reset_plugin_vars
    [ -f "$_pdir/plugin.conf" ] && . "$_pdir/plugin.conf"
    [ -n "$PACKAGE" ] || PACKAGE=$(basename "$_pdir")
    CURRENT_PLUGIN_DIR="$_pdir"
    cfss_profile_load "$PACKAGE"
}

cfss_valid_downscale() {
    case "$1" in
        0.3|0.30|0.35|0.4|0.40|0.45|0.5|0.50|0.55|0.6|0.60|0.65|0.7|0.70|0.75|0.8|0.80|0.85|0.9|0.90) return 0 ;;
        *) return 1 ;;
    esac
}

# ---- per-game profile (P4): data/profiles/<pkg>.json -----------------------
# 无 profile 零开销：只做一次 [ -f ] 判断，不 fork 任何进程。
# 有 profile 时把其中可用字段写回插件变量（仅当字段非空），并在 context.env 里
# 追加 CFSS_AA / CFSS_PROFILE。source.engine 仅允许单机 / Unity Mono / 开源引擎，
# 且必须 risk=high + enabled=false；带 source.engine 的 profile 一律忽略。
CFSS_AA="off"
CFSS_AA_QUALITY="low"
CFSS_AA_EDGE=""
CFSS_PROFILE=""
cfss_profile_load() {
    _pkg="$1"
    CFSS_AA="off"; CFSS_AA_QUALITY="low"; CFSS_AA_EDGE=""; CFSS_PROFILE=""
    _pf="$CFSS_MODULE_DIR/data/profiles/$_pkg.json"
    [ -f "$_pf" ] || return 0
    _ps="$CFSS_MODULE_DIR/tools/profile.sh"
    [ -f "$_ps" ] || return 0
    CFSS_PROFILE="$_pf"
    _se=$(sh "$_ps" "$_pkg" source.engine 2>/dev/null)
    if [ -n "$_se" ] && [ "$_se" != "none" ]; then
        _sr=$(sh "$_ps" "$_pkg" source.risk 2>/dev/null)
        _sen=$(sh "$_ps" "$_pkg" source.enabled 2>/dev/null)
        if [ "$_sr" != "high" ] || [ "$_sen" = "true" ] || [ "$_sen" = "1" ]; then
            cfss_log "profile $_pkg: source.engine=$_se ignored (requires risk=high and enabled=false)"
        else
            cfss_log "profile $_pkg: source.engine=$_se present, risky adapters are disabled in this build"
        fi
    fi
    _v=$(sh "$_ps" "$_pkg" aa 2>/dev/null)
    case "$_v" in off|smaa) CFSS_AA="$_v" ;; esac
    _v=$(sh "$_ps" "$_pkg" aa_quality 2>/dev/null)
    case "$_v" in low|high) CFSS_AA_QUALITY="$_v" ;; esac
    _v=$(sh "$_ps" "$_pkg" aa_edge 2>/dev/null)
    case "$_v" in ''|*[!0-9.]*) ;; *) CFSS_AA_EDGE="$_v" ;; esac
    _v=$(sh "$_ps" "$_pkg" downscale 2>/dev/null)
    if [ -n "$_v" ] && { [ "$_v" = "disable" ] || cfss_valid_downscale "$_v"; }; then BASELINE_DOWNSCALE="$_v"; fi
    _v=$(sh "$_ps" "$_pkg" fps 2>/dev/null)
    case "$_v" in disable) BASELINE_FPS="disable" ;; ''|*[!0-9]*) ;; *) [ "$_v" -ge 24 ] && [ "$_v" -le 144 ] && BASELINE_FPS="$_v" ;; esac
    _v=$(sh "$_ps" "$_pkg" sr 2>/dev/null)
    case "$_v" in lite) FEATURE_SUPERRES=1 ;; off) FEATURE_SUPERRES=0 ;; esac
    _v=$(sh "$_ps" "$_pkg" refresh_rate 2>/dev/null)
    case "$_v" in auto|auto_hz|AUTO|disable|''|*[!0-9.]*) ;; *) REFRESH_RATE="$_v" ;; esac
    return 0
}

cfss_plugin_sig() {
    echo "$PLUGIN_TYPE|$PLUGIN_ENABLED|$FEATURE_BASELINE|$FEATURE_SUPERRES|$FEATURE_FRAMEGEN|$BASELINE_DOWNSCALE|$BASELINE_FPS|$ADAPTIVE_ENABLED|$FRAME_GEN_MULTIPLIER|$FRAME_GEN_TARGET_FPS|$SUPER_RES_TIER|$TARGET_MODE|$RAY_TRACING_MODE|$VIDEO_FULLSCREEN_ONLY|$VIDEO_KEEP_UI|$ALLOW_ANTICHEAT_INJECTION|$REFRESH_RATE|${CFSS_AA:-off}"
}

cfss_write_context() {
    cfss_capabilities
    _rt="$1"
    _pdir="$2"
    {
        echo "CFSS_VERSION=$CFSS_VERSION"
        echo "CFSS_PACKAGE=$PACKAGE"
        echo "CFSS_PLUGIN_DIR=$_pdir"
        echo "CFSS_RUNTIME_DIR=$_rt"
        echo "CFSS_PLUGIN_TYPE=$PLUGIN_TYPE"
        echo "CFSS_ADAPTIVE=$ADAPTIVE_ENABLED"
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
        echo "CFSS_REFRESH_RATE=$REFRESH_RATE"
        echo "CFSS_BASELINE_DOWNSCALE=$BASELINE_DOWNSCALE"
        echo "CFSS_BASELINE_FPS=$BASELINE_FPS"
        echo "CFSS_SCREEN_SIZE=$(wm size 2>/dev/null | tail -1)"
        echo "CFSS_ANDROID=$(getprop ro.build.version.release)"
        echo "CFSS_SOC=$(getprop ro.soc.model)"
        echo "CFSS_ROM_ID=$CFSS_ROM_ID"
        echo "CFSS_ROM_NAME=$CFSS_ROM_NAME"
        echo "CFSS_CAP_REFRESH=$CAP_REFRESH"
        echo "CFSS_CAP_VDISPLAY=$CAP_VDISPLAY"
        echo "CFSS_CAP_OVERLAY=$CAP_OVERLAY"
        echo "CFSS_AA=${CFSS_AA:-off}"
        echo "CFSS_AA_QUALITY=${CFSS_AA_QUALITY:-low}"
        echo "CFSS_AA_EDGE=${CFSS_AA_EDGE:-}"
        echo "CFSS_OVERLAY_TRUSTED=${CFSS_OVERLAY_TRUSTED:-}"
        echo "CFSS_PROFILE=${CFSS_PROFILE:-}"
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

cfss_thermal_read() {
    _ts=$(dumpsys thermalservice 2>/dev/null)
    THERMAL_STATUS=$(echo "$_ts" | sed -n 's/^Thermal Status: \([0-9]*\).*/\1/p' | head -1)
    [ -n "$THERMAL_STATUS" ] || THERMAL_STATUS=0
    SKIN_TEMP=$(echo "$_ts" | awk -F'mValue=' '/mName=skin/ {split($2,a,","); v=a[1]+0; if (v>m) m=v} END {if (m=="") print 0; else printf "%.1f", m}')
    CPU_TEMP=$(echo "$_ts" | awk -F'mValue=' '/mName=CPU0/ {split($2,a,","); v=a[1]+0; if (v>m) m=v} END {if (m=="") print 0; else printf "%.1f", m}')
    GPU_TEMP=$(echo "$_ts" | awk -F'mValue=' '/mName=GPU0/ {split($2,a,","); v=a[1]+0; if (v>m) m=v} END {if (m=="") print 0; else printf "%.1f", m}')
    NPU_TEMP=$(echo "$_ts" | awk -F'mValue=' '/mName=nsp7/ {split($2,a,","); v=a[1]+0; if (v>m) m=v} END {if (m=="") print 0; else printf "%.1f", m}')
    _bt=$(dumpsys battery 2>/dev/null | sed -n 's/^[ \t]*temperature: \([0-9]*\).*/\1/p' | head -1)
    [ -n "$_bt" ] || _bt=0
    BATTERY_TEMP=$((_bt / 10))
}

cfss_adaptive_level_file() {
    echo "$CFSS_STATE_DIR/$1.adaptive_level"
}

# Update and persist the adaptive level for a package. Returns 0 and writes the file.
cfss_adaptive_update() {
    _pkg="$1"
    cfss_thermal_read
    _stored=0
    _af=$(cfss_adaptive_level_file "$_pkg")
    [ -f "$_af" ] && _stored=$(cat "$_af" 2>/dev/null)
    case "$_stored" in 0|1|2) ;; *) _stored=0 ;; esac

    _target=0
    if awk -v s="$SKIN_TEMP" -v b="$BATTERY_TEMP" -v st="$THERMAL_STATUS" 'BEGIN { exit !((st >= 3) || (s >= 50) || (b >= 45)) }'; then
        _target=2
    elif awk -v s="$SKIN_TEMP" -v b="$BATTERY_TEMP" -v st="$THERMAL_STATUS" 'BEGIN { exit !((st >= 2) || (s >= 47) || (b >= 42)) }'; then
        _target=1
    fi
    # 降温恢复渐进，每次轮询最多降一级，避免档位来回跳
    if [ "$_target" -lt "$_stored" ]; then
        _target=$((_stored - 1))
    fi
    if [ "$_target" != "$_stored" ]; then
        echo "$_target" > "$_af"
        cfss_log "adaptive level $_stored -> $_target for $_pkg (status=$THERMAL_STATUS skin=$SKIN_TEMP cpu=$CPU_TEMP gpu=$GPU_TEMP npu=$NPU_TEMP batt=$BATTERY_TEMP)"
        return 0
    fi
    return 1
}

# 温度历史：每次轮询追加一行，最多保留 200 行；用于 WebUI 展示趋势
cfss_thermal_history_add() {
    _hf="$CFSS_DATA/thermal_history.log"
    _line="$(date '+%s') $SKIN_TEMP $CPU_TEMP $GPU_TEMP $NPU_TEMP $BATTERY_TEMP $THERMAL_STATUS"
    printf '%s\n' "$_line" >> "$_hf" 2>/dev/null
    _n=$(wc -l < "$_hf" 2>/dev/null || echo 0)
    if [ "${_n:-0}" -gt 200 ]; then
        tail -n 120 "$_hf" > "$_hf.tmp" 2>/dev/null && mv "$_hf.tmp" "$_hf"
    fi
}

cfss_thermal_history_get() {
    _hf="$CFSS_DATA/thermal_history.log"
    [ -f "$_hf" ] && tail -n 60 "$_hf" || true
}

cfss_baseline_effective() {
    _lvl="$1"
    EFF_DOWNSCALE="$BASELINE_DOWNSCALE"
    EFF_FPS="$BASELINE_FPS"
    if [ "$_lvl" -ge 1 ] && [ "$EFF_DOWNSCALE" != "disable" ] && [ -n "$EFF_DOWNSCALE" ]; then
        _v=$(awk -v d="$EFF_DOWNSCALE" -v l="$_lvl" 'BEGIN { v = d - 0.05 * l; if (v < 0.5) v = 0.5; if (v > 0.9) v = 0.9; printf "%.2f", v }')
        EFF_DOWNSCALE=$(awk -v v="$_v" 'BEGIN { best=0.5; bd=9; for (i=0; i<=8; i++) { c = 0.5 + i*0.05; d = c - v; if (d < 0) d = -d; if (d < bd) { bd = d; best = c } } printf "%.2f", best }')
    fi
    if [ "$_lvl" -ge 2 ] && [ "$EFF_FPS" != "disable" ] && [ -n "$EFF_FPS" ]; then
        if [ "$EFF_FPS" -gt 45 ] 2>/dev/null; then EFF_FPS=45; fi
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

    _lvl=0
    if [ "$ADAPTIVE_ENABLED" = "1" ] && [ "$PLUGIN_TYPE" = "game" ]; then
        cfss_adaptive_update "$_pkg" >/dev/null 2>&1
        _af=$(cfss_adaptive_level_file "$_pkg")
        [ -f "$_af" ] && _lvl=$(cat "$_af" 2>/dev/null)
        case "$_lvl" in 0|1|2) ;; *) _lvl=0 ;; esac
    fi
    cfss_baseline_effective "$_lvl"

    _sig="$EFF_DOWNSCALE|$EFF_FPS|$_lvl"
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
    if cfss_valid_downscale "$EFF_DOWNSCALE"; then
        if [ -n "$EFF_FPS" ] && [ "$EFF_FPS" != "disable" ]; then
            _out=$(cmd game set --downscale "$EFF_DOWNSCALE" --fps "$EFF_FPS" "$_pkg" 2>&1)
            _rc=$?
            cfss_log "cmd game set rc=$_rc: $_out"
            [ "$_rc" = "0" ] && _did=1
        else
            _out=$(cmd game set --downscale "$EFF_DOWNSCALE" "$_pkg" 2>&1)
            _rc=$?
            cfss_log "cmd game set rc=$_rc: $_out"
            [ "$_rc" = "0" ] && _did=1
        fi
    elif [ -n "$EFF_FPS" ] && [ "$EFF_FPS" != "disable" ]; then
        _out=$(cmd game set --fps "$EFF_FPS" "$_pkg" 2>&1)
        _rc=$?
        cfss_log "cmd game set rc=$_rc: $_out"
        [ "$_rc" = "0" ] && _did=1
    fi

    _cfg=$(cmd game list-configs "$_pkg" 2>/dev/null)
    if [ "$_did" = "1" ] && echo "$_cfg" | grep -q 'Modes:'; then
        touch "$CFSS_STATE_DIR/$_pkg.baseline_applied"
        echo "$_sig" > "$CFSS_STATE_DIR/$_pkg.baseline_sig"
        cfss_log "baseline applied for $_pkg: downscale=$EFF_DOWNSCALE fps=$EFF_FPS adaptive_level=$_lvl"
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
    # 重新应用（配置热变更/档位切换）时先停掉旧后端，避免残留多个守护进程
    cfss_stop_backends_only "$_pkg"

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
    cfss_rt_apply "$_pkg"
}

# ---- 实时渲染层（cfss_rt：VirtualDisplay 镜像 → GL sr_lite → overlay）--------
# 进入插件应用且 FEATURE_SUPERRES / FEATURE_FRAMEGEN 任一开启时启动（context.env 里已有全部参数）
cfss_rt_apply() {
    _pkg="$1"
    _rtc="$CFSS_MODULE_DIR/backends/qcom_npu/rt_ctl.sh"
    [ -x "$_rtc" ] || return 0
    [ "${FEATURE_SUPERRES:-0}" = "1" ] || [ "${FEATURE_FRAMEGEN:-0}" = "1" ] || return 0
    # AA：profile 的 CFSS_AA 优先，其次全局 AA_MODE（r17+）
    _aa="${CFSS_AA:-off}"
    [ "$_aa" = "off" ] && _aa="${AA_MODE:-off}"
    _aaq="${CFSS_AA_QUALITY:-${AA_QUALITY:-low}}"
    _aae="${CFSS_AA_EDGE:-${AA_EDGE:-}}"
    # cfss_rt 的 NPU flow sock 必须指向当前 pkg 的 qnn_runner（否则 findNpuSock 会捡到别的残留 sock）
    _nsock="/data/local/tmp/cfss_qnn_state/$_pkg/qnn_runner_$_pkg.sock"
    CFSS_PACKAGE="$_pkg" CFSS_PLUGIN_DIR="${CURRENT_PLUGIN_DIR:-}" CFSS_RT_OVERLAY="${CFSS_RT_OVERLAY:-layer}" \
      CFSS_FEATURE_SUPERRES="${FEATURE_SUPERRES:-0}" CFSS_FEATURE_FRAMEGEN="${FEATURE_FRAMEGEN:-0}" CFSS_HUD_MASKS="${HUD_MASKS:-}" \
      CFSS_AA="$_aa" CFSS_AA_QUALITY="$_aaq" CFSS_AA_EDGE="$_aae" \
      CFSS_OVERLAY_TRUSTED="${CFSS_OVERLAY_TRUSTED:-both}" \
      CFSS_NPU_SOCK="$_nsock" CFSS_FG="${CFSS_FG:-on}" CFSS_FG_OFF_IF_SLOW="${CFSS_FG_OFF_IF_SLOW:-}" \
      CFSS_CONTEXT_FILE="$CFSS_RUNTIME_ROOT/$_pkg/context.env" \
      sh "$_rtc" start >> "$CFSS_LOG_DIR/core.log" 2>&1 \
      && cfss_log "rt cfss_rt started for $_pkg (aa=$_aa/$_aaq overlay-trusted=${CFSS_OVERLAY_TRUSTED:-both})" \
      || cfss_log "rt cfss_rt start failed for $_pkg"
}
cfss_rt_alive() {
    [ -f /data/local/tmp/cfss_rt.pid ] || return 1
    _p=$(cat /data/local/tmp/cfss_rt.pid 2>/dev/null)
    case "$_p" in ''|*[!0-9]*) return 1 ;; esac
    [ -d "/proc/$_p" ] || return 1
    # app_process 的 /proc/pid/cmdline 可能因权限读空；退而看 comm（CfssRt 的 comm 也是 app_process 派生名）
    if [ -r "/proc/$_p/cmdline" ]; then
        tr '\0' ' ' < "/proc/$_p/cmdline" 2>/dev/null | grep -q -E 'CfssRt|cfss_rt' && return 0
        [ -r "/proc/$_p/comm" ] && grep -q -E 'CfssRt|cfss_rt' "/proc/$_p/comm" 2>/dev/null && return 0
    fi
    return 0   # pid 存在就认为活着（避免误重启；进程真死时 /proc/pid 会消失）
}
cfss_rt_stop() {
    _rtc="$CFSS_MODULE_DIR/backends/qcom_npu/rt_ctl.sh"
    [ -x "$_rtc" ] || return 0
    [ -f /data/local/tmp/cfss_rt.pid ] || return 0
    sh "$_rtc" stop >> "$CFSS_LOG_DIR/core.log" 2>&1
    cfss_log "rt cfss_rt stopped"
}

# ---- 自适应刷新率（per-app）-----------------------------------------------
# 目标：进入已配置的应用时，把系统刷新率锁定到该应用的目标帧率；若该应用未配置
# （或配置为 auto/空），则锁定到屏幕支持的最高帧率。离开应用还原。
# 读取顺序：
#   1. 插件 plugin.conf 的 REFRESH_RATE（数字，如 60/90/120，或 auto/""）
#   2. 全局 config.conf 的 REFRESH_DEFAULT（auto=最高，或数字）
# 高刷增强 FORCE_HIGH_REFRESH=1 时：所有场景都锁 120（老行为），优先级最高。

# 屏幕支持的最高可用刷新率（从 dumpsys display 的 supportedRefreshRates 里取最大值）
# 缓存：dumpsys display 在本机要 ~2s，WebUI state 会多次调用它 → 文件缓存 600s（CFSS_HSR_CACHE 可覆盖）
cfss_refresh_supported_max() {
    # ⚠️ 不再调用 `dumpsys display`：本机该命令要 2–10s，且 system_server 的 PowerManagerService.dump
    #    在 handler 线程里向输出管道写；读端慢会把它卡住 → Watchdog 杀 system_server → 软重启
    #    （2026-12-25 09:52 实测：Blocked in handler on PowerManagerService for 71s）。
    # 改为读 sysfs 的 DRM modes：`/sys/class/drm/card0-DSI-1/modes` -> "1220x2656x120cmd@120x10idle"。
    # 先查缓存（600s），再查 sysfs，最后用 settings 兜底，再不行按 120。
    _cf="${CFSS_HSR_CACHE:-$CFSS_STATE_DIR/hsr_max}"
    if [ -f "$_cf" ]; then
        _mx=$(sed -n '1p' "$_cf" 2>/dev/null); _ct=$(sed -n '2p' "$_cf" 2>/dev/null)
        _now=$(date +%s 2>/dev/null || echo 0)
        case "$_mx$_ct" in *[!0-9]*) _mx="" ;; esac
        if [ -n "$_mx" ] && [ -n "$_ct" ] && [ $((_now - _ct)) -lt 600 ] 2>/dev/null; then
            echo "$_mx"; return 0
        fi
    fi
    _mx=0
    for _mf in /sys/class/drm/card0-DSI-1/modes /sys/class/drm/card*-DSI-1/modes /sys/class/drm/card*-*/modes; do
        [ -r "$_mf" ] || continue
        # 取 "WxHxRATE..." 里 RATE 的最大值（只看纯数字段）
        _m=$(awk -F'[x@ ]' '{ for(i=1;i<=NF;i++) if ($i ~ /^[0-9]+cmd$/ || $i ~ /^[0-9]+$/) { v=$i; sub(/cmd$/,"",v); if (i>=3 && v+0>m && v+0<=240) m=v+0 } } END{ if(m>0) printf "%d", m }' "$_mf" 2>/dev/null)
        case "$_m" in ''|*[!0-9]*) ;; *) [ "$_m" -gt "$_mx" ] && _mx="$_m" ;; esac
        break
    done
    if [ "$_mx" -gt 0 ] 2>/dev/null; then
        mkdir -p "$CFSS_STATE_DIR" 2>/dev/null
        printf '%s\n%s\n' "$_mx" "$(date +%s 2>/dev/null || echo 0)" > "$_cf.tmp" 2>/dev/null && mv "$_cf.tmp" "$_cf" 2>/dev/null
        echo "$_mx"; return 0
    fi
    # 兜底：settings（不调 dumpsys）
    _m=$(settings get system peak_refresh_rate 2>/dev/null | sed 's/\..*//')
    case "$_m" in ''|*[!0-9]*) _m=120 ;; esac
    echo "$_m"
}
# 归一化刷新率：整数 24..240；auto/空 -> 最高支持
cfss_refresh_norm() {
    _v=$(echo "${1:-}" | tr -d '"' | tr -d ' ')
    case "$_v" in
        auto|AUTO|''|0|null|disable) cfss_refresh_supported_max; return 0 ;;
    esac
    case "$_v" in
        *[!0-9.]*) echo auto; return 0 ;;
    esac
    _n=$(awk -v v="$_v" 'BEGIN{printf "%.0f", v+0.5}')
    if [ "$_n" -ge 24 ] && [ "$_n" -le 240 ]; then echo "$_n"; else cfss_refresh_supported_max; fi
}

# 当前应用的刷新率目标：插件 REFRESH_RATE > 全局 REFRESH_DEFAULT > 最高
cfss_refresh_target() {
    _pk="${1:-}"
    if [ "${FORCE_HIGH_REFRESH:-0}" = "1" ]; then echo 120; return 0; fi
    _rr=""
    if [ -n "$_pk" ]; then
        _pdir=$(cfss_find_plugin_dir "$_pk" 2>/dev/null) || _pdir=""
        if [ -n "$_pdir" ] && [ -f "$_pdir/plugin.conf" ]; then
            _rr=$(sed -n 's/^REFRESH_RATE=//p' "$_pdir/plugin.conf" 2>/dev/null | head -1)
        fi
    fi
    if [ -z "$_rr" ]; then _rr="${REFRESH_DEFAULT:-auto}"; fi
    cfss_refresh_norm "$_rr"
}

# 应用（锁定）目标刷新率。写 settings + cmd display user-preferred-display-mode（若可用）
# 写系统刷新率（settings 三件套 + 系统首选显示模式 cmd display）；_t 为目标 Hz
cfss_refresh_do_write() {
    _t="$1"
    case "$_t" in ''|*[!0-9]*) return 0 ;; esac
    # 记下我们刚写的目标值（cfss_refresh_current 优先读它，避免调 dumpsys display）
    mkdir -p "$CFSS_STATE_DIR" 2>/dev/null
    printf '%s\n%s\n' "$_t" "$(date +%s 2>/dev/null || echo 0)" > "$CFSS_STATE_DIR/refresh_rate.tmp" 2>/dev/null \
        && mv "$CFSS_STATE_DIR/refresh_rate.tmp" "$CFSS_STATE_DIR/refresh_rate" 2>/dev/null
    # ROM profile: 要写哪些 settings（"namespace:key ..."）
    _list="${REFRESH_SETTINGS:-system:peak_refresh_rate system:min_refresh_rate}"
    for _item in $_list; do
        _ns=${_item%%:*}; _k=${_item#*:}
        [ -n "$_k" ] && [ "$_k" != "$_item" ] && settings put "$_ns" "$_k" "$_t" 2>/dev/null
    done
    # 若 ROM 声明了"智能帧率"键，且它=1，会压过手动刷新率 → 置 0
    if [ -n "${REFRESH_SMART_FPS_SETTING:-}" ]; then
        _sns=${REFRESH_SMART_FPS_SETTING%%:*}; _sk=${REFRESH_SMART_FPS_SETTING#*:}
        [ "$(settings get "$_sns" "$_sk" 2>/dev/null)" = "1" ] && settings put "$_sns" "$_sk" 0 2>/dev/null
    fi
    # 系统级首选显示模式（ROM profile 的 REFRESH_DISPLAY_CMD，%W %H %.1f）
    _w=$(wm size 2>/dev/null | tail -1 | sed -n 's/.*: \([0-9]*\)x\([0-9]*\).*/\1 \2/p')
    if [ -n "$_w" ] && [ -n "${REFRESH_DISPLAY_CMD:-}" ] && [ -x /system/bin/cmd ]; then
        set -- $_w
        _cmd=$(echo "$REFRESH_DISPLAY_CMD" | sed "s/%W/$1/g; s/%H/$2/g" | sed "s/%.1f/$_t.0/g")
        [ -n "$_cmd" ] && cmd $_cmd >/dev/null 2>&1
    fi
    # 校验是否真的生效；若不生效（部分 ROM 的 DMD 对相同值不重新评估），
    # 用邻近值"扰动"一次 user-preferred-display-mode 再写回目标（REFRESH_NEEDS_NUDGE=1）
    if [ "${REFRESH_NEEDS_NUDGE:-0}" = "1" ] && [ -n "$_w" ] && [ -x /system/bin/cmd ]; then
        _cur=$(cfss_refresh_current)
        if [ "$_cur" != "$_t" ]; then
            set -- $_w
            cmd display set-user-preferred-display-mode "$1" "$2" "$((_t + 1)).0" 0 >/dev/null 2>&1
            cmd display set-user-preferred-display-mode "$1" "$2" "${_t}.0" 0 >/dev/null 2>&1
        fi
    fi
}

cfss_refresh_apply() {
    _pk="${1:-}"
    [ "${ADAPTIVE_REFRESH:-1}" = "1" ] || return 0
    _t=$(cfss_refresh_target "$_pk")
    case "$_t" in ''|*[!0-9]*) return 0 ;; esac
    _cur=$(cfss_refresh_current)
    [ "$_cur" = "$_t" ] && return 0
    cfss_refresh_do_write "$_t"
    cfss_log "refresh: locked ${_t}Hz for ${_pk:-system} (ADAPTIVE_REFRESH=1)"
}

# 读回当前实际生效的刷新率（settings 或 renderFrameRate）
# 注意：dumpsys display 在本机要 2–10s，且会占 system_server 的 DisplayPowerController dump 路径
# （读端慢时 PowerManagerService 线程写管道阻塞 → Watchdog 杀 system_server → 软重启）。
# 因此：① 设置超时 ② 结果缓存 30s（data/state/refresh_rate），失败时退回 settings 里的值。
cfss_refresh_current() {
    # ⚠️ 不再调用 `dumpsys display`（见上方说明：会导致 system_server Watchdog 软重启）。
    # 用 settings 的值作为「当前生效」近似：user_refresh_rate / peak_refresh_rate / min_refresh_rate。
    # 若调用方写过 data/state/refresh_rate（cfss_refresh_do_write 写入）优先用它。
    _cf="$CFSS_STATE_DIR/refresh_rate"
    _p=""; _ct=""
    if [ -f "$_cf" ]; then
        _p=$(sed -n '1p' "$_cf" 2>/dev/null); _ct=$(sed -n '2p' "$_cf" 2>/dev/null)
        case "$_p$_ct" in *[!0-9]*) _p="" ;; esac
        if [ -n "$_p" ] && [ -n "$_ct" ] && [ $(( $(date +%s 2>/dev/null || echo 0) - _ct )) -lt 600 ] 2>/dev/null; then
            echo "$_p"; return 0
        fi
    fi
    _p=$(settings get secure user_refresh_rate 2>/dev/null | sed 's/\..*//')
    case "$_p" in ''|null|*[!0-9]*) _p=$(settings get system peak_refresh_rate 2>/dev/null | sed 's/\..*//') ;; esac
    case "$_p" in ''|null|*[!0-9]*) _p=$(settings get system min_refresh_rate 2>/dev/null | sed 's/\..*//') ;; esac
    case "$_p" in ''|null|*[!0-9]*) _p=0 ;; esac
    echo "$_p"
}
# 还原：回到全局默认（REFRESH_DEFAULT；auto=屏幕最高）或 FORCE_HIGH_REFRESH=1 时锁 120
cfss_refresh_restore() {
    [ "${ADAPTIVE_REFRESH:-1}" = "1" ] || return 0
    if [ "${FORCE_HIGH_REFRESH:-0}" = "1" ]; then
        cfss_refresh_do_write 120
        cfss_log "refresh: pinned 120Hz (FORCE_HIGH_REFRESH=1)"
        return 0
    fi
    _t=$(cfss_refresh_norm "${REFRESH_DEFAULT:-auto}")
    cfss_refresh_do_write "$_t"
    cfss_log "refresh: restored to ${_t}Hz (no plugin app)"
}

# 兼容旧调用名
cfss_refresh_enable() { cfss_refresh_apply "${1:-}"; }
cfss_adaptive_level_now() {
    _lvl=0
    _af=$(cfss_adaptive_level_file "$1")
    [ -f "$_af" ] && _lvl=$(cat "$_af" 2>/dev/null)
    case "$_lvl" in 0|1|2) echo "$_lvl" ;; *) echo 0 ;; esac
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
    cfss_refresh_apply "$_pkg"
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
    # 温控档 L2：暂停 NPU/GPU 增强后端，只保留 GameManager 降采样，进一步压低功耗
    if [ "$PLUGIN_TYPE" = "game" ] && [ "$ADAPTIVE_ENABLED" = "1" ]; then
        _lvl=$(cfss_adaptive_level_now "$_pkg")
        if [ "$_lvl" -ge 2 ] && { [ "$FEATURE_SUPERRES" = "1" ] || [ "$FEATURE_FRAMEGEN" = "1" ] || [ "$RAY_TRACING_MODE" != "off" ]; }; then
            if [ -f "$CFSS_STATE_DIR/$_pkg.backends" ]; then
                cfss_stop_backends_only "$_pkg"
                cfss_log "thermal L2: backends paused for $_pkg"
            fi
            return 0
        fi
    fi
    cfss_apply_backends "$_pkg" "$_pdir"
}

cfss_stop_backends_only() {
    cfss_rt_stop
    _pkg="$1"
    [ -f "$CFSS_STATE_DIR/$_pkg.backends" ] || return 0
    while IFS= read -r _be_id; do
        [ -n "$_be_id" ] || continue
        _be="$CFSS_MODULE_DIR/backends/$_be_id/backend.sh"
        if [ -f "$_be" ]; then
            CFSS_PACKAGE="$_pkg" CFSS_RUNTIME_DIR="$CFSS_RUNTIME_ROOT/$_pkg/$_be_id" \
            sh "$_be" stop "$_pkg" >> "$CFSS_LOG_DIR/backend-$_be_id.log" 2>&1
        fi
    done < "$CFSS_STATE_DIR/$_pkg.backends"
    rm -f "$CFSS_STATE_DIR/$_pkg.backends"
}

cfss_stop_package() {
    cfss_rt_stop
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
    cfss_refresh_restore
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
    cfss_refresh_restore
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

    _pidf="$CFSS_DATA/service.pid"
    if [ -f "$_pidf" ]; then
        _oldp=$(cat "$_pidf" 2>/dev/null)
        if [ -n "$_oldp" ] && [ "$_oldp" != "$$" ] && [ -d "/proc/$_oldp" ] && grep -q 'cfss_universal' "/proc/$_oldp/cmdline" 2>/dev/null; then
            cfss_log "service already running pid=$_oldp, exiting"
            return 0
        fi
    fi
    echo "$$" > "$_pidf"

    cfss_log "service started (module=$CFSS_MODULE_DIR)"
    cfss_cleanup_stale ""
    CURRENT_PKG=""
    LAST_SIG=""

    _cleanup() {
        cfss_log "service stopping, restoring current package"
        [ -n "$CURRENT_PKG" ] && cfss_stop_package "$CURRENT_PKG"
        [ -f "$CFSS_DATA/service.pid" ] && [ "$(cat "$CFSS_DATA/service.pid" 2>/dev/null)" = "$$" ] && rm -f "$CFSS_DATA/service.pid"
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
        cfss_thermal_read
        cfss_thermal_history_add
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
                elif { [ "${FEATURE_SUPERRES:-0}" = "1" ] || [ "${FEATURE_FRAMEGEN:-0}" = "1" ]; } \
                     && [ "$PLUGIN_ENABLED" = "1" ] && ! cfss_rt_alive; then
                    # cfss_rt 进程不在了（例如被 --seconds 到点退出 / 被杀）→ 重新拉起
                    cfss_log "rt cfss_rt not running for $CURRENT_PKG, restarting"
                    cfss_rt_apply "$CURRENT_PKG"
                elif [ "$PLUGIN_TYPE" = "game" ] && [ "$PLUGIN_ENABLED" = "1" ] && [ "$FEATURE_BASELINE" = "1" ] && [ "$ADAPTIVE_ENABLED" = "1" ] && [ "$ENABLE_BASELINE" = "1" ]; then
                    # 温控自适应：每轮检查温度档位；档位变化时重设 GameManager 降采样/帧率并联动后端
                    cfss_adaptive_update "$CURRENT_PKG"
                    if [ $? -eq 0 ]; then
                        rm -f "$CFSS_STATE_DIR/$CURRENT_PKG.baseline_sig"
                        cfss_apply_package "$CURRENT_PKG" "$_pdir"
                    fi
                fi
            fi
        fi
        sleep "$POLL_INTERVAL"
    done
}
