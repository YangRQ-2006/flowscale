# weights/ — trained tensors for the lite SR / Flow graphs

Keys match `build/onnx/gen_models.py` exactly, so regenerating the ONNX is a no-op apart from
loading these arrays:

* `sr_x2.npz`  : conv1_w/b, conv2_w/b, conv3_w/b   (3x3 convs 3->24->24->12, PixelShuffle 2)
* `flow.npz`   : conv1..conv5_w/b, deconv0..deconv3_w/b  (FlowNetS-lite)

Produced by `train_lite.py` (repo root) on DIV2K; accuracy numbers in `psnr.txt`.
Both are demonstration-scale models sized for a <10 ms/tile mobile budget, not SOTA quality.
