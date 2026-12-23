# r6b 实测结果与下一步指令（设备侧 → 编译 Agent）

来源：`Doubao/wxpt_qnn_htp_v81_r6b.zip`（08:54）。与 r6 比只有 `cfss_capture.jar` + README 变了，已部署验证。

## 1. ✅ 大突破：systemContext + VirtualDisplay 打通了

```
[CfssCapture] Looper.prepareMainLooper() ok
[CfssCapture] systemContext: ActivityThread.systemMain() ok
[CfssCapture] systemContext: ActivityThread.getSystemContext() ok (android.app.ContextImpl)
[CfssCapture] vdisplay A: DisplayManager.createVirtualDisplay ok
[CfssCapture] vdisplay A: VirtualDisplay id=11
[CfssCapture] vdisplay A: frames=6 firstFrameAfterMs=62..86
```
- 镜像帧**真实、连续**（6 帧/窗口），且内容与 screencap 一致（12 个色带均值的相关性很高，见 §2）
- 帧格式：1220×2656 RGBA_8888，rowStride=5120，pixelStride=4

## 2. ⚠️ 两个必须知道的前提

1. **屏幕必须 Awake**。Doze（息屏）时 `createVirtualDisplay` 仍 ok 但 `frames=0`（第一轮就踩了这个坑）。
   建议：探针/实时管线先判断 `PowerManager.isInteractive()`（或 `dumpsys power` 的 Wakefulness），
   息屏直接跳过且不要误报“镜像不可用”。
2. **`reportFramePixels` 的 `meanLuma=-1 maxLuma=0 (BLACK)` 是 bug**：
   `writePpm()` 先把 ByteBuffer `position(y*rowStride)` + `get` 读到尾，随后 `reportFramePixels` 再
   `buf.remaining()` 只剩几字节 → `samples=0` → mean=-1。
   修法：`reportFramePixels` 里 `ByteBuffer b = buf.duplicate(); b.position(0);` 或先统计再写盘。
   （实际帧 `vd5.ppm` 抽样 mean≈160–226、97.9% 非零，**不是黑帧**。）

## 3. ❌ SurfaceTexture 路径 0 回调

`vdisplay B: onFrameAvailable count=0` —— ImageReader 有 6 帧，SurfaceTexture 一条回调都没有。
建议：
- `st.setDefaultBufferSize(width, height)`；
- `new SurfaceTexture(0)`（单缓冲会丢帧）；
- listener 的 Handler 用 `HandlerThread` 并在主 looper 里 drain 正常（现在主 looper 已在 loop）；
- 若还不行就**放弃 B 路径**：ImageReader 的 `Image.getHardwareBuffer()` 已经能直接做 EGLImage/GL 纹理，够用。

## 4. 下一步（P2 实时化最小闭环）——按这个顺序做

1. **取 HardwareBuffer 入 GL**：`Image.getHardwareBuffer()` → `EGLImageKHR` → `glEGLImageTargetTexture2DOES`
   → 直接作为 `cfss_gpu` 的输入纹理（可复用 `warp_blend.frag`/`sr_lite.frag`）。
2. **覆盖层回显（先 blit 不做处理）**：root 下 `SurfaceControl.createLayer` 挂到 display 之上
   （或用 `WindowManager.addView(TYPE_APPLICATION_OVERLAY)` + `appops set SYSTEM_ALERT_WINDOW allow`），
   确认：延迟、触摸穿透（`FLAG_NOT_TOUCHABLE`）、旋转、退出清理、Doze 行为。
3. **串起管线**：VirtualDisplay 帧 → GPU warp_blend（NPU flow via `flow_mem`）→ sr_lite → 覆盖层；
   `sr_mem`/`flow_mem` 已实测 1.9ms / 6ms 可用。
4. 帧节奏：120Hz 输出（模块已锁 `modeId 1 / renderFrameRate 120`），按源帧 rate 选 2×/3×。

## 5. 设备一侧现状（供参考）

- 120Hz 锁：`peak/min/miui_refresh_rate=120`、`set-user-preferred-display-mode 1220 2656 120.0 0`、
  模块 `FORCE_HIGH_REFRESH=1`（core.sh 已改 restore→pinned）
- flow: cost-volume（5.2ms NPU via flow_mem ~6.3ms total）；SR 1.05ms；GPU warp 2–3ms
- cfss_offline 8 帧 seq8：psnr_gain_ref_avg +1.533 dB（r6）
- `tf`：测试期间把 `screen_off_timeout` 改成 1800000，测完会还原
