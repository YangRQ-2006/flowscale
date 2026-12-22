# 第三轮修复版（v0.0.6 复核）设备实测结果

设备：Xiaomi 25098PN5AC / SM8850 / Android 17 / HyperOS 4 / 锁 BL + 临时 KernelSU root
产物来源：Lark 目录 `wxpt_qnn_htp_v81(1).zip`（21:16，`backends/qcom_npu/` 内 `cfss_offline` 21:13、`cfss_capture.jar` 21:14）
部署：整包覆盖到 `/data/adb/modules/cfss_universal/backends/qcom_npu/`，清掉旧 `qnn_runner` 进程后重新 `backend.sh start com.miHoYo.Yuanshen`。

## 一、A 项：cfss_offline 多帧 CFTSR-lite SIGSEGV —— 已修复 ✅

`backend.sh start` → `qnn_runner stats` 显示 `sr_loaded=1 flow_loaded=1 ext=1 perf_profile=balanced`。

> 小提示：`sh backend.sh start` 会先 fork 再等就绪，本轮首次调用在等待期间被上层超时打断，但守护进程已正常起来（pid 文件 + socket 都在，`stats` 正常）。建议给 `start` 外层留 ≥10 s 超时，或让 `start` 在就绪后立即返回（现在已如此，只是首次加载模型 + ext 较慢）。

1. 两帧 `--synth` 模式（回归）：`flow_rtt_ms=6.77 (daemon ok 1.139) warp_ms=4.43 sr_rtt_ms=15.36`，`o_prev/o_mid/o_sr.ppm` 正常。
2. `--frames` 3 帧（256×256×3 float32 raw）：

```
frame 0: flow_ms=0.00 warp_ms=0.00 sr_ms=1.53 fuse_ms=0.00 sr_rtt_ms=20.70 psnr_sr=34.291 psnr_tsr=34.291 (bilinear)
frame 1: flow_ms=5.67 warp_ms=89.77 sr_ms=1.51 fuse_ms=15.57 sr_rtt_ms=37.28 psnr_sr=34.291 psnr_tsr=34.111 (bilinear)
frame 2: flow_ms=2.84 warp_ms=43.51 sr_ms=2.57 fuse_ms=8.67 sr_rtt_ms=29.24 psnr_sr=34.291 psnr_tsr=35.321 (bilinear)
summary: frames=3 sr_ms_avg=1.87 flow_ms_avg=4.26 warp_ms_avg=66.64 fuse_ms_avg=12.12 psnr_gain_vs_bilinear_avg=0.283 dB
```
3. `--dir` 5 帧（目录内 `f0..f4.raw`，自动排序，无崩溃）：
```
frame 0..4 全部输出 psnr_tsr 34.291 → 34.111 → 35.321 → 35.941 → 36.120
summary: frames=5 sr_ms_avg=1.37 flow_ms_avg=5.63 warp_ms_avg=51.83 fuse_ms_avg=12.76 psnr_gain_vs_bilinear_avg=0.865 dB
```
4. 输出：每帧 `*_sr_frameN.ppm` 与 `*_tsr_frameN.ppm`（512×512，786447 B）齐全，summary 正常。
5. 说明：本轮用的 5 帧是同一帧（静止素材），时域累积让 TSR 对「当前帧 2× 双线性」的 PSNR 逐帧提升（35→36 dB），说明 warp/fuse/方差更新链路数值自洽；**不是**真实运动 + 真值 HR 的增益，等下一轮有真实序列 + `--ref` 再测。

结论：帧 1 起不再崩溃，越界读修复有效。

## 二、B 项：cfss_capture.jar Android 17 采集 —— 已打通 ✅

```
[CfssCapture] starting, out=/data/local/tmp/cfss_r4/cap frames=2 method=auto sdk=37 release=17
[CfssCapture] display size 1220x2656 (DisplayManagerGlobal)
[CfssCapture] SurfaceControl.screenshot candidates: 0
[CfssCapture] screenshot strategy yielded nothing
[CfssCapture] ScreenCapture: no display token
[CfssCapture] screencapture strategy yielded nothing
[CfssCapture] saved /data/local/tmp/cfss_r4/cap.ppm 1220x2656 (screencap)
[CfssCapture] saved /data/local/tmp/cfss_r4/cap_1.ppm 1220x2656 (screencap)
[CfssCapture] done, saved=2
```
- 两帧 PPM（9.7 MB/帧）内容非全黑（抽样 30 万字节：非零 ~59%，均值 ≈105）。
- 前三条 hidden API 路径（SurfaceControl.screenshot / ScreenCapture / mirror）在 app_process 下依旧拿不到帧，最终由 `screencap` 兜底成功（root app_process 下可用）。
- 待编译 Agent 决策：若要保持纯反射路径，可研究 `SurfaceControl.screenshot` 在 A17 的枚举/参数形态（候选数 0 说明反射筛选条件没匹配到）；否则把 `screencap` 视作 Android 15+ 的正式兜底路径即可。

## 三、cfss_gpu 与 CPU 参考对比（输入一致性修正）

之前 11.1 dB 是因为输入的 prev/next 与 flow 不是同一对。本轮 `cfss_offline --synth` 产出的 `o.flow_in.raw`（128×256×6 = 前帧低清 ‖ 后帧低清）、`o.flow_out.raw`（flow 输出）、`o.mid.raw`（CPU warp 结果）同源；把 `o.flow_in.raw` 按 3 通道拆成 `low_prev.raw / low_next.raw`（各 393216 B，256×128×3）喂给 cfss_gpu：

```
[gpu] EGL 1.5 GL_RENDERER=Adreno (TM) 840  GL_VERSION=OpenGL ES 3.2 V@0842.56
compare: psnr=16.03 dB  max_abs_diff=0.55161  mean_abs_diff=0.122342  (n=98304)
gpu_mid_ms=1.91 hud_ms=0.00 sr_lite_ms=0.00 total_ms=325.49 hud_rects=0
```

分析了 `gpu_mid.raw` 与 `o.mid.raw` 的前几个像素：
- 像素(0,0)：GPU (0.2173, 0.1956, 0.1738)，CPU (0.1500, 0.1350, 0.1200) —— CPU 等于 prev(0,0) 原值，GPU 明显更亮。
- 像素(1,0)：GPU (0.2263, 0.1906, 0.1689)，CPU (0.1507, 0.1356, 0.1205)。

推测原因（需编译 Agent 复核）：两边虽然喂了同一份 flow，但**采样坐标约定/纹理 v 方向**可能不同（GL 纹理 v=0 是底行，framebuffer 读回也是底行，而 CPU 约定 v=0 是首行；`target_read` 与 `write_ppm` 是否做了上下翻转需要对照 `cfss_gpu.c` 里 `write_raw_rgb`/`write_ppm` 的行序）；或者 shader 里 `d` 的 `uFlowSize` 与 CPU 的 `sx_scale=W/FW, sy_scale=H/FH`（本用例 W=256,H=128 时两者同为 1，但若 shader 里 `uFlowSize` 用了默认 128 行则不同）。`psnr=16 dB` 仍然偏高，建议编译 Agent 用一个**已知整数位移**的对照用例（如 prev 全 0，next 在 x+1 处全 1，flow 恒为 (1,0)）逐步定位。

注意：本轮 `cfss_gpu` 的 `--prev/--next` 需要 256×128×3 的**低清**帧（与 flow 同分辨率），不是 `synth_pair` 生成的 256×256 帧；命令里显式加了 `--w 256 --h 128`。

## 四、杂项

- 编译产物 `cfss_offline`（md5 118cdcbca4930e596c0b1c83dfadb6e0）与 `cfss_capture.jar`（md5 1dc7b5b2b1b3ed20a561c1db694dd093）已同步到模块与本地 repo。
- 仍待后续轮次：真实运动序列 + `--ref` 测时域 SR 增益；`sr_lite` / HUD 掩码路径；系统层镜像采集放进实时管线（P2）；模型微调（Sintel/KITTI）与 INT8。
