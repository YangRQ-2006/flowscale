# 第二十轮（r20）设备实测：overlay 投 120Hz 被抖音的 app request 钳到 60

来源：`Doubao/wxpt_qnn_htp_v81_r20.zip`（12-25 20:12）。产物：cfss_rt.jar `50e02060…`（只改 Java 侧）、
libcfss_rt.so `555de225…` 未变、rt_ctl.sh `08f84f84…`（云端版；设备侧把之前丢的修复补回 + 加 `--overlay-fps` 透传）。
已部署，r19 备份 `/data/local/tmp/r19_backup/`。

## 1. overlay 投票成功（代码层）
```
rt_ctl start: … --hud-masks …/aweme/hud_masks.json --overlay-trusted both --overlay-fps 120 --fg on --fg-maxflow 64 …
[cfss_rt] overlay setFrameRate 120 ok (Transaction compat=0 strategy=0)      ← 两次（建层 + nativeInit 后 reassert）
[cfss_rt] aa=off/low edge=0.10 overlay_trusted=both overlay_fps=120
```
`dumpsys SurfaceFlinger` 里我们的层：
```
├─ cfss-rt-overlay#9515 requestedFrameRate: {120.00 Hz FrameRateCompatibility::Default FrameRateCategory::Default} flags:0 a:1 pid=27736 uid=0
```

## 2. 但屏幕仍是 60Hz
```
dumpsys display        mFrameRateOverrides=[{uid=0 frameRateHz=60.000004}, {uid=10334 frameRateHz=60.000004}]
dumpsys SurfaceFlinger activeMode={id=7 … vsyncRate=60.00 Hz}
                       FrameRateOverrides= setFrameRate= (uid, frameRate)={0, 60.00 Hz}, {10334, 60.00 Hz}
                       displayManagerPolicy={… appRequestRanges={physical=[0,inf], render=[0.00 Hz, 60.00 Hz]} …}
```
**根因**：`displayManagerPolicy.appRequestRanges.render=[0, 60]` —— 这是由 app 的 `setFrameRate` 请求决定的。
抖音的视频 Surface 层：
```
VRI-com.ss.android.ugc.aweme/…SplashActivity#9409 requestedFrameRate: {60.00 Hz FrameRateCompatibility::ExactOrMultiple}
```
这一层请求 60（ExactOrMultiple）把 appRequestRanges 的上限压到 60；
我们的 overlay 层虽然 `requestedFrameRate 120`，但 SF 在 appRequestRanges=[0,60] 范围内取 → 最终 60（`setFrameRate` 表里 uid=0 也变 60）。
→ **单靠 layer 投票（compat=Default）压不过 app 的 setFrameRate(60)**（HyperOS/AOSP 的 appRequestRanges 以 app 请求为准）。

## 3. 结论 & 下一步
- 代码层没问题：`--overlay-fps 120` 生效（层请求 120 可验证）。
- 屏幕 60 是抖音的 app 请求 + HyperOS 的 appRequestRanges 策略所致；**在系统/ROM 不改的前提下，我们的投票无效**。
- 试过无效的其它路径（r19 记录）：`set-user-preferred-display-mode 120 0`、`set-match-content-frame-rate-pref 0`、
  `resetprop ro.surface_flinger.enable_frame_rate_override false`。
- 建议：
  1. **用户侧**：HyperOS「设置→显示与亮度→刷新率」里若提供「应用刷新率/游戏高刷」之类把抖音设 120（或用开发者选项「强制高刷新率」）—— 这条路直接有效。
  2. **代码侧（可试，需云端）**：把 overlay 层的 frameRate 请求改成 `FRAME_RATE_COMPATIBILITY_FIXED_SOURCE`（compat=1）
     看能否成为 Exact 的“固定源”请求从而参与 appRequestRanges；以及试 `--overlay-fps 90`（若 90 能生效，说明 app 的 60 请求不是硬上限）。
     不改 SR/flow。
  3. 观感：**抖音评论区打开时抖音自己请求 120Hz**，插帧（fg）在那时能真显现；信息流下 60Hz 里插帧的中间帧
     有一部分被 60Hz 合成丢弃，观感提升有限。

## 4. 设备侧已补回的（云端 rt_ctl 又丢）
- `--seconds ${CFSS_RT_SECONDS:-86400}`（否则 10 秒退出）
- HUD 相对路径解析为 `$CFSS_PLUGIN_DIR/$HUD`（否则 `--hud-masks` 没传，hud=0）
- `CFSS_FG` 默认 `on`、`--fg-off-if-slow ${CFSS_FG_OFF_IF_SLOW:-0}`（避免冷启动误关 fg）
- 新增 `CFSS_OVERLAY_FPS`（默认 120）→ `--overlay-fps`
