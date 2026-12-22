#!/system/bin/sh
# CFSS Universal - cleanup on uninstall
MODDIR=${0%/*}
. "$MODDIR/common/core.sh"
cfss_uninstall
exit 0
