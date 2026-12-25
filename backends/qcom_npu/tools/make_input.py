#!/usr/bin/env python3
"""Generate a float32 raw tile for qnn_runner (NHWC, 256x256x3 by default)."""
import argparse, numpy as np

ap = argparse.ArgumentParser()
ap.add_argument("--w", type=int, default=256)
ap.add_argument("--h", type=int, default=256)
ap.add_argument("--c", type=int, default=3)
ap.add_argument("--frames", type=int, default=1, help="2 for flow (prev|next concatenated)")
ap.add_argument("--out", default="tile.raw")
a = ap.parse_args()
c = a.c * a.frames
ys, xs = np.mgrid[0:a.h, 0:a.w].astype(np.float32)
img = np.zeros((a.h, a.w, c), dtype=np.float32)
for ch in range(c):
    img[..., ch] = ((xs * (ch + 1) + ys * (ch + 2)) % 255.0) / 255.0
img.astype(np.float32).tofile(a.out)
print(a.out, img.size, "float32 values,", img.nbytes, "bytes; shape", img.shape)
