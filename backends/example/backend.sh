#!/system/bin/sh
# CFSS backend 接口示例。复制本目录为 backends/<your-backend>/ 后实现。
# 核心调用约定：
#   backend.sh probe [package]            返回 0 表示可用，非 0 表示不可用
#   backend.sh start <package>            启动后端；环境变量见 docs/BACKEND_API.md
#   backend.sh stop  <package>            停止后端并清理自身资源
#   backend.sh status [package]           输出状态
CMD="$1"
shift 2>/dev/null
case "$CMD" in
    probe)
        # 模板未安装实际引擎，始终不可用
        exit 1
        ;;
    start)
        # 这里启动你的原生后端/守护进程。
        # 要求：不得写 /system /vendor /boot；退出时必须可完全停止。
        echo "example backend: not implemented" >&2
        exit 1
        ;;
    stop)
        exit 0
        ;;
    status)
        echo "example: idle"
        exit 0
        ;;
    *)
        echo "usage: backend.sh {probe|start|stop|status} [package]"
        exit 2
        ;;
esac
