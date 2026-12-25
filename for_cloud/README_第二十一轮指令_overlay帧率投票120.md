# 第二十一轮指令（r20）：让"插帧看得见"——overlay 层参与 120Hz 帧率投票

## 现状（r19 实测，见 docs/INVESTIGATION_FG_NOT_VISIBLE_60HZ_R19.md）
- 插帧链路 OK：`fg_calls≈fg_present≈frames`，flow 3.4ms、fg_pass ~10.5ms，fps 48–52。
- **但抖音信息流时屏幕上不去 120Hz**：抖音自己 `Surface.setFrameRate(60)`（ARR per-app override）
  → `mFrameRateOverrides=[{uid=10334 frameRateHz=60}]`、SF activeMode=60Hz。
- 打开抖音评论区时抖音自己 setFrameRate(120) → 屏幕 120Hz。**"开评论变 120" 是抖音行为**，不是模块。
- 已试无效：`cmd display set-user-preferred-display-mode ... 120 0`（已设）、`set-match-content-frame-rate-pref 0`、
  `resetprop ro.surface_flinger.enable_frame_rate_override false`（SF 已缓存，ro 属性只读）。
- 禁用模块后抖音信息流依旧 60Hz → 不是模块引起的。

## 目标：让 cfss_rt 的 overlay 层把 120Hz 投票投上去
SF 的 `DisplayModeDirector` 把所有可见 layer 的 `setFrameRate()` 请求作为 vote（APP_REQUEST），
并与 `PRIORITY_MIUI_REFRESH_RATE` 的 `0..120` 合并。当前 app(10334) 投 60，我们没投 → 60。
若我们的 overlay layer（`cfss-rt-overlay`）投 120，看能否让最终到 120（不同 ROM 权重不同，实测为准）。

### 改动（CfssRt.java，小）
1. 新建 overlay 的 SurfaceControl `sc` 之后，加：
   ```java
   // r20: vote 120Hz for the display refresh rate selection (ARR / DisplayModeDirector)
   try {
       Method sf = SurfaceControl.Transaction.class.getDeclaredMethod("setFrameRate",
           SurfaceControl.class, float.class, int.class, int.class);
       sf.setAccessible(true);
       // 2 = FRAME_RATE_COMPATIBILITY_DEFAULT (Surface.FRAME_RATE_COMPATIBILITY_DEFAULT = 0? 见下)
       // 3 = FRAME_RATE_CHANGE_ONLY_IF_SEAMLESS(1) / ... 先用 DEFAULT 兼容 + 0 (no fixed source)
       sf.invoke(txn, sc, Float.valueOf(120f), Integer.valueOf(0), Integer.valueOf(0));
       log("overlay setFrameRate 120 (Transaction.setFrameRate)");
   } catch (Throwable t) { log("overlay setFrameRate(Transaction): " + chain(t)); }
   ```
   若 `Transaction.setFrameRate(sc, float, int, int)` 不在 A17 的 hidden 签名里（需 dexdump 确认）：
   用 `Surface` 对象上的公开方法：
   ```java
   // Surface.setFrameRate(float frameRate, int compatibility, int changeFrameRateStrategy)
   Method sm = Surface.class.getMethod("setFrameRate", float.class, int.class, int.class);
   sm.invoke(surf, 120f, 0 /*DEFAULT*/, 0 /*ALWAYS*/);   // API 31+ 公开
   ```
   ⚠️ 用 `Surface.setFrameRate` 是公开 API（API 24+ `setFrameRate(float,int)`；30+ 有三参数重载）。
2. 可选：参数 `--overlay-fps 120`（0=不设），默认 120（只影响 vote）。
3. 打印日志 `overlay setFrameRate 120 ok`，并在 stats 不动。

### 设备侧验收
```sh
# 抖音信息流前台，cfss_rt 开（--fg on）
dumpsys display | grep -o 'mFrameRateOverrides=\[[^]]*\]'   # 期望不再只有 60，或为空
dumpsys SurfaceFlinger | grep -o 'activeMode={id=[0-9]*, [^}]*vsyncRate=[0-9.]* Hz' | head -1   # 期望 120
dumpsys SurfaceFlinger --latency | head -1 | awk '{print 1e9/$1 " Hz"}'
```
- 若达到 120Hz：再确认画面观感（信息流视频 30fps → 插帧 60 或 120 是否可见改善）。
- 若仍 60：说明该 ROM 的 APP_REQUEST 投票以 app 为准 → 回退，转去「用户设置」路径（HyperOS 的
  应用刷新率白名单 / 开发者选项强制 120），并在 README 写明限制。

## 其它（同步）
- 版本仍 v0.0.6；不改 SR/flow 结构。
