#!/system/bin/sh
# FlowScale - 系统视频增强白名单（Xiaomi VideoService VPP）补丁工具
#
# 说明：HyperOS/MIUI 的视频超帧/超分（FRC/AIS/DVE）由 vendor.xiaomi.hardware.videoservice
# 读取 /data/vendor/video/videobox.json 里的白名单决定哪些应用可用。像抖音这样的应用
# 默认不在白名单里，所以视频工具箱的“超帧/超画”对抖音没效果。
# 本工具只备份和修改 /data/vendor/video/videobox.json 这一份运行数据，不改系统分区。
#
# 用法: videobox.sh status | check <pkg> | apply <pkg>... | revert

JSON=/data/vendor/video/videobox.json
MODDIR=${0%/*}
case "$MODDIR" in */*) MODDIR=$(cd "$MODDIR/.." 2>/dev/null && pwd) ;; *) MODDIR=/data/adb/modules/cfss_universal ;; esac
DATA="${CFSS_DATA:-/data/adb/modules/cfss_universal/data}"
BACKUP_DIR="$DATA/backup"
BACKUP="$BACKUP_DIR/videobox.json.orig"

ensure_backup() {
    mkdir -p "$BACKUP_DIR" 2>/dev/null
    if [ ! -f "$BACKUP" ] && [ -f "$JSON" ]; then
        cp -f "$JSON" "$BACKUP" && chmod 600 "$BACKUP"
    fi
}

# 检查包名是否已在 FRC/AIS/DVE 三个白名单中
has_pkg() {
    [ -f "$JSON" ] || return 1
    awk -v pkg="$1" '
      BEGIN { inarr=0; found=0 }
      {
        if ($0 ~ /^[ \t]*"VppWhiteList(FRC|AIS|DVE)"[ \t]*:[ \t]*\[/) { inarr=1; arr=$0; next }
        if (inarr) {
          if ($0 ~ /^[ \t]*\]/) { inarr=0; next }
          line=$0
          gsub(/",?[ \t]*$/, "", line)
          sub(/^[ \t]*"/, "", line)
          if (line == pkg) counts[arr]++
        }
      }
      END {
        # must be present in all three
        yes=0; no=0
        for (k in counts) if (counts[k] > 0) yes++
        if (yes >= 3) exit 0
        exit 1
      }' "$JSON"
}

patch_add() {
    pkg="$1"
    tmp="$JSON.tmp.$$"
    awk -v add="$pkg" '
      BEGIN { inarr=0 }
      {
        if (!inarr && $0 ~ /^[ \t]*"VppWhiteList(FRC|AIS|DVE)"[ \t]*:[ \t]*\[/) {
          header=$0; inarr=1; n=0; found=0; delete items
          next
        }
        if (inarr) {
          if ($0 ~ /^[ \t]*\]/) {
            print header
            for (i=1; i<=n; i++) { gsub(/,[ \t]*$/, "", items[i]) }
            for (i=1; i<=n; i++) { if (items[i] ~ ("\"" add "\"")) found=1 }
            if (!found) { n++; items[n] = "        \"" add "\"" }
            for (i=1; i<n; i++) print items[i] ","
            print items[n]
            print $0
            inarr=0
            next
          }
          if ($0 ~ /"/) { n++; items[n] = $0 }
          next
        }
        print
      }' "$JSON" > "$tmp" 2>/dev/null
    if [ -s "$tmp" ]; then
        cat "$tmp" > "$JSON" && rm -f "$tmp"
        chmod 600 "$JSON" 2>/dev/null
        chown mediacod:system "$JSON" 2>/dev/null
        return 0
    fi
    rm -f "$tmp"
    return 1
}

restart_videoservice() {
    # 让 vendor videoservice 重新读取白名单
    if [ "$(getprop init.svc.videoservice-service)" = "running" ]; then
        setprop ctl.restart videoservice-service 2>/dev/null
        sleep 1
    fi
}

do_status() {
    echo "json: $JSON"
    if [ ! -f "$JSON" ]; then echo "状态: 文件不存在"; return 0; fi
    echo "backup: $([ -f "$BACKUP" ] && echo "$BACKUP" || echo '(尚未备份)')"
    echo "--- 白名单包含情况 ---"
    for p in "$@"; do
        [ -n "$p" ] || continue
        if has_pkg "$p"; then echo "$p: 已在 FRC/AIS/DVE 白名单"; else echo "$p: 未在白名单"; fi
    done
}

cmd="${1:-status}"
shift 2>/dev/null

case "$cmd" in
    status)
        do_status "$@"
        ;;
    check)
        [ -n "$1" ] || { echo "usage: videobox.sh check <pkg>"; exit 2; }
        has_pkg "$1"
        ;;
    apply)
        [ -n "$1" ] || { echo "usage: videobox.sh apply <pkg>..."; exit 2; }
        [ -f "$JSON" ] || { echo "ERR=$JSON 不存在"; exit 1; }
        ensure_backup
        rc=0
        for p in "$@"; do
            case "$p" in
                ''|*[!A-Za-z0-9._]*|.*) echo "skip invalid pkg: $p"; rc=1; continue ;;
            esac
            if has_pkg "$p"; then
                echo "already: $p"
                continue
            fi
            if patch_add "$p"; then
                echo "added: $p"
            else
                echo "ERR=patch failed for $p"; rc=1
            fi
        done
        restart_videoservice
        echo "restarted_videoservice: pid=$(pidof vendor.xiaomi.hardware.videoservice-service 2>/dev/null)"
        exit $rc
        ;;
    revert)
        if [ ! -f "$BACKUP" ]; then echo "ERR=没有备份可还原"; exit 1; fi
        cp -f "$BACKUP" "$JSON" && chmod 600 "$JSON" && chown mediacod:system "$JSON" 2>/dev/null
        restart_videoservice
        echo "reverted from $BACKUP"
        ;;
    *)
        echo "usage: videobox.sh {status [pkg...]|check <pkg>|apply <pkg>...|revert}"
        exit 2
        ;;
esac
