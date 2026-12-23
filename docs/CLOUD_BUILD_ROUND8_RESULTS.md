# 第八轮（r8）设备实测结果

设备：Xiaomi 25098PN5AC / SM8850 / Android 17 / HyperOS 4 / 锁 BL + 临时 KernelSU root
来源：`Doubao/wxpt_qnn_htp_v81_r8.zip`（12:23）。相对 r7 只有 `CfssRt.java` / `cfss_rt_jni.c` 及其产物
（cfss_rt.jar md5 c9bf32ce…、libcfss_rt.so md5 6051f124…，与 README 一致）。

## 1. ✅ A：退出 / summary 修好了

```
[cfss_rt] nativeInit ok: 1220x2656 flip=0 import=0 present=0 haveWin=0 useWin=0 dumpFrame=30
[cfss_rt] entering main Looper.loop() (finisher thread will print the summary and System.exit)
[cfss_rt] summary: frames=235 elapsed=5.0s fps=47.0 draw_avg=1.34ms p50=0.85ms p95=3.34ms p99=7.33ms age_p50=6.97ms age_p95=14.22ms
[cfss_rt] native failures: hb=0 clientbuf=0 eglImage=0 tex=0 swap=0 lock=0 lockpost=0 importSwitched=0 swapSwitched=0
[cfss_rt] done, frames=235 -> exit 0
```
- 不再出现 `Only one Looper may be created per thread`、`quitSafely IllegalStateException`
- `--stats-file` 正常写（rt_stats.txt）
- `--import cpu`：fps 62.5、draw p50 0.12ms（比 EGL 路径快，因为没有任何 GL 工作）
- Doze 时 `PowerManager.isInteractive = false` → `exit 3` 正确

## 2. ✅ B：overlay 的降级链生效

```
overlay SurfaceControl built: Surface(name=cfss-rt-overlay#43599)
Transaction.setBufferSize ok / Transaction.setGeometry ok
overlay Transaction show/setLayer(0x40000000)/setPosition/apply ok
EGL window(overlay) surface 1220x2656 created (config separate from pbuffer)
eglSwapBuffers failed 0x300d (frame 0)
present: eglSwapBuffers failed -> switching to ANativeWindow_lock/unlockAndPost
summary: frames=194 elapsed=6.0s fps=32.3 draw_avg=4.44ms p50=4.34ms ...
native failures: hb=0 clientbuf=0 eglImage=0 tex=0 swap=1 lock=0 lockpost=0 importSwitched=0 swapSwitched=1
```
- swap 失败自动切 lock，lock/lockpost 都成功（=0 失败），跑到 exit 0
- SurfaceFlinger 里层确实存在：`cfss-rt-overlay#43710 z=1073741824`，`visible reason= buffer=... frame=90 contentDirty`，
  `bounds={0,0,2656,1220}`（**注意是横屏尺寸，屏幕 rotation 0 应 1220x2656**）
- 但**屏幕上看不到镜像内容**：overlay 运行中 screencap 的 `with.raw` 与 base.raw 统计几乎相同（mean 132.5 vs 127.5，nz 都 86.5%），
  没有黑块/镜像块 → 覆盖层上没画出东西（见 §3 根因）。

## 3. ❌ 仍存在的根因：GL 上下文不在 worker 线程

r8 代码仍是在 **主线程** 调 `nativeInit()`（里面 `eglMakeCurrent(pbuffer)`），而 `nativeFrame()` 在 **worker 线程** 里被调用。
EGL/GL 上下文是线程私有的 → worker 线程没有 current context：
- 所有 GL 调用是空转（`glGetError` 也返回 0），这就是 `--dump-frame` 全 0（`sampling sum=0 nonzero=0`）、
  `--import cpu` 也全 0、overlay lock 写入的像素也是空的根本原因；
- 也解释了 draw_avg 低到 0.12–0.85ms（没真正做 GPU 工作）。
- 这同时是 r7 里 `eglSwapBuffers 0x300d` 的可能原因（swap 也在 worker 线程）。

**修法（r9）**：
1. 在 worker 线程开头 `eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx)`（`--overlay none` 用 pbuffer，`overlay layer` 用 window 或 pbuffer）；
   或者把 `nativeInit` + `nativeFrame` + `nativeClose` 全放到同一个线程（把 init 从 main 挪进 worker）；
2. 在 `nativeFrame` 入口加自检：`if (eglGetCurrentContext()==EGL_NO_CONTEXT) LOGI("no current context in this thread")`，
   以及 `glGetError()==GL_INVALID_OPERATION` 时打印；
3. 修 `setGeometry`/`setBufferSize` 的尺寸顺序（SF 显示 bounds 2656x1220 而屏幕 1220x2656），确认 Rect 是 (0,0,w,h) 不是 (0,0,h,w)；
   或干脆不设 setGeometry 只设 setBufferSize；
4. 建议验证顺序：先 `--overlay none --dump-frame 30`（看 sampling sum>0），再 `--overlay layer` 看 screencap 里是否出现镜像。

## 4. 本轮其它

- 之前 r7 的 `PowerManager.isInteractive` 检查仍然有效（r8 保留）
- 设备端：屏幕 2 分钟超时会息屏，`cfss_rt` 会 exit 3（不是失败）
