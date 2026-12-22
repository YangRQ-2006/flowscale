#!/system/bin/sh
# CFSS NPU backend contract for the Weixuan (微玄) QNN/HTP backend.
# Usage: backend.sh {probe|start|stop|status} <package>
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
PKG=${2:-com.miHoYo.Yuanshen}
RT=${CFSS_RUNTIME_DIR:-/data/local/tmp/cfss}
# Prefer the QNN runtime shipped next to this backend, fall back to the system copy.
if [ -d "$HERE/runtime" ]; then
  LIB_DIR="$HERE/runtime"
else
  LIB_DIR=/data/local/tmp/qnn/lib
fi
SKEL_DIR="$HERE/runtime/skel/hexagon-v81"
[ -d "$SKEL_DIR" ] || SKEL_DIR=/data/local/tmp/qnn/skel

mkdir -p "$RT"
export LD_LIBRARY_PATH="$LIB_DIR:${LD_LIBRARY_PATH:-}"
export ADSP_LIBRARY_PATH="$SKEL_DIR:$LIB_DIR:${ADSP_LIBRARY_PATH:-}"

BIN="$HERE/qnn_runner"
COMMON="--qnn-lib-dir $LIB_DIR --models-dir $HERE/models"

case "${1:-}" in
  probe)
    exec "$BIN" probe "$PKG" $COMMON
    ;;
  start)
    exec "$BIN" start "$PKG" $COMMON --ipc "$RT/qnn_runner_$PKG.sock"
    ;;
  stop)
    exec "$BIN" stop "$PKG" $COMMON
    ;;
  status)
    "$BIN" status $COMMON
    for f in "$RT"/qnn_runner_*.pid; do
      [ -f "$f" ] || continue
      pid=$(cat "$f" 2>/dev/null)
      if [ -n "${pid:-}" ] && [ -d "/proc/$pid" ]; then
        echo "running: $f pid=$pid"
      else
        echo "stale:   $f (pid ${pid:-?})"
      fi
    done
    ;;
  *)
    echo "usage: $0 {probe|start|stop|status} <package>" >&2
    exit 2
    ;;
esac
