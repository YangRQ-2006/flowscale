# FlowScale 第三轮云端编译清单（给编译 Agent）

前置状态：上一轮产物已全部验证通过并在设备上运行（v0.0.4）。

- `qnn_runner`（常驻 IPC：`sr` / `flow` / `stats` / `stop`）正常，SR 2× 稳态 ~3.4 ms/tile，Flow ~1.1 ms/帧
- `cfss_offline`（Flow → CPU warp/blend → SR 2×）正常
- 设备侧适配（runtime 镜像、分号 ADSP_LIBRARY_PATH、短 socket 路径）已固化在 `backends/qcom_npu/backend.sh`

本轮需要交付 4 件事，按优先级排列。源码均在设备 `/data/adb/modules/cfss_universal/backends/qcom_npu/` 下，对应公开仓库 `github.com/YangRQ-2006/flowscale`。

---

## 1. qnn_runner：HTP 功耗档 + 静止跳过 + 异步/零拷贝（优先）

目标：让 NPU 只在需要时开、按温度/负载选档，进一步降低功耗。

### 1.1 HTP perf profile 切换

QNN HTP 扩展（`libQnnHtpNetRunExtensions.so`）的 device config 支持 `perf_profile` 字符串，可用值（已从库字符串确认）：

```
burst
balanced
sustained_high_performance
high_performance
power_saver
low_power_saver
high_power_saver
extreme_power_saver
```

以及 `rpc_control_latency`（整数）。

要做：
- `qnn_runner` 初始化时按 `--perf-profile <name>` 或环境变量 `CFSS_HTP_PERF_PROFILE`（默认 `balanced`）设置 device config
- Unix socket 新增命令 `perf <profile>`，运行中热切 profile（用 QnnHtpPerfInfrastructure 的 deviceSetPowerConfig 或重建 device/session；若重启 session 代价大，可先实现“停止→换档→重启内部 session→恢复 socket 监听”，不退出进程）
- `stats` 返回中加 `perf_profile=<当前档>`
- 默认策略：插帧/超分刚触发用 `balanced`；`EXTREME` 热时切 `power_saver`；空闲 4 帧以上切 `low_power_saver` 并释放 NPU vote

### 1.2 静止/低帧差跳过

- 新增 `flowdiff <in.raw> <out_json>` 或在 `flow` 命令里加可选 `--skip-if-static <threshold>`：先在下采样后比较前后帧平均绝对差，低于阈值直接返回 `ok static 0.000`，不调 `graphExecute`
- 输出 JSON 给上层判断（例如 `/data/.../flow_stat.json`，或 socket 返回一行 `static <mad>`）

### 1.3 零拷贝/Ion（可选，收益大但工程量大）

- 用 `QnnMem` + dma-buf 注册输入输出缓冲，避免每次 `run`/IPC 抄 393KB/1.5MB
- 先保证功能，再优化；如时间不够，至少把 `run` 的读盘/写盘与推理分离（`--in-fd/--out-fd`）

### 1.4 验收

```sh
# 设备侧
sh /data/adb/modules/cfss_universal/backends/qcom_npu/backend.sh status
# 启动后手动发命令（nc 不可用，可用 bash /dev/tcp 或写一个小脚本；或用 qnn_runner 自带 CLI）
qnn_runner perf power_saver
qnn_runner stats          # 应显示 perf_profile=power_saver，SR/Flow 仍可执行
qnn_runner run --repeat 50 --model sr_x2.bin --input tile.raw --output out.raw
```

期望：切换后耗时变化符合预期（power_saver 通常略慢/更省电），不崩溃，停止后无残留。

---

## 2. cfss_offline：多帧时域超分（CFTSR-lite 原型）

目标：用真实连续帧验证“历史帧重投影 + 方差裁剪”能否提升画质/降噪，为后续 GPU shader 版做算法基线。

现状：`cfss_offline.c` 只处理两帧（prev/next），输出插帧中间帧和 SR x2。

要做：

- 支持 `--frames a.raw,b.raw,c.raw`（同一分辨率 256×256×3 float32，至少 2 帧，建议 5 帧），或 `--dir frames_dir`
- 对第 N 帧：
  1. 用 Flow 估计 N-1 → N 运动（128×256）
  2. 用该光流把上一帧的 SR 结果重投影到当前帧时间（warp）
  3. 与当前帧 SR 结果按可信度融合（简单做法：计算两帧局部方差/差异，差异大处降低历史权重，避免鬼影）
  4. 输出 `*_sr_frameN.ppm` 与 `*_tsr_frameN.ppm`（时域版）
- 输出每帧 PSNR（把第 N 帧 256×256 双线性 2× 作参考，或若输入本身是高清下采样则用高清参考；可选 `--ref frameN_hr.raw`）
- 记录耗时：flow / warp / sr / fuse

### 验收

- 同一序列下 tsr 的输出相对 sr 有降噪/更稳的细节，且快速运动不出现明显拖影
- 有 `--ref` 时打印 PSNR 对比；没有时至少输出 PPM 可肉眼比较
- 不破坏原有 `--synth` 两帧模式

---

## 3. CfssCapture.java：系统层镜像采集探针（P2.1）

现状：源码在 `backends/qcom_npu/build/capture/CfssCapture.java` 与 `build_capture.sh`，尚未编译。

要做：

- 用 Android SDK（JDK 17 + build-tools d8 + android-35.jar）执行 `sh build_capture.sh build-arm64`，得到 `cfss_capture.jar`
- 若 Apollo/Android 17 隐藏 API 签名变化导致编译失败，请按 `javap`/SDK 源码修正反射方法名与参数
- 推回设备：`/data/adb/modules/cfss_universal/backends/qcom_npu/cfss_capture.jar`

### 设备验收

```sh
CLASSPATH=/data/adb/modules/cfss_universal/backends/qcom_npu/cfss_capture.jar \
  app_process /system/bin CfssCapture --out /data/local/tmp/cfss_cap --frames 2 --wait-ms 2000
ls -l /data/local/tmp/cfss_cap*.ppm
```

期望：生成 PPM，内容为当前屏幕（或至少非全黑）；打印 `display size`、`saved` 日志。若 SurfaceControl 路径失败，可尝试：
- `DisplayManagerGlobal.createVirtualDisplay`（hidden API）
- `SurfaceControl.createDisplay` + `Transaction.setDisplaySurface/setDisplayProjection/apply` 的新签名
- 备用：`MediaProjection`（需要授权弹窗，仅作兜底验证）

---

## 4. GPU shader 合成骨架（warp/blend + HUD 掩码 + 防振铃锐化）

目标：把当前 CPU 参考实现换成 GLES3/Vulkan compute 或 fragment shader，为 P2.3 实时管线做准备。

### 要做

- 新建 `backends/qcom_npu/build/gpu/cfss_gpu.c`（或 `.cpp`）+ `shaders/`：
  - `warp_blend.frag`：输入 prev/next 纹理 + 128×256 光流纹理（上采样到全屏），双线性采样，0.5 位置混合；带 `max_flow` 钳制
  - `hud_mask.frag`/uniform：矩形掩码数组（从 `hud_masks.json` 解析或直接传 uniform），掩码区域输出原像素并跳过插帧
  - `sr_lite.frag`：Catmull-Rom 4-tap + 方向性斜坡锐化 + 双带限幅防振铃（可参考文章 CFSR 参数：1.35×–2.35×）
- 用 EGL pbuffer + GLES3 跑通离线：读两张 256×256 RGBA raw + flow raw → 输出 warp/blend 的中间帧 raw/PPM
- 与 `cfss_offline` 的 CPU 结果对比（PSNR/差异），确认 GPU 版本一致
- 编译：NDK r27b，链接 `-lEGL -lGLESv3 -llog -lm`

### 验收

```sh
cfss_gpu --prev prev.raw --next next.raw --flow flow.raw --out gpu_mid.ppm
# 与 cfss_offline 的 mid 对比，差异应很小（float 精度范围）
```

---

## 5. 交付与回传

产物统一放回 `backends/qcom_npu/` 对应位置：

```
backends/qcom_npu/qnn_runner              # 覆盖
backends/qcom_npu/cfss_offline            # 覆盖（多帧版）
backends/qcom_npu/cfss_capture.jar        # 新增
backends/qcom_npu/cfss_gpu                # 新增
backends/qcom_npu/README.md               # 更新命令说明
```

设备侧注意（不用改）：
- `backend.sh` 会自动同步 `qnn_runner` 与 runtime 到 `/data/local/tmp/cfss_universal_qnn_runtime`
- 临时 root 重启请用 `cfss.sh reboot`（KernelSU soft-reboot）
- 所有产物推回后执行一次 `sh /data/adb/modules/cfss_universal/tools/doctor.sh` 确认探活
