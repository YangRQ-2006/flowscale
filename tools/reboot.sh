#!/system/bin/sh
# FlowScale 安全重启助手
# 临时 root（锁 BL / KernelSU late-load）必须走 ksud soft-reboot，否则掉 root。
# 用法: reboot.sh [--dry-run] [--soft] [--hard]

DRY=0
FORCE=""
for a in "$@"; do
    case "$a" in
        --dry-run) DRY=1 ;;
        --soft) FORCE="soft" ;;
        --hard) FORCE="hard" ;;
    esac
done

is_temp_root() {
    _locked=$(getprop ro.boot.flash.locked 2>/dev/null)
    _vb=$(getprop ro.boot.verifiedbootstate 2>/dev/null)
    # 锁 BL（locked=1 或 verifiedbootstate=green/red）下无法刷入持久 boot 补丁，
    # 只能是运行时加载的临时 root，必须用 KernelSU soft-reboot 保留内核模块。
    if [ "$_locked" = "1" ] || [ "$_vb" = "green" ] || [ "$_vb" = "red" ]; then
        return 0
    fi
    # 无 boot 补丁但存在运行中的 kernelsu LKM，也按临时 root 处理
    if grep -q '^kernelsu ' /proc/modules 2>/dev/null && [ ! -f /data/adb/ksu/preinit_status ]; then
        return 0
    fi
    return 1
}

mode=""
if [ -n "$FORCE" ]; then
    mode="$FORCE"
elif is_temp_root; then
    mode="soft"
else
    mode="hard"
fi

if [ "$mode" = "soft" ]; then
    if [ ! -x /data/adb/ksud ]; then
        echo "ERR=临时 root 但找不到 /data/adb/ksud，无法软重启"
        exit 1
    fi
    if [ "$DRY" = "1" ]; then
        echo "MODE=soft"
        echo "CMD=/data/adb/ksud soft-reboot"
        echo "REASON=temporary root (locked=$(getprop ro.boot.flash.locked) vb=$(getprop ro.boot.verifiedbootstate))"
        exit 0
    fi
    echo "MODE=soft"
    echo "正在执行 KernelSU 软重启（保留临时 root）…"
    /data/adb/ksud soft-reboot
else
    if [ "$DRY" = "1" ]; then
        echo "MODE=hard"
        echo "CMD=svc power reboot"
        echo "REASON=permanent root (locked=$(getprop ro.boot.flash.locked) vb=$(getprop ro.boot.verifiedbootstate))"
        exit 0
    fi
    echo "MODE=hard"
    echo "正在执行系统重启…"
    svc power reboot 2>/dev/null || reboot
fi
