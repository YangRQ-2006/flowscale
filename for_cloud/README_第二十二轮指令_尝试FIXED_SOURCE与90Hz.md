# 第二十二轮指令（r21）：overlay 投票被 appRequestRanges 钳在 60 —— 试 FIXED_SOURCE / 90Hz

## r20 实测（docs/CLOUD_BUILD_ROUND20_RESULTS.md）
- `--overlay-fps 120` 生效：`overlay setFrameRate 120 ok (Transaction compat=0 strategy=0)`；
  SF 里我们层 `requestedFrameRate: {120.00 Hz FrameRateCompatibility::Default …}` ✓。
- 但 `displayManagerPolicy.appRequestRanges.render=[0, 60]`，来自抖音视频层
  `VRI-…aweme…SplashActivity#9409 requestedFrameRate: {60.00 Hz FrameRateCompatibility::ExactOrMultiple}`；
  → `mFrameRateOverrides=[{uid=0,60},{uid=10334,60}]`、activeMode 60Hz。**compat=Default 压不过 app 的 ExactOrMultiple(60)**。

## 本轮就试两个小改动（只改 CfssRt.java 的 setFrameRate 参数，不改渲染）
1. 允许指定 compat：`--overlay-fps-compat 0|1`（0=Default 现状，1=FIXED_SOURCE），默认先用 **1** 做实验。
   - `Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE = 1`（公开常量）；
   - `Transaction.setFrameRate(sc, fps, compat, strategy)`：在 (compat=1, strategy=0) / (1,1) 也试（现在只试了 0/0、0/1、1/0、1/1 的兼容？请用参数控制）。
   在 SF 的 `displayManagerPolicy.appRequestRanges` 计算里，FIXED_SOURCE 的层请求会被当作 "fixed source" 参与
   （AOSP: `FrameRateCompatibility::Exact/FixedSource` 与 `ExactOrMultiple` 的优先级不同）。
2. 同时试 `--overlay-fps 90`（或 60→90）：如果 90 能生效而 120 不能，说明上限来自 display 的
   `primaryRanges/mAppRequestFrameRates`（60 档模式组）而非 app 请求。

## 设备侧验收（我看到的结果会按这个判）
```sh
# 抖音信息流前台，cfss_rt 开
grep -E 'overlay setFrameRate' data/log/cfss_rt.log | tail -2
dumpsys display | grep -o 'mFrameRateOverrides=\[[^]]*\]' | head -1
dumpsys SurfaceFlinger | grep -o 'activeMode={id=[0-9]*, [^}]*vsyncRate=[0-9.]* Hz' | head -1
dumpsys SurfaceFlinger | grep -o 'appRequestRanges={[^}]*}' | head -1
dumpsys SurfaceFlinger --latency | head -1 | awk '{print 1e9/$1 " Hz"}'
```
- 成功判据：`appRequestRanges render` 上限变 120（或 ≥90）、activeMode 变 120（或 ≥90）、latency Hz ≥ 90。
- 若 120 不行、90 行 → 记 90 为可用档（`CFSS_OVERLAY_FPS=90`）。
- 都不行 → 结论：HyperOS 的 app 请求不可被第三方层覆盖 → 只能走用户设置（HyperOS 刷新率里的应用高刷）。

## 其它
- 若 `--overlay-fps-compat 1` 让 **别的 app**（非插件）也跑 120 → 需给 per-package 开关（`CFSS_OVERLAY_FPS` 已可按包在 plugin.conf 里扩展）。
- 版本仍 v0.0.6；不动 SR/flow。
