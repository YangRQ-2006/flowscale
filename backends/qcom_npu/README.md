# backends/qcom_npu — 微玄 / CFSS 高通 HTP 后端

用 QAIRT/QNN **2.50.0.260828** 在 x86 Linux 上离线编译的轻量 NPU 资产，目标机为 Xiaomi 25098PN5AC（SM8850，HTP v81）。
本版本已换成**训练过的真实权重**（DIV2K），并修掉了 `graphExecute` 的张量维度悬空 bug。

## 目录

```
backends/qcom_npu/
├── qnn_runner              # arm64-v8a 可执行（NDK r27b，API 30+；常驻 IPC + perf_profile + 静止跳过 + fd I/O）
├── libhtpextshim.so        # HTP extensions C++ 包装（perf_profile 用，qnn_runner 运行时 dlopen；runtime/ 下也有一份）
├── cfss_offline            # arm64-v8a 离线帧管线验证工具（两帧插帧 + 多帧时域超分 CFTSR-lite）
├── cfss_capture.jar        # app_process 系统层镜像采集探针（classes.dex）
├── cfss_rt / cfss_rt.jar / libcfss_rt.so   # P2 最小实时闭环（VirtualDisplay → HardwareBuffer → EGLImage → GL blit → 覆盖层，第七轮）
├── cfss_gpu                # EGL pbuffer + GLES3 合成骨架（warp_blend / hud_mask / sr_lite）
├── backend.sh              # CFSS 后端契约：probe / start / stop / status
├── pipeline/               # cfss_offline.c + build_offline.sh
├── models/
│   ├── sr_x2.bin           # 超分 2×，HTP v81 context binary（graph sr_x2，258 KB）
│   ├── sr.json             # 输入输出名/dims/dtype/量化/结构说明
│   ├── flow.bin            # 光流（代价体 matcher gen2），HTP v81 context binary（graph flow，1.0 MB）
│   ├── flow.json
│   ├── sr_x2_v79.bin       # 可选：v79 兼容版（同图，dsp_arch v79 编译）
│   └── flow_v79.bin
├── weights/                # 训练好的权重（NPZ，键名与 gen_models.py 一致）
│   ├── sr_x2.npz           # conv1_w/b conv2_w/b conv3_w/b（训练所得）
│   └── flow_cv.npz         # 固定解析常量（la_w / shift_w / beta / radius / smooth），无训练权重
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
    ├── runner/             # qnn_runner.c + build.sh + ext/htp_ext_shim.cpp
    ├── capture/            # CfssCapture.java + build_capture.sh
    ├── gpu/                # cfss_gpu.c + build_gpu.sh + shaders/{warp_blend,hud_mask,sr_lite}.frag
    └── scripts/            # htp_v81.json / htp_v79.json / backend_ext_v81.json / convert_all.sh
```

## 模型规格（当前版本）

| 模型 | graph | 输入 | 输出 | dtype | params | MACs/帧 | 目标 |
|---|---|---|---|---|---|---|---|
| SR 2× | `sr_x2` | `image` 1×256×256×3 NHWC | `out_image` 1×512×512×3 | FP16 无量化 | 8 484 | 556.0 M | <10 ms/tile |
| Flow | `flow` | `frames` 1×128×256×6（前帧 RGB ‖ 后帧 RGB） | `flow` 1×128×256×2，(dx,dy) 像素 | FP16 无量化 | 11 839 | 379.8 M | <12 ms/帧 |

**SR 结构**：残差形式 `out = bilinear2x(image) + PixelShuffle_2(conv3×3: 3→24→24→12)`。
- 双线性基座在图内（`ResizeBilinear`，half_pixel，即 align_corners=False），残差分支只学细节，所以输出**永远不会低于双线性基线**，训练也更快收敛。
- 输入按 NHWC 喂 FP16 raw；输出 0..1 浮点，边缘可能轻微越界，host 侧 clamp 即可。

**Flow 结构（第六轮起，代价体 gen 2）**：显式代价体匹配器（无学习权重，常量见 `weights/flow_cv.npz`）。
`luma(prev)` / `luma(next)` 1×1 conv（ITU-R 601 系数）→ `luma(next)` 先 `Pad(edge)` 4 px → 9×9 移位 conv 1→81（覆盖 sx,sy∈[−4,4] 的全部 81 个整数位移，one-hot 核）→
`cost = |luma(prev) − shift(luma(next))|`（81 通道）→ 可分离 31×31 盒滤波（两个 depthwise conv 31×1、1×31，group=81，各自先 `Pad(edge)`）→
`softmax(−250·cost)` → soft-argmax（1×1 conv 乘 sx / sy 表）→ `(dx,dy)`（LR 像素单位）。
旧 FlowNetS-lite（34 946 参数，6 通道 conv 堆、无匹配层）训练后塌缩成常数预测器（任何输入都输出 dy≈−0.10，EPE≈1.5 px），第六轮已整体替换并从 `weights/` 删除。

## 权重来源与精度

- 训练脚本：`train_lite.py`（在仓库根，依赖 torch CPU）；数据：DIV2K 100 张 HR 验证集，随机 64×64 LR patch，L1 损失，Adam+cosine。
- SR 与双线性/双三次基线在同一批 512×512 裁片上对比，PSNR 见 `weights/psnr.txt`。
- Flow gen 2 为解析构造，无需训练：同帧输入/全零输入输出 0（逐像素 ≤0.0008，fp16 舍入），−1 px 平移 → dx=−1.000；DIV2K 加噪（σ=0.012）随机平移 |d|≤4 的 EPE ≈ 0.25 px。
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

---

## 第三轮新增（v0.0.5）：功耗档 + 静止跳过 + 多帧时域超分 + 采集探针 + GPU 骨架

### 0. 本轮改动文件

| 文件 | 说明 |
|---|---|
| `qnn_runner` | 覆盖：perf_profile、静止跳过、flowdiff、`--in-fd/--out-fd`、`stats` 扩展、CLI `stats/perf` 自动找 socket |
| `libhtpextshim.so` | 新增（顶层 + `runtime/` 各一份）：HTP extensions 的 C++ 包装（NDK clang++ / libc++），qnn_runner 运行时 dlopen |
| `cfss_offline` | 覆盖：多帧时域超分 CFTSR-lite（原 `--synth` / `--prev/--next` 两帧模式保持不变） |
| `cfss_capture.jar` | 新增：`app_process` 系统层镜像采集探针（classes.dex 6920 B） |
| `cfss_gpu` | 新增：EGL pbuffer + GLES3 合成骨架（warp_blend / hud_mask / sr_lite） |
| `build/capture/` | `CfssCapture.java`（删掉 2 个 hidden API 的编译期 import，运行时仍全反射）+ `build_capture.sh` |
| `build/gpu/` | `cfss_gpu.c` + `build_gpu.sh` + `shaders/*.frag` + 生成的 `shader_src.h` |
| `build/runner/ext/` | `htp_ext_shim.cpp`（extern "C" 4 个入口） |

### 1. qnn_runner：perf_profile / 静止跳过 / fd 路径

**perf_profile 是怎么生效的**：`perf_profile` 不是 `QnnHtpPerfInfrastructure` 的 power mode，而是 `libQnnHtpNetRunExtensions.so`
的 JSON schema 定义的（`{"devices":[{"cores":[{"perf_profile":"<name>"}]}]}`），由该库导出的 C++（libc++ ABI）`IBackend` 接口实现：
`create → setupLogging → initialize(libQnnHtp.so 的 handle) → loadConfig(json) → beforeCreateDevice(socModel, &configs) → afterCreateDevice`。
`libhtpextshim.so` 把它包成 `htp_ext_open / htp_ext_device_configs / htp_ext_after_device / htp_ext_close`；
`session_open()` 里把 `beforeCreateDevice(socModel)` 拿到的 `QnnDevice_Config_t*[]` 传给 `api.deviceCreate(log, cfgs, &device)`。
- 必须用 **NDK clang++（libc++）** 编 shim：用 libstdc++ 编出来调 `loadConfig` 会报 `Cannot open file <乱码>`（std::string ABI 不匹配）。
- `socModel` 必须给 **87**（SM8850）：给 0 时 `beforeCreateDevice` 返回 0 个 config（x86 上用同一份库验证：87 → 2 个 config；非法档名被库改成 HIGH_PERFORMANCE）。
- shim 缺失 / `libQnnHtpNetRunExtensions.so` 不在 `--qnn-lib-dir` 时自动退回 `deviceCreate(log, NULL, &device)`，推理不受影响。

参数与命令：

- `--perf-profile <name>` / `CFSS_HTP_PERF_PROFILE`（默认 `balanced`）；可用：`burst / balanced / sustained_high_performance / high_performance / power_saver / low_power_saver / high_power_saver / extreme_power_saver`（`default` → high_performance）
- `--soc-model <id>` / `CFSS_HTP_SOC_MODEL`（默认 87）
- `--perf-auto` / `CFSS_HTP_PERF_AUTO=1`（默认关）：daemon 250 ms poll 一次；连续 `CFSS_IDLE_WINDOWS`（默认 4，≈1 s）无请求 → `low_power_saver`；热区温度 ≥ `CFSS_TEMP_EXTREME_MC`（默认 80000 = 80 ℃）→ `power_saver`；下一个请求到来后切回基础档（启动档或 `perf` 指定的档）
- socket `perf <profile>`：释放 SR/Flow 两个 session + ext → 按新档重写 `<runtime_dir>/htp_ext_<profile>.json` → ext_load → 重开两个 session（不退出进程，socket 保持监听）；失败自动回滚旧档并回复 `err perf_failed (rolled back to ...)`
- socket `stats`：在原有字段后追加 `perf_profile=.. static_threshold=.. static_skips=.. ext=0|1 auto=0|1`
- CLI `qnn_runner stats`（= `status`，并打印 daemon 的 stats）与 `qnn_runner perf <profile>`：自动找 socket（`--ipc` → `$CFSS_RUNTIME_DIR/qnn_runner_*.sock` → `/data/local/tmp/cfss_qnn_state/*/qnn_runner_*.sock` → `/data/local/tmp/cfss` → `/data/local/tmp`），不需要知道 pkg
- 静止跳过：`--static-threshold <v>` / `CFSS_STATIC_THRESHOLD`（默认 0=关）；socket `flow <in> <out> [threshold]` 第三参数可临时覆盖；`mad = mean|prevRGB − nextRGB|`（128×256×6 输入）；`mad < threshold` 时不调 `graphExecute`，写出**全零** flow 输出文件（保证下游仍可读），回复 `ok static <mad>`；正常仍回复 `ok <ms>`
- socket `flowdiff <in.raw> <out.json>`：只算 MAD，写 `{"mad":..,"pixels":32768,"threshold":..,"static":true|false}`，回复 `ok mad <mad> static 0|1`；本地版 `qnn_runner flowdiff <in.raw> <out.json> [--static-threshold v]`（不依赖 daemon）
- 零拷贝路径：`run --in-fd <n> --out-fd <n>` 直接读写已打开的 fd（memfd 等，优先于 `--input/--output`）

设备侧验收（推回后）：

```sh
B=/data/adb/modules/cfss_universal/backends/qcom_npu
sh $B/backend.sh status
sh $B/backend.sh probe com.miHoYo.Yuanshen        # probe: htp ext OK perf_profile=balanced soc_model=87
sh $B/backend.sh start com.miHoYo.Yuanshen
$B/qnn_runner stats                                # 含 perf_profile=balanced ext=1
$B/qnn_runner perf power_saver                     # ok perf_profile=power_saver
$B/qnn_runner stats                                # perf_profile=power_saver（SR/Flow 已重建）
# 热切后再跑 SR/Flow 验证仍可执行（cfss_offline --synth 或 qnn_runner run ...）
$B/qnn_runner perf balanced
# 静止跳过（同一个文件当 prev/next → mad=0）
$B/qnn_runner flowdiff /data/local/tmp/frames_static.raw /data/local/tmp/flow_stat.json --static-threshold 0.002
# → mad=0.000000 ... static=1；JSON 写到 flow_stat.json
$B/qnn_runner run --repeat 50 --model sr_x2.bin --input tile.raw --output out.raw
sh $B/backend.sh stop com.miHoYo.Yuanshen
```

> 如果 `probe` 显示 `htp ext NOT-APPLIED`：确认 `libhtpextshim.so` 在 `$B/` 或 `$B/runtime/`（runtime 目录会被模块镜像到 `/data/local/tmp/cfss_universal_qnn_runtime/`，记得删掉该目录里的旧 `qnn_runner`/`runtime` 镜像让它重同步），且 `--qnn-lib-dir` 下有 `libQnnHtpNetRunExtensions.so`。

### 2. cfss_offline：多帧时域超分（CFTSR-lite）

```sh
# 5 帧序列（256×256×3 float32 raw）
./cfss_offline --ipc <$CFSS_RUNTIME_DIR>/qnn_runner_<pkg>.sock \
    --frames a.raw,b.raw,c.raw,d.raw,e.raw --out /data/local/tmp/tsr/t
# 或者目录模式（按文件名排序，只收 256×256×3 的 *.raw，自动跳过 *.flow_* / *.sr_* / *.mid*）
./cfss_offline --ipc <sock> --dir /data/local/tmp/frames --out /data/local/tmp/tsr/t
# 可选：高清参考（512×512×3）→ 打印 PSNR；单个 ref 只对最后一帧
./cfss_offline --ipc <sock> --dir ... --out ... --ref ref0.raw,ref1.raw,...
# 可选：把静止阈值透传给 flow 命令（daemon 侧 --static-threshold 为 0 时用）
... --skip-static 0.002
```

算法（第 N 帧，N≥1）：Flow(N-1→N) on HTP（128×256，mid-res 像素）→ 用双线性上采样的流场把上一帧的 **TSR**（512×512）和它的方差图一起 warp 到当前时刻 → 与当前帧 SR 按可信度融合：
`d = 5×5 局部的 mean|SR_N − warped_TSR|`，`w = αmax · 1/(1+(d/τ)²) · 1/(1+0.5·var/τ²)`，`TSR_N = w·warped + (1−w)·SR_N`；越界像素 w=0；方差图按 `0.85·warped_var + 0.15·|SR_N − TSR_N|²` 更新。
默认 `τ=0.06`（`--tau`）、`αmax=0.75`（`--alpha-max`）。

输出：`<out>_sr_frameN.ppm`、`<out>_tsr_frameN.ppm`（N=0..K-1，512×512）；每帧一行
`frame N: flow_ms=.. warp_ms=.. sr_ms=.. fuse_ms=.. sr_rtt_ms=.. psnr_sr=.. psnr_tsr=.. (ref|bilinear)`，最后一行 `summary: ...`。
`--ref` 缺省时 PSNR 相对「当前帧 256×256 双线性 2×」计算（此时 `psnr_sr=99` 说明 SR 就是双线性基线，属正常）。
原 `--synth` 两帧模式输出不变（`o_prev.ppm / o_mid.ppm / o_sr.ppm`），并顺手修了 `flow_rtt_ms` 那行打印成 SR 回复的问题。

### 3. cfss_capture.jar

`build_capture.sh` 用 JDK 17 + build-tools 35.0.0 的 d8 + `platforms/android-35/android.jar` 编译；原 `CfssCapture.java` 因 `import android.hardware.display.DisplayManagerGlobal;` 与 `import android.view.DisplayInfo;` 两个 hidden API 编译失败，已删掉这两行 import（代码里本来就是 `Class.forName` / 反射访问字段，功能不变）。

```sh
CLASSPATH=/data/adb/modules/cfss_universal/backends/qcom_npu/cfss_capture.jar \
  app_process /system/bin CfssCapture --out /data/local/tmp/cfss_cap --frames 2 --wait-ms 2000
ls -l /data/local/tmp/cfss_cap*.ppm
```

### 4. cfss_gpu：EGL pbuffer + GLES3 合成骨架

`build/gpu/shaders/`：`warp_blend.frag`（prev/next RGB16F + RG16F flow → `0.5·prev(x+0.5d)+0.5·next(x−0.5d)`，`|d|` 钳到 `--max-flow`，与 CPU 参考同一坐标约定，已用 NDK `glslc` 校验通过）、`hud_mask.frag`（16 个归一化矩形 uniform，掩码内输出 `uBase` 原像素）、`sr_lite.frag`（Catmull-Rom 4×4 + 方向性斜坡锐化 `uSharp` + 双带限幅 `uRingLo=1.35 / uRingHi=2.35`）。shader 编译时嵌入 `shader_src.h`，运行时可用 `--shaders <dir>` 覆盖。

```sh
# 用 cfss_offline 产出的 prev/mid/flow_out 做对比（cfss_offline --synth --out /data/local/tmp/o 会写出 o.flow_out.raw / o.mid.raw）
B=/data/adb/modules/cfss_universal/backends/qcom_npu
$B/cfss_gpu --prev prev.raw --next next.raw --flow flow.raw --out /data/local/tmp/gpu_mid.ppm \
            --raw-out /data/local/tmp/gpu_mid.raw --compare /data/local/tmp/o.mid.raw
# 可选：HUD 掩码 + sr_lite
$B/cfss_gpu ... --hud "0,0,0.25,0.25;0.75,0,1,1" --sr-out /data/local/tmp/gpu_sr.ppm
# 或 --hud-masks hud_masks.json（{"masks":[[x0,y0,x1,y1],...]} 归一化坐标；>1.5 的值按像素处理）
```

`--compare` 打印 `psnr / max_abs_diff / mean_abs_diff`（输入/输出走 16F 纹理，理论误差在 1e-3 量级，PSNR 约 60–70 dB）。
注意：`cfss_gpu` 是 EGL pbuffer 离线渲染，设备上若报 `eglGetDisplay/eglChooseConfig` 失败（某些 ROM 不给非特权进程 GPU 上下文），属预期限制，可后续换 Vulkan compute 或走 SurfaceTexture 路径。

### 5. 重新编译

```sh
sh build/runner/build.sh build-arm64          # qnn_runner + libhtpextshim.so
sh pipeline/build_offline.sh build-arm64      # cfss_offline
sh build/gpu/build_gpu.sh build-arm64         # cfss_gpu（先生成 shader_src.h）
ANDROID_SDK_ROOT=/path/android-sdk BUILD_TOOLS=$ANDROID_SDK_ROOT/build-tools/35.0.0 \
  ANDROID_JAR=$ANDROID_SDK_ROOT/platforms/android-35/android.jar \
  sh build/capture/build_capture.sh build-arm64   # cfss_capture.jar
```

---

## 第三轮修复（v0.0.6，按设备实测反馈）

### A. `cfss_offline` 多帧模式 SIGSEGV（帧 1 起 `SEGV_ACCERR`）

根因：`warp_history_hr()` 对**单通道方差图** `var_prev` 走 `ch==1` 分支时调用了 3 通道版 `sample_bilinear()`，后者用 `get_px()` 按 `((y*w+x)*3 + c)` 索引，对 1 通道数组越界读近 3 倍。
修复：新增 `get_px1()/sample_bilinear1()`（按 `y*w+x` 索引、边界 clamp），`ch==1` 分支改用它；3 通道路径不变。
验证：宿主机用 `-fsanitize=address` 重编后跑 `--frames`（3 帧 + `--ref`）与 `--dir`（5 帧，含静止序列）均无越界/泄漏报告（`ASAN_OPTIONS=detect_leaks=0`），输出 `*_sr_frameN.ppm` / `*_tsr_frameN.ppm` 与 summary 正常。

验收（设备）：

```sh
B=/data/adb/modules/cfss_universal/backends/qcom_npu
$B/cfss_offline --ipc <sock> --frames /data/local/tmp/f0.raw,/data/local/tmp/f1.raw --out /data/local/tmp/tsr/t2
$B/cfss_offline --ipc <sock> --dir /data/local/tmp/frames --out /data/local/tmp/tsr/t5
ls -l /data/local/tmp/tsr/    # *_sr_frame0..N.ppm + *_tsr_frame0..N.ppm
```

### B. `cfss_capture.jar` 在 Android 17 上抛 `NoSuchMethodException`（`DisplayManagerGlobal.getDisplay [int]`）

新版不再依赖任何单一的 hidden API，全部 try/catch 并逐条打日志：

- **显示尺寸**（三路回退）：`DisplayManagerGlobal.getDisplayInfo(int)` 的 `logicalWidth/logicalHeight` → `DisplayManager` 公开 API（system context → `getDisplays()` → `getMode()` / `getRealSize()`）→ `/sys/class/graphics/fb0/virtual_size` → 都失败用 720×1280。
- **采集策略链**（`--method auto` 默认，前一个没拿到帧才试下一个）：
  1. `screenshot`：`SurfaceControl` 里所有返回 `Bitmap` 的 `screenshot(...)` 重载，按参数表自动填 `(Rect, W, H, 0, 0, …, false)`（按参数个数升序尝试）
  2. `screencapture`：`android.window.ScreenCapture.captureDisplay(DisplayCaptureArgs)`（Android 14+ 新路径；display token 依次试 `getInternalDisplayToken / getDisplayToken / getDefaultDisplayToken`）→ `ScreenshotHardwareBuffer.asBitmap()`
  3. `screencap`：`/system/bin/screencap -p /data/local/tmp/.cfss_cap_tmp_N.png` + 纯 Java PNG 解码（8-bit，RGB/RGBA/灰度，filter 0–4，非隔行）→ PPM（已用 Pillow 生成的 RGB/RGBA PNG 单测解码结果逐字节一致）
  4. `mirror`：原 `SurfaceControl.createDisplay(name, secure)` + `Transaction.setDisplaySurface/setDisplayProjection/apply` → `ImageReader` 虚拟屏镜像路径（保留，可用 `--method mirror` 单独测）

```sh
CLASSPATH=$B/cfss_capture.jar app_process /system/bin CfssCapture --out /data/local/tmp/cfss_cap --frames 2 --wait-ms 2000
# 或指定单一路径排查：--method screenshot | screencapture | screencap | mirror
# 日志形如：[CfssCapture] display size 1080x2400 (DisplayManager)
#            [CfssCapture] saved /data/local/tmp/cfss_cap.ppm 1080x2400 (screencap)
#            [CfssCapture] done, saved=2
```

注意：`screencap` 兜底走 `Runtime.exec("/system/bin/screencap")`，需要 root app_process（设备上已验证可用；普通 uid 会被 SELinux 拒绝，此时只能靠前两条路径）。

---

# 第五轮（v0.0.6 修订，按第四轮实测反馈）

本轮只改**实现**，不动目录结构、不动 `backend.sh` 契约（`probe/start/stop/status` 与 socket 命令名）、不改
`models/*.bin` 的 graph 名与 I/O 名，版本号仍为 `0.0.6`。

## 0. 本轮改动清单

| 文件 | 变更 | 目的 |
|---|---|---|
| `qnn_runner` | 新增 `sr_batch`/`flow_batch`、`sr_mem`/`flow_mem`、`sr_fd`/`flow_fd`；连接改为**长连接**；`stats` 增 IO 统计 | 打掉 90% 花在 open/read/write 上的时间 |
| `cfss_offline` | 持久连接 + 共享内存输入、`--shm`、`--flow-scale`、`--detail`、`--warp-resid` 输出、无 `--ref` 时输出 `n/a`；warp 合并为单趟 | 每帧 IPC 从"3 次 connect"降到 1 条长连接；warp 提速 ~35% |
| `cfss_gpu` | 行序**自动标定**、CPU oracle、`--cpu-ref`/`--selftest`/`--cpu-only`、输入尺寸自动识别 | 修第四轮 16.03 dB 的不一致 |
| `cfss_capture.jar` | 新增 `--debug`：方法表、token 逐条尝试、异常 cause 链全打印 | 定位 A17 "0 candidates / no display token" |
| `tools/gen_seq8` | 新增 8 帧平移序列 + HR 真值生成器 | 给时域增益一个可复现的测试集 |

## 1. qnn_runner：IPC 快速路径（第四轮第 6 条，P0）

设备实测 `graphExecute` SR 0.84–1.14 ms / Flow 0.34–0.39 ms，而 socket 往返 9–17 ms，
瓶颈在"每条命令都要 open/read 输入 + open/write 输出"。三条新路径，逐层去掉文件系统：

```
# 1) 批处理：一条命令最多 32 对，复用同一连接（输入/输出都是已有 raw 文件）
echo "sr_batch /data/local/tmp/a_in.raw /data/local/tmp/a_out.raw /data/local/tmp/b_in.raw /data/local/tmp/b_out.raw" | nc -U $SOCK
#   -> ok <wall_ms> n=<pairs> npu=<sum_ms> io=<sum_ms>

# 2) 共享内存：mmap 布局 [0,in_bytes) 输入 / [in_bytes,in_bytes+out_bytes) 输出
#    文件先 dd 成对应大小并常驻（page cache 命中，不再每次 open）
echo "sr_mem /data/local/tmp/cfss_shm/sr.bin" | nc -U $SOCK
#   -> ok <ms> io <io_ms> bytes <n> total <ms>
#   flow_mem /data/local/tmp/cfss_shm/flow.bin 同理

# 3) fd 直传（SCM_RIGHTS，客户端已有打开的文件描述符时最快）
#    C 侧见 pipeline/cfss_offline.c 的 sr_fd/flow_fd；只传 1 个 fd 时按同文件 in_b 偏移写
```

`stats` 现在多五个字段：

```
sr_io_ms=  flow_io_ms=  sr_batch_total=  flow_batch_total=
```

`sr_io_ms`/`flow_io_ms` 是**最近一次**推理本身的 IO（`fread`+`fwrite`/`mmap` 拷贝）耗时，
不是 socket 时间——用它和 `sr_ms` 一起判断"慢在 NPU 还是慢在 IO"。若开了 `perf_profile`，
注意实测差异只有 ~0.1 ms，属于噪声，**不要指望它加速**。

验收（设备）：
- `sr_batch` 15 个 tile 总耗时 ≤25 ms（NPU 部分应约 13–17 ms）
- `sr_mem` 单次 ≤3 ms、`flow_mem` ≤1.5 ms
- 对比：同一批 tile 用老的 `sr`（每对 open/read/write）应显著更慢

## 2. cfss_offline：长连接 + 共享内存 + 时域细节回注

### 2.1 持久连接

第四轮每帧要发 3 条命令，每次 `connect()` + 关连接。现在整帧序列只 `connect()` 一次，
每条命令按行收发（`bye` 关连接、`stop` 关 daemon）。`qnn_runner` 侧的 `serve_connection()`
支持一个连接多条换行分隔命令，且兼容"最后一条没有换行"的客户端。

### 2.2 `--shm`（共享内存输入，需 `qnn_runner` 侧 `sr_mem`/`flow_mem`）

```sh
# 先按 SR/Flow 的 in/out 字节数各建一个常驻文件（只建一次）
SRB=$((256*256*3*4 + 512*512*3*4))     # 786432 + 3145728 = 3932160
FLB=$((128*256*6*4 + 128*256*2*4))     # 786432 + 262144  = 1048576
mkdir -p /data/local/tmp/cfss_shm
dd if=/dev/zero of=/data/local/tmp/cfss_shm/cfss_offline_sr.bin   bs=1 count=$SRB
dd if=/dev/zero of=/data/local/tmp/cfss_shm/cfss_offline_flow.bin bs=1 count=$FLB

cfss_offline --ipc $SOCK --dir /data/local/tmp/frames --shm \
  --out /data/local/tmp/cfss_out --ref /data/local/tmp/ref/frame%d.raw
```

宿主机用 mock daemon 验证过：`--shm` 与文件模式跑同一 8 帧序列，最后两帧 `*.tsr_frame*.ppm`
**md5 完全一致**（`19d3348b5e03463e4b2157eae44f579c`），说明两条路径语义等价。

### 2.3 `--flow-scale sx,sy`（flow 单位不确定时的现场判定）

flow 模型的输出网格是 128×256（LR 的 1/2 分辨率），而 flow 的数值单位有两种可能：
"模型自身 grid 像素"（dx 单位 = 1 个 LR 像素）或"LR 帧像素"（dx 单位 = 2 个 LR 像素）。
默认按前者（`sx=W/FW=1`、`sy=H/FH=2`，W/H 为 LR 半分辨率），现场用 `warp_resid` 判定：

- `warp_resid` 是**warp 后历史帧与本帧 SR 的平均绝对差**，正确单位下应该接近噪声级；
- 若单位错，残差会明显变大（宿主机实测：y 多除 2 → 0.0038 恶化到 0.0204，PSNR 掉 2–3 dB）。

因此：`--flow-scale 1,1` 与默认值各跑一次，取 `warp_resid` 小的那个，写进配置即可。

### 2.4 `--detail k`（默认 0.5）：修"递归融合越跑越糊"

多帧递归融合每帧都会做一次 warp 双线性重采样，等于每帧都低通一次，累积下来时域增益会被抹平。
现在的做法是融合后回注本帧 SR 的高频：

```
tsr = fused + k * (SR - blur5(SR))
```

宿主机 8 帧噪声平移序列（SR 换真双线性 2×，是最坏情况）实测：

| `--detail` | `psnr_gain_ref_avg` |
|---|---|
| 0（旧行为） | −0.063 dB |
| **0.5（默认）** | **+1.878 dB** |
| 1.0 | −0.431 dB |

也就是说：不开回注，时域几乎零增益；0.5 是当前最佳点；1.0 过锐开始掉点。
**第四轮"时域增益测不出来"的一个根因就是这里**，另一个是当时没有 HR 真值。
注意 `--detail > 0` 时 `warp_resid` 会随帧号缓慢变大（历史帧被锐化，与当前 SR 的差自然变大），
这是预期的，不代表 warp 错。

### 2.5 warp 提速

`warp_history_hr` 原来对 RGB 和方差图各走一遍完整循环（flow 采样、坐标换算全做两次）。
本轮合并成单趟 `warp_history_hr2()`，宿主机 `warp_ms_avg` 从 17.9 ms 降到 11.6 ms（−35%）。
设备上原为 40–90 ms，预期同比例下降；剩余成本主要在每像素双线性 4 次采样 ×3 通道 + 方差 1 通道。

### 2.6 无 `--ref` 时的 summary

```
psnr_gain_ref_avg=n/a (no --ref given)
```
不再打印容易误读的 0.000。

## 3. 8 帧平移测试序列：`tools/gen_seq8`

```sh
# 设备上（或宿主机）：生成 8 帧 LR + 8 帧 HR 真值
cd /data/local/tmp && /data/adb/modules/cfss_universal/backends/qcom_npu/tools/gen_seq8 seq8 8
# 输出 lr_frame0..7.raw (256x256x3 float32) / hr_frame0..7.raw (512x512x3 float32)
# 场景 = 渐变 + 圆环 + 棋盘 + 细纹理 + 斜边增强 + 静止 HUD 块；第 k 帧整体平移 (-2k,-2k) HR 像素
#   （= 每帧 1 个 LR 像素的亚像素运动），LR 由 HR 2x2 box 平均，叠加确定性伪随机噪声 σ≈0.012
#   GEN_NOISE=0 关噪声，GEN_NOISE=0.03 加大噪声
```

设备上跑：

```sh
SOCK=/data/local/tmp/cfss_qnn_state/com.miui.player/qnn_runner_com.miui.player.sock
./cfss_offline --ipc $SOCK --dir /data/local/tmp/seq8 \
  --out /data/local/tmp/seq_out --detail 0.5 \
  --ref "$(ls /data/local/tmp/seq8/hr_frame*.raw | sort -V | tr '\n' ',' | sed 's/,$//')"
```

看 `summary:` 那一行的 `psnr_gain_ref_avg`。真 CNN 的 SR 比双线性锐利，增益通常**高于**宿主机
mock 的 +1.878 dB；若明显低于 0，先查 `warp_resid`（flow 单位）再查 `--detail`。

## 4. cfss_gpu：数值一致性问题（第四轮第 1 条）

第四轮现象：同源输入下 `psnr=16.03 dB`，首像素 GPU `0.2173/0.1956/0.1738` vs CPU
`0.1500/0.1350/0.1200`，三通道比值 1:0.9:0.8 完全一致 → 说明是坐标/采样约定问题，不是舍入。

本轮把约定显式化，并让程序**自己测**：

1. **行序自动标定**：启动时用 8×8 的 prev 图（行索引编码为亮度）+ flow=0 渲染一次回读，
   若读出的行序与上传相反就自动翻行（`--flip-rows` / `--no-flip-rows` 可强制）。日志：
   `orientation probe: readback row0=0.000 row7=1.000 -> TOP-DOWN (no flip)`
2. **纹理 v 方向**：上传时按行序写入，采样用 texel 中心 `(i+0.5)/N`，`CLAMP_TO_EDGE`。
3. **flow 纹理方向**：flow 与帧同向（v 向下为正），按 `W/FW`、`H/FH` 缩放；`max_flow` 截断。
4. **`--prev/--next` 语义**：都是**低清帧**（256×128×3 f32，与 `o.flow_in.raw` 里切出来的
   `low_prev/low_next` 一致），不是 `*.mid.raw`（256×256 全分辨率）。
   尺寸按文件字节数自动识别，日志会打印 `frame size auto-detected: 256x128 (in_ch=3, ...)`。
5. CPU oracle 改成与 shader 逐行镜像实现（同样的 uv、同样的截断、同样的 mix 顺序）。

自检：

```sh
# 三个用例（不需要任何输入文件）
./cfss_gpu --selftest
#  1. row order (flow=0 copies prev)   PASS  row0=0.0000 row1=1.0000
#  2. constant blend (0.2,0.8)->0.5    PASS  min=0.4998 max=0.4998
#  3. GPU vs CPU oracle                PASS  psnr=65.2 dB (want >=45)

# 验收主路径：同一对 prev/next/flow，GPU 帧 vs 内建 CPU oracle（同尺寸，不会串输入）
./cfss_gpu --prev low_prev.raw --next low_next.raw --flow flow.raw --cpu-ref
#  设备宿主机参考值：psnr=80.21 dB max_abs_diff=0.000176
#  验收门槛：psnr>=45 dB、max_abs_diff<=0.01
```

> 注意 `--compare *.mid.raw` 的语义是"GPU 全分辨率输出 vs 外部 .mid.raw"，两边必须是
> **同一对输入的同一分辨率产物**；若尺寸不符会明确提示改用 `--cpu-ref`。
> 第四轮那种"拿 256×128 低清对去对 256×256 mid"的比法本身不成立。

`--cpu-only` 不需要 EGL，可在任何机器上跑（交叉验证用）。

## 5. cfss_capture.jar：`--debug`

第四轮日志里 `SurfaceControl.screenshot candidates: 0` 和 `ScreenCapture: no display token`
把真实原因吞掉了。现在：

```sh
CLASSPATH=/data/adb/modules/cfss_universal/backends/qcom_npu/cfss_capture.jar \
  app_process /system/bin CfssCapture --out /data/local/tmp/cap --frames 1 --debug
```

`--debug` 会打印：
- `SurfaceControl loaded, <N> declared methods`（类是否加载成功、方法表规模）
- 所有名字含 `screenshot` 的方法签名与返回类型（`candidate? ...`）
- 每个候选方法调用失败的 **cause 链**（`X <- Caused by: Y: msg`），不再只打印外层异常
- `SurfaceControl.screenshot: 0 candidates (methods=N, class=...)` —— 明确区分
  "类加载失败" 与 "方法被隐藏/改名"
- `ScreenCapture` 的 token 逐条尝试：`getInternalDisplayToken` / `getDisplayToken(int)` /
  `getDefaultDisplayToken` / `getPhysicalDisplayToken` / `getDisplayTokenByName` 以及
  `DisplayControl.getDisplayToken(int)`，每条失败都打 cause；全失败才打
  `no display token (all lookups failed)`

**结论约定**：若 `--debug` 显示 `SurfaceControl` 类加载正常但 screenshot 系列全部
`NoSuchMethodException` / `SecurityException`，且 token 全部拿不到，则在 A17 上
hidden 截图路径不可用，**只剩 `screencap` 兜底**（root `app_process` exec `/system/bin/screencap`，
1220×2656、约 9.7 MB/帧）。这种情况下请以 `--debug` 的实际输出为准，不再尝试无意义的
`mirror`/`screenshot` 分支（自动模式下会先记录失败原因再退回 screencap）。

## 6. 本轮宿主机验证结果（mock daemon，非设备）

mock：`numpy` 实现的 `qnn_runner` 替身（支持 `sr`/`flow`/`sr_mem`/`flow_mem`/`sr_batch`/`flow_batch`/`stats`/`bye`，
长连接、逐行解析；SR 为真双线性 2×，flow 为 SAD + 抛物线亚像素，输出模型自身 grid 单位）。

| 项 | 结果 |
|---|---|
| file 模式 vs `--shm` 模式（8 帧） | `*_tsr_frame7.ppm` md5 相同 |
| 8 帧噪声序列 `--detail 0.5` | `psnr_gain_ref_avg = +1.878 dB` |
| 8 帧噪声序列 `--detail 0` | −0.063 dB |
| 8 帧噪声序列 `--detail 1.0` | −0.431 dB |
| `warp_resid`（正确 flow 单位） | 0.0039（numpy 理论最优 0.0038） |
| `warp_ms_avg`（合并单趟后） | 11.6 ms（原 17.9 ms） |
| `cfss_gpu --selftest` | 3/3 PASS（llvmpipe，PSNR 65.2 dB） |
| `cfss_gpu --cpu-ref` | 80.21 dB / max_abs_diff 1.76e-4 |

设备侧的数字需要你实测确认，尤其是：`sr_batch` 15 tile 总耗时、`sr_mem`/`flow_mem` 单次往返、
`cfss_gpu --cpu-ref` 的 PSNR、以及真实 flow 模型的 `warp_resid`。

## 7. 设备侧验收顺序（建议）

```sh
M=/data/adb/modules/cfss_universal/backends/qcom_npu
SOCK=/data/local/tmp/cfss_qnn_state/com.miui.player/qnn_runner_com.miui.player.sock   # 按包名替换

# 0) 先重同步 runtime（覆盖 qnn_runner 后必须删缓存目录）
rm -rf /data/local/tmp/cfss_universal_qnn_runtime
$M/backend.sh start com.miui.player        # 外层超时给 >=10s

# 1) IPC 快速路径
echo stats | nc -U $SOCK                   # 看 sr_io_ms/flow_io_ms
#   sr_batch / sr_mem / flow_mem 见第 1 节

# 2) GPU 数值
cd /data/local/tmp && dd if=o.flow_in.raw of=low_prev.raw bs=4 count=98304 skip=0
dd if=o.flow_in.raw of=low_next.raw bs=4 count=98304 skip=98304
$M/cfss_gpu --selftest
$M/cfss_gpu --prev low_prev.raw --next low_next.raw --flow o.flow.raw --cpu-ref

# 3) 时域增益（8 帧）
$M/tools/gen_seq8 seq8 8
$M/cfss_offline --ipc $SOCK --dir /data/local/tmp/seq8 --out /data/local/tmp/seq_out \
  --detail 0.5 --ref "$(ls /data/local/tmp/seq8/hr_frame*.raw | sort -V | tr '\n' ',' | sed 's/,$//')"

# 4) 采集探针
CLASSPATH=$M/cfss_capture.jar app_process /system/bin CfssCapture \
  --out /data/local/tmp/cap --frames 1 --debug
```


---

## 第六轮（按 `README_第五轮实测与修复指令.md`）

第五轮实测确认通过：IPC 快速路径（`sr_mem` 1.9–2.5 ms、`flow_mem` 0.47–0.54 ms）、`cfss_gpu` 数值一致（66.65 dB / max_abs_diff 0.00225）、`cfss_capture --debug` 确认 A17 上 hidden 截图全部不可用。
本轮三条：**P0 Flow 模型输出与输入无关**、`cfss_offline --dump-flow`、`cfss_capture` 关 hidden 分支 + VirtualDisplay 探针。

### 1. P0：Flow 退化 bug（已定位并整体替换模型）

**根因**：不是 QNN 转换的问题，是旧 FlowNetS-lite **没学会**。
- `weights/flow.npz` 权重 std 0.03–0.06，与 PyTorch 默认 Kaiming 初始化完全一致（`train.log` 里 flow 的 loss 一直在 1–3.8 抖动）；
- 用 onnxruntime 直接跑旧的 `flow.onnx`：零输入和随机输入都输出 dx mean −0.0002 / dy mean −0.1069，std 0.0013；
- 复跑旧 `train_lite.py` 的 FlowLite 400 it 仍不收敛：纯 conv 堆在 6 通道输入上无法自己学出匹配，退化成常数预测器（EPE≈1.5 px）。

**修复**：`build/onnx/gen_models.py` 的 `make_flow()` 改成**显式代价体（cost volume）+ soft-argmax** 的解析匹配器（图名 `flow_cv`，I/O 名、dims 不动）：

```
frames [1,6,128,256]  (prev RGB | next RGB, 与之前相同)
  -> Conv 1x1：分别得到 luma(prev)、luma(next)（0.299/0.587/0.114）
  -> Pad(edge) 4 px + Conv 9x9（1 -> 81，每个候选 (sx,sy)∈[-4,4]^2 一个 one-hot 核）
     即 81 个整数位移后的 luma(next)
  -> cost = |luma(prev) - shifted|            [1,81,128,256]
  -> 可分离 31x31 盒滤波：Pad(edge) + Conv 31x1 (group=81) -> Pad(edge) + Conv 1x31 (group=81)
  -> logits = -250 * cost -> Softmax(axis=1) -> soft-argmax（Conv1x1 乘 sx / sy 表）
  -> Concat -> flow [1,2,128,256]（LR 像素单位）
```

关键点：
- **`Pad(mode="edge")`**（ops 集 13，pads 作为 int64 初始化器输入；QNN HTP v81/v79 均可转换）——移位卷积和盒滤波都不再看到零填充边界：
  同帧输入在**整个画面**（含四边）给 0，全零输入输出 0；之前用「border_mask 硬置 0」的版本正是靠这条边带掉 2–4 dB。`border_mask` 已删除。
- 常量：`CV_R=4`、`CV_BETA=250`、`CV_SMOOTH=31`；参数 11 839（全是解析常量），MACs ≈ 380 M/帧（旧模型 276.5 M）。`weights/flow_cv.npz` 只是把这几个数写出来备查，**flow 图不再读任何训练权重**（旧的 `weights/flow.npz` 已删除）。
- onnxruntime 验证（`gen_models.py verify()`，opset 13）：
  - 全零输入 → `|max| = 0.0`
  - 同帧 → `|max| = 0.0008`（fp32 softmax 舍入，远小于 0.02 门槛）
  - −1 px x 平移 → `dx = −1.000, dy = 0.000`
  - seq8 `lr_frame0→1`（256×256 垂直双线性降到 128×256）：`dx=0.83, dy=0.46`（真值 +1.0 / +0.5 网格 px，符号约定与 warp 一致：`warped(x)=prev(x−d)`）
  - DIV2K 噪声（σ=0.012）随机平移 |d|≤4：EPE ≈ 0.25 px

**QNN context binary 已重转（v81 + v79）**：`models/flow.bin` 1 037 288 B（graph `flow`，frames [1,128,256,6] fp16 → flow [1,128,256,2] fp16，dspArch 81），`models/flow_v79.bin` 1 029 096 B；`models/flow.json` 已改为 `flow_cv` 描述。`sr_x2.bin` 未变（转换脚本重跑后字节相同）。

### 2. `cfss_offline`：融合门限改为自适应 + `--dump-flow`

新 flow 把整帧 warp 残差从 0.026（旧退化流）降到 0.0126（interior），但逐像素看：中间区 TSR 比 SR 高 +1.5–2 dB，**静止 HUD 小块（HR 24..140 × 400..448）和运动边界处**因 31×31 盒窗把静止/运动两种代价混在一起，flow 偏差仍大（dloc 0.03–0.12）；固定 `tau=0.06` 时这些像素照样拿 0.5+ 的权重 → 整帧平均只有 +0.39 dB。**根因是门限而不是 flow 本身**：局部 |SR−warped| 必须跟“本帧整体对齐水平”比，而不是跟固定 0.06 比。

- `--alpha-max` 默认 0.75 → **0.50**。
- `--tau` 默认改为**自适应**：`tau_eff = clamp(1.2 × mean(|SR − warped| 的 valid 像素), 0.010, 0.060)`；显式传 `--tau v` 则仍用固定值。header 打印 `tau=adaptive alpha_max=0.50`。
- 新增 **`--dump-flow <path>`**：把每对相邻帧（n=1..N−1）算出的 flow 场按帧顺序追加写入 `<path>`（float32，每帧 128×256×2 = 262 144 B，先 dx 平面后 dy 平面，LR 像素单位，8 帧共 1 835 008 B），同时逐帧打印统计：
  ```
  flow 1: dx mean=0.7445 min=-2.815 max=3.481 | dy mean=0.4286 min=-0.736 max=1.820 | |v|>0.5: 84.9%
  ```
- 宿主机 mock（bilinear SR + 新 flow.onnx，8 帧 seq8，`--detail 0.5`）：

| 配置 | `psnr_gain_ref_avg` | 备注 |
|---|---|---|
| 旧 flow（第五轮） | −2.45 dB | 退化模型 |
| 新 flow + 旧默认（tau 0.06, alpha 0.75） | +0.388 dB | 中间区 +1.5–2 dB，HUD/边界掉 2–4 dB |
| 新 flow + **自适应 tau + alpha 0.50**（本轮默认） | **+1.935 dB** | 每帧 +1.91 … +2.24；warp_resid 0.0126–0.0169；`warp_ms_avg` 13.9 ms |
| 对照：理想恒定流（mock `MOCK_FLOW_FIX=1,0.5`，旧默认） | +1.859 dB | 第五轮参考值 |

逐帧：f1 35.350 / f2 35.514 / f3 35.524 / f4 35.507 / f5 35.510 / f6 35.512 / f7 35.495（psnr_sr ≈ 33.27）。

### 3. `cfss_capture.jar`：auto 只走 screencap + VirtualDisplay 镜像可行性探针

- **`--method auto` 现在只做 `screencap`**：不再先试 hidden 的 `SurfaceControl.screenshot`（0 candidates）和 `ScreenCapture.captureDisplay`（无 display token），省掉每帧 ~200 ms 的 `NoSuchMethodException` 异常开销；启动日志写 `auto: screencap only (hidden screenshot / screencapture / mirror disabled; use --method screenshot|screencapture|mirror to force)`。hidden 三条路径代码保留，只有显式 `--method screenshot|screencapture|mirror` 才会跑。
- **system context 三路兜底 + 主 looper 握手**（原先只有 `currentActivityThread → systemMain → getSystemContext`，且失败只打 `toString()`，看不到 cause）：
  1. 每一层 catch 都改打 `chain(t)`（`ActivityThread.currentActivityThread` / `getSystemContext` / `getSystemUiContext` / `systemMain` / `ContextImpl.createSystemContext` 全都有 cause 链）；
  2. 先 `Looper.prepareMainLooper()` 再 `ActivityThread.systemMain()`（顺序反了必失败：`systemMain()` 假定主 looper 已就绪，而 `ActivityThread.main()` 平时替我们做这一步）；
  3. 拿 context 的顺序：`currentActivityThread()` → `systemMain()` 后 `getSystemContext()` → `getSystemUiContext()` → **`ContextImpl.createSystemContext(ActivityThread)`**（绕过 getter，反射调用）。
  探针本身放到 worker 线程轮询，主线程在 `Looper.loop()` 里等一个 `postDelayed(quitSafely)`——否则我们自己 prepare 的主 looper 没人排空，`onDisplayAdded`/显示状态回调永远收不到，会误判成“拿不到帧”。
- **`createVirtualDisplay` 两路**：先用公开 `DisplayManager.createVirtualDisplay(name,w,h,dpi,surface,AUTO_MIRROR=16)`；失败（或拿不到 Context）再反射 `DisplayManagerGlobal.getInstance().createVirtualDisplay(...)`，按参数表自动填 `Context / Surface / Handler / String / int(width,height,dpi,flags) / long / boolean / MediaProjection / VirtualDisplay.Callback / VirtualDisplayConfig / IBinder`，`VirtualDisplayConfig` 用其 `Builder(name,w,h,dpi)` + `setSurface/setFlags/build` 现造；所有 overload 逐个试并打 cause。
- **新增 `--method vdisplay`**（`--debug` 下 auto 跑完 screencap 后也会自动探一次）——用**公开 API** 验证实时化路线是否可行：
  1. `DisplayManager.createVirtualDisplay("cfss-vd-probe", w, h, dpi, ImageReader.getSurface(), 16 /* AUTO_MIRROR */)`（宽高/DPI 取自 `queryDisplaySize()` 与 `DisplayMetrics.densityDpi`）→ 轮询 `ImageReader.acquireLatestImage()`，打印 `frames=<N> firstFrameAfterMs=<t>`，首帧存 `--out` 的 PPM 并打印 `meanLuma / maxLuma`（判是否黑帧）；结束时 `VirtualDisplay.release()`。
  2. 同上换成 `SurfaceTexture` 作为 consumer：只统计 `onFrameAvailable` 回调次数与首帧回调延迟（`onFrameAvailable count=N firstCallbackAfterMs=t`），不需要 GL。
  3. 每步都有独立 `try/catch` + cause 链日志；失败不会影响 screencap 的帧。
- 期望：`vdisplay A frames>0 (non-black)` → 实时镜像可行、下一轮可直接替换 screencap；若 `createVirtualDisplay` 抛 `SecurityException` 或长期 `frames=0`，则说明该 ROM 不给 app_process 镜像权限，需换方案（如 SurfaceFlinger 权限 / `screenrecord` 流 / GPU 直读）。

### 4. 本轮改动的文件

| 文件 | 改动 |
|---|---|
| `build/onnx/gen_models.py` | `make_flow()` 重写为代价体图（Pad(edge)+移位 conv+盒滤波+softmax+soft-argmax）；新增 `save_flow_weights("flow_cv.npz")`；`verify()` 改 flow 三条断言 |
| `build/onnx/flow.onnx` | 重新生成（48 648 B） |
| `weights/flow_cv.npz` / `weights/README.md` / `weights/psnr.txt` | 新常量文件 + 说明；`weights/flow.npz`（旧退化权重）删除 |
| `models/flow.bin` / `flow_v79.bin` / `flow.json` | 重转的 v81/v79 context binary + 新描述 |
| `build/scripts/convert_all.sh` | gen_models 用 `/opt/python3.12/bin/python3`（避开 qairt-py 的 numpy 2/onnxruntime 冲突）；QNN info json 兼容 `info.graphs` 结构 |
| `pipeline/cfss_offline.c` → `cfss_offline` | 自适应 tau、`--alpha-max` 默认 0.50、`--dump-flow` |
| `build/capture/CfssCapture.java` → `cfss_capture.jar` | auto 只走 screencap；新增 `--method vdisplay` 探针（+ prepareMainLooper→systemMain 顺序、`ContextImpl.createSystemContext`、`DisplayManagerGlobal.createVirtualDisplay` 兜底、失败改打 cause 链） |

版本号仍为 `0.0.6`；`backend.sh` 契约、`models/*.bin` 的 graph 名与 I/O 名均未变。

### 5. 设备侧验收（第六轮）

```sh
M=/data/adb/modules/cfss_universal/backends/qcom_npu
SOCK=/data/local/tmp/cfss_qnn_state/com.miui.player/qnn_runner_com.miui.player.sock   # 按包名替换
dd if=/dev/zero of=/data/local/tmp/z.raw bs=786432 count=1 2>/dev/null    # 全零 flow 输入 128x256x6 f32

# 0) 覆盖后必须删缓存重同步
rm -rf /data/local/tmp/cfss_universal_qnn_runtime
$M/backend.sh start com.miui.player

# 1) P0：flow 与输入是否相关（要求：全零 → |v|<0.02；同帧 → ~0；−1px → dx≈−1）
printf 'flow /data/local/tmp/z.raw /data/local/tmp/fz.raw\n' | nc -U $SOCK
od -An -t f4 -N 16 /data/local/tmp/fz.raw          # 应为 0 0 0 0（近 0）
# 同帧 / 平移用例沿用第五轮的 seq8 lr_frame0→0 / lr_frame0→1（拼 6 通道 flow 输入）
printf 'flow /data/local/tmp/low_same.raw /data/local/tmp/fs.raw\n' | nc -U $SOCK
od -An -t f4 -N 16 /data/local/tmp/fs.raw          # ~0
# 提示：--dump-flow 需要 cfss_offline 自己组 flow 输入，直接看统计更省事（见 2）

# 2) 时序增益 + flow 场转储（要求 psnr_gain_ref_avg > 0）
$M/cfss_offline --ipc $SOCK --dir /data/local/tmp/seq8 --out /data/local/tmp/seq_out \
  --detail 0.5 --dump-flow /data/local/tmp/seq8_flow.bin \
  --ref "$(ls /data/local/tmp/seq8/hr_frame*.raw | sort -V | tr '\n' ',' | sed 's/,$//')"
ls -l /data/local/tmp/seq8_flow.bin                # 7 帧 × 262144 B = 1835008 B

# 3) 采集：auto 只走 screencap；--debug 附带 VirtualDisplay 探针
CLASSPATH=$M/cfss_capture.jar app_process /system/bin CfssCapture \
  --out /data/local/tmp/cap --frames 1 --debug
# 只看探针：CLASSPATH=$M/cfss_capture.jar app_process /system/bin CfssCapture --out /data/local/tmp/cap --frames 1 --method vdisplay
```

设备上要重点回报：`flow` 全零/同帧/平移三个用例的数值、`cfss_offline` 的每帧 `flow` 统计行与 `psnr_gain_ref_avg`、以及 `vdisplay A/B` 两段日志（`frames=` / `meanLuma=` / `onFrameAvailable count=`）。


---

## 第七轮（按 `README_第七轮实测与修复指令.md`）

r6b 实测确认了突破口：`Looper.prepareMainLooper() → ActivityThread.systemMain() → getSystemContext()` 全通，
`DisplayManager.createVirtualDisplay(..., AUTO_MIRROR=16)` 返回 VirtualDisplay id=11，ImageReader 62–86 ms 出首帧、6 帧/窗口，内容与 screencap 一致。
本轮：修掉 `cfss_capture` 的两个前提问题（亮屏判断 / meanLuma bug）、试完 SurfaceTexture（B 路），并落地 **P2 最小实时闭环 stage 0（`cfss_rt`）**。

### 1. `cfss_capture.jar` 修正（按实测反馈 §2、§3）

| 问题 | 修法 |
|---|---|
| `reportFramePixels` 报 `meanLuma=-1 maxLuma=0 (BLACK)` | `writePpm()` 先把 `ByteBuffer.position()` 推到了行尾，`buf.remaining()` 只剩几字节 → `samples=0`。现在统计走 `buf.duplicate(); buf.clear()`（position 0，`capacity()` 长度）——像素抽样与写盘互不影响 |
| 息屏/Doze 时 `frames=0` 会被误报成“镜像不可用” | 新增 `checkInteractive(ctx)`：`PowerManager.isInteractive()`，`vdisplay` 探针开始就打印 `PowerManager.isInteractive = false (screen OFF / Doze -> VirtualDisplay yields 0 frames; wake the screen before probing)` 并 **跳过探针（返回 −1，进程 exit 3，日志 `vdisplay: skipped -- screen is off (this is NOT a mirror failure)`）**；`--debug` 下 auto 的附带探针同样跳过 |
| SurfaceTexture（B 路）0 回调 | 先试 `new SurfaceTexture(0)`（单缓冲会丢帧的规避），失败回退 `new SurfaceTexture(false)`；`setDefaultBufferSize(width,height)`；listener 里调用 `updateTexImage()`；仍为 0 时明确打 `(no frames on SurfaceTexture -- dropping route B; use Image.getHardwareBuffer() -> EGLImage)`。B 路只作参考，实时化不再依赖它 |
| 为下一步铺路 | 探针 A 首帧多发一行 `Image.getHardwareBuffer() = … WxH fmt=… layers=… usage=0x… (import path: AHardwareBuffer -> EGLImage -> glEGLImageTargetTexture2DOES)` |

### 2. 新增 `cfss_rt`：P2 最小实时闭环 stage 0（blit only）

按反馈 §4 的顺序先做第 1、2 步：**HardwareBuffer 入 GL** + **覆盖层 blit 回显**。

```
cfss_rt (sh) → CLASSPATH=cfss_rt.jar app_process CfssRt
  Java: prepareMainLooper → systemMain → systemContext → isInteractive 检查
        DisplayManager.createVirtualDisplay(AUTO_MIRROR, → ImageReader RGBA_8888)
        SurfaceControl.Builder(name).setBufferSize(w,h).setFormat(TRANSLUCENT).setOpaque(false).build()
        → new Surface(SurfaceControl)（hidden 构造，反射）
        → Transaction.show / setLayer(0x40000000) / setPosition(0,0) / apply
        循环: ImageReader.acquireLatestImage → Image.getHardwareBuffer() → nativeFrame()
  Native (libcfss_rt.so, JNI + EGL + GLES3):
        AHardwareBuffer_fromHardwareBuffer
        → eglGetNativeClientBufferANDROID → eglCreateImageKHR(EGL_NATIVE_BUFFER_ANDROID, EGL_IMAGE_PRESERVED_KHR)
        → glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES) → samplerExternalOES 全屏 blit
        → 覆盖层 EGL window surface（eglCreateWindowSurface(ANativeWindow_fromSurface)）→ eglSwapBuffers
        → 每帧 eglDestroyImageKHR；--dump-frame N 时 glReadPixels 存 PPM 做像素核对
```

用法（设备上）：

```sh
M=/data/adb/modules/cfss_universal/backends/qcom_npu
$M/cfss_rt --seconds 10 --stats-every 60                         # 覆盖层 blit 回显，屏幕需亮着
$M/cfss_rt --seconds 10 --overlay none --dump-frame 30 --out /data/local/tmp/rt   # 离屏(不画覆盖层) + 转储第 30 帧
$M/cfss_rt --seconds 10 --vflip 1                                # 若回显上下颠倒，加这个（ExternalOES 采样行序）
```

日志/指标：每 60 帧与结束时打印 `frames / fps / draw_avg p50 p95 p99（nativeFrame 总耗时：EGLImage+draw+swap）/ age_p50 age_p95（ImageReader 时间戳到当前的帧龄）`，
以及失败计数 `native failures: hb= clientbuf= eglImage= texImage= glErr=`；退出码 `0 ok / 2 失败 / 3 息屏跳过`。

设计取舍（都已在此轮代码里）：
- **触摸穿透**：SurfaceControl 图层没有 InputWindow，输入天然穿透，不需要 `FLAG_NOT_TOUCHABLE`；
- **清理**：退出时 `Transaction.hide+remove+apply` → `SurfaceControl.release()` → `Surface.release()` → `vd.release()` → `reader.close()` → `nativeClose()`（EGL 上下文/程序/纹理/FBO/ANativeWindow 全释放）；
- **息屏**：`isInteractive=false` 直接 exit 3（不建 VirtualDisplay、不误报失败）；
- **每步反射都有 cause 链日志**：Builder 构造/`setBufferSize`/`setFormat`/`setOpaque`/`build`/`new Surface(sc)`/`Transaction.*` 哪一步在 A17 上失败一眼可见；任一必需步骤失败则自动降级 `--overlay none`（离屏渲染 + 统计照常，`--dump-frame` 仍可用）；
- **行序**：ExternalOES 采样行序未定，默认 `--vflip 0`，若覆盖层/转储上下颠倒用 `--vflip 1`（`uFlip` uniform 翻 vUv，不改像素）。

**验证顺序（设备）**：

```sh
# A) 先离屏验证 HardwareBuffer → EGLImage → GL → 像素（不依赖覆盖层是否建成功）
$M/cfss_rt --seconds 5 --overlay none --dump-frame 30 --out /data/local/tmp/rt
ls -l /data/local/tmp/rt/rt_dump.ppm            # 应有 1220x2656 P6；抽样非黑（可用 cfss_capture 的 vd5.ppm 对照）
# B) 再开覆盖层看回显
$M/cfss_rt --seconds 10 --stats-every 60        # 看 fps / draw p50 / age p50，与 screencap 对照是否镜像
# C) 息屏跑一次，应 exit 3 且日志写 “skipped -- screen is off (this is NOT a mirror failure)”
```

### 3. 本轮改动文件

| 文件 | 改动 |
|---|---|
| `build/capture/CfssCapture.java` → `cfss_capture.jar` | reportFramePixels duplicate/clear；`checkInteractive`（PowerManager）+ 息屏跳过 exit 3；SurfaceTexture(0)/setDefaultBufferSize/updateTexImage；探针 A 打印 HardwareBuffer 信息 |
| `build/rt/CfssRt.java` / `cfss_rt_jni.c` / `build_rt.sh` → `cfss_rt`、`cfss_rt.jar`、`libcfss_rt.so` | **新**：最小实时闭环 stage 0（VirtualDisplay → HardwareBuffer → EGLImage → GL blit → SurfaceControl 覆盖层 + 延迟/fps 统计） |
| `README.md` | 本章 + 目录 |

版本号仍 `0.0.6`；`backend.sh` 契约、`models/*.bin` 的 graph/I/O 名不变。`qnn_runner`/`cfss_offline`/`cfss_gpu` 与 r6b 字节相同。

---

## 第八轮（r8）：cfss_rt 退出修复 / 覆盖层呈现双路径 / dump 修复

针对第七轮设备实测的三项必修（A 主线程 quitSafely 被禁 → 不退出；B overlay `eglSwapBuffers` 0x300d；C `--dump-frame` 全黑）：

### 1. 修复 A：退出与 summary（`build/rt/CfssRt.java`）
- 删除主线程 `quitSafely()`；`main()` 在启动采集 worker 后进入 `Looper.loop()`（只负责 drain 主 looper 的显示回调），由独立的 **finisher 线程** `worker.join()` 后打印 `summary:` 与 `native failures: ...`、做清理并 `System.exit(0/2)`，进程一定会退出。
- `ensureMainLooper()` 加 `g_looperMine` 幂等标志，`systemContext()` 内不再重复 prepare（日志不再出现 `Only one Looper...`）。
- 新增 `--stats-file <path>`：stats 行和 summary/failures 行同时追加写入该文件。

### 2. 修复 B：覆盖层呈现（EGL swap 失败自动降级）
- 窗口 EGL surface 改用**独立的 `EGL_WINDOW_BIT` config**（不再和 pbuffer 配置混用）；创建前 `ANativeWindow_setBuffersGeometry(win, w, h, WINDOW_FORMAT_RGBA_8888)`；Transaction 里追加反射 `setBufferSize` / `setGeometry(Rect,Rect,0)`；创建前清空 EGL sticky error 再建窗口 surface。
- 渲染始终画进 **RGBA8 FBO**；present 有两条路径：
  - `swap`（默认先试）：`glBlitFramebuffer(FBO → 默认 FB)` → `eglSwapBuffers`（失败时打印新的 `eglGetError()`）；
  - `lock`（自动降级）：销毁窗口 EGL surface 回到 pbuffer 上下文，`glReadPixels` → `ANativeWindow_lock / unlockAndPost`（`--present lock` 可强制）。
- `--present auto|swap|lock`（默认 auto：swap 失败自动切 lock，并打印 `present: eglSwapBuffers failed -> switching to ANativeWindow_lock/unlockAndPost`）；`native failures` 里 `swapSwitched` 标记是否发生切换。

### 3. 修复 C：`--dump-frame`（离屏也能 dump）
- 像素统一先画进 FBO，dump 一律从该 FBO `glReadPixels` 写出 `rt_dump.ppm`，并打印抽样 `sum/nonzero` 自检（`dump frame N: sampling sum=... nonzero=...`），无论 overlay none/layer、swap/lock 都可用。
- 新增 `--import auto|egl|cpu`（默认 auto）：先走 EGLImage 导入（`samplerExternalOES`），若 `AHardwareBuffer_fromHardwareBuffer` / `eglGetNativeClientBufferANDROID` / `eglCreateImageKHR` / `glEGLImageTargetTexture2DOES` 任一步失败或 GL 报错，**自动切到 CPU 导入**：`AHardwareBuffer_lock(CPU_READ_OFTEN)` → `glTexSubImage2D` 到 `GL_TEXTURE_2D`（`sampler2D` 程序），并打印 `import: EGLImage path failed (rc=..) -> switching to CPU import`。`nativeGetFailCounts` 扩为 9 个计数（hb/clientbuf/eglImage/tex/swap/lock/lockpost/importSwitched/swapSwitched）。

### 4. 第九轮候选（本轮未做）
- 若 lock 呈现正常且 dump 正确：接 `flow_mem` / `sr_mem`（已实测 6.3ms / 1.9ms）到 `cfss_rt` 做 warp_blend + sr_lite；读 `plugins/<pkg>/hud_masks.json`。

### 5. 设备验证命令
```sh
M=/data/adb/modules/cfss_universal/backends/qcom_npu
# A+C 离屏：应正常退出并打出 summary
$M/cfss_rt --seconds 5 --overlay none --dump-frame 30 --out /data/local/tmp/rt
echo "exit=$?"; ls -l /data/local/tmp/rt/rt_dump.ppm
# B 覆盖层：swap 失败会自动切 lock 并给出 failures 行
$M/cfss_rt --seconds 10 --stats-every 60 --stats-file /data/local/tmp/rt_stats.txt --dump-frame 30 --out /data/local/tmp/rt
# 强制 CPU 导入 / 强制 lock 交叉验证
$M/cfss_rt --seconds 5 --overlay none --import cpu --present lock --dump-frame 10 --out /data/local/tmp/rt
```
产物：`cfss_rt`（wrapper，未变）、`cfss_rt.jar` 10137 B md5 c9bf32ce97e3c02aaa89dea4ac592fd1、`libcfss_rt.so` 21408 B md5 6051f124b1315906a6503000ab1b5d02。

---

## 第九轮（r9）：修复 worker 线程无 EGL 上下文（r8 所有输出全 0 的根因）

r8 设备实测：A（退出/summary/stats-file）、`--import cpu` 完成、Doze exit 3、overlay swap→lock 降级链都通过；但 dump 全 0、overlay 写进去也是空像素、draw_avg 低到 0.12–0.85ms。根因：**EGL/GL 上下文是 thread-local**，`nativeInit()` 在主线程 `eglMakeCurrent`，`nativeFrame()` 在 worker 线程调用 → worker 上 `eglGetCurrentContext()==EGL_NO_CONTEXT`，所有 GL 调用是 no-op（`glGetError()` 也恒 0）。

### 改动（`build/rt/cfss_rt_jni.c`、`build/rt/CfssRt.java`）
1. `nativeInit()` 在 init_gl 之后 `eglMakeCurrent(dpy, NO_SURFACE, NO_SURFACE, NO_CONTEXT)` 主动解绑，日志打印 `nativeInit: context released on main thread (worker must nativeAttach)`。
2. 新增 JNI `nativeAttach()`（`Java_CfssRt_nativeAttach`）：调用线程若无当前上下文则 `eglMakeCurrent(dpy, surf, surf, ctx)`，有 overlay window surface 且 present!=lock 时用 window，否则用 pbuffer；返回 0=刚绑定 / 1=已有 / <0 失败。
3. worker 线程 `run()` 开头先调 `nativeAttach()` 并打印 `worker thread: nativeAttach rc=…`；rc<0 直接结束（finisher 照样打 summary 与 failures 并 exit 2）。
4. `nativeFrame()` 入口自检：`eglGetCurrentContext()==EGL_NO_CONTEXT` 时打印 `nativeFrame: NO CURRENT CONTEXT on calling thread -> attaching` 并尝试 attach（失败返回 −20）；`draw glError 0x…` 打印时带 import 方式；`native failures` 不变。
5. overlay 几何：去掉 `Transaction.setBufferSize` / `Transaction.setGeometry`（r8 SF 报 `bounds={0,0,2656,1220}` 转置），只保留 `Builder.setBufferSize(w,h)`、`setFormat(TRANSLUCENT)`、`setOpaque(false)`、`Transaction.show/setLayer(0x40000000)/setPosition(0,0)`。
6. swap 失败的降级仍在 worker 线程内：`eglMakeCurrent(g_pbuf…)` + `eglDestroySurface(winsurf)` → `ANativeWindow_lock/unlockAndPost`（同线程，没问题）。

产物：`cfss_rt.jar` 10031 B、`libcfss_rt.so` 22456 B（md5 见交付说明）；`cfss_rt` wrapper 不变。版本号 0.0.6，其余文件与 r8 相同。

### 设备验证
```sh
M=/data/adb/modules/cfss_universal/backends/qcom_npu
# 1) 离屏 dump：应非黑（关键看 worker attach rc=0 与 dump sampling nonzero>0）
$M/cfss_rt --seconds 5 --overlay none --dump-frame 30 --out /data/local/tmp/rt; echo exit=$?
# 2) 覆盖层：screen 上出现镜像画面（rotation 0 竖屏 1220x2656）
$M/cfss_rt --seconds 10 --stats-every 60 --stats-file /data/local/tmp/rt_stats.txt --dump-frame 30 --out /data/local/tmp/rt
# 3) 强制 CPU 导入 / lock 交叉验证
$M/cfss_rt --seconds 5 --overlay none --import cpu --present lock --dump-frame 10 --out /data/local/tmp/rt
```

---

## 第十轮（r10）：vflip 默认 1 + GPU sr_lite 超分直通 + HUD 掩码 + stats 落盘 data/log + rt_ctl.sh

### 1. `--vflip` 默认值改为 1（r9 实测：ExternalOES 的 v 方向）。
启动日志会打印 `vflip default = 1 (round 10; ExternalOES v direction on this device)`；需要时仍可 `--vflip 0`。

### 2. GPU `sr_lite` 超分通道（不依赖 NPU，先做“看得见”的增强）
`--sr lite`（默认 `off`）在 cfss_rt 管线里加第二趟：
`源帧 → FBO(原图 g_coltex) → glBlitFramebuffer 0.5x 降采样到 srDown(W/2×H/2) → sr_lite.frag(Catmull-Rom 4×4 + 方向性斜坡锐化 + 双带限幅，与 cfss_gpu 同源) → 全分辨率 FBO(g_coltex2) → dump / overlay 呈现`。
- 参数 `--sr-sharp 0.35 --sr-ring-lo 1.35 --sr-ring-hi 2.35` 透传 shader uniform。
- dump 与 overlay 读的都是**输出** FBO：`dump frame N: … (readback from FBO, sr=1)`；`sr pass glError 0x…` 会出现在 failures/tex 计数里。
- 坐标约定与 sr_lite.frag 相同（vUv 0..1，源像素中心为整数），降采样用 GL_LINEAR blit。

### 3. HUD 掩码（`hud_mask.frag` 的等价逻辑，内置在 sr_lite shader 里）
- `--hud-masks <plugins/<pkg>/hud_masks.json>`（`{"masks":[[x0,y0,x1,y1],…]}` 或 `[{"x0":…,"y0":…,"x1":…,"y1":…},…]`，>1.5 的值按像素归一化；归一化以图像顶行为 y=0，shader 内 `huv.y = 1 - vUv.y` 转换）
- `--hud "x0,y0,x1,y1;x0,y0,x1,y1"` 行内指定，最多 16 个；掩码内输出**原图全分辨率像素**（uOrig），不参与超分。
- 通道未接 NPU 之前 HUD 掩码对 sr_lite 输出生效。

### 4. 日志/统计落盘
- `--stats-file <path>`；未指定时若 `<module>/data/log/` 存在则自动写 `<module>/data/log/cfss_rt_stats.txt`（每次 run 追加）。
- 新增 `rt_ctl.sh {start|stop|status} [args]`：读 `CFSS_FEATURE_SUPERRES`（1→`--sr lite`）、`CFSS_HUD_MASKS`（文件存在→`--hud-masks`），后台拉起 `cfss_rt`，日志 `<module>/data/log/cfss_rt.log`，pid `/data/local/tmp/cfss_rt.pid`。`common/core.sh` 的 `cfss_apply_package` 可在前台包匹配时 `rt_ctl.sh start`、切走时 `rt_ctl.sh stop`（模块脚本不在本包内，需你在设备侧把这两行挂上）。

### 5. 本轮未接：NPU `flow_mem` / `sr_mem` + warp_blend 插帧
等 `--sr lite` 与 overlay 回显、HUD 掩码在设备上确认后，下一轮在 worker 里按帧调 `flow_mem`（128×256×6 f32）并用 warp_blend shader 合成（延迟预算：sr_mem 1.9ms / flow_mem 6.3ms）。

### 6. 设备验证
```sh
M=/data/adb/modules/cfss_universal/backends/qcom_npu
# 1) 默认 vflip=1 + sr_lite，看 dump 是否非黑 & 镜像方向正常
$M/cfss_rt --seconds 5 --overlay none --sr lite --dump-frame 30 --out /data/local/tmp/rt
# 2) overlay + sr_lite + stats 落盘
$M/cfss_rt --seconds 10 --sr lite --stats-every 60 --dump-frame 30 --out /data/local/tmp/rt
# 3) HUD 掩码（示例：左上 25% 方块保持原像素）
$M/cfss_rt --seconds 5 --overlay none --sr lite --hud "0,0,0.25,0.25" --dump-frame 30 --out /data/local/tmp/rt
# 4) 生命周期脚本
$M/rt_ctl.sh start; sleep 3; $M/rt_ctl.sh status; $M/rt_ctl.sh stop
```
产物：`cfss_rt.jar` 12046 B、`libcfss_rt.so` 26936 B、`cfss_rt`（未变）、新增 `rt_ctl.sh`。

---

## 第十一轮（r11）：修 `--sr lite` uniform 全 −1（0x502）+ hud_masks.json `regions` 格式 + sr pass 耗时统计

### 1. 修 `--sr lite` 每帧 glError 0x502（根因：uniform location 没取到）
r10 里 `g_progSR = link_prog(FRAG_SR, &g_uSrSrc, &g_uSrSize)`，而 `link_prog()` 查的是 `uTex`/`uFlip`（主 OES/2D program 的名字）→ `uSrc`/`uSrcSize`/`uOrig`/`uSharp`/`uRingLo`/`uRingHi`/`uHud`/`uHudCount` 全没设 → `uSrcSize=0` 除零、`uSrc` 未绑 → 0x502。
- 改为 `link_prog(FRAG_SR, &dummy1, &dummy2)`，再逐个 `glGetUniformLocation(g_progSR, "真实名字")`：`uSrc`、`uSrcSize`、`uOrig`、`uSharp`、`uRingLo`、`uRingHi`、`uHud[0]`（取不到再试 `uHud`）、`uHudCount`。
- 启动日志自检：`sr_lite uniforms: uSrc=… uSrcSize=… uOrig=… uSharp=… uRingLo=… uRingHi=… uHud=… uHudCount=…`；任一关键 uniform <0 直接 `sr_lite: MISSING uniform location(s) -> abort init` 返回 −3。
- `glGetError` 检查点分步：降采样 blit 后（`sr downsample blit glError 0x…`）、SR pass 后（`sr pass glError 0x…`），都计入 `tex` 计数。

### 2. HUD 掩码兼容模块 schema（`hud_masks.json` 的 `regions`）
新增解析顺序：
1. `{"regions":[{"name":…,"x1":0.0,"y1":0.0,"x2":1.0,"y2":0.14,"enabled":true},…]}`（`x1,y1`=左上、`x2,y2`=右下、归一化 y=0 顶行；`"enabled":false` 跳过并打印 `hud region skipped (enabled=false)`）；
2. 兼容旧的 `{"x0":…,"y0":…,"x1":…,"y1":…}` 对象；
3. 兼容旧的 `[[x0,y0,x1,y1],…]` 数组（>1.5 按像素归一化）。
`--hud "…"` 行内写法不变。

### 3. stats 增加 SR pass 耗时
JNI 新增 `nativeGetSrMs()`（sr pass 累计 µs / 调用次数 → ms 平均）与 `nativeGetSrCalls()`；`stats:` / `summary:` 行末尾追加 `sr_pass_avg=0.00ms sr_calls=0`（`--sr off` 时为 0）。

产物：`cfss_rt.jar` 12479 B（md5 见交付说明）、`libcfss_rt.so` 27912 B；`cfss_rt`、`rt_ctl.sh` 未变。

### 设备验证
```sh
M=/data/adb/modules/cfss_universal/backends/qcom_npu
$M/cfss_rt --seconds 5 --overlay none --sr lite --dump-frame 30 --out /data/local/tmp/rt
#  期望: sr_lite uniforms 全 >=0；无 sr pass glError；tex=0；dump sum 正常
$M/cfss_rt --seconds 5 --overlay layer --sr lite --hud-masks /data/adb/modules/cfss_universal/plugins/com.ss.android.ugc.aweme/hud_masks.json --dump-frame 30 --out /data/local/tmp/rt
#  期望: "hud masks from …: N rect(s)" N>0

---

## 第十二轮（r12）：sr_lite 快速路径 `--sr-quality low|high`（默认 low，5 tap）

r11 实测 sr_lite 全质量（Catmull-Rom 4×4 + 方向性锐化 + 双带限幅）sr_pass 13.9–14.2ms/帧，超 60fps 预算（draw 16.7–18.7ms，fps 45–48）。

### 改动
- 新增 `FRAG_SR_FAST`（`--sr-quality low`，**默认**）：
  - 每输出像素 **5 次双线性采样**（中心 + 上下左右各 1 个源像素偏移，`o = 1/uSrcSize`）；
  - 锐化：unsharp mask `s = c + 1.5·uSharp·(c − avg4)`（uSharp 默认 0.35）；
  - 防振铃：`s` 钳到 `mid ± uRingLo·halfSpan`（mid、halfSpan 由 5 个采样的 min/max 得，uRingLo 默认 1.35）；`uRingHi` 在 fast 路径未用（location=-1 时跳过设置）；
  - HUD 掩码逻辑不变（命中直接 `uOrig`）。
- `--sr-quality high` 走原来的完整 `FRAG_SR`（Catmull-Rom 4×4 + 方向性斜坡锐化 + 双带限幅），便于画质对照。
- 启动日志：`sr_lite quality=low (5-tap bilinear + unsharp + anti-ring (fast))` + `sr_lite uniforms: …`；`nativeInit` 签名增加 `srQuality`。
- 采样数从 ~40 次/像素（16 CR + 16 gx/gy CR + 4 邻域）降到 5 次/像素，预计 sr_pass 从 14ms 降到 1–3ms（设备实测为准）。
- `rt_ctl.sh` 仍只传 `--sr lite`（默认即 low）。

产物：`cfss_rt.jar` 12537 B、`libcfss_rt.so` 29480 B；`cfss_rt`、`rt_ctl.sh` 未变。

### 设备验证
```sh
M=/data/adb/modules/cfss_universal/backends/qcom_npu
$M/cfss_rt --seconds 5 --overlay none --sr lite --dump-frame 30 --out /data/local/tmp/rt   # 默认 low：看 sr_pass_avg
$M/cfss_rt --seconds 5 --overlay none --sr lite --sr-quality high --dump-frame 30 --out /data/local/tmp/rt  # 画质对照
```

---

## 第十三轮（r13）：sr 输入按真实降采样（`--sr-down` 0.80）+ 锐化默认 1.0 + overlay 性能（直绘窗口 + `eglSwapInterval(0)`）

### 1. 让 sr_lite “看得见”（r12 用户反馈：0.5× 再放回 ≈ 只加轻锐化）
- `--sr-down <factor>`：srDown 纹理尺寸 = `round(W*down) × round(H*down)`，默认 **0.80**（= 游戏插件 `BASELINE_DOWNSCALE`；未给 `--sr-down` 时读 env `CFSS_BASELINE_DOWNSCALE`，否则 0.80），钳到 0.25..1.0。blit 目标 `srDownFbo` 用该尺寸，`uSrcSize` 传 `(dw,dh)`；日志 `sr_lite pass ready: src 976x2125 (down=0.800) -> out 1220x2656 sharp=1.00 …`。
- `--sr-sharp` 默认 **1.00**（原 0.35）；low 路径有效系数 1.5×uSharp，`--sr-ring-lo` 1.35。
- 说明：真正的低清来源（游戏 `cmd game set --downscale 0.80`、视频源低于屏幕）仍需设备侧把系统放大后的帧喂进来；本轮只是让 SR 的源尺度与插件基线一致，并把锐化调到肉眼可见。

### 2. overlay 呈现性能（r12：overlay fps 33 vs none 47）
- **去掉 FBO→window 全屏 blit**：当 overlay EGL window surface 为当前上下文且 `present != lock`（`direct_win`）时，最终 pass **直接画进默认帧缓冲 0**——无 sr 时源帧直接画到 0；有 sr 时源帧→g_fbo（供 0.5/down 采样与原图），SR pass 直接渲染到 0；然后只 `eglSwapBuffers`。锁存/离屏模式仍走 FBO（dump/readback 不变）。
- **`eglSwapInterval(0)`**（新增 `--swap-interval N`，默认 0）：窗口 surface 建好后设置并打印 `eglSwapInterval(0) set on window surface (swap_behavior=0x…)`，不再等 vsync 阻塞。
- dump 仍从 bound 的 out_fbo（0 或 FBO2/FBO）`glReadPixels`，两种方向 path 都可用。

产物：`cfss_rt.jar` 12758 B、`libcfss_rt.so` 29632 B；`cfss_rt`、`rt_ctl.sh` 未变。

### 设备验证
```sh
M=/data/adb/modules/cfss_universal/backends/qcom_npu
$M/cfss_rt --seconds 6 --overlay none --sr lite --dump-frame 30 --out /data/local/tmp/rt        # 默认 down=0.8 sharp=1.0
$M/cfss_rt --seconds 6 --overlay layer --sr lite --dump-frame 30 --out /data/local/tmp/rt       # 看 fps 是否回到 45+
$M/cfss_rt --seconds 6 --overlay layer --sr off                                                 # 基线对照
$M/cfss_rt --seconds 6 --overlay none --sr lite --sr-down 0.5 --sr-sharp 1.5 --dump-frame 30 --out /data/local/tmp/rt
```

---

## 第十四轮（r14）：CFTSR 时域超分接进 cfss_rt（NPU `flow_mem` + warp/fuse/detail GPU pass）

### 1. 新增 `--sr-tsr on|off`（**默认 on**）
每帧在 sr_lite（可选）之后做一次时域融合，输出 RGBA16F 的 TSR 历史 + R16F 方差图（乒乓双缓冲，全分辨率 1220×2656）：
1. **NPU flow**：把当前帧（g_fbo）`glBlitFramebuffer` 到 256×128 → `glReadPixels` → 转 float RGB；与上一帧拼成 `[1,6,128,256]` NHWC（`flow_in[(y*256+x)*6 + c]=prev, +3=cur`，与 cfss_offline 同布局）写入 `/data/local/tmp/cfss_shm/cfss_rt_flow.bin`，向 qnn_runner socket 发 `flow_mem <shm>`，读回 `ok` 后取输出 128×256×2 float 上传为 `RG16F` flow 纹理。socket 自动发现 `/data/local/tmp/cfss_qnn_state/*/qnn_runner_*.sock`（或 `CFSS_NPU_SOCK` / `--npu-sock`）；连不上/失败时 `useFlow=0`（退化为不 warp，只做 detail 回注，日志 `npu flow init rc=…` 与 `tsr flow_mem failed`）。
2. **warp + fuse + detail（单 pass，MRT 输出 RGBA16F tsr + R16F var）**：
   - `d = flow * size/flowSize`（输出像素，|d|≤64），`suv = uv − d/size`，越界 valid=0 → w=0；
   - `w = aMax / (1+(dm/τ)²) / (1+0.5·var/τ²)`，`dm=|mean(SR−warped)|`；`TSR = mix(SR, warped, w)`；
   - 防鬼影：TSR clamp 到 SR 3×3（十字 5 tap）邻域 min/max ±0.02；
   - `detail` 回注：`TSR += k·(SR − box4(SR))`（k=0.5）；`var_cur = 0.85·var_w + 0.15·|SR−warped|²/3`；
   - HUD 掩码内直接输出 SR 原像素、var=0；首帧/无 flow：输出 `SR + k·detail`。
   - 参数：`--tsr-tau 0.030`（τ，固定值；离线自适应 τ 需全帧均值，本轮用固定默认）、`--tsr-alpha-max 0.5`、`--tsr-detail 0.5`。
3. **合成输出**：TSR 结果经 copy pass（g_prog2D）画到最终目标——overlay window 当前时直接画进默认 FB 0（不 blit），离屏时画进 g_fbo；dump/present 流程不变。可与 `--sr lite` 叠加（TSR 输入 = sr_lite 输出 g_coltex2），也可 `--sr off --sr-tsr on`（TSR 输入 = 原始帧 g_coltex）。
4. **统计**：`stats:`/`summary:` 行新增 `tsr_pass_avg=…ms flow_avg=…ms`（flow 含 socket 往返 + shm + 上传）；`native failures` 不变。
5. **缓冲**：`--shm-dir` 默认 `/data/local/tmp/cfss_shm`。

### 2. 设备验证
```sh
M=/data/adb/modules/cfss_universal/backends/qcom_npu
# 需先有 qnn_runner 在跑（backend.sh start <pkg> 或 cfss_rt 自动发现 socket）
$M/cfss_rt --seconds 6 --overlay none --sr lite --dump-frame 60 --out /data/local/tmp/rt_tsr    # 默认 --sr-tsr on
$M/cfss_rt --seconds 6 --overlay none --sr lite --sr-tsr off --dump-frame 60 --out /data/local/tmp/rt_sr   # 对照
$M/cfss_rt --seconds 8 --overlay layer --sr lite --stats-every 60 --stats-file /data/local/tmp/rt_stats.txt
```
日志关注：`npu flow init rc=0`、`tsr uniforms: …`、`tsr pass ready: tau=0.030 alphaMax=0.50 detail=0.50 flow=256x128 npu=connected`、`summary: … tsr_pass_avg=…ms flow_avg=…ms`、`native failures:`。

### 3. 未做（下一步）
- P1 换更强 SR 模型（当前 sr_x2 31.43 dB < bicubic 31.85 dB，需 GPU 侧训练/换网络）；
- 自适应 τ（需读回整帧 |SR−warped| 均值）、每帧 flow 的静止跳过。

## 第十五轮（r15）：修「overlay 层吞触摸」+ 修 SR 图的两个静默错误并重训 sr_x2

### 1. 【必修】`--overlay layer` 让下面应用完全无法触控
**根因**（设备侧 `dumpsys input` 实证）：`cfss_rt` 用 SurfaceControl 建的 `cfss-rt-overlay`
层在 z=1073741824（最顶层），但**没有 InputWindowInfo**，注册成
`inputConfig=NO_INPUT_CHANNEL, touchableRegion=<empty>`，所以触摸事件被这一层吞掉，下面的
抖音收不到。正常不拦触摸的悬浮窗（omarea.vtools）是
`NOT_FOCUSABLE | NOT_TOUCHABLE | TRUSTED_OVERLAY`。

**修法**（`build/rt/CfssRt.java`）：`SurfaceControl$Builder` 在 A17 没有
`setInputConfig` / `setTouchableRegion`，只能在 `Transaction` 上做——
`buildOverlay()` 里 `setPosition` 之后、`apply()` 之前调用新的
`setOverlayInputInfo()`：

```java
InputWindowHandle(InputApplicationHandle(), 0)
  name            = "cfss-rt-overlay"
  inputConfig     = NOT_TOUCHABLE(8) | NOT_FOCUSABLE(4)      // android.os.InputConfig
  touchableRegion = new Region()                             // empty
  frame           = Rect(0, 0, w, h)
  displayId       = 0
txn.setInputWindowInfo(surfaceControl, iwh)                  // 反射
```

每个字段单独 try/catch，缺字段只打日志不中断；整段失败打
`overlay inputInfo NOT applied -> touches may still be blocked by the overlay`，
成功打
`overlay InputWindowInfo set (NOT_TOUCHABLE|NOT_FOCUSABLE, empty touchableRegion) name=… frame=…x…`。
`libcfss_rt.so` 本轮**未改动**（native 侧没有变化）。

### 2. 【画质】SR 图里两个静默错误（这才是"开 sr 看不出增强"的一部分原因）
本次重训 sr_x2 时用 onnxruntime 逐图对齐 torch，发现 `build/onnx/gen_models.py` 生成的
`sr_x2.onnx` 与训练时的网络**不是同一个函数**：

1. **`Resize` 的 `roi` 是 `np.zeros(0)`**。ONNX 规范要求 roi 是 `2*rank` 长度；空 roi 时
   onnxruntime 直接忽略 `half_pixel`，退化成 align_corners=True 的采样，于是出厂模型实际
   用的是"另一个双线性基座"。修成 `roi=[0,0,0,0,1,1,1,1]` 后与
   `F.interpolate(bilinear, align_corners=False)` 逐像素一致（max diff 1.8e-7）。
2. **`DepthToSpace` 用了 ONNX 默认 mode=DCR**，而 torch `pixel_shuffle` 等价于 **CRD**，
   12 个亚像素通道被置换 → 残差的 R/G/B 互相串了。

两个 bug 合计让实测 PSNR 从 32.76 掉到 31.16 dB。现在 `gen_models.py` 已改
（`roi` 8 元素 + `mode="CRD"`），`models/sr_x2.bin` / `sr_x2_v79.bin` 重新导出
（271 144 / 226 088 B，比上一版大一点：CRD 需要额外的通道重排）。

### 3. sr_x2 重训（同结构，不加 MAC）
`sr_x2.npz` 重新训练（89 张 DIV2K valid、patch 112、bs 8、9000 iter、L1、cosine，CPU 约 16 分钟）：

| 权重 / 图 | PSNR（val10） | 边缘能量比 |
|---|---|---|
| bicubic 2x 基线 | 32.00 | 0.78 |
| r14 权重 @ r14 图 | 31.16 | 0.94 |
| r14 权重 @ r15 图 | 32.28 | 0.78 |
| **r15 权重 @ r15 图** | **32.76** | 0.74 |

结构仍是 3→24→24→12 + PixelShuffle(2)，8 484 参数、552.1 M MAC/256² tile、
HTP 约 1.05 ms/tile，**graph 名与 I/O 名（`image` 1×3×256×256 → `out_image` 1×3×512×512）
完全不变**，`qnn_runner` / `cfss_offline` / `backend.sh` 均无需改动。

### 4. 设备验证
```sh
M=/data/adb/modules/cfss_universal/backends/qcom_npu
rm -f /data/adb/modules/cfss_universal/data/disable     # 模块现在是停用状态，测前先启用

# A) 触控（最关键）
$M/cfss_rt --seconds 20 --overlay layer --sr off &
sleep 2
dumpsys input | grep -i "cfss-rt-overlay" -A3       # 期望 inputConfig=... NOT_TOUCHABLE ...
# 然后进抖音，滑动/点击应当正常；日志里应有 InputWindowInfo set (...) 那一行
$M/rt_ctl.sh stop

# B) SR 图是否变好（会用到 models/sr_x2.bin）
$M/qnn_runner --model $M/models/sr_x2.bin --ones --bench 20      # 时延应仍在 1 ms/tile 量级
$M/cfss_offline --model $M/models/sr_x2.bin --frames data/seq8 --psnr
#   期望 psnr_gain_ref_avg 从 +1.5 dB 附近明显抬升，且颜色不再错位

# C) r14 的 CFTSR 一起补测
$M/cfss_rt --seconds 6 --overlay none --sr lite --dump-frame 60 --out /data/local/tmp/rt_tsr
```

### 5. 回滚
- 触控：`--overlay none`（或配置 `CFSS_RT_OVERLAY=none`，设备侧 `data/config.conf` 现在就是 none）。
- 模型：r14 的 `models/sr_x2*.bin` 与旧 `weights/sr_x2.npz` 都还有原始副本
  （`sr_research/sr_x2_shipped_r14.npz`，以及 r14 zip 里的 `models/`）。

## 第十六轮（r16）：`InputApplicationHandle` 构造修复 + CFTSR 耗时五段拆分 + `--sr-tsr` 默认关

### 1. 【必修】r15 的 `setOverlayInputInfo` 没生效
r15 设备日志：`NoSuchMethodException: android.view.InputApplicationHandle.<init> []`。
dexdump 实证 A17 上 `InputApplicationHandle` **只有** `(IBinder, String, long)` 一个构造，无参构造不存在
（r15 指令里写的"无参构造存在"是错的）。

修法（`build/rt/CfssRt.java` → `setOverlayInputInfo`）：
1. 先试无参构造（兼容其它版本），失败再试 `(IBinder, String, long)`，参数 `(null, "cfss-rt-ia", 2000L)`；
   两者都失败则 `iah = null` 并打日志（不放弃，继续往下走）。
2. `InputWindowHandle(InputApplicationHandle, int)` 若传 `null` 抛异常，再试一次 `(null, 0)`。
3. 字段赋值不变：`name`、`inputConfig = NOT_TOUCHABLE(8)|NOT_FOCUSABLE(4)`、`touchableRegion = new Region()`、
   `frame = Rect(0,0,w,h)`、`displayId = 0`，然后 `Transaction.setInputWindowInfo(sc, iwh)`。

新增日志：成功时打印 `overlay InputApplicationHandle: (IBinder,String,long) ctor ok` 与
`overlay InputWindowInfo set (NOT_TOUCHABLE|NOT_FOCUSABLE, empty touchableRegion) name=… frame=…x…`；
失败时 `overlay InputApplicationHandle: no ctor worked: …` + `overlay inputInfo NOT applied -> …`。

### 2. CFTSR 耗时五段拆分（r16 新增统计字段）
`cfss_rt_jni.c` 在 TSR pass 内新增计时累加器与两个 JNI 导出：
- `nativeGetTsrBreakdown(double[5])` → `[grab, flow_ipc, flow_up, tsr_gpu, copy]` 平均值（ms），返回 `tsr_calls`
- `nativeSetTsrMode(int)` → 运行时开关 CFTSR（置位时重置时域历史）

| 字段 | 含义 | 计时区间 |
|---|---|---|
| `tsr_grab_avg` | 抓低分辨率帧 | `tsr_grab_lowres()`：blit→256×128 + `glReadPixels` + RGBA→float RGB 转换 |
| `flow_ipc_avg` | NPU flow 的 socket 往返 | `send("flow_mem …")` → 收到 `ok` |
| `flow_up_avg` | flow 上传 | `memcpy` → `glTexSubImage2D`（仅该调用耗时，GL 异步，不含 GPU 执行） |
| `tsr_gpu_avg` | warp+fuse+detail pass | 绑 tsrFbo → draw → `glFinish()`（本轮在 TSR draw 后新增一个 `glFinish` 以切分） |
| `copy_avg` | 结果合成到输出 | 绑 out_fbo → `gl_prog2D` 画 tsrTex → `glFinish()` |

总时长 `tsr_pass_avg` 仍保留，约等于五段之和 + 引擎侧开销。stats/summary 行现在形如：

```
summary: … sr_pass_avg=2.51ms sr_calls=120 tsr_pass_avg=42.41ms flow_avg=31.86ms
 tsr_grab_avg=…ms flow_ipc_avg=…ms flow_up_avg=…ms tsr_gpu_avg=…ms copy_avg=…ms
```

### 3. `--sr-tsr` 默认改为 **off** + 低帧率自动关
- 默认 `tsrArg = "off"`（r14/r15 为 on）。要开必须显式 `--sr-tsr on`。原因：r15 实测 `--sr lite --sr-tsr off`
  60.0 fps，开了 TSR 掉到 19–22 fps。
- 新增 `--tsr-min-fps <f>`（默认 **45**，`0` 关闭该保护）。TSR 开着时 worker 每秒统计一次 fps，
  连续 2 秒低于阈值就调用 `nativeSetTsrMode(0)` 关掉 CFTSR（重置时域历史），并打
  `tsr auto-off: fps 38.2 < 45 for 2 s -> CFTSR disabled (was mode=1)` 与 stats 行
  `tsr auto-off @frame=…: fps=… < …`。
- `rt_ctl.sh` 未改（它不传 `--sr-tsr`，所以走默认 off；需要时用 `rt_ctl.sh start --sr-tsr on`）。

### 4. 改动文件 / 产物
- `build/rt/CfssRt.java` → `cfss_rt.jar` 15 684 B md5 `9e6809751d1587b60d7755d59e3d9c65`
- `build/rt/cfss_rt_jni.c` → `libcfss_rt.so` 41 160 B md5 `77be907d2546a0cd87727455350b1c69`
- `weights/`、`models/`、其它 jar/exe **未改**（r15 的 sr_x2 重训与图修复继续有效）。

### 5. 设备验证
```sh
M=/data/adb/modules/cfss_universal/backends/qcom_npu
rm -f /data/adb/modules/cfss_universal/data/disable

# A) 触控
$M/cfss_rt --seconds 20 --overlay layer --sr off &
sleep 2
dumpsys input | grep -i cfss-rt-overlay -A3     # 期望 inputConfig=... NOT_TOUCHABLE ...
#   日志应有：overlay InputApplicationHandle: (IBinder,String,long) ctor ok
#             overlay InputWindowInfo set (NOT_TOUCHABLE|NOT_FOCUSABLE, empty touchableRegion)
#   进抖音滑动/点击
$M/rt_ctl.sh stop

# B) CFTSR 耗时拆分（显式打开）
$M/cfss_rt --seconds 8 --overlay none --sr lite --sr-tsr on --stats-every 60 --stats-file /data/local/tmp/rt_tsr.txt
grep summary /data/local/tmp/rt_tsr.txt
#   看 tsr_grab / flow_ipc / flow_up / tsr_gpu / copy 哪一段占大头

# C) 默认行为（不写 --sr-tsr 应为 off，fps 回到 ~60）
$M/cfss_rt --seconds 6 --overlay none --sr lite --stats-every 60 --stats-file /data/local/tmp/rt_sr.txt
```

## 第十七轮（r17）：`TRUSTED_OVERLAY` 触控修复 + SMAA 1x 后处理 AA（`--aa off|smaa`）

### 1. 触控：overlay 层补 `INPUT_TRUSTED_OVERLAY`

r16 设备验证：`overlay InputWindowInfo set(...)` 成功，但 `dumpsys input` 里 display 0 的 cfss 层仍显示 `inputConfig=NO_INPUT_CHANNEL`，没有 `NOT_TOUCHABLE`。原因是只有 **trusted overlay** 才会把 layer 的 `inputConfig` 同步给 InputDispatcher，所以只设 `inputConfig` 不够。

本轮改动（`build/rt/CfssRt.java`）：

- 新增常量 `INPUT_TRUSTED_OVERLAY = 16`，`inputConfig = NOT_TOUCHABLE | NOT_FOCUSABLE | TRUSTED_OVERLAY = 28`；
- 首选通过 `Transaction.setTrustedOverlay(sc, true)`（`SurfaceControl` + `boolean`）设置；失败则发 `setTrustedOverlay(sc, int 2)`；
- 新增 `--overlay-trusted auto|input|trusted|both`（默认 `both`，四种组合都走一遍：`inputConfig=28` + `setTrustedOverlay`）：
  - `auto`：先 `setTrustedOverlay(true)`，失败退回 `inputConfig=28`；
  - `input`：只设 `inputConfig=28`；
  - `trusted`：只调 `setTrustedOverlay`；
  - `both`：两者都做（默认）；
- 备选 B（自动兜底，`--overlay-trusted auto|input|trusted` 下若 `setOverlayInputInfo` 被拒）：`InputWindowInfo` 走 `layoutParamsType=2038`、`layoutParamsFlags=FLAG_NOT_TOUCHABLE(16)|FLAG_NOT_FOCUSABLE(8)`、`ownerPid/ownerUid`、`packageName="android"`、`token=new Binder()`；对应 `InputWindowInfo` 字段为 `iwh` 结构（r16 的 `InputApplicationHandle` 修复保留）。

设备验证：

```sh
# 1) 模块侧打开 overlay，比如 CFSS_RT_OVERLAY=layer（模块 config.conf 若还没有，先手工 export）
# 2) 拉起后看日志
grep -E "setTrustedOverlay|overlay trusted" /data/adb/modules/cfss_universal/data/log/cfss_rt.log
#   期望：overlay setTrustedOverlay(true) ok（或 setTrustedOverlay(int 2) ok）
# 3) 看输入分发器
dumpsys input | grep -i -A3 cfss
#   期望：该层 inputConfig 含 NOT_TOUCHABLE 与 TRUSTED_OVERLAY（不再是 NO_INPUT_CHANNEL）
# 4) 抖音正常可触控、可滑动
```

### 2. 新增 SMAA 1x 后处理 AA（纯后处理，不依赖 depth / MV）

移动端原神没有 AA，这是当前 ROI 最高的一项。本轮把它做成**可选后处理 pass**：对合成后的最终输出帧做抗锯齿，不改变任何既有渲染路径。

参数（`CfssRt.java`）：

- `--aa off|smaa`（默认 `off`）
- `--aa-quality low|high`（默认 `low`）
- `--aa-edge 0.10`（边沿阈值，0.05–0.25 可调；越小越敏感）
- `nativeInit(..., int aaMode, float aaEdge)`：`0=off / 1=low / 2=high`；JNI 签名同步追加两个参数；新增 `nativeGetAaMs()` 导出
- 日志：`aa pass ready: mode=smaa/low|high edge=0.10 res=WxH`，启动参数回显 `aa=smaa/low edge=0.10`
- `stats` 新增 `aa_pass_avg=%.2fms`（`--aa off` 时恒为 `0.00`）

实现（`cfss_rt_jni.c`，GLSL ES 3.0，全部复用现有 FBO / VAO / `prog2D`）：

| 模式 | 内容 | 预估耗时（1080p / Adreno） | 说明 |
|---|---|---|---|
| `low` | 单 pass 简化版：luma 局部对比 + 3×3 方向估计，9 tap 沿边沿单侧混合（FXAA 类） | ≤0.6 ms | 默认；开销最小 |
| `high` | 2 pass：pass1 生成边沿图（RG=水平/垂直边沿强度，B=luma）写 `g_aaFboE`；pass2 沿边沿方向 ±1..4 段、每段 3 tap 共 27 tap 的切向混合 | ~0.8–1.5 ms | **无 AreaTex / SearchTex LUT** 的简化 SMAA 1x；不是完整 SMAA 8-bit LUT 版，但结构等价 |

**如实说明**：指令里 `high=完整 SMAA 1x（SearchTex/AreaTex）`；本轮为了不引入 LUT 生成/打包风险，`high` 先落地为“无 LUT 的 2 pass 边沿图 + 27 tap 切向混合”，后续可以再用 CPU 程序化生成 AreaTex 升级为 LUT 版。

管线位置与注意事项：

- AA 插在 **所有 SR/TSR 之后、dump 与 present 之前**，输入永远是“最终输出纹理”，所以 `--sr off|lite|tsr` 都能叠加；
- 开 AA 时禁用直绘窗口（`direct_win=false`），AA 结果统一落回 FBO 或直接写窗口；
- 避免“读 `g_coltex` 同时写 `g_fbo`”：离屏路径下 AA 先写到 `g_aaFboA`，再用 `prog2D` copy 回 `g_fbo`；present 判断从 `direct_win || tsr` 统一改为 `out_fbo == 0`（`swap`）；
- HUD mask：shader 内用 `uHud[16] / uHudCount` 保护区（命中 HUD 区的像素直接输出原像素，不做 AA），沿用 `--hud-masks` 文件；
- `nativeClose` 释放 3 个 AA program 与 2 组 AA 纹理/FBO。

`rt_ctl.sh`：读取 `CFSS_AA`（`off|smaa`，默认 `off`）、`CFSS_AA_QUALITY`（`low|high`）、`CFSS_AA_EDGE`（默认 0.10），另支持 `CFSS_OVERLAY_TRUSTED`；`AA_MODE=off` 默认写在模块 `config.conf`，`cfss.sh` / `webui_api.sh` 增加 `AA_MODE` 键（这两个文件在模块仓库侧，不在本 vm 包里）。
> 本 vm 交付包只有 `backends/`，模块的 `core.sh` / `webui_api.sh` / `config.conf` / `webroot` 请在设备侧同步加键：`config.conf` 加 `AA_MODE=off`（可选 `AA_QUALITY=low`、`AA_EDGE=0.10`），`cfss.sh` 把 `AA_MODE` 写入 `context.env` 的 `CFSS_AA`。

设备验证：

```sh
# 1) --aa off 回归：应与 r16 行为一致（只多一行 aa_pass_avg=0.00）
.../cfss_rt ... --aa off ... ; grep -E "aa_pass_avg|aa=" /data/adb/modules/cfss_universal/data/log/cfss_rt.log
# 2) 打开 AA（先关 SR 验证 pass 本身）
.../cfss_rt ... --sr off --aa smaa --aa-quality low --aa-edge 0.10 ...
#   期望日志：aa=smaa/low edge=0.10 ; aa pass ready: mode=smaa/low ... ; stats: aa_pass_avg <= 0.60ms（high <= 1.50ms）
# 3) 叠加 SR：--sr lite --aa smaa --aa-quality low   期望 sr_lite ~2.5-4.8ms + aa <= 0.60ms
# 4) dump 帧看边缘：find /data/local/tmp -name "*.ppm" -newer ... ; 边缘锯齿/台阶减小
# 5) 无闪烁：连续 60 帧差分均值不应比 --aa off 升高 >10%
# 6) 模块侧：把 AA_MODE=smaa 写进 config.conf，rt_ctl.sh start 后 grep cfss_rt.log 确认 "--aa smaa" 生效
```

### 3. 自检清单（本轮）

- [x] `cd build/rt && bash build_rt.sh` 出 `cfss_rt` / `cfss_rt.jar`（16 688 B，md5 `abd1c22cd6f3049dd1a522587d428cab`）/ `libcfss_rt.so`（49 480 B，md5 `b082f702ec504979b4fa0944b45d0ecb`）
- [x] GLSL ES 3.0：3 个 AA shader 语法 + uniform 名与 C 侧 `glGetUniformLocation` 一一对应（r11 因 uniform 名错出现 0x502 的教训；任一必需 uniform 缺失 init_gl 直接返回 `-5` 并在日志里点名）
- [x] `--aa off` 时 `direct_win` / `out_fbo` 推导与 r16 相同（`direct_win = win_direct && !tsr`），只多一行 `aa_pass_avg=0.00`
- [x] `--aa smaa` 与 `--sr off` / `--sr lite` 均可叠加；TSR 开时 AA 在 tsr 之后跑
- [x] `--overlay layer` 不新增 GL 调用（只在 `setInputConfig`/`Transaction` 层加 trusted overlay）
- [x] 版本号仍 `v0.0.6` / `versionCode 6`（未升）
- [ ] 设备实测数字（等用户回传：trusted overlay 后 `dumpsys input` 是否有 NOT_TOUCHABLE+TRUSTED_OVERLAY、抖音触控、aa_pass_avg、dump 帧对比）

### 4. 为什么不做这些（hard NO，方向已冻结）

| 想做的 | 结论 | 原因 |
|---|---|---|
| 拿引擎的 jitter / depth / MV | NO | 运行时缓冲，移动端原神无 AA 大概率无 MV；拆包只能拿静态资源；进程内注入有反作弊/协议风险 |
| 追 PC 端纹理细节 / LOD / mip | NO | 域内数据微调 24/24 网络已够用；更高清需要训练数据域外信息 |
| 追 PC 光影 / 阴影 / 光追 | NO | 硬件 RT 是给 shader 的工具，不是系统开关；原神旧管线无 RT；要做得重写管线，网游不做 |
| 默认开 TSR（`--sr-tsr`） | NO（默认 off） | r16 五段实测 flow_ipc 26.69ms 是瓶颈，总耗时远超 5ms 预算 |
| 更大的 SR 模型 / 更强网络结构 | NO | 功耗与延迟不划算，冻结 24/24 结构 |
| 拆包改资源 / 注入网游进程 | NO | 协议与封号风险 |

## 第十八轮（r18）：帧生成（frame generation / mid-frame synthesis）接入 `cfss_rt`

`FEATURE_FRAMEGEN` 从"只有开关"补齐为真正可用的插帧 pass：每收到 1 帧真实帧，输出 **cur + 合成中间帧** 两帧（2× 输出帧率）。

### 1. 新增参数与输出

- `--fg on|off`（默认 `off`）、`--fg-maxflow <float>`（默认 `64.0`，|d| 上限，单位输出像素）
- `nativeInit(..., int fgMode, float fgMaxFlow)`：`fgMode 0=off / 1=on`；新增 JNI `nativeGetFgMs()` / `nativeGetFgCalls()`
- 启动日志：`fg=on maxflow=64.0`；初始化日志：`fg pass ready: mode=mid res=WxH maxflow=64.0 flow=256x128 npu=connected|OFF`
- `stats` 行新增 `fg_pass_avg=%.2fms fg_calls=%d`（`--fg off` 时恒为 `0.00` / `0`）
- 版本号仍 `v0.0.6`

### 2. 算法（`FRAG_FG`，与 `cfss_gpu/shaders/warp_blend.frag` 数学一致）

```
mid(x,y) = 0.5 * prev(x + 0.5*d) + 0.5 * cur(x - 0.5*d)
d = flow(vUv) * (W/FLOW_FW, H/FLOW_FH)      // 低清 flow 像素 → 输出像素
if (|d| > uMaxFlow) d *= uMaxFlow/|d|
mid = clamp(mid, mn - 0.02, mx + 0.02)      // mn/mx 取 {cur, prev(+off), cur(-off), cur(+off)} 邻域，抑制遮挡处拖影
```

- **HUD 遮罩区（`uHud[16]/uHudCount`）直接输出 cur**，不 warp，防 UI 鬼影；
- flow 来自 `qnn_runner` 的 `flow_mem`（复用 `nativeNpuInit` 与 `tsr_run_flow()`，不新增 socket / shm）；`fgMode!=0` 时 Java 侧也会调 `nativeNpuInit`；
- NPU 不可用（`tsr_run_flow()` 返回 0）→ **不 present 中间帧**，仅正常输出原帧（安全降级）；
- 每帧流程：`fg_copy_to_cur(最终输出纹理)` → `fg_grab_lowres_from_cur()`（blit 到 256×128 + readPixels）→ `tsr_run_flow()` → `fg_render_mid()` → `fg_present_mid()`（先 present 中间帧）→ 交换 prev/cur 纹理并重建 `g_fgCurFbo` 绑定；首帧只把当前低清帧写入 `g_lr_prev` 作种子。

### 3. 管线接线（`cfss_rt_jni.c`）

- `direct_win = win_direct && !tsr && !aa && !fg`：开 fg 时强制走纹理 FBO（中间帧要先 present，最终帧再画窗口）；
- TSR 的 `out_fbo = (win_direct && !aa_on && !fg_on) ? 0 : g_fbo`；AA 的 `final_out = (win_direct && !fg_on) ? 0 : g_fbo`；
- AA 之后、dump 之前插入 FG 块；FG 完成后 `out_fbo` 归到 `g_fbo` 或 `g_fbo2`（不为 0）；
- present 新增分支 `else if (win_direct && out_fbo != 0)`：`prog2D` 把最终纹理画到 window 默认 FB 再 `eglSwapBuffers`（fg 时最终帧不在 FB0）；
- `init_gl()` 末尾 `if (g_fg_mode)`：link `FRAG_FG`，建 `g_fgTexPrev/g_fgTexCur/g_fgTexMid`（RGBA8 `g_w×g_h`）、`g_fgFbo`（→Mid）、`g_fgCurFbo`（→Cur）；若 TSR 没开则顺带创建 `g_flowTex`、`g_lrTex/g_lrFbo` 与 `g_lr_*` 缓冲；缺任一必需 uniform 返回 `-6`；
- `nativeClose` 释放 fg program / 3 纹理 / 2 FBO（以及 flow/lr 资源）。

### 4. `rt_ctl.sh` 透传

`CFSS_FEATURE_FRAMEGEN=1 && CFSS_FG!=off` → `--fg on --fg-maxflow ${CFSS_FG_MAXFLOW:-64}`。
模块侧 `common/core.sh` 已透传 `CFSS_FEATURE_FRAMEGEN`（本轮无需改动）。

### 5. 设备侧验收

```sh
M=/data/adb/modules/cfss_universal/backends/qcom_npu
# 1) 语法回归：--fg off 应与 r17 完全一致（只多 fg_pass_avg=0.00 fg_calls=0）
$M/cfss_rt --overlay none --sr off --aa off --seconds 8 --stats-every 60
# 2) 开插帧（离屏，需 NPU flow：qnn_runner 起来）
$M/backend.sh start com.ss.android.ugc.aweme 2>/dev/null || true
$M/cfss_rt --overlay none --sr off --fg on --seconds 10 --stats-every 60
#    期望：fg=on maxflow=64.0 / fg pass ready: mode=mid ... npu=connected / stats 有 fg_pass_avg & fg_calls>0
# 3) overlay 档（可见）：--overlay layer --sr lite --aa smaa --fg on，观察屏幕（fps 应 ~2× 源帧率，无黑屏/无撕裂）
# 4) 眼睛：快速运动边缘是否有鬼影（可把 --fg-maxflow 降到 16~32 收窄）
```

### 6. 已知限制（如实）

- HUD 区不 warp（直接 cur）；大面积遮挡变化处可能有轻微鬼影（已按邻域 min/max ± 0.02 钳制缓解），若鬼影呈"镜像/反向"说明 flow 方向约定相反，需把 `FRAG_FG` 里 `off` 符号取反（本轮按 `warp_blend.frag` 公式 `prev(+off) / cur(-off)` 实现）；
- `--fg on` 与 `--sr-tsr on` 共用同一套 NPU flow / `g_lr_*` 缓冲，**不建议同时开**（TSR 默认 off）；
- 只支持 swap 路径（`--present lock` / `ANativeWindow_lock` 路径不二次 present，仅出原帧）；
- 中间帧在 `fg_render_mid` 内 `glFinish` + `eglSwapBuffers`，每帧两次 present；`fg_pass_avg` 含 copy/grab/flow IPC/GPU/present 全流程，预期主要开销仍是 NPU flow IPC（r16 实测 26.69ms 档，取决于当时负载）。

## 第十九轮（r19）：flow 轻量化（插帧实时瓶颈）+ `--fg` 保护与统计

r18 实测（`--fg on`）：链路通、中间帧渲染+present、无 glError，但 `flow_ipc_avg 28ms`（`qnn_runner stats: flow_ms=23.232`）→ `fg_pass 40ms` → 21 fps。瓶颈 = NPU flow 推理。本轮把 flow 从"能跑"压到"实时"。

### 1. flow cost-volume 轻量化：A+B+C 全做

| 项 | r18（gen2） | r19（轻量） | 变化 |
|---|---|---|---|
| 网格 `frames`（ONNX NCHW） | `[1,6,128,256]` | `[1,6,64,128]`（导出 NHWC `[1,64,128,6]`） | 像素 /4 |
| 搜索半径 `CV_R` / 候选数 K | 4 / 81（9×9 shift conv） | 2 / 25（5×5 shift conv） | 通道 /3.24 |
| 盒滤波窗口 `CV_SMOOTH` | 31×31（两遍 depthwise 31-tap） | 15×15（两遍 15-tap） | 窗 /4.1 |
| MACs/帧 | 379.8 M | **~12.0 M** | **~1/32** |
| `models/flow.bin` 体积 | 1 037 288 B | **140 264 B** | /7.4 |
| `models/flow_v79.bin` | 1 029 096 B | **136 168 B** | /7.6 |

**物理感受野没缩**：`2×W/128 = 4×W/256`（1280 宽都是 ±20 px 搜索范围），15 px LR 窗口在输出像素上也和原来 31 px 相当（粗化网格抵消了窗口减半）；只是位移量化从 4.2 px/格 变为 8.4 px/格（1080p），靠 soft-argmax 的亚像素连续性兜底。onnxruntime 自检：±0.5 / ±1 / ±2 px 平移 → +0.49 / +1.00 / +1.98（方向、精度正确）；identical frames 与全零输入仍 ~0。

同步修改的 5 处：
1. `build/onnx/gen_models.py`：`FLOW_H, FLOW_W = 64, 128`、`CV_R = 2`、`CV_SMOOTH = 15`，输入/输出 shape 与 `verify()` 全部按新尺寸；重新生成 `build/onnx/flow.onnx`（7 133 B）与 `weights/flow_cv.npz`（shift_w `[25,1,5,5]`、radius 2、smooth 15）。**未改 `sr_x2.onnx` / `sr_x2*.bin`**。
2. `build/scripts/convert_all.sh`：`-d frames 1,6,64,128`。
3. `build/runner/qnn_runner.c`：**无需改**（`in_feed_bytes/output_bytes/infer_mem` 全按模型元数据动态取，`flow_mem`/`flow_fd`/`flow` 自动适配 128×64；`flow_mad_of` 的像素上限是 cap 不绑定）。
4. `cfss_rt_jni.c`：`FLOW_FW 128` / `FLOW_FH 64`（`g_lr_*` 大小 `3×W×H float`、`g_flow_data 2×W×H`、shm `W*H*6+W*H*2` float 都按宏推导，自动跟着变）；`FRAG_TSR` 的 `uFlowSize = (128,64)`。
5. `pipeline/cfss_offline.c`：`FW=128, FH=64`（`legacy_two_frame` 与多帧 TSR 路径两处），重编 `cfss_offline`（29 456 B，md5 `20aea41f…`）。

> `models/flow.json` 已更新为 `[1,64,128,6] -> [1,64,128,2]`、`target_ms 5.0`、`macs_per_frame ~11.96M`。

### 2. 附带修掉 r18 的一个方向 bug（`FRAG_FG`）

flow 模型实测语义是 **prev→next 位移 d**（`b(x)=a(x-d)` 时输出 `dx=+d`，已用 onnxruntime 验证）。r18 的 `FRAG_FG` 照 `warp_blend.frag` 注释写了 `prev(+0.5d) / cur(-0.5d)`，符号相反（`FRAG_TSR` 用 `prev(x-d)` 才是对的）。r19 改为：

```
mid(x,y) = 0.5 * prev(x - 0.5*d) + 0.5 * cur(x + 0.5*d)
```

（这也解释了 r18 快速运动为什么会有鬼影——方向反了，是"双影"而不是纯拖影；邻域 min/max±0.02 钳制保留。）`cfss_offline.c` 的 `legacy_two_frame` 里的 mid 公式未改（仅离线复现用），如要离线对齐可同改。

### 3. `--fg` 的保护与统计

- `--fg-off-if-slow <fps>`（默认 30，0=不启用）：与 `--tsr-min-fps` 同构——1 s 窗口 fps 连续 2 次低于阈值 → 调 `nativeSetFgMode(0)` 运行时关 fg，日志 `fg auto-off: fps .. < .. for 2 s -> frame generation disabled (was mode=1)`，stats 文件追加 `fg auto-off @frame=N: fps=.. < ..`
- JNI 新增 `nativeGetFgPresent()` / `nativeSetFgMode(int)`；`fg_present_mid()` 返回 1 时计数
- `stats` 行：`fg_pass_avg=%.2fms fg_calls=%d fg_present=%d`（`--fg off` 时三者恒 0）
- `rt_ctl.sh`：`CFSS_FG_OFF_IF_SLOW` 可选透传 `--fg-off-if-slow`
- 保留 `--fg off` 默认；`--fg on` 仍由 `CFSS_FEATURE_FRAMEGEN=1 && CFSS_FG!=off` 驱动

### 4. 产物

- `libcfss_rt.so` 56 816 B（md5 `555de2256d6b710aeb13059f46c0dfca`）、`cfss_rt.jar` 17 457 B（md5 `a3fa2ac018187409a5b60e85a9990ae2`）
- `models/flow.bin` 140 264 B（md5 `e7c7dc316246f89a992bbe850533c297`）、`models/flow_v79.bin` 136 168 B（md5 `6c745a2234ebcd43e96d45aece3f9f61`）
- `cfss_offline` 重编（md5 `20aea41f50f7e3d5a8fa8967fa0fa1f8`）；`sr_x2*.bin` 未动
- 版本仍 `v0.0.6`

### 5. 设备侧验收

```sh
M=/data/adb/modules/cfss_universal/backends/qcom_npu
# 0) 确认拿到新 flow 模型（尺寸变了）
ls -l $M/models/flow.bin                 # ~140KB (was ~1.0MB)
$M/backend.sh stop com.ss.android.ugc.aweme 2>/dev/null; $M/backend.sh start com.ss.android.ugc.aweme
$M/qnn_runner --sock /data/local/tmp/cfss_qnn_state/com.ss.android.ugc.aweme/qnn_runner_com.ss.android.ugc.aweme.sock stats 2>/dev/null | head -2
# 1) 纯 flow 计时（同一负载条件下）
$M/cfss_rt --overlay none --sr off --fg on --seconds 10 --stats-every 60 --stats-file /data/local/tmp/r19_stats.txt
grep -E "fg=|fg pass ready" /data/adb/modules/cfss_universal/data/log/cfss_rt.log | tail -3
tail -2 /data/local/tmp/r19_stats.txt
#    期望：flow_ipc_avg <= 5ms、fg_pass_avg <= 8ms、fps >= 40、fg_present > 0（只算 visible/overlay 档）
# 2) 离屏 + SR：--sr lite --fg on  期望 sr+fg >= 30fps
# 3) 保护：--fg on --fg-off-if-slow 60，确认 fps 掉到 60 以下 2s 后出现 "fg auto-off @frame="
# 4) overlay：--overlay layer --sr lite --aa smaa --fg on，快速运动看鬼影是否比 r18 明显减轻
```

**预期数字对比（flow_mem 纯 NPU `flow_ms`）**：r18 高负载 23.2 ms（r9 空载 5.2–5.9 ms）→ r19 MAC 1/32、体积 1/7.4，**同负载下目标 ≤2 ms、验收线 ≤5 ms**（以设备实测为准，本轮 vm 无 NPU 无法给实测值）。

### 6. hard NO（沿用）

不加大网络（SR/flow 都只减不加）、不做 GAN、不默认开 TSR、不搞注入/拆包拿 MV。

## 第二十轮（r20）：overlay 层参与 120Hz 帧率投票

r19 实测结论（`docs/INVESTIGATION_FG_NOT_VISIBLE_60HZ_R19.md`）：插帧链路已通（`fg_calls≈fg_present≈frames`，flow 3.4 ms、fg_pass ~10.5 ms、fps 48–52），但**屏幕停在 60 Hz**——抖音自己 `Surface.setFrameRate(60)`，`mFrameRateOverrides=[{uid=10334 frameRateHz=60}]`、SF `activeMode=60Hz`。开评论区抖音自己投 120，屏才上 120。已确认与模块无关（禁用模块后信息流依旧 60）。

### 改了什么（`CfssRt.java`，仅 vote，不动渲染）

1. **新增参数 `--overlay-fps <hz>`（默认 120，0 = 不投票）**，模块侧 `CFSS_OVERLAY_FPS` 透传。
2. 新建 overlay 的 `SurfaceControl` 后，在**同一个 Transaction**（show/setLayer/setPosition/setInputWindowInfo 之后、`apply()` 之前）投票 120 Hz：
   - 首选 `Transaction.setFrameRate(SurfaceControl, float, int compatibility, int strategy)`（hidden，反射），按 `(compat, strategy)` = `(0,0)→(0,1)→(1,0)→(1,1)` 依次尝试（`0` = `FRAME_RATE_COMPATIBILITY_DEFAULT`，strategy `0` = `ONLY_IF_SEAMLESS`、`1` = `ALWAYS`）；
   - 回退到公开 API `Surface.setFrameRate(float,int,int)`（API 30+，compat 0 / strategy 1），再回退 2 参重载（API 24+）；
   - 日志：`overlay setFrameRate 120 ok (Transaction compat=.. strategy=..)` 或 `... NOT applied (no usable API)`。
3. `nativeInit` 成功后**再投一次**（`reassertOverlayFrameRate`，部分 ROM 会丢弃 apply 之前的 frame-rate 投票），日志会再出现一行 `setFrameRate 120 ok`。
4. 启动日志新增 `overlay_fps=120`；`stats` 不变。

### 设备侧验收

```sh
M=/data/adb/modules/cfss_universal/backends/qcom_npu
# 抖音信息流前台，cfss_rt 开（--fg on，overlay 档）
grep -E "overlay setFrameRate|overlay_fps=" $M/../../data/log/cfss_rt.log | tail -4
#   期望：overlay setFrameRate 120 ok (Transaction compat=0 strategy=..)  ×2 行
dumpsys display | grep -o 'mFrameRateOverrides=\[[^]]*\]'      # 期望不再只有 60，或为空
dumpsys SurfaceFlinger | grep -o 'activeMode={id=[0-9]*, [^}]*vsyncRate=[0-9.]* Hz' | head -1   # 期望 120
dumpsys SurfaceFlinger --latency | head -1 | awk '{print 1e9/$1 " Hz"}'
```

- **若上到 120**：确认观感（信息流 30 fps 源 → 插帧 60/120 是否可见改善），并把 `--overlay-fps 0` 作为省电档记录在案。
- **若仍 60**：说明该 ROM 的 `APP_REQUEST` 合并以 app 投票为准（或 HyperOS 的 per-app 刷新率白名单优先）。此时回退 `--overlay-fps 0`，改走「用户设置」路径（HyperOS 应用刷新率白名单 / 开发者选项强制 120 / `cmd display set-user-preferred-display-mode`），README 保留此限制说明。
- 副作用检查：投票 120 会拉动整屏刷新率（含桌面/其它应用），**功耗会升**；若只想在游戏里用，建议由模块按包名开关 `CFSS_OVERLAY_FPS`。

### 产物

- `cfss_rt.jar` 18 367 B（md5 `50e02060ed180d678138526e6c0823bb`）
- `libcfss_rt.so` 未变（56 816 B，md5 `555de2256d6b710aeb13059f46c0dfca`）——本轮只改 Java 侧
- `rt_ctl.sh` 新增 `CFSS_OVERLAY_FPS` 透传；版本仍 `v0.0.6`；SR/flow 结构未动

## 第二十一轮（r21）：overlay 投票被 appRequestRanges 钳在 60 —— 试 FIXED_SOURCE / 90Hz

r20 设备实测：`--overlay-fps 120` 本身生效（`overlay setFrameRate 120 ok (Transaction compat=0 strategy=0)`，SF 里我们层 `requestedFrameRate: {120.00 Hz FrameRateCompatibility::Default}`），但 `displayManagerPolicy.appRequestRanges.render=[0,60]` 来自抖音视频层 `requestedFrameRate: {60.00 Hz FrameRateCompatibility::ExactOrMultiple}` → `mFrameRateOverrides=[{uid=0,60},{uid=10334,60}]`、activeMode 60Hz。**compat=Default 压不过 app 的 ExactOrMultiple(60)**。

### 本轮改动（只改 `CfssRt.java` 的 setFrameRate 参数）

1. **`--overlay-fps-compat 0|1`**（`Surface.FRAME_RATE_COMPATIBILITY_DEFAULT=0` / `FIXED_SOURCE=1`），**默认改为 1** 做实验（模块侧 `CFSS_OVERLAY_FPS_COMPAT` 透传）。
2. `applyOverlayFrameRate` 重写：
   - 先试**请求的 compat**（默认 `1=FIXED_SOURCE`），strategy 先 0（`ONLY_IF_SEAMLESS`）再 1（`ALWAYS`）；再试另一个 compat（`0=Default`）的 0/1 —— 即 `(c0,0)→(c0,1)→(c1,0)→(c1,1)`，每次成功/失败都打日志；
   - 回退 `Surface.setFrameRate(float,int,int)` / 2 参重载时也带上所选 compat；
   - 成功日志：`overlay setFrameRate 120 ok (Transaction compat=1 strategy=0)`；启动日志新增 `compat=1`。
3. 仍会在 `nativeInit` 成功后再投一次（`reassertOverlayFrameRate`）。
4. `--overlay-fps 90`（或 60→90）无需改代码：直接命令行/`CFSS_OVERLAY_FPS=90` 传即可。

### 设备侧验收（两组实验，分别跑）

```sh
M=/data/adb/modules/cfss_universal/backends/qcom_npu
# --- 实验 A：FIXED_SOURCE + 120 ---
$M/rt_ctl.sh start --overlay layer --fg on --overlay-fps 120 --overlay-fps-compat 1
grep -E 'overlay setFrameRate|compat=' data/log/cfss_rt.log | tail -4
dumpsys display | grep -o 'mFrameRateOverrides=\[[^]]*\]' | head -1
dumpsys SurfaceFlinger | grep -o 'activeMode={id=[0-9]*, [^}]*vsyncRate=[0-9.]* Hz' | head -1
dumpsys SurfaceFlinger | grep -o 'appRequestRanges={[^}]*}' | head -1
dumpsys SurfaceFlinger --latency | head -1 | awk '{print 1e9/$1 " Hz"}'
# --- 实验 B：若 120 仍 60，改 90 ---
$M/rt_ctl.sh stop; $M/rt_ctl.sh start --overlay layer --fg on --overlay-fps 90 --overlay-fps-compat 1
# 同样看上面 5 条
```

**判据**：`appRequestRanges render` 上限变 120（或 ≥90）、`activeMode` 变 120（或 ≥90）、latency Hz ≥ 90。若 120 不行而 90 行 → 记 90 为可用档（`CFSS_OVERLAY_FPS=90`）；都不行 → 结论：HyperOS 的 app 请求不可被第三方层覆盖，只能走用户设置（HyperOS 刷新率里的应用高刷）。

**副作用**：若 `compat=1` 让别的 app（非插件包）也跑到 120，需按包名开关——`CFSS_OVERLAY_FPS` / `CFSS_OVERLAY_FPS_COMPAT` 可在 `plugin.conf` 里按包覆盖。

### 产物

- `cfss_rt.jar` 18 571 B（md5 `260211f6cddfa3edd76ba5271189c57d`）
- `libcfss_rt.so` 未变；`rt_ctl.sh` 新增 `CFSS_OVERLAY_FPS_COMPAT`；版本仍 `v0.0.6`；SR/flow 未动
