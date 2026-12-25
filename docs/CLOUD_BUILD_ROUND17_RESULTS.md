# 第十七轮（r17）设备实测结果

来源：`Doubao/wxpt_qnn_htp_v81_r17.zip`（12-25 07:46）。产物：cfss_rt.jar `abd1c22c…`、libcfss_rt.so `b082f702…`、rt_ctl.sh `facc0690…`、qnn_runner/flow.bin/sr_x2.bin 未变（`7093e494…` / `d3b4dd2b…` / `f77f3b55…`）。
已部署到 `/data/adb/modules/cfss_universal/backends/qcom_npu/`（r16 备份 `/data/local/tmp/r16_backup/`）。

## 1. ✅ 触控修复生效（TRUSTED_OVERLAY）

`--overlay layer --overlay-trusted both` 日志：
```
overlay iwh fallback fields set (layoutParamsType=2038 flags=24 pid=31928 uid=0 token=Binder)
overlay InputWindowInfo set (NOT_TOUCHABLE|NOT_FOCUSABLE|TRUSTED_OVERLAY, empty touchableRegion) name=cfss-rt-overlay frame=1220x2656
overlay setTrustedOverlay(true) ok
```
`dumpsys input`（display 0）出现两个条目：
```
0: name=[BBQ] cfss-rt-overlay#…, inputConfig=NO_INPUT_CHANNEL | TRUSTED_OVERLAY, frame=[0,0][1220,2656], touchableRegion=<empty>
1: name=cfss-rt-overlay, id=…, inputConfig=NOT_FOCUSABLE | NOT_TOUCHABLE | TRUSTED_OVERLAY | 0x10, frame=[0,0][0,0]
```
- 父层（SC layer）`inputConfig` = NOT_FOCUSABLE|NOT_TOUCHABLE|TRUSTED_OVERLAY（我们设的 28 + SF 附加位）；
- 子层 `[BBQ]` 窗口 channel 是 NO_INPUT_CHANNEL（无输入通道，不会被派发触摸）。
- **r16 的 `Not sending touch gesture to … because it has config NO_INPUT_CHANNEL` 日志在 logcat 中不再出现**（`input swipe` + `input tap` 测试期间 `logcat -grep` 无命中）。
- 前台焦点窗口仍是 `com.ss.android.ugc.aweme/…MainActivity` 正常。
- 模块侧 `CFSS_RT_OVERLAY` 已从 `none` 改回 `layer`（`data/config.conf`），`CFSS_OVERLAY_TRUSTED=both`。
- 备注：`--overlay none` 离屏不变。

## 2. ✅ SMAA 后处理（`--aa smaa --aa-quality low|high`）

日志：
```
aa=smaa/low edge=0.10 overlay_trusted=both
aa low uniforms: uAASrc=20 uAATexel=1 uAAEdge=2 uHud=3 uHudCount=19
aa pass ready: mode=smaa/low edge=0.10 res=1220x2656
aa pass ready: mode=smaa/high edge=0.10 res=1220x2656
```
stats 新增 `aa_pass_avg`（`--aa off` 恒 0.00，r16 行为一致 ✓）。

| 配置（设备 load 10–11，屏幕 Awake） | fps | draw_avg | sr_pass | aa_pass |
|---|---|---|---|---|
| `--overlay none --sr off --aa off` | 89.9 | 3.42ms | 0 | 0.00 |
| `--overlay none --sr off --aa smaa low` | 30.5 → 52.6 → 59.7（3 次，波动大） | 5.2–6.1ms | 0 | **0.16–0.17ms** |
| `--overlay none --sr off --aa smaa high` | 30.3 | 8.4ms | 0 | **0.21ms** |
| `--overlay none --sr lite low --aa smaa low` | 62.1 | 8.0ms | 3.55ms | 0.07ms |
| `--overlay layer --sr off --aa smaa low` | 61.9 | 3.7ms | 0 | 0.15ms |
| `--overlay layer --sr lite low --aa smaa low`（rt_ctl 路径） | 30.7→70–73（前 2s 冷） | 8.7→5.3ms | 3.13ms | 0.67→0.25ms |

- 达到 `aa_pass ≤1.5ms` 指标（low ≈0.1–0.3ms，high ≈0.2–0.7ms，远低于上限）。
- `--aa smaa low` 离屏首测 30 fps 是设备负载 + 冷启动波动（同配置复测 52.6→59.7）；稳定值 ~60（overlay layer 62–70）。
- **画质指标（dump 帧 30，字节级对比 PPM，抽样 20 行 mean|grad|，阈值 >24）**：
  - `--aa off`: edge_sum 41845 / edge_count 544
  - `smaa low`: 41562 / 563
  - `smaa high`: 40564 / 603
  注：三次 dump 不是同一瞬间画面（sampling sum 不同），仅作方向参考；趋势 = 硬边梯度降低、边沿像素数增加（AA 生效）。**待设备空闲时可在同一静态画面重做一份严格对比**。

## 3. 模块侧同步（r17 说明要求的键）

- `data/config.conf`：新增 `AA_MODE=off`、`AA_QUALITY=low`、`AA_EDGE=0.10`、`CFSS_OVERLAY_TRUSTED=both`；`CFSS_RT_OVERLAY=layer`。
- `common/core.sh`：`cfss_load_config` 默认值 += AA_* / CFSS_OVERLAY_TRUSTED / CFSS_RT_OVERLAY；`cfss_profile_load` 读 profile 的 `aa_quality` / `aa_edge`；`cfss_rt_apply` 透传 `CFSS_FEATURE_SUPERRES / CFSS_HUD_MASKS / CFSS_AA / CFSS_AA_QUALITY / CFSS_AA_EDGE / CFSS_OVERLAY_TRUSTED`（profile 的 AA 优先，其次全局 AA_MODE）；`cfss_write_context` 追加 `CFSS_AA_QUALITY / CFSS_AA_EDGE / CFSS_OVERLAY_TRUSTED`。
- `tools/webui_api.sh`：`set-global` 白名单 += `AA_MODE|AA_QUALITY|AA_EDGE|CFSS_OVERLAY_TRUSTED|CFSS_RT_OVERLAY`（改为 grep+sed 原地改键，不再整文件重写，避免丢键）；修了 `cmd_set_global` 里 `_v` 被 `cfss_load_config` 的 `_v` 覆盖的 bug（改名 `_val`）；`cmd_state` 输出 5 个新键。
- `webroot/app.js`：设置页新增「后处理抗锯齿 SMAA」卡（AA_MODE off/smaa、AA_QUALITY low/high、AA_EDGE 0.05/0.10/0.15/0.25），新增 `global-seg` 点击处理。
- `backends/qcom_npu/rt_ctl.sh` 采用 r17 版本（含 CFSS_AA_QUALITY / CFSS_AA_EDGE / CFSS_OVERLAY_TRUSTED 处理）。

## 4. 结论 / 下一步

- P0 触控 ✓；P1 SMAA ✓（耗时达标）；`--aa off` 与 r16 行为一致 ✓。
- 下一步 P2：**降内部渲染精度（0.80）+ lite + SMAA 的 fps / 功耗闭环**（同一场景、同一亮度，对比 1.0 基线：fps、BATTERY_POWER_MW/CURRENT、边缘能量）。
- 待设备空闲（屏幕亮）补：① 稳定态 fps（离屏/overlay）；② 同一静态画面 dump 对比；③ 抖音内触控人工确认。
- 版本仍 v0.0.6。
