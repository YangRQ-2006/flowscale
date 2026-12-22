# backends/qcom_npu — 微玄 / CFSS 高通 HTP 后端

用 QAIRT/QNN **2.50.0.260828** 在 x86 Linux 上离线编译的轻量 NPU 资产，目标机为 Xiaomi 25098PN5AC（SM8850，HTP v81）。
本版本已换成**训练过的真实权重**（DIV2K），并修掉了 `graphExecute` 的张量维度悬空 bug。

## 目录

```
backends/qcom_npu/
├── qnn_runner              # arm64-v8a 可执行（NDK r27b，API 30+，动态加载 QNN；含常驻 IPC）
├── cfss_offline            # arm64-v8a 离线帧管线验证工具（Flow → CPU warp/blend → SR 2×）
├── backend.sh              # CFSS 后端契约：probe / start / stop / status
├── pipeline/               # cfss_offline.c + build_offline.sh
├── models/
│   ├── sr_x2.bin           # 超分 2×，HTP v81 context binary（graph sr_x2，258 KB）
│   ├── sr.json             # 输入输出名/dims/dtype/量化/结构说明
│   ├── flow.bin            # 光流，HTP v81 context binary（graph flow，410 KB）
│   ├── flow.json
│   ├── sr_x2_v79.bin       # 可选：v79 兼容版（同图，dsp_arch v79 编译）
│   └── flow_v79.bin
├── weights/                # 训练好的权重（NPZ，键名与 gen_models.py 一致）
│   ├── sr_x2.npz           # conv1_w/b conv2_w/b conv3_w/b
│   └── flow.npz            # conv1..5 + deconv0..3
├── runtime/                # aarch64 运行库 + Hexagon skel
│   ├── libQnnHtp.so, libQnnSystem.so, libQnnHtpNetRunExtensions.so
│   ├── libQnnHtpV81Stub.so, libQnnHtpV79Stub.so
│   ├── htp_v81.json / htp_v79.json   # 编译时用的 backend extension 配置
│   └── skel/hexagon-v81/libQnnHtpV81Skel.so, skel/hexagon-v79/libQnnHtpV79Skel.so
├── tools/
│   ├── make_input.py       # 造 float32 raw 输入
│   └── verify_onnx.py      # onnxruntime CPU 形状/通道校验
└── build/
    ├── onnx/               # gen_models.py（读 weights/*.npz）+ sr_x2.onnx + flow.onnx
    ├── runner/             # qnn_runner.c + build.sh
    └── scripts/            # htp_v81.json / htp_v79.json / backend_ext_v81.json / convert_all.sh
```

## 模型规格（当前版本）

| 模型 | graph | 输入 | 输出 | dtype | params | MACs/帧 | 目标 |
|---|---|---|---|---|---|---|---|
| SR 2× | `sr_x2` | `image` 1×256×256×3 NHWC | `out_image` 1×512×512×3 | FP16 无量化 | 8 484 | 556.0 M | <10 ms/tile |
| Flow | `flow` | `frames` 1×128×256×6（前帧 RGB ‖ 后帧 RGB） | `flow` 1×128×256×2，(dx,dy) 像素 | FP16 无量化 | 34 946 | 276.5 M | <5 ms/帧 |

**SR 结构**：残差形式 `out = bilinear2x(image) + PixelShuffle_2(conv3×3: 3→24→24→12)`。
- 双线性基座在图内（`ResizeBilinear`，half_pixel，即 align_corners=False），残差分支只学细节，所以输出**永远不会低于双线性基线**，训练也更快收敛。
- 输入按 NHWC 喂 FP16 raw；输出 0..1 浮点，边缘可能轻微越界，host 侧 clamp 即可。

**Flow 结构**：FlowNetS-lite，conv 6→16(k5s2)→32→32→64(s2) 后接 4 个 ConvTranspose ×2 回到 128×256，末层 conv 8→2。

## 权重来源与精度

- 训练脚本：`train_lite.py`（在仓库根，依赖 torch CPU）；数据：DIV2K 100 张 HR 验证集，随机 64×64 LR patch，L1 损失，Adam+cosine。
- SR 与双线性/双三次基线在同一批 512×512 裁片上对比，PSNR 见 `weights/psnr.txt`。
- Flow 用 DIV2K 裁片做**合成平移**监督（|d| ≤ 4 px），EPE ≈ 1.5 px；它是“能跑、方向对”的演示模型，真实运动需要拿 Sintel/KITTI 微调（同一份 npz 键名，换数据即可）。
- 两个模型都是**演示级**：参数量按“单帧 SR <10 ms”倒推出来的，追求的是成本与链路打通，不是 SOTA 画质。

## 设备侧用法

```sh
# 模块化部署（CFSS 模块会自动把 runtime 镜像到 /data/local/tmp 再跑）
sh /data/adb/modules/cfss_universal/backends/qcom_npu/backend.sh status
sh .../backend.sh probe com.miHoYo.Yuanshen

# 离线单帧 SR + 纯 NPU 耗时
/data/local/tmp/cfss_universal_qnn_runtime/qnn_runner run \
  --qnn-lib-dir /data/local/tmp/cfss_universal_qnn_runtime \
  --models-dir /data/adb/modules/cfss_universal/backends/qcom_npu/models \
  --model sr_x2.bin --input /data/local/tmp/tile_sr.raw \
  --output /data/local/tmp/sr_out.raw --repeat 50 --log info

# 光流
... --model flow.bin --input /data/local/tmp/frames.raw --output /data/local/tmp/flow_out.raw --repeat 50

# 守护进程（给 CFSS / cfss_offline 用）
sh .../backend.sh start com.miHoYo.Yuanshen
sh .../backend.sh stop  com.miHoYo.Yuanshen
```

### 常驻推理 IPC（`start` 起）

`start` 先 bind socket 再 fork，**子进程里**才 `dlopen` QNN 并加载模型（避免 fork 继承 QNN 线程状态）；
加载完通过 pipe 给父进程回一个 `'R'`，所以 `start` 返回 0 就代表模型已就绪，失败会返回非 0。
同时加载 SR 与 Flow：SR 取 `--model`（默认 `sr_x2.bin`），Flow 跟随 SR 架构：
模型名含 `v79` → `flow_v79.bin`，否则 `flow.bin`；**Flow 加载失败不阻塞 SR**。

socket 命令（每条一个连接，回复一行）：

| 命令 | 回复 | 说明 |
|---|---|---|
| `sr <in.raw> <out.raw>` | `ok <ms>` / `err sr_failed code=N` | float32 NHWC 256×256×3 → 512×512×3 float32；`<ms>` 为纯 `graphExecute` |
| `flow <in.raw> <out.raw>` | `ok <ms>` / `err flow_failed code=N` / `err no_flow_model` | 128×256×6 → 128×256×2 float32 |
| `stats` | `ok sr_loaded=.. flow_loaded=.. sr_ms=.. flow_ms=.. sr_count=.. flow_count=.. flow_model=..` | 最近一次耗时与加载状态 |
| `stop` | `stopping` | 释放两个 session、删 socket/pid 退出 |

`code`：1 读输入失败，2 输入大小/类型不符，3 `graphExecute` 失败，4 输出写盘失败。

### 离线帧管线验证

```sh
sh pipeline/build_offline.sh build-arm64            # 产物 pipeline/build-arm64/cfss_offline
./cfss_offline --ipc <$CFSS_RUNTIME_DIR>/qnn_runner_<pkg>.sock --synth --out /data/local/tmp/cfss_offline_out/o
# 输出 o_prev.ppm / o_mid.ppm / o_sr.ppm + o.mid.raw / o.sr.raw / o.flow_out.raw
```

`run` 打印 `iter N: x.xxx ms` 与 `npu_us_avg` / `npu_ms_avg`（CLOCK_MONOTONIC，只含 `graphExecute`，不含读盘和首次加载）。
输出 raw 大小：SR `1×512×512×3` float32（`--out-fp16` 则减半），Flow `1×128×256×2` float32。

注意：
- FastRPC 的 `ADSP_LIBRARY_PATH` 必须用**分号** `;` 分隔，不能用冒号。
- `qnn_runner` 不静态打包 `libcdsprpc.so`，依赖系统/App 提供。
- 用户态 socket 路径 ≤108 字节，`backend.sh` 用 `/data/local/tmp/cfss_qnn_state/<pkg>/` 这类短路径。

## 本轮修复的两个问题

1. **`graphExecute failed 0x1774 / Tensor ID 23 dim 1 mismatch. 512 != 0`**：`clone_tensor()` 之前只浅拷贝 `systemContextGetBinaryInfo()` 返回的 `name`/`dimensions` 指针，而那块内存在 `systemContextFree()` + `free(buf)` 后已释放，dims 读到 0。现改为深拷贝（`strdup` + `calloc/memcpy`），并在 `session_free()` 里逐个释放。
2. **权重是随机初始化**：`gen_models.py` 现在优先读 `weights/{sr_x2,flow}.npz`，缺失才退回随机（并在文件名注释里标明只能用来测耗时）。

## 重新编译 / 重新转换

```sh
export QAIRT_SDK_ROOT=/path/to/qairt/2.50.0.260828
export ANDROID_NDK=/path/to/android-ndk-r27b

# 1) 训练（可选，已有 weights/*.npz 可跳过）
python -m venv trainpy && trainpy/bin/pip install torch --index-url https://download.pytorch.org/whl/cpu
trainpy/bin/pip install numpy pillow onnx onnxruntime
trainpy/bin/python train_lite.py --data data/div2k --sr-iters 5000 --flow-iters 5000

# 2) ONNX（读 weights/）
python3 build/onnx/gen_models.py --out-dir build/onnx

# 3) 转 QNN + 编 context binary（v81 + v79），并装进 models/
source $QAIRT_SDK_ROOT/bin/envsetup.sh
sh build/scripts/convert_all.sh both

# 4) runner
sh build/runner/build.sh build-arm64
```

`convert_all.sh` 里 `backend_ext_v81.json` 的 `config_file_path` 必须指向 **绝对路径**的 `htp_v81.json`，写错就会报 `Unable to initialize backend extensions`。
生成后可用 `qnn-context-binary-utility --context_binary models/sr_x2.bin --json_file /tmp/i.json` 校验：`socModel 87` = SM8850，`socModel 69` = SM8750。
