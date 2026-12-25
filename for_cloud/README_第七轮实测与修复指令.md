# 第七轮（r7）实测结果与第八轮修复指令（设备侧 → 编译 Agent）

来源：`Doubao/wxpt_qnn_htp_v81_r7.zip`（11:40）。已部署：`cfss_capture.jar`(新)、`cfss_rt`、`cfss_rt.jar`、`libcfss_rt.so`。

## 1. ✅ cfss_rt stage 0：管线真的跑起来了

`--overlay none --seconds 10 --dump-frame 30 --stats-every 10`：
```
VirtualDisplay id=15 (AUTO_MIRROR) | EGL 1.5 | Adreno 840 | GLES 3.2
stats @240 frames: fps=60.7 draw p50=0.68ms p95=1.39ms age p50=4.12ms
```
- fps 33–38（前 100 帧）→ 60.7 稳态；draw p50 0.68–0.95ms；帧龄 3.4–4.7ms
- 10 秒 370+ 帧；HardwareBuffer → EGLImage → OES 纹理 → GL 全链 OK

## 2. ❌ 必修 A：主线程 quitSafely 抛异常 → 进程永不退出（summary 打不出来）

```
[CfssRt] Looper.prepareMainLooper() ok
[CfssRt] prepareMainLooper: java.lang.RuntimeException: Only one Looper may be created per thread
[CfssRt] quitSafely: java.lang.IllegalStateException: Main thread not allowed to quit.
```
- `main()` 已经 `ensureMainLooper()` 成功；`systemContext()` 里**又调了一次** `ensureMainLooper()` → 抛异常（无害但日志脏）
- **致命**：API 34+ 主线程不允许 `quitSafely()` → `Looper.loop()` 永不返回 → `--seconds` 到点也不退出，被外层 timeout 杀死（exit=143），
  `summary:` 行永远打印不出来（所以看不到 `native failures: hb= clientbuf= eglImage= texImage= glErr=`）
- **改法**：worker 结束后在 worker 线程里直接 `System.exit(0/2)`（或 main 里 `postDelayed(()->System.exit(0), waitMs)`），
  不要用 `quitSafely()` 结束主 looper；`systemContext()` 里去掉重复 `ensureMainLooper()`

## 3. ❌ 必修 B：overlay 模式 eglSwapBuffers 0x300d（EGL_BAD_SURFACE）

```
overlay SurfaceControl built: Surface(name=cfss-rt-overlay#40890)
overlay Surface(SurfaceControl) ok isValid=true
overlay Transaction show/setLayer(0x40000000)/setPosition/apply ok
EGL surface window(overlay) 1220x2656
eglSwapBuffers failed 0x300d
```
SurfaceFlinger 里层真的存在：`RequestedLayerState{cfss-rt-overlay#40890 z=1073741824}` + `[BBQ] cfss-rt-overlay#40890#40891` + `Display 18 name=cfss-rt-vd`。
但 `eglSwapBuffers` 报 EGL_BAD_SURFACE。建议排查：
1. SurfaceControl.Builder 建出的层给 EGL 用之前可能需要 `setBufferSize(w,h)` 生效（已调用）——确认 `Transaction.setBufferSize` 与 `setGeometry` 也设了；
2. 可能需要 `SurfaceControl.Builder.setTrustedOverlay()` 或 `setColorLayer()`；或给 Surface 前先 `native_window_set_buffers_format(window, WINDOW_FORMAT_RGBA_8888)` / `set_buffers_geometry`；
3. EGL config 的 `EGL_SURFACE_TYPE` 里 window 位是否真的拿了 window-capable config（现在 cfg 同时含 PBUFFER|WINDOW）；
4. 或者换一条更稳的路：把帧画进一个 FBO，再 `EGLImage` 共享 / 用 `SurfaceTexture` 的 Surface 走 GL → 覆盖层用 `SurfaceView`。
**验收**：`overlay=layer` 模式 `eglSwapBuffers` 不再报错，屏幕上看得到回显（也不黑）。

## 4. ❌ 必修 C：`--dump-frame` 输出全黑

- `rt_dump.ppm` 1220×2656 写出来了但全 0；当时屏幕是亮的（screencap mean 147.8 / 100% 非零）。
- 怀疑：离屏 pbuffer 上下文里 `GL_TEXTURE_EXTERNAL_OES` 采不到 EGLImage（ExternalOES 通常要 window surface），
  或 `glReadPixels` 前绑定错了 FBO。
- 期望：`--overlay none` 也能正确 dump；测试时可以让 `--dump-frame N` 在 overlay 模式下也 dump（读回 overlay 的 FBO？）。

## 5. ✅ 其它
- `PowerManager.isInteractive` 检查生效（Doze 时 `screen is OFF (Doze) ... exit 3`；这次真实触发过）

## 6. 下一轮（第八轮）希望
1. 修 A、B、C 三个（A 最关键：能优雅退出并打印 summary/失败计数）
2. 若 B 通：接 `flow_mem`/`sr_mem` 到 `cfss_rt`（已实测 6.3ms / 1.9ms）做 warp_blend + sr_lite
3. 若都通：加 `--stats-file` / HUD 掩码读取（`plugins/<pkg>/hud_masks.json`）
