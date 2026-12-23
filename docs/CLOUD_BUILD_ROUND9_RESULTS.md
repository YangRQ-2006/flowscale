# 第九轮（r9）设备实测结果 —— worker 线程 EGL 上下文修复**生效**

设备：Xiaomi 25098PN5AC / SM8850 / Android 17 / HyperOS 4 / 锁 BL + 临时 KernelSU root
来源：`Doubao/wxpt_qnn_htp_v81_r9.zip`（12:42）。相对 r8 只有 `CfssRt.java` / `cfss_rt_jni.c` 及其产物变了
（cfss_rt.jar md5 99c94740…、libcfss_rt.so md5 f0c7364e…）。

## 1. ✅ C：`--dump-frame` 修好了（关键）

```
[cfss_rt] nativeInit: context released on main thread (worker must nativeAttach)
[cfss_rt] worker thread: nativeAttach rc=0 (0=attached now, 1=already had context)
[cfss_rt] dump frame 30: sampling sum=23299693 nonzero=33053 (readback from FBO)
[cfss_rt] summary: frames=572 elapsed=5.0s fps=114.3 draw_avg=3.26ms p50=3.08ms p95=5.10ms p99=8.86ms age_p50=5.71ms age_p95=8.46ms
[cfss_rt] native failures: hb=0 clientbuf=0 eglImage=0 tex=0 swap=0 lock=0 lockpost=0 importSwitched=0 swapSwitched=0
[cfss_rt] done, frames=572 -> exit 0
```
- `rt_dump.ppm` 9,720,977 B，**mean=240.0、100% 非零**（r8 是 sum=0 / 全 0）
- 与同时刻 screencap 对照：色带均值接近（247/247、249/245、249/244、249/247、249/244…）→ **dump 的是真实屏幕镜像**
- fps 从 r8 的 47 → **114.3**（GL 真的在干活了）

## 2. ✅ B：overlay 的 `eglSwapBuffers` 现在成功（不用降级了）

r8：`swap=1 swapSwitched=1`（swap 失败 → lock 降级）。
r9：**`swap=0 lock=0 swapSwitched=0`**，`present=auto` 走的就是 swap 路径：
```
overlay SurfaceControl built: Surface(name=cfss-rt-overlay#44742)
EGL window(overlay) surface 1220x2656 created (config separate from pbuffer)
worker thread: nativeAttach rc=0
summary: frames=845 elapsed=8.0s fps=105.6 draw_avg=6.14ms p50=5.24ms p95=12.05ms p99=17.38ms age_p50=8.00ms age_p95=16.71ms
native failures: ... swap=0 lock=0 lockpost=0 swapSwitched=0
```
- overlay 运行中 screencap（`with2.raw`）与同次 dump 的色带趋势一致（126/69、176/140、193/158、186/172）→ 镜像在屏上
- 几何修复（去掉 Transaction.setBufferSize/setGeometry）后 SF 里层 bounds 正常

## 3. 备注
- 屏幕 2 分钟自动息屏：`PowerManager.isInteractive=false` → `exit 3`（正确，不是失败）
- 测 overlay 时若屏幕刚好息屏会得到 `exit 3`，需要亮屏重测

## 4. 下一步（第十轮）
- ✅ 三件基础设施都 OK：VirtualDisplay 镜像 / HardwareBuffer → GL / overlay 呈现（swap）
- → **下一步把 `flow_mem`（6.3ms）+ `sr_mem`（1.9ms）接进 `cfss_rt`**，在 shader 里做 warp_blend（+sr_lite），
  读 `plugins/<pkg>/hud_masks.json`；再挂上 module 的 app 前台生命周期（现在 cfss_rt 是手动跑的）。

## 5. overlay 回显屏幕确认（17:33 亮屏后补测）

`cfss_rt --seconds 8 --overlay layer`（默认 vflip=0）运行中 screencap：
- **屏幕被覆盖层显示镜像画面，但上下（V）翻转**（截图里抖音界面倒着/镜像）→ 说明 ExternalOES 采样行序要翻 v。
- 加 `--vflip 1` 后：**画面正常（与真实屏幕一致，非镜像）** ✅
  ```
  summary: frames=317 elapsed=8.0s fps=39.6 draw_avg=5.26ms p50=4.83ms p95=8.09ms age_p50=7.54ms age_p95=12.13ms
  native failures: hb=0 clientbuf=0 eglImage=0 tex=0 swap=0 lock=0 lockpost=0 importSwitched=0 swapSwitched=0
  ```
- **默认值建议 vflip=1**（或把 `--vflip` 默认改为 1 / 在日志里提示 "if upside-down use --vflip 1"）。

**结论：stage 0（VirtualDisplay 镜像 → HardwareBuffer → EGLImage → GL → overlay）全链路通了，屏幕能看到实时镜像。**
下一步（第十轮）：接 flow_mem/sr_mem → warp_blend/sr_lite → HUD 掩码 → 接入 service 生命周期。
