"""Generate lightweight ONNX models for the Weixuan QNN NPU backend.

  sr_x2.onnx : ESPCN x2 upscaler,  input "image" [1,3,256,256] -> "out_image" [1,3,512,512]
  flow.onnx  : FlowNet-lite flow,  input "frames" [1,6,128,256] -> "flow" [1,2,128,256]

Tensor values come from ../weights/{sr_x2,flow}.npz (written by train_lite.py on DIV2K).
If an npz is missing, seeded-random values are used -- those are timing-only models and
must not be shipped as a quality model.
"""
import argparse
import os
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
# Cost-volume optical flow (generation 2, replaces the collapsed FlowNetS-lite).
#
#   frames [1,6,128,256] = prev RGB | next RGB
#     -> luminance of each frame                         Conv 6->1 (ITU-R 601 weights)
#     -> luma(b) shifted by every integer (sx,sy) in [-4,4]^2   Pad(edge) + Conv 1->81, 9x9 one-hot
#     -> C[k] = |luma(a) - shift_k(luma(b))|                    Abs(Sub) -> 81 channels
#     -> box smooth 31x31 (separable 31x1 + 1x31, depthwise, Pad(edge) before each)
#     -> weights = softmax(-beta * C)                           beta = CV_BETA
#     -> (dx, dy) = sum_k w_k * (sx_k, sy_k)                    1x1 convs, LR pixel units
#   flow [1,2,128,256]
#
# Why: the old FlowNetS-lite (conv stack on the 6-channel input, no matching)
# never got below the constant predictor (EPE ~1.5 px, output collapsed to
# dy ~ -0.107 independent of the input).  An explicit cost volume is a template
# matcher: it cannot collapse, is exactly 0 on identical frames (edge padding
# keeps the border honest), and averages 0.25 px EPE on DIV2K translations
# |d| <= 4 px with sigma = 0.012 noise.
CV_R = 4          # search radius in LR pixels (81 candidates)
CV_BETA = 250.0   # softmax inverse temperature on the box-smoothed L1 cost
CV_SMOOTH = 31    # cost-volume box window (pixels)
CV_LUMA = (0.299, 0.587, 0.114)


def make_flow(out_path: Path, seed: int = 2) -> None:
    import numpy as _np
    R = CV_R
    cands = [(sx, sy) for sy in range(-R, R + 1) for sx in range(-R, R + 1)]
    K = len(cands)
    inits, nodes = [], []

    def init(name, arr):
        inits.append(numpy_helper.from_array(arr.astype(_np.float32), name))
        return name

    # luminance of prev (frames[0:3]) and next (frames[3:6])
    wla = _np.zeros((1, 6, 1, 1), _np.float32)
    wla[0, 0:3, 0, 0] = CV_LUMA
    wlb = _np.zeros((1, 6, 1, 1), _np.float32)
    wlb[0, 3:6, 0, 0] = CV_LUMA
    init("la_w", wla)
    init("lb_w", wlb)
    init("rep_w", _np.ones((K, 1, 1, 1), _np.float32))
    ws = _np.zeros((K, 1, 2 * R + 1, 2 * R + 1), _np.float32)
    for k, (sx, sy) in enumerate(cands):
        ws[k, 0, R + sy, R + sx] = 1.0
    init("shift_w", ws)
    wv = _np.zeros((K, 1, CV_SMOOTH, 1), _np.float32)
    wv[:, 0, :, 0] = 1.0 / CV_SMOOTH
    wh = _np.zeros((K, 1, 1, CV_SMOOTH), _np.float32)
    wh[:, 0, 0, :] = 1.0 / CV_SMOOTH
    init("smooth_v_w", wv)
    init("smooth_h_w", wh)
    init("px_w", _np.array([c[0] for c in cands], _np.float32).reshape(1, K, 1, 1))
    init("py_w", _np.array([c[1] for c in cands], _np.float32).reshape(1, K, 1, 1))
    init("neg_beta", _np.array([-CV_BETA], _np.float32))

    # Pad(edge) lengths as INT64 initializers (opset 13 Pad takes pads as a tensor input)
    def pads(name, h, w):
        inits.append(numpy_helper.from_array(_np.array([0, 0, h, w, 0, 0, h, w], _np.int64), name))
        return name

    S = CV_SMOOTH // 2
    pads("pads_lb", R, R)
    pads("pads_sv", S, 0)
    pads("pads_sh", 0, S)

    nodes += [
        helper.make_node("Conv", ["frames", "la_w"], ["la"], kernel_shape=[1, 1]),
        helper.make_node("Conv", ["frames", "lb_w"], ["lb"], kernel_shape=[1, 1]),
        helper.make_node("Conv", ["la", "rep_w"], ["la_rep"], kernel_shape=[1, 1]),
        # edge-replicate luma(b) by R, then every 9x9 tap is a valid shift
        helper.make_node("Pad", ["lb", "pads_lb"], ["lb_p"], mode="edge"),
        helper.make_node("Conv", ["lb_p", "shift_w"], ["lb_sh"], kernel_shape=[2 * R + 1, 2 * R + 1]),
        helper.make_node("Sub", ["la_rep", "lb_sh"], ["diff"]),
        helper.make_node("Abs", ["diff"], ["cost"]),
        # separable 31x31 box smoothing, edge padded on the axis that is filtered
        helper.make_node("Pad", ["cost", "pads_sv"], ["cost_pv"], mode="edge"),
        helper.make_node("Conv", ["cost_pv", "smooth_v_w"], ["cost_v"], kernel_shape=[CV_SMOOTH, 1], group=K),
        helper.make_node("Pad", ["cost_v", "pads_sh"], ["cost_pvh"], mode="edge"),
        helper.make_node("Conv", ["cost_pvh", "smooth_h_w"], ["cost_s"], kernel_shape=[1, CV_SMOOTH], group=K),
        helper.make_node("Mul", ["cost_s", "neg_beta"], ["logits"]),
        helper.make_node("Softmax", ["logits"], ["weights"], axis=1),
        helper.make_node("Conv", ["weights", "px_w"], ["dx"], kernel_shape=[1, 1]),
        helper.make_node("Conv", ["weights", "py_w"], ["dy"], kernel_shape=[1, 1]),
        helper.make_node("Concat", ["dx", "dy"], ["flow"], axis=1),
    ]

    inp = helper.make_tensor_value_info("frames", TensorProto.FLOAT, [1, 6, 128, 256])
    out = helper.make_tensor_value_info("flow", TensorProto.FLOAT, [1, 2, 128, 256])
    graph = helper.make_graph(nodes, "flow_cv", [inp], [out], initializer=inits)
    model = helper.make_model(graph, opset_imports=[helper.make_opsetid("", 13)])
    model.ir_version = 8
    onnx.checker.check_model(model)
    onnx.save(model, str(out_path))
    print("wrote", out_path, out_path.stat().st_size)


def save_flow_weights(out_path: Path) -> None:
    """Dump the fixed cost-volume constants so weights/ describes the shipped model."""
    R = CV_R
    cands = [(sx, sy) for sy in range(-R, R + 1) for sx in range(-R, R + 1)]
    K = len(cands)
    ws = np.zeros((K, 1, 2 * R + 1, 2 * R + 1), np.float32)
    for k, (sx, sy) in enumerate(cands):
        ws[k, 0, R + sy, R + sx] = 1.0
    np.savez(out_path,
             la_w=np.array([0.299, 0.587, 0.114, 0, 0, 0], np.float32),
             lb_w=np.array([0, 0, 0, 0.299, 0.587, 0.114], np.float32),
             shift_w=ws,
             beta=np.array([CV_BETA], np.float32),
             radius=np.array([CV_R], np.float32),
             smooth=np.array([CV_SMOOTH], np.float32),
             )


def verify():
    import onnxruntime as ort

    for name, iname, shape in (("sr_x2.onnx", "image", (1, 3, 256, 256)),):
        s = ort.InferenceSession(str(HERE / name), providers=["CPUExecutionProvider"])
        out = s.run(None, {iname: np.random.rand(*shape).astype(np.float32)})[0]
        print(name, iname, shape, "->", out.shape, "finite", bool(np.isfinite(out).all()),
              "range", round(float(out.min()), 4), round(float(out.max()), 4))
    # flow: zeros -> 0, identical frames -> 0, -1px x shift -> dx ~ -1
    s = ort.InferenceSession(str(HERE / "flow.onnx"), providers=["CPUExecutionProvider"])
    z = s.run(None, {"frames": np.zeros((1, 6, 128, 256), np.float32)})[0]
    print("flow.onnx zeros -> |max|", float(np.abs(z).max()))
    img = np.random.rand(1, 3, 128, 256).astype(np.float32)
    # smooth the random image so the shift is well defined
    img = (img + np.roll(img, 1, 3) + np.roll(img, -1, 3) + np.roll(img, 1, 2) + np.roll(img, -1, 2)) / 5.0
    same = s.run(None, {"frames": np.concatenate([img, img], 1)})[0]
    print("flow.onnx same frame -> |max|", float(np.abs(same).max()))
    b = np.roll(img, -1, axis=3)   # b(x) = a(x+1)  ->  d = -1
    sh = s.run(None, {"frames": np.concatenate([img, b], 1)})[0]
    print("flow.onnx shift -1px x -> dx %.3f dy %.3f" % (float(sh[0, 0, 16:-16, 16:-16].mean()),
                                                         float(sh[0, 1, 16:-16, 16:-16].mean())))


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--out-dir", default=str(HERE))
    a = ap.parse_args()
    d = Path(a.out_dir)
    d.mkdir(parents=True, exist_ok=True)
    make_sr(d / "sr_x2.onnx")
    make_flow(d / "flow.onnx")
    save_flow_weights(WEIGHTS / "flow_cv.npz")
    verify()
