# r6b 产物设备实测结果（vdisplay 实时镜像打通）

设备：Xiaomi 25098PN5AC / SM8850 / Android 17 / HyperOS 4 / 锁 BL + 临时 KernelSU root
来源：Doubao `wxpt_qnn_htp_v81_r6b.zip`（08:54 版）。与 r6 相比只有 `cfss_capture.jar`（md5 f43a1df5…）与 README 变了。

## 1. 结果总览

| 项 | 结果 |
|---|---|
| `Looper.prepareMainLooper()` + `systemMain()` | **ok**（systemContext ok, android.app.ContextImpl） |
| `DisplayManager.createVirtualDisplay` (AUTO_MIRROR=16) | **ok**，VirtualDisplay id=3..11 建得出来 |
| ImageReader 收帧 | **frames=6 firstFrameAfterMs=62–86 ms** ✅ |
| 帧内容 | **非黑、与 screencap 一致** ✅（见 §2） |
| SurfaceTexture 路径 | `onFrameAvailable count=0`（回调没来）❌ 待查 |
| `reportFramePixels` | 打印 `meanLuma=-1 maxLuma=0 (BLACK)` 是**统计 bug**（见 §3） |

## 2. 镜像内容验证（awake 状态，vd5.ppm vs screencap）

```
0%: screencap=243 vd5=226
8%: 207 / 204 | 16%: 217 / 195 | 25%: 249 / 170
33%: 249 / 230 | 42%: 192 / 247 | 50%: 249 / 240
58%: 249 / 244 | 66%: 240 / 244 | 75%: 231 / 253
83%: 249 / 247 | 92%: 220 / 217
```
两块内容逐带均值大体一致（多数差 ≤30）→ 镜像确实在输出当前屏幕画面。
`vd5.ppm` 大小 9,720,977 B（header 16 + 1220×2656×3），rowStride=5120 / pixelStride=4 写入正常；
`frames=6 firstFrameAfterMs=81` 说明帧是连续到达的（不是单张偶发）。

**注意**：屏幕必须 **Awake**；Doze（息屏）下 `createVirtualDisplay` 仍然成功但 `frames=0`
（第一轮 vdisplay 就是在 Dozing 下跑的，所以看到 0 帧）。建议把这点写进文档：
探针/实时管线在熄屏时应等 `PowerManager.isInteractive` 或直接跳过。

## 3. reportFramePixels 的 bug（导致误报 BLACK）

顺序是：`writePpm(pl.getBuffer(), ...)` 先调用 → 里面 `buf.position(y*rowStride)` + `get(...)` 一直到尾
→ 之后 `reportFramePixels` 再 `buf.remaining()` 只剩几字节 → samples=0 → `meanLuma=-1 maxLuma=0 (BLACK)`。
建议：`reportFramePixels` 里先 `buf.position(0)`/用 `duplicate()`，或先统计再写盘。

## 4. SurfaceTexture 路径

`vdisplay B: onFrameAvailable count=0` —— ImageReader 路径都收得到 6 帧，SurfaceTexture 却 0 次回调。
可能是 `SurfaceTexture(false)`（单缓冲）或 `setDefaultBufferSize` 没设 / listener 在 handler（HandlerThread）上没排空。
建议：`st.setDefaultBufferSize(width,height)`，或改 `new SurfaceTexture(0)` + 显式 listener 线程；实在不行先放弃 B，
因为 ImageReader 路径已经够用（可以拿 `Image.getHardwareBuffer()` 做 GL 纹理）。

## 5. 下一步（实时化）

现在链路：`VirtualDisplay(AUTO_MIRROR) → ImageReader.Surface → Image (RGBA_8888, rowStride=5120)` 已经通。
下一步做最小闭环：
1. 拿 `Image.getHardwareBuffer()` → `EGLImageKHR` → `glEGLImageTargetTexture2DOES` → 采样进现有 warp_blend/sr_lite shader；
2. 覆盖层回显：root 下 `SurfaceControl.createLayer`（或 `WindowManager.addView` TYPE_APPLICATION_OVERLAY + appops）
   → 先 blit 原帧不做处理，确认延迟/触摸穿透/退出清理；
3. 再把 qnn_runner `flow_mem`/`sr_mem` 接进来。

## 6. 其它

- 120Hz 仍锁（`modeId 1, renderFrameRate 120.00001`）
- `screen_off_timeout` 临时改 1800000 以便测试（原来很短，录到一半就 Doze，导致 frames=0），测后建议还原
- 本轮未重测 flow/SR/GPU（与 r6 相同二进制）
