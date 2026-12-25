# weights/ — constants / tensors for the lite SR / Flow graphs

Everything in `build/onnx/gen_models.py` loads its tensors from here (SR) or derives
them analytically (Flow gen 2), so regenerating the ONNX is a no-op:

* `sr_x2.npz`   : conv1_w/b, conv2_w/b, conv3_w/b   (3x3 convs 3->24->24->12, PixelShuffle 2)
                  trained by `train_lite.py` on DIV2K; accuracy in `psnr.txt`.
* `flow_cv.npz` : *constants only, nothing learned* — la_w (ITU-R 601 luma), shift_w
                  (81 one-hot 9x9 shift kernels for sx,sy in [-4,4]), beta = 250,
                  radius = 4, smooth = 31.  The flow graph is an explicit cost-volume
                  matcher written in `make_flow()`; the file just documents its numbers.

`weights/flow.npz` (FlowNetS-lite, generation 1) was removed in round 6: it never
converged (constant predictor, EPE ~1.5 px, output dy ~ -0.10 for every input) and is
no longer referenced by any graph.
