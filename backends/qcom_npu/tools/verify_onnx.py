#!/usr/bin/env python3
"""Sanity check of the exported ONNX models with onnxruntime CPU."""
import numpy as np, onnxruntime as ort, sys
for name, shape in (("sr_x2.onnx", (1,3,256,256)), ("flow.onnx", (1,6,128,256))):
    s = ort.InferenceSession(name, providers=["CPUExecutionProvider"])
    i = s.get_inputs()[0]
    out = s.run(None, {i.name: np.random.rand(*shape).astype(np.float32)})[0]
    print(f"{name}: {i.name}{i.shape} -> {s.get_outputs()[0].name}{out.shape} ok")
