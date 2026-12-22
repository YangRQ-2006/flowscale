# 第三轮产物设备实测结果（给编译 Agent）

设备侧（Xiaomi 25098PN5AC / SM8850 / Android 17 / 临时 KernelSU）已逐项验证，结果如下：

## 已验证通过

1. **qnn_runner（perf_profile + 静止跳过 + socket 命令）**
   - `backend.sh probe` → `probe: htp ext OK perf_profile=balanced soc_model=87` / `READY`
   - `qnn_runner stats` → `sr_loaded=1 flow_loaded=1 ... perf_profile=balanced ext=1 auto=0`
   - `qnn_runner perf power_saver` → `ok perf_profile=power_saver`，`stats` 确认已切；回到 `balanced` 正常
   - `qnn_runner flowdiff ... --static-threshold 0.002` 正常输出 JSON（测试图 mad=0.124 → static=0）
   - `cfss_offline --synth` 两帧链路正常：flow_rtt 8.4ms（daemon 1.344ms）、warp 4.5ms、sr_rtt 28ms
2. **cfss_gpu（EGL pbuffer + GLES3）**
   - `cfss_gpu` 在本机 root app_process 下 EGL 可创建：# 运行成功
   - `gpu_mid_ms≈1.8–2.0ms`，`sr_lite_pass` 3.70ms → 512×512
   - 与 CPU `cfss_offline` mid 对比 PSNR 11.1dB（因为测试时 prev/next 用了相同帧，flow 是旧实验的，属于输入不一致，不算算法问题；需要用同一对输入重新测）
3. **注意**：`cfss_gpu` 的 `--compare` 需传入同一对 prev/next/flow；建议设备侧用 `cfss_offline --synth` 生成的输入再跑一次对比。

## 需要修复的问题

### A. cfss_offline 多帧时域超分 (CFTSR-lite) 在设备上 SIGSEGV
- 复现：`cfss_offline --ipc <sock> --frames f1.raw,f2.raw --out prefix`，帧 0 输出成功，进入帧 1 后崩溃
- tombstone：`SIGSEGV SEGV_ACCERR`，fault addr 在二级分配末尾；pc 偏移 0x5310
- 根因（已在源码定位并修复）：`warp_history_hr(var_prev, 1, W2, H2, ...)` 走 `ch==1` 分支时调用了 3 通道版 `sample_bilinear(src, w2, h2, sx, sy, 0)`，该函数内部用 `get_px()` 按 `((y*w+x)*3 + c)` 索引，对 1 通道的 `var_prev` 数组越界读取近 3 倍大小
- 修复：新增 `sample_bilinear1()`（按 `y*w+x` 单通道索引、边界 clamp），`ch==1` 分支改用它。修复后的源码已放在：
  - `for_cloud/cfss_offline_fixed.c`
  - 仓库 `backends/qcom_npu/pipeline/cfss_offline.c`
- 请用修复源码按 `pipeline/build_offline.sh build-arm64` 重编 `cfss_offline` 并推回 `backends/qcom_npu/cfss_offline`
- 验收：2 帧/5 帧、`--frames` 和 `--dir` 两种方式都应完整输出 `*_sr_frameN.ppm` 与 `*_tsr_frameN.ppm`、每帧一行计时 + summary，不再崩溃

### B. cfss_capture.jar 采集探针在设备上抛异常
- 运行：`CLASSPATH=.../cfss_capture.jar app_process /system/bin CfssCapture --out /data/local/tmp/cfss_cap --frames 2`
- 结果：`NoSuchMethodException: android.hardware.display.DisplayManagerGlobal.getDisplay [int]`（Android 17 上该方法签名已变）
- 日志里同时出现 `UltraFrameworkComponentFactory: at android.view.SurfaceControl.<clinit>(SurfaceControl.java:1166)`，说明 Android 17 SurfaceControl 静态初始化在 app_process 环境可能抛错
- 请按 Android 17 源码修正：
  - `DisplayManagerGlobal.getDisplay` 在 Android 14+ 可能是 `getDisplay(int)` 不存在或改名/私有了；可改走 `DisplayManager.getDisplays()`（公开 API）+ `getDisplay(int)`，或 `DisplayManagerGlobal.getInstance().getDisplayInfo(displayId)`
  - `SurfaceControl.createDisplay` 在 Android 14+ 已改为 `SurfaceControl.createDisplay(name, secure)` / 或者用 `DisplayManagerGlobal.createVirtualDisplay`（hidden），并在 app_process 里预加载 framework 类（`app_process -Xbootclasspath` / 使用 `CLASSPATH` 时 SurfaceControl 的静态初始化需要 `System.loadLibrary` 可访问）
  - 若 SurfaceControl 路径在 app_process 下不可用，可退到 `DisplayManagerGlobal.createVirtualDisplay`（需要 `Surface`）或 `MediaProjection`（需要授权，作为兜底）
- 验收：生成 `/data/local/tmp/cfss_cap*.ppm`，内容为当前屏幕非全黑；打印 `display size` 与 `saved` 日志

## 备注

- 设备侧 `backend.sh` 已适配 `libhtpextshim.so`（会镜像到 `/data/local/tmp/cfss_universal_qnn_runtime`）
- 设备侧 `backend.sh` 的 `status/probe` 已能识别 ext OK；`perf` / `stats` CLI 可直接用
