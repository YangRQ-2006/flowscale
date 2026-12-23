# 第八轮（r8）实测结果与第九轮修复指令（设备侧 → 编译 Agent）

来源：`Doubao/wxpt_qnn_htp_v81_r8.zip`（12:23）。已部署：`cfss_rt.jar`(c9bf32ce…)、`libcfss_rt.so`(6051f124…)、`cfss_rt`、`cfss_capture.jar`。
设备：Xiaomi 25098PN5AC / SM8850 / Android 17 / HyperOS 4 / 临时 KernelSU root

## ✅ 通过

### A. 退出 / summary / stats-file
```
[cfss_rt] summary: frames=235 elapsed=5.0s fps=47.0 draw_avg=1.34ms p50=0.85ms p95=3.34ms p99=7.33ms age_p50=6.97ms age_p95=14.22ms
[cfss_rt] native failures: hb=0 clientbuf=0 eglImage=0 tex=0 swap=0 lock=0 lockpost=0 importSwitched=0 swapSwitched=0
[cfss_rt] done, frames=235 -> exit 0
```
- 无 `Only one Looper...`、无 `quitSafely IllegalStateException`、exit 0 正确
- `--stats-file` 内容正确；`--import cpu` 也能跑完（fps 62.5 / draw p50 0.12ms）
- Doze → isInteractive=false → exit 3 正确

### B. overlay 降级链（swap → lock）
```
eglSwapBuffers failed 0x300d (frame 0)
present: eglSwapBuffers failed -> switching to ANativeWindow_lock/unlockAndPost
summary: frames=194 elapsed=6.0s fps=32.3 draw_avg=4.44ms p50=4.34ms ...
native failures: ... swap=1 lock=0 lockpost=0 importSwitched=0 swapSwitched=1
```
- `Transaction.setBufferSize ok` / `setGeometry ok`，window surface 建立，swap 失败切 lock 成功，exit 0
- SurfaceFlinger 里层在：`RequestedLayerState{cfss-rt-overlay#43710 z=1073741824}`、`visible ... frame=90 contentDirty`

## ❌ 仍存在的根因：worker 线程没有 EGL 上下文（r9 必修）

**现象**：`--dump-frame` 全 0（`dump frame 30: sampling sum=0 nonzero=0`）、`--import cpu` 也全 0、
overlay lock 写进覆盖层的也是空像素（overlay 运行中 screencap `with.raw` 与 `base.raw` 统计几乎相同：
mean 132.5 vs 127.5、nz 86.5% → 屏幕上没有镜像块）、draw_avg 低到 0.12–0.85ms。

**根因**：`nativeInit()` 在**主线程**里 `eglMakeCurrent(g_pbuf)`，而 `nativeFrame()` 在 **worker 线程**里被调用。
EGL/GL 上下文是 thread-local 的 → worker 线程里 `eglGetCurrentContext()==EGL_NO_CONTEXT`，
所有 GL 调用是 no-op（`glGetError` 也读不出错）。r7 的 `eglSwapBuffers 0x300d` 很可能也是这个原因（swap 在 worker 线程）。

**修法**：
1. worker 线程开头 `eglMakeCurrent(g_dpy, surf, surf, g_ctx)`：`--overlay none` 用 pbuffer；`overlay layer` 用 window surface（或统一用 pbuffer，window 只在 present 时用）；
   或者把 `nativeInit` 也移到 worker 线程（init+frame+close 同线程）。
2. `nativeFrame` 入口自检：`if (eglGetCurrentContext() == EGL_NO_CONTEXT) LOGI("nativeFrame: NO CURRENT CONTEXT (worker thread)");`
   并把 `glGetError()` 的 `GL_INVALID_OPERATION`（0x502）打印出来（当前 glGetError 恒为 0 的假象要破除）。
3. 顺手修几何：SF 显示 `bounds={0,0,2656,1220}`（横屏），而屏幕是 rotation 0 的 1220×2656。
   检查 `setGeometry(sc, new Rect(0,0,w,h), new Rect(0,0,w,h), 0)` 和 `setBufferSize` 的 w/h 顺序，
   或先只保留 `Builder.setBufferSize(w,h)` + `setPosition(0,0)`，不做 setGeometry。

**验收**：
- `--overlay none --dump-frame 30` → `dump frame 30: sampling sum>0 nonzero>0`，rt_dump.ppm 非黑
- `--overlay layer` 运行中 screencap → 出现镜像画面（与屏幕一致）
- 然后才做「接 flow_mem/sr_mem → warp_blend + sr_lite」
