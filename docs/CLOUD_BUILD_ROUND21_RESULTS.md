# 第二十一轮（r21）实测：FIXED_SOURCE / 90Hz 都压不过 HyperOS 的 appRequestRanges

来源：`Doubao/wxpt_qnn_htp_v81_r21.zip`（12-25 21:03）。产物：cfss_rt.jar `260211f6…`（只改 Java）、
libcfss_rt.so `555de225…` 不变、rt_ctl.sh `0dc3536f…`（云端版；设备侧补回丢的修复 + `CFSS_OVERLAY_FPS_COMPAT` 透传）。
已部署，r20 备份 `/data/local/tmp/r20_backup/`。

## 1. 代码层：`--overlay-fps-compat 1` 生效
```
rt_ctl start: … --overlay-fps 120 --fg on --fg-maxflow 64 …           (compat 默认 1=FIXED_SOURCE，由 cfss_rt 内置)
[cfss_rt] overlay setFrameRate 120 ok (Transaction compat=1 strategy=0)   ×2
[cfss_rt] aa=off/low edge=0.10 overlay_trusted=both overlay_fps=120 compat=1
```
`dumpsys SurfaceFlinger` 里我们层：
```
cfss-rt-overlay#11080 requestedFrameRate: {120.00 Hz FrameRateCompatibility::ExactOrMultiple FrameRateCategory::Default} pid=28604 uid=0
```
（FIXED_SOURCE 在 SF 里显示为 ExactOrMultiple）

## 2. 屏幕仍 60Hz（抖音前台）
```
dumpsys display        mFrameRateOverrides=[{uid=10334 frameRateHz=60.000004}]
                       （r20 时还有 {uid=0,60}；compat=1 之后 uid=0 那条没再出现）
dumpsys SurfaceFlinger appRequestRanges={physical=[0,inf], render=[0.00 Hz, 60.00 Hz]}
                       setFrameRate= (uid, frameRate)={10334, 60.00 Hz}      Backdoor={10334, 30.00 Hz}
                       activeMode={id=7 … vsyncRate=60.00 Hz}
--latency               60 Hz
```
实验 B：`CFSS_OVERLAY_FPS=90 --overlay-fps-compat 1` → 层 `requestedFrameRate {90.00 Hz ExactOrMultiple}`，
但 `appRequestRanges render 上限仍 60`、latency 60 Hz。

## 3. 结论
- **HyperOS 的 `appRequestRanges` 只认 app（窗口层）的 setFrameRate 请求**；第三方 layer（我们的 overlay）即便请求
  120/90（Default 或 FIXED_SOURCE/ExactOrMultiple）也不能扩大这个 range → 屏幕仍按抖音的 60Hz 合成。
- `--overlay-fps` 代码本身没问题（层请求可见地 120/90），**但在此 ROM 上不能强制刷新率**。
- r20/r21 所有尝试（user-preferred-display-mode 120、match-content-frame-rate 0、resetprop
  enable_frame_rate_override=false、overlay setFrameRate 120/90 + FIXED_SOURCE）都无效。

## 4. 可行路径（需用户侧，不改 ROM）
- **HyperOS 设置 → 显示与亮度 → 刷新率 → 高刷新率选项 / 应用高刷新率**：把「抖音」设为高刷（或「全部应用高刷」）。
  实测时用户正停在该设置页 (`com.xiaomi.misettings/.display.RefreshRate.HighRefreshOption…`)。
- 或开发者选项里的「强制 120Hz / 强制刷新率」之类（若有）。
- 开了之后我们的插帧（fg）在 120Hz 下才能看到 120 观感；此前 60Hz 下 fg 的中间帧有一半被 60Hz 合成丢弃。

## 5. 设备侧已恢复
- rt_ctl.sh 合并回（云端版又丢）：`--seconds 86400`、HUD 绝对路径、`CFSS_FG=on` 默认、`--fg-off-if-slow 0`；
  新增 `CFSS_OVERLAY_FPS_COMPAT` 透传（默认 120 + compat 1）。
- 服务已重启、模块启用；当前前台是「设置-高刷新率」页面（用户在看），core 不拉 cfss_rt 属正常。

## 6. 用户侧确认：「高刷新率应用」开关开着也无效
- 用户在 HyperOS「设置 → 高刷新率应用」页看到抖音等开关全部为开。
- 该页数据源 = `content://com.miui.powerkeeper.configure/highRefreshRateTable`（`HighRefreshOptionsActivity`），
  `content query` 只返回 3 条（com.android.incallui / com.xiaomi.scanner / com.miui.mediaviewer），**不含 aweme**
  —— 该表是「默认全开」之外的特例表，不是把某个 app 拉到 120 的覆盖。
- 即：**「高刷新率应用」开关 ≠ 覆盖 app 的 setFrameRate**；抖音信息流仍由它自己的 `setFrameRate(60)` 决定 60Hz。

**结论（最终）**：在 HyperOS + 抖音信息流的组合下，屏幕刷新率由抖音的 ARR 请求决定（60Hz），
cfss_rt 的 overlay setFrameRate（120/90，Default/FIXED_SOURCE）都无法突破 appRequestRanges；
用户系统侧「高刷新率应用」开关也不覆盖。**插帧要“看得见”只能在抖音自己请求 120 的场景（如评论区）看到。**
