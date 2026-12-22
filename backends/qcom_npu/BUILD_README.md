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
├── cfss_gpu                # EGL pbuffer + GLES3 合成骨架（warp_blend / hud_mask / sr_lite）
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
    ├── runner/             # qnn_runner.c + build.sh + ext/htp_ext_shim.cpp
    ├── capture/            # CfssCapture.java + build_capture.sh
    ├── gpu/                # cfss_gpu.c + build_gpu.sh + shaders/{warp_blend,hud_mask,sr_lite}.frag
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
