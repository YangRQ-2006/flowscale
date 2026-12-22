"""Generate lightweight ONNX models for the Weixuan QNN NPU backend.

  sr_x2.onnx : ESPCN x2 upscaler,  input "image" [1,3,256,256] -> "out_image" [1,3,512,512]
  flow.onnx  : FlowNet-lite flow,  input "frames" [1,6,128,256] -> "flow" [1,2,128,256]

Tensor values come from ../weights/{sr_x2,flow}.npz (written by train_lite.py on DIV2K).
If an npz is missing, seeded-random values are used -- those are timing-only models and
must not be shipped as a quality model.
"""
import argparse
from pathlib import Path

import numpy as np
import onnx
from onnx import TensorProto, helper, numpy_helper

HERE = Path(__file__).resolve().parent
WEIGHTS = HERE.parents[1] / "weights"   # backends/qcom_npu/weights (sibling of build/)
_CACHE = {}


def _npz(fname):
    """Trained tensors of one model (sr_x2.npz / flow.npz keep separate key spaces)."""
    if fname not in _CACHE:
        p = WEIGHTS / fname
        d = {}
        if p.exists():
            with np.load(p) as z:
                for k in z.files:
                    d[k] = z[k].astype(np.float32)
            print(f"loaded {p} ({len(d)} tensors)")
        _CACHE[fname] = d
    return _CACHE[fname]


def tensor(z, name, shape, rng, fan_in):
    if name in z:
        arr = z[name]
        if arr.shape != tuple(shape):
            raise SystemExit(f"{name}: npz shape {arr.shape} != graph shape {tuple(shape)}")
        return arr
    return (rng.standard_normal(shape) * (1.0 / np.sqrt(fan_in))).astype(np.float32)


def binit(z, name, n, rng):
    if name in z:
        arr = z[name]
        if arr.shape != (n,):
            raise SystemExit(f"{name}: npz shape {arr.shape} != {(n,)}")
        return arr
    return np.zeros(n, dtype=np.float32)


# ---------------------------------------------------------------------- SR
def make_sr(out_path: Path, seed: int = 1) -> None:
    rng = np.random.default_rng(seed)
    inits, nodes = [], []

    def init(name, arr):
        inits.append(numpy_helper.from_array(arr, name))
        return name

    roi = init("roi", np.zeros(0, dtype=np.float32))
    scales = init("scales", np.array([1.0, 1.0, 2.0, 2.0], dtype=np.float32))
    z = _npz("sr_x2.npz")
    # widths follow the trained npz when present (16/16 default = 3.5k-param lite net)
    c1 = z["conv1_w"].shape[0] if "conv1_w" in z else 16
    c2 = z["conv2_w"].shape[0] if "conv2_w" in z else 12
    w1 = init("conv1_w", tensor(z, "conv1_w", (c1, 3, 3, 3), rng, 27))
    b1 = init("conv1_b", binit(z, "conv1_b", c1, rng))
    w2 = init("conv2_w", tensor(z, "conv2_w", (c2, c1, 3, 3), rng, c1 * 9))
    b2 = init("conv2_b", binit(z, "conv2_b", c2, rng))
    w3 = init("conv3_w", tensor(z, "conv3_w", (12, c2, 3, 3), rng, c2 * 9))
    b3 = init("conv3_b", binit(z, "conv3_b", 12, rng))

    nodes += [
        helper.make_node("Conv", ["image", w1, b1], ["c1"], kernel_shape=[3, 3], pads=[1, 1, 1, 1], strides=[1, 1]),
        helper.make_node("Relu", ["c1"], ["r1"]),
        helper.make_node("Conv", ["r1", w2, b2], ["c2"], kernel_shape=[3, 3], pads=[1, 1, 1, 1], strides=[1, 1]),
        helper.make_node("Relu", ["c2"], ["r2"]),
        helper.make_node("Conv", ["r2", w3, b3], ["c3"], kernel_shape=[3, 3], pads=[1, 1, 1, 1], strides=[1, 1]),
        # pixel shuffle x2 -> residual detail [1,3,512,512]
        helper.make_node("DepthToSpace", ["c3"], ["detail"], blocksize=2),
        # bilinear 2x base branch (align_corners=False == half_pixel), then add residual
        #   out = bilinear2x(image) + detail : residual form trains fast and never
        #   falls below the bilinear baseline.
        helper.make_node("Resize", ["image", roi, scales], ["base"], mode="linear",
                         coordinate_transformation_mode="half_pixel"),
        helper.make_node("Add", ["base", "detail"], ["out_image"]),
    ]

    inp = helper.make_tensor_value_info("image", TensorProto.FLOAT, [1, 3, 256, 256])
    out = helper.make_tensor_value_info("out_image", TensorProto.FLOAT, [1, 3, 512, 512])
    graph = helper.make_graph(nodes, "sr_x2", [inp], [out], initializer=inits)
    model = helper.make_model(graph, opset_imports=[helper.make_opsetid("", 13)])
    model.ir_version = 8
    onnx.checker.check_model(model)
    onnx.save(model, str(out_path))
    print("wrote", out_path, out_path.stat().st_size)


# -------------------------------------------------------------------- flow
def make_flow(out_path: Path, seed: int = 2) -> None:
    rng = np.random.default_rng(seed)
    z = _npz("flow.npz")
    inits, nodes = [], []

    def init(name, arr):
        inits.append(numpy_helper.from_array(arr, name))
        return name

    def conv(name, ic, oc, k, s, p, relu=True, src="frames"):
        w = init(name + "_w", tensor(z, name + "_w", (oc, ic, k, k), rng, ic * k * k))
        b = init(name + "_b", binit(z, name + "_b", oc, rng))
        nodes.append(helper.make_node("Conv", [src, w, b], [name],
                                      kernel_shape=[k, k], pads=[p, p, p, p], strides=[s, s]))
        if relu:
            nodes.append(helper.make_node("Relu", [name], [name + "_r"]))
            return name + "_r"
        return name

    def deconv(name, ic, oc, k, s, p, src, relu=True):
        w = init(name + "_w", tensor(z, name + "_w", (ic, oc, k, k), rng, oc * k * k))
        b = init(name + "_b", binit(z, name + "_b", oc, rng))
        nodes.append(helper.make_node("ConvTranspose", [src, w, b], [name],
                                      kernel_shape=[k, k], pads=[p, p, p, p], strides=[s, s]))
        if relu:
            nodes.append(helper.make_node("Relu", [name], [name + "_r"]))
            return name + "_r"
        return name

    x = conv("conv1", 6, 16, 5, 2, 2)            # 128x256 -> 64x128
    x = conv("conv2", 16, 32, 3, 2, 1, src=x)    # -> 32x64
    x = conv("conv3", 32, 32, 3, 2, 1, src=x)    # -> 16x32
    x = conv("conv4", 32, 64, 3, 2, 1, src=x)    # -> 8x16
    x = deconv("deconv0", 64, 64, 4, 2, 1, x)    # -> 16x32
    x = deconv("deconv1", 64, 32, 4, 2, 1, x)    # -> 32x64
    x = deconv("deconv2", 32, 16, 4, 2, 1, x)    # -> 64x128
    x = deconv("deconv3", 16, 8, 4, 2, 1, x)     # -> 128x256
    x = conv("conv5", 8, 2, 3, 1, 1, relu=False, src=x)
    nodes.append(helper.make_node("Identity", [x], ["flow"]))

    inp = helper.make_tensor_value_info("frames", TensorProto.FLOAT, [1, 6, 128, 256])
    out = helper.make_tensor_value_info("flow", TensorProto.FLOAT, [1, 2, 128, 256])
    graph = helper.make_graph(nodes, "flow_lite", [inp], [out], initializer=inits)
    model = helper.make_model(graph, opset_imports=[helper.make_opsetid("", 13)])
    model.ir_version = 8
    onnx.checker.check_model(model)
    onnx.save(model, str(out_path))
    print("wrote", out_path, out_path.stat().st_size)


def verify():
    import onnxruntime as ort

    cases = (("sr_x2.onnx", "image", (1, 3, 256, 256)), ("flow.onnx", "frames", (1, 6, 128, 256)))
    for name, iname, shape in cases:
        s = ort.InferenceSession(str(HERE / name), providers=["CPUExecutionProvider"])
        out = s.run(None, {iname: np.random.rand(*shape).astype(np.float32)})[0]
        print(name, iname, shape, "->", out.shape, "finite", bool(np.isfinite(out).all()),
              "range", round(float(out.min()), 4), round(float(out.max()), 4))


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--out-dir", default=str(HERE))
    a = ap.parse_args()
    d = Path(a.out_dir)
    d.mkdir(parents=True, exist_ok=True)
    make_sr(d / "sr_x2.onnx")
    make_flow(d / "flow.onnx")
    verify()
