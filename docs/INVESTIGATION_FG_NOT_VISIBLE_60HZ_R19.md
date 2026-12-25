# 为什么"插帧没生效"：抖音信息流把屏幕锁在 60Hz（ARR frameRateOverride）

## 实测（r19 + 全部修复，模块启用）

| 场景 | 屏幕 activeMode / latency | `mFrameRateOverrides` | 抖音刚调的 `setFrameRate` |
|---|---|---|---|
| 抖音**信息流**（视频播放） | 60Hz（`id=7 vsyncRate=60`） | `{uid=10334 frameRateHz=60.000004}` | 60 |
| 抖音**评论区打开** | 120Hz | `{uid=10334 frameRateHz=120.00001}` | 120 |
| 模块**禁用**时抖音信息流 | 仍 60Hz | 仍 `{uid=10334 =60}` | — |

→ **不是模块造成的**：禁用模块后抖音信息流仍请求 60Hz。
→ **"开评论区变 120" 是抖音自己的行为**：评论区 -> `setFrameRate 120`，信息流 -> `setFrameRate 60`。

`dumpsys SurfaceFlinger` 里：
```
setFrameRate= (uid, frameRate)={10334, 60.00 Hz}   # 信息流
enableFrameRateOverride=true                       # ro.surface_flinger.enable_frame_rate_override=true（只读属性）
```
`DisplayModeDirector` votes 里 `PRIORITY_MIUI_REFRESH_RATE -> 0..120`，`APP_REQUEST_BASE_MODE_REFRESH_RATE=120.00001`，
但**最终被 per-app ARR override（app 自己 setFrameRate 60）压到 60**。

## 为什么这会让"插帧看起来没生效"
cfss_rt 的 FG 在自己的 EGL 窗口上「每源帧 present 两次（mid + cur）」，stats `fg_present ≈ fg_calls ≈ frames`
（r19 实测 fg_calls 2159/2160、fps 52），中间帧**确实送出去了**。
但 SurfaceFlinger 的显示刷新率被抖音压到 60Hz（60 次合成/秒）→ 我们在 60 个合成槽里塞 2 倍帧 → 一半被丢/混叠，
观感仍是 60。要在信息流里看到 120 的插帧效果，**必须让屏幕跑 120Hz**。

## 试过但无效
- `cmd display set-user-preferred-display-mode 1220 2656 120 0`：已设成 120（`get ... 0` → 1220 2656 120.0），仍被 ARR override 压。
- `cmd display set-match-content-frame-rate-pref 0`：短暂清掉 `mFrameRateOverrides` 后又出现 60（已恢复原值 1）。
- `resetprop ro.surface_flinger.enable_frame_rate_override false`：SF 启动时已缓存该值，运行时改无效（已恢复 true）。

## 可行方向（需改 cfss_rt / 云端编译，或用户设置）
1. **cfss_rt 给 overlay layer 设 frameRate=120**：`Surface.setFrameRate(120, FRAME_RATE_COMPATIBILITY_DEFAULT, ...)` 或
   `SurfaceControl.Transaction.setFrameRate(sc, 120, ...)`（r9 的 overlay 是 SurfaceControl，Transaction 有 setFrameRate）。
   layer 的 frameRate 也是 ARR 的投票之一；能否压过 app 的 60 需实测（不同 ROM 的 DisplayModeDirector 权重不同）。
2. 关闭系统 ARR：`ro.surface_flinger.enable_frame_rate_override` 只读，需改 boot props（不改 boot 的前提下不行）。
3. 让用户在系统设置里把抖音的「刷新率」设成高（HyperOS：设置→显示与亮度→刷新率→应用刷新率/抖音 120），或开发者选项的「强制 120Hz」。
4. 单纯看效果：**在抖音评论区打开时**（抖音自己请求 120Hz）插帧就能显现。

## 附：`--fg on` 本身的产出（r19 实测，与屏幕刷新率无关）
- `fg pass ready: mode=mid … npu=connected`；`fg_calls 2159 / fg_present 2159`；`flow_avg ~3.4ms`、`fg_pass ~10.5ms`、`sr_pass ~2.5ms`；fps 48–52。
- HUD 掩码修好后 `hud masks … aweme/hud_masks.json: 6 rect(s)`、`hud=6`；评论区 `comment_panel` (0,0.40)-(1,1.0) 已加。
