#!/bin/sh
# Rebuild SR/Flow ONNX -> QNN model libs -> HTP context binaries (v81 + v79)
# from the trained weights in ../weights/{sr_x2,flow}.npz.
#
#   sh build/scripts/convert_all.sh [v81|v79|both]
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)          # backends/qcom_npu
EAIRT=${QAIRT_SDK_ROOT:-/home/user/Doubao/chats/38459869272848130/qairt/qairt/2.50.0.260828}
WORK=${WORK:-/home/user/Doubao/chats/38459869272848130/qcom_npu/qnn_work}
MODE=${1:-both}

export LD_LIBRARY_PATH=$EAIRT/../qairt-deps/libcxx:/opt/python3.12/lib:$LD_LIBRARY_PATH
mkdir -p "$WORK/libs" "$WORK/ctx/v79"

echo "== 1. ONNX from trained weights"
${PYBIN:-/opt/python3.12/bin/python3} "$ROOT/build/onnx/gen_models.py" --out-dir "$ROOT/build/onnx"

echo "== 2. ONNX -> QNN model libs (x86 host)"
cd "$WORK"
qnn-onnx-converter -i "$ROOT/build/onnx/sr_x2.onnx" -d image 1,3,256,256 --float_bitwidth 16 -o sr_x2.cpp
qnn-onnx-converter -i "$ROOT/build/onnx/flow.onnx"  -d frames 1,6,128,256 --float_bitwidth 16 -o flow.cpp
qnn-model-lib-generator -c sr_x2.cpp -b sr_x2.bin -t x86_64-linux-clang -l libsr_x2.so -o libs
qnn-model-lib-generator -c flow.cpp  -b flow.bin  -t x86_64-linux-clang -l libflow.so  -o libs

echo "== 3. context binaries"
case "$MODE" in
  v81|both)
    qnn-context-binary-generator --backend "$EAIRT/lib/x86_64-linux-clang/libQnnHtp.so" \
      --model libs/x86_64-linux-clang/libsr_x2.so --binary_file sr_x2 --output_dir ctx \
      --config_file "$ROOT/build/scripts/backend_ext_v81.json" --log_level info 2>&1 | tail -5
    qnn-context-binary-generator --backend "$EAIRT/lib/x86_64-linux-clang/libQnnHtp.so" \
      --model libs/x86_64-linux-clang/libflow.so --binary_file flow --output_dir ctx \
      --config_file "$ROOT/build/scripts/backend_ext_v81.json" --log_level info 2>&1 | tail -5
    ;;
esac
case "$MODE" in
  v79|both)
    qnn-context-binary-generator --backend "$EAIRT/lib/x86_64-linux-clang/libQnnHtp.so" \
      --model libs/x86_64-linux-clang/libsr_x2.so --binary_file sr_x2 --output_dir ctx/v79 \
      --config_file "$ROOT/build/scripts/backend_ext_v79.json" --log_level info 2>&1 | tail -5
    qnn-context-binary-generator --backend "$EAIRT/lib/x86_64-linux-clang/libQnnHtp.so" \
      --model libs/x86_64-linux-clang/libflow.so --binary_file flow --output_dir ctx/v79 \
      --config_file "$ROOT/build/scripts/backend_ext_v79.json" --log_level info 2>&1 | tail -5
    ;;
esac

echo "== 4. metadata check (v81)"
qnn-context-binary-utility --context_binary ctx/sr_x2.bin --json_file ctx/sr_x2_info.json 2>/dev/null | tail -2
qnn-context-binary-utility --context_binary ctx/flow.bin --json_file ctx/flow_info.json 2>/dev/null | tail -2
python3 - "$WORK" <<'PY'
import json, sys
w = sys.argv[1]
for n in ("sr_x2", "flow"):
    j = json.load(open(f"{w}/ctx/{n}_info.json"))
    jj = j.get("info") or j
    if not jj.get("graphs"): print(n, "NO GRAPHS in info json"); continue
    g = (j.get("info") or j)["graphs"][0]
    print(n, "graph", g["info"]["graphName"], [(t["info"]["name"], t["info"]["dimensions"],
          t["info"]["dataType"]) for t in g["info"]["graphInputs"]],
          "->", [(t["info"]["name"], t["info"]["dimensions"]) for t in g["info"]["graphOutputs"]],
          "socModel", j.get("socModel", jj.get("socModel", "?")))
PY

echo "== 5. install into models/"
cp ctx/sr_x2.bin          "$ROOT/models/sr_x2.bin"
cp ctx/flow.bin           "$ROOT/models/flow.bin"
cp ctx/v79/sr_x2.bin      "$ROOT/models/sr_x2_v79.bin"
cp ctx/v79/flow.bin       "$ROOT/models/flow_v79.bin"
ls -l "$ROOT/models"
