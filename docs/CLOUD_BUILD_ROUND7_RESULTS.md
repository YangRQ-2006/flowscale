# 第七轮（r7 zip）设备实测结果 + 本轮框架改动

设备：Xiaomi 25098PN5AC / SM8850 / Android 17 / HyperOS 4 / 锁 BL + 临时 KernelSU root
来源：`Doubao/wxpt_qnn_htp_v81_r7.zip`（11:40）。相对 r6b：`cfss_capture.jar` 更新 + 新增 `cfss_rt`/`cfss_rt.jar`/`libcfss_rt.so`。

## 1. ✅ cfss_rt 实时闭环 stage 0：管线跑通了（fps≈60，draw≈0.7ms，age≈4ms）

```
[cfss_rt] target 1220x2656 dpi=520 overlay=none vflip=0 seconds=10.0
[cfss_rt] VirtualDisplay id=15 (AUTO_MIRROR)
[cfss_rt] EGL 1.5 vendor=Android | EGL surface pbuffer(offscreen) 16x16
[cfss_rt] GL_VERSION=... GL_RENDERER=Adreno (TM) 840
[cfss_rt] nativeInit ok: 1220x2656 mode=0 flip=0 window=0 dumpFrame=30 dump=...
[cfss_rt] stats @240 frames: fps=60.7 draw p50=0.68ms p95=1.39ms  age p50=4.12ms
```
- fps：33–38（前 100 帧）→ 60.7 稳态；draw p50 0.68–0.95 ms；帧龄 p50 3.4–4.7 ms
- 10 秒内跑到 370+ 帧，说明 HardwareBuffer → EGLImage → OES 纹理 → GL 全链正常

## 2. ❌ 两个 bug（给编译 Agent）

### A. 主线程 `quitSafely()` 抛 IllegalStateException → 进程永不退出
```
[cfss_rt] Looper.prepareMainLooper() ok
[cfss_rt] prepareMainLooper: java.lang.RuntimeException: Only one Looper may be created per thread   ← systemContext() 里又调了一次
[cfss_rt] quitSafely: java.lang.IllegalStateException: Main thread not allowed to quit.
```
`main()` 里 `ensureMainLooper()` 已成功 `prepareMainLooper()`；`systemContext()` 里又调了一次（重复），
且 API 34+ 主线程 `quitSafely()` 直接被禁 → `Looper.loop()` 永远不退出，`--seconds 5` 到了也不结束，
只能被外层 timeout 杀（`exit=143`），summary 永远打印不出来。
**修法**：不要在 `systemContext()` 里再调 `ensureMainLooper()`；退出改用 `System.exit()` 由定时器线程/worker 结束后直接调
（或 `Handler.postDelayed(() -> System.exit(...))`）。

### B. `eglSwapBuffers failed 0x300d (EGL_BAD_SURFACE)` on overlay
```
[cfss_rt] overlay SurfaceControl built: Surface(name=cfss-rt-overlay#40890)
[cfss_rt] overlay Surface(SurfaceControl) isValid=true
[cfss_rt] overlay Transaction show/setLayer(0x40000000)/setPosition/apply ok
[cfss_rt] EGL surface window(overlay) 1220x2656
[cfss_rt] eglSwapBuffers failed 0x300d
```
- SurfaceFlinger 里层确实在（`RequestedLayerState{cfss-rt-overlay#40890 z=1073741824}` + `[BBQ]` 子层 + `Display 18 name=cfss-rt-vd`）
- 但 `eglSwapBuffers` 报 EGL_BAD_SURFACE。可能原因：SurfaceControl 层的 buffer 参数（`setBufferSize`/format）与 EGL config 不匹配，
  或 SurfaceControl 的 Surface 需要 `setTrustedOverlay`/`setColorLayer`，或需 `native_window_set_buffers_format` 后再 createWindowSurface。
  这是 stage 0 唯一的卡点，建议下一步优先。

### C. `--dump-frame` 全黑（离开 overlay 路径）
- `rt_dump.ppm`（1220×2656，9.7MB）写出成功但全 0；而此时屏幕是亮的（screencap mean 147.8, 100% 非零）。
- 可能是离屏 FBO 的 `GL_TEXTURE_EXTERNAL_OES` 采样在 pbuffer 上下文里拿不到 EGLImage 数据（ExternalOES 常需 window surface），
  或 `glReadPixels` 读的 FBO 不是当前绑定的那个（`glBindFramebuffer(g_fbo)` 在 draw 前正确，但 `glFinish()` 后又绑 0？查看代码）
  期望下一步：`--overlay none` 时也能正确 dump（或给个 `--dump-overlay` 绕过）。

## 3. ✅ 其它（r7 capture）
- `PowerManager.isInteractive` 检查已生效：Doze 时 `screen is OFF (Doze) ... exit 3`（这次测试真实触发到了）
- `auto` 只走 screencap（本轮没有再刷异常）

## 4. 本轮设备侧框架改动（非云端，FlowScale 模块）

### 4.1 自适应刷新率（用户要求）
新功能：**进入生效应用自动锁定屏幕刷新率；未配置则锁屏幕支持的最高帧率**。
- `common/core.sh`：
  - `cfss_refresh_supported_max`：遍历所有 `supportedRefreshRates` 取最大（之前 `head -1` 只拿到副屏 60，已修）
  - `cfss_refresh_norm`（auto→最高 / 数字 24..240）
  - `cfss_refresh_target <pkg>`：插件 `REFRESH_RATE` > 全局 `REFRESH_DEFAULT`(auto) > 最高
  - `cfss_refresh_do_write <hz>`：按 `REFRESH_SETTINGS` 写 settings（含 HyperOS 的 `secure:user_refresh_rate`）、
    清 `is_smart_fps`、`cmd display set-user-preferred-display-mode`（ROM profile 的 `REFRESH_DISPLAY_CMD`）、
    不生效时用邻近值扰动（`REFRESH_NEEDS_NUDGE`）
  - `cfss_refresh_apply <pkg>` / `cfss_refresh_restore`（离开应用 → `REFRESH_DEFAULT`；`FORCE_HIGH_REFRESH=1` → 全场景 120）
  - `cfss_refresh_current`：读实际 `renderFrameRate`
- `plugin.conf` 新增 `REFRESH_RATE`（4 个内置插件都加 `"auto"`）；`new_plugin.sh` 模板同步
- `webui_api.sh`：`set-plugin <pkg> REFRESH_RATE <v>`、`set-global ADAPTIVE_REFRESH 0|1`、
  state 输出 `ADAPTIVE_REFRESH / REFRESH_TARGET / ROM / CAP_*`
- 全局 `config.conf`：`ADAPTIVE_REFRESH=1`、`REFRESH_DEFAULT=auto`；之前的 `FORCE_HIGH_REFRESH=1` 改回 0

**为什么系统会"锁 90"**：HyperOS 的 `secure user_refresh_rate=90` + `system is_smart_fps=1` 会覆盖 `peak/min`；
要一起写。另外写 settings 后 DMD 不一定重估，需 `cmd display set-user-preferred-display-mode`；同值不触发，需邻近值扰动。

### 4.2 多 ROM / 多应用适配框架（为社区 PR 准备）
- 新增 `roms/{hyperos4,coloros15,aosp16,default}/`：`rom.profile`（`MATCH_PROP`/`MATCH_PROP_CONTAINS`/`PRIORITY`）
  + `profile.conf`（`REFRESH_SETTINGS`、`REFRESH_DISPLAY_CMD`、`REFRESH_NEEDS_NUDGE`、`REFRESH_SMART_FPS_SETTING`、
  `GAMEMODE_SUPPORTED`、`VIDEOBOX_PATH`、`HAS_*` 能力位…）
- `core.sh`：`cfss_rom_load()`（按 prop 匹配 -> 载入 profile，写 `CFSS_ROM_ID/NAME`，进 context.env）+ `cfss_capabilities()`（`CAP_*`）
- `docs/ADAPTATION_FRAMEWORK.md`：三层扩展点（backend / roms / plugins）、能力探测表、新 ROM/新应用 PR 步骤、issue 模板

### 4.3 日志采集
- 新增 `tools/collect_logs.sh`：一键打包 `meta.txt`（设备/ROM/刷新率全套 settings/supportedRefreshRates/renderFrameRate/
  thermal/battery）、`core.log`、`backend-*.log`、`config.conf`、`status.txt`、`doctor.txt`、`plugins/*`、
  `dumps/{activity,window,power,display,thermalservice,battery,SurfaceFlinger}.txt`、`backends/*`、可选 `--with-screenshot`
  → `/sdcard/Download/cfss_universal/logs/cfss_logs_<ts>.tar.gz`（实测 146KB / 32 项）
- 入口：`tools/collect_logs.sh` / `cfss.sh export-logs` / `webui_api.sh export-logs`
