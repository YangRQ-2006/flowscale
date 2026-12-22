#!/system/bin/sh
# KernelSU/Magisk 模块 Action 按钮：显示状态
MODDIR=${0%/*}
sh "$MODDIR/tools/cfss.sh" status
