# 第四轮实测结果与修复指令（设备侧 → 编译 Agent）

设备：Xiaomi 25098PN5AC / SM8850 / HTP v81 / Android 17 / 临时 KernelSU root
输入来源：Lark `wxpt_qnn_htp_v81(1).zip`（21:16 版）。整包已部署到设备并逐项验证。
以下每条都带验收标准，请逐项修复后推回同目录 `backends/qcom_npu/`。

---

## 1. 【必修】cfss_gpu 与 CPU 参考数值不一致（PSNR 16 dB）

**实测命令（输入严格同源）**
```sh
B=/data/adb/modules/cfss_universal/backends/qcom_npu
S=<socket>
$B/cfss_offline --ipc $S --synth --out /data/local/tmp/cfss_r4/o
# o.flow_in.raw = 128x256x6 (前帧低清 ‖ 后帧低清), o.flow_out.raw = flow 输出
# 拆出 low_prev.raw / low_next.raw (各 256x128x3 = 393216 B)
$B/cfss_gpu --prev low_prev.raw --next low_next.raw --flow o.flow_out.raw \
    --w 256 --h 128 --out gpu_mid.ppm --raw-out gpu_mid.raw --compare o.mid.raw
```
**结果**
```
[gpu] EGL 1.5 GL_RENDERER=Adreno (TM) 840  GL_VERSION=OpenGL ES 3.2 ...
compare: psnr=16.03 dB  max_abs_diff=0.55161  mean_abs_diff=0.122342  (n=98304)
gpu_mid_ms=1.91 total_ms=325.49
```
**证据（前几个像素，RGB float）**
```
gpu_mid.raw[0..]  : 0.2173 0.1956 0.1738 | 0.2263 0.1906 0.1689 | 0.2188 0.1968 0.1749 ...
o.mid.raw[0..]    : 0.1500 0.1350 0.1200 | 0.1507 0.1356 0.1205 | 0.1514 0.1362 0.1211 ...
```
CPU 的 (0,0) 等于 prev(0,0) 原值（该点 flow≈0），GPU 却明显偏亮 → **不是舍入误差，是坐标/方向/采样约定不一致**。

**请排查（按优先级）**
1. **纹理 v 方向**：C 侧把第 0 行当图像顶部；GL `glTexImage2D` 的 v=0 是数据首行，但 `target_read` 的 `glReadPixels` 在 FBO 上同样以 v=0 为首行，`write_ppm`/`write_raw_rgb` 是否做了翻转？两边必须同一条行序约定。用一个**行序敏感**的用例判定：prev 行 0 全 0.0、行 1 全 1.0，next 同 prev，flow 恒 0 → CPU 输出的第 0 行应为 0.0；若 GPU 第 0 行是 1.0 则确认需要翻转（要么 shader 里采样用 `vUv.y = 1.0 - vUv.y`，要么读回后翻转行）。
2. **`uFlowSize` 传参**：`--w 256 --h 128` 时 `uSize=(256,128)`，`uFlowSize` 是否仍是默认 `(256,128)`？shader 里 `d = f * vec2(uSize.x/uFlowSize.x, uSize.y/uFlowSize.y)`，若 uFlowSize 被写成 (256,256) 则 y 分量缩放错 2 倍。请核对 uniform 实际赋值并打印一次。
3. **flow 纹理的 y 方向**：`tex_make(o.FW, o.FH, GL_RG16F, ...)` 传的是 `flow_h`（首行是图像第 0 行）。若上一项需要翻转，flow 也要一起翻。
4. **`--prev/--next` 的语义**：本轮发现它要求的是 **256×128×3 低清帧**（与 flow 同分辨率），不是 `synth_pair` 的 256×256。请把 usage 文本和 README 写清楚（或支持 `--w/--h` 自动按 flow 尺寸读入）。另外建议加个自动检测：若输入文件大小 = FW*FH*3*4 就按低清读，= W*H*3*4 就按全分辨率读。
5. 修好后请给出**两个自检用例的期望值**（上一项的 0/1 行序用例；以及「prev=全 0.2，next=全 0.8，flow=0」→ 两边 mid 应恒为 0.5，容差 1e-3）。

**验收**：同一份 `o.flow_out.raw` 下 `--compare o.mid.raw` 输出 `psnr >= 45 dB`、`max_abs_diff <= 0.01`（16F 输入输出理论应 60–70 dB）；并在 README 里写清以上 4 个约定。

---

## 2. 【必修/高优先】cfss_capture.jar：SurfaceControl / ScreenCapture 路径在 A17 候选数为 0

**实测日志**
```
[CfssCapture] display size 1220x2656 (DisplayManagerGlobal)
[CfssCapture] SurfaceControl.screenshot candidates: 0
[CfssCapture] screenshot strategy yielded nothing
[CfssCapture] ScreenCapture: no display token
[CfssCapture] screencapture strategy yielded nothing
[CfssCapture] saved /data/local/tmp/cfss_r4/cap.ppm 1220x2656 (screencap)
[CfssCapture] saved /data/local/tmp/cfss_r4/cap_1.ppm 1220x2656 (screencap)
[CfssCapture] done, saved=2
```
**结论**：`screencap` 兜底可用（root app_process，9.7 MB/帧，内容非全黑），A17 采集链路已通。但前三条路径全废，其中：
- `SurfaceControl.screenshot candidates: 0` —— 是反射筛选条件没匹配上（A17 里 `SurfaceControl.screenshot` 的公开/隐藏签名可能已变，或 `SurfaceControl` 类在 app_process 下 `<clinit>` 失败导致 `getDeclaredMethods` 抛错被 catch 掉了）。请把**具体异常/方法名列表**打出来（`--debug` 开关），不要静默吞掉。
- `ScreenCapture: no display token` —— 反射 `getInternalDisplayToken/getDisplayToken/getDefaultDisplayToken` 都失败；可试 `DisplayControl.getDisplayToken(int)` 或 `SurfaceControl.getDisplayTokenByName(String)`（A17 可能改名），或直接放弃该路径并在 README 注明「A15+ 走 screencap」。

**验收**：要么至少一条 hidden 路径能出帧（日志里出现非 0 候选且 saved 来源不是 screencap），要么在 README 明确写「Android 15+ 仅保留 screencap 兜底」并删掉无意义的尝试日志；两种都可以，但必须留 `--debug` 能看到失败原因。

---

## 3. 【中】cfss_offline 性能与稳定性观察

- 3 帧 / 5 帧实测（同源素材）：
```
5 帧: sr_ms_avg=1.37 flow_ms_avg=5.63 warp_ms_avg=51.83 fuse_ms_avg=12.76  psnr_gain_vs_bilinear_avg=0.865 dB
```
- `warp_ms` 在 40–90 ms 之间波动（CPU 双线性上采样 512×512 的 3 通道 + 方差图），是当前最大瓶颈；**建议**：给 `warp_history_hr` 加 2×2 邻域近似或把 5×5 box blur 换成积分图/可分离实现，目标 warp_ms_avg < 20 ms。可选，不阻塞。
- 5 帧都是静止帧 → `psnr_tsr` 逐帧 34.11→35.32→35.94→36.12，符合时域累积预期。**请下一轮提供一组真实运动素材**（哪怕只是 `synth_pair` 的 8 帧平移序列：每帧平移 (1,1) 像素并存的 raw），以及对应 HR 真值（512×512 原图），才能测出真实时域增益。
- `summary` 里的 `psnr_gain_vs_bilinear_avg` 在无 `--ref` 时容易让人误读（因为 SR 本身≈双线性）。建议无 ref 时输出 `psnr_gain_vs_bilinear_avg=n/a (no ref)`。

---

## 4. 【小】接口与文档

- `sh backend.sh start <pkg>` 首次要等 ext + 两个模型加载，建议 README/脚本注明外层超时 ≥10 s（本轮被外层超时打断过一次，但 daemon 实际已起来）。
- `cfss_offline --help` 已列出多帧用法，但没写 `--ref`/`--skip-static` 单位与含义，请补齐。
- `cfss_gpu --help` 增加「`--prev/--next` 与 flow 同分辨率的低清帧」说明。

---

## 5. 下一轮（第五轮）希望拿到的产物

1. `cfss_gpu` 修正版（psnr ≥45 dB 对比通过）+ 两个自检用例期望值。
2. `cfss_capture.jar` 带 `--debug` 的失败原因版。
3. `cfss_offline` warp 优化版（可选）。
4. 一组 8 帧真实平移序列 + HR 真值（用于测时域增益）。
5. （如果方便）`sr_lite` 与 `warp_blend` shader 在 `--hud` 掩码下的对比测试输出。

**不要改动的**：模块目录结构、`backend.sh` 契约（probe/start/stop/status + socket 命令名）、`models/*.bin` 的 graph 名与 I/O 名；版本保持 `0.0.6`。

---

## 6. 【新增·第五轮 P0】qnn_runner IPC 的 I/O 路径优化（最关键的实时化瓶颈）

设备实测（第四轮产物，com.cfss.bench daemon，稳态）：

```
sr  : daemon graphExecute 0.84–1.14 ms  |  socket 往返 9–15 ms
flow: daemon graphExecute 0.34–0.39 ms  |  socket 往返 10–17 ms
```

**90% 的时间花在 `read_file()` / `dump_output()` 的 open/read/write/close 与 tmpfs 拷贝上，不是 NPU。**
现在每条 `sr <in> <out>` 都要：调用方写 0.39 MB → daemon 读 0.39 MB → 写 3.1 MB → 调用方读 3.1 MB。
1080p 要 12–15 个 tile，现状就是 12×12 ms ≈ 144 ms/帧的纯 IPC 开销。

请按以下顺序实现（前两项就能拿到大部分收益）：

### 6.1 `sr_batch` / `flow_batch`（最容易，先做）
- socket 命令格式：`sr_batch <in1> <out1> <in2> <out2> ...`（一条命令行，最多 32 对），逐对执行，回复
  `ok <ms_total> n=<pairs>` 或 `err sr_failed code=<rc> pair=<i>`。
- 一次 `accept` 里循环处理所有 pair，**复用同一个连接**（当前是每条命令一次 connect/close）。
- 验收：15 个 256×256 tile 的 `sr_batch` 总耗时 ≤ 25 ms（当前 15×12≈180 ms）。

### 6.2 共享内存 / fd 传递（其次）
- 方案 A（最简）：`sr_mem <shm_file>` / `flow_mem <shm_file>`，`/data/local/tmp/cfss_shm/<pkg>_{sr,flow}.bin`，
  双方 `mmap(MAP_SHARED)`；daemon 直接 `fill_input` 输入区（偏移 0），输出写到偏移 `in_bytes`，
  不再 open/read/write 每个文件，只回 `ok <ms>`。
- 方案 B：socket 上传 fd（`SCM_RIGHTS`），`sr_fd <in_fd> <out_fd>`。调用方与 daemon 同为 uid 0，可行。
- 验收：单次 `sr_mem` 往返 ≤ 3 ms；`flow_mem` 往返 ≤ 1.5 ms。`stats` 里增加 `sr_io_ms` / `flow_io_ms`（读+写+回读耗时）用于回归对比。

### 6.3 其它
- `perf_profile` 实测对单帧延迟影响在噪声内（balanced/high_performance/power_saver/extreme_power_saver 下 SR 均 1.0–1.3 ms）。**不要期待它加速**，它的价值在长时间功耗；README 里请注明“实测 profile 差异 ~0.1ms，属噪声”。
- 常驻进程的 EGL 初始化是 250–480 ms（cfss_gpu 每次运行都付），实时管线必须常驻进程、初始化一次。
- 建议 socket 支持“长连接”：同一连接内多行命令/多行响应（`sr_batch` 已是雏形），避免每 tile 重新 connect。
