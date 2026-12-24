# 第十六轮（r16）设备实测结果（P0 验证）

来源：`Lark/wxpt_qnn_htp_v81_r16.zip`（12-24 19:43）。产物：cfss_rt.jar `9e680975…`、libcfss_rt.so `77be907d…`、qnn_runner `7093e494…`（未变）。
已部署到 `/data/adb/modules/cfss_universal/backends/qcom_npu/`（r15 备份 `/data/local/tmp/r15_backup/`）。
设备状态：load avg 12–22（微信/抖音/WebView 在前台跑），mWakefulness=Awake。

## 1. ⚠️ 触控修复：日志成功但 `dumpsys input` 仍未生效（**原因已找到：缺 TRUSTED_OVERLAY**）

r16 日志：
```
overlay InputApplicationHandle: (IBinder,String,long) ctor ok
overlay InputWindowInfo set (NOT_TOUCHABLE|NOT_FOCUSABLE, empty touchableRegion) name=cfss-rt-overlay frame=1220x2656
overlay Transaction show/setLayer(0x40000000)/setPosition/apply ok
```
但运行中 `dumpsys input`（display 0 Windows 第 0 项）仍是：
```
0: name=[BBQ] cfss-rt-overlay#56832#56833, id=56833, displayId=0, inputConfig=NO_INPUT_CHANNEL, miuiFlags=0x0,
   alpha=1, frame=[0,0][1220,2656], ... applicationInfo.name=, applicationInfo.token=<null>, touchableRegion=<empty>, ownerPid=23498, ownerUid=0
```
→ 没有 `NOT_TOUCHABLE | NOT_FOCUSABLE | TRUSTED_OVERLAY`，仍是 `NO_INPUT_CHANNEL`。

**原因**（`libinputflinger.so` / `libgui.so` 字符串实证，A17）：
- `libgui.so`：`layer_state_t::eTrustedOverlayChanged`、`Transaction::setTrustedOverlay(SurfaceControl, bool)`、`Transaction::setTrustedOverlay(SurfaceControl, TrustedOverlay)`、
  `Stripped attempt to set eTrustedOverlay in sanitize`
- `libinputflinger.so`：`Not sending touch gesture to %s because it has config NO_INPUT_CHANNEL`（**这条就是抖音不能触控的直接原因**）；
  另有 `Dropping untrusted touch event due to %s/%s`、`info.inputConfig.test(TRUSTED_OVERLAY)` 等。
- `InputConfig.TRUSTED_OVERLAY = 16`（枚举顺序：NO_INPUT_CHANNEL=1, NOT_VISIBLE=2, NOT_FOCUSABLE=4, NOT_TOUCHABLE=8, TRUSTED_OVERLAY=16）。
- SurfaceFlinger 侧只有在 layer 被标成 trusted overlay（`eTrustedOverlay`）时，才会把 WindowInfo 的 inputConfig 传给 InputDispatcher；
  否则 InputDispatcher 认为这是不可信的 overlay 窗口，丢掉我们设置的 inputConfig，并保留默认 `NO_INPUT_CHANNEL`。

**设备侧已改 `CfssRt.java`（r16b，待云端重编 cfss_rt.jar）**：
1. `INPUT_TRUSTED_OVERLAY = 16`，`inputConfig = NOT_TOUCHABLE | NOT_FOCUSABLE | TRUSTED_OVERLAY`（=28）。
2. `Transaction.setTrustedOverlay(SurfaceControl, boolean)`（先 bool=true；失败再试 `(SurfaceControl, int)` 传 2）——写在 `setInputWindowInfo` 之后、`apply` 之前。
3. 日志新增 `overlay setTrustedOverlay(true) ok`。
文件：`/data/adb/modules/cfss_universal/backends/qcom_npu/build/rt/CfssRt.java`（备份 `CfssRt.java.r16bak` 在 /data/local/tmp/）。

**验收（云端出 r17 后设备侧执行）**：
- 日志出现 `overlay setTrustedOverlay(true) ok`；
- `dumpsys input` 中 cfss 行为 `inputConfig=NO_INPUT_CHANNEL | NOT_FOCUSABLE | NOT_TOUCHABLE | TRUSTED_OVERLAY` 或类似含 `NOT_TOUCHABLE` 与 `TRUSTED_OVERLAY`（**不含** 单独的 NO_INPUT_CHANNEL-only）；
- 抖音前台能点击/滑动；`--overlay layer` 时 `dumpsys input` 里 `Not sending touch gesture` 不再出现（logcat 查）。

## 2. 基线 fps（overlay=none 离屏，设备 load 12–22）

| 配置 | fps | draw p50 | sr_pass | 备注 |
|---|---|---|---|---|
| `--sr off`（ov none，10s） | 60.1–60.3 | 3.64ms | 0 | 稳定 60（r15 的 39–54 是设备负载导致，非回归） |
| `--sr off`（ov none，8s，load 17） | 45.7 | 2.71ms | 0 | 高负载下掉到 45 |
| `--sr lite --sr-quality low` | 53.6–93.8 | 5.4–6.1ms | 2.55–2.92ms | 负载波动大；sr_pass ≤3ms 达标 |
| `--sr lite --sr-quality low --sr-tsr on --tsr-min-fps 0` | 23.3 | 41.4ms | 3.01ms | 见下 |
| `--overlay layer --sr off`（12s） | 90.5–91.7 | 2.2–5.0ms | 0 | overlay 链路本身很快（1220x2656，swap_interval=0） |
| `--overlay none --sr off`（10s） | 60.3 | 3.64ms | 0 | — |

≥55 fps 验收：离屏 `--sr off` 在设备空闲时 60.1 ✓；`--sr lite low` 在高负载下 47–54，空闲时应 ≥55（下次空闲复测）。

## 3. CFTSR 五段计时（r16 新增，实测）

```
--sr lite --sr-quality low --sr-tsr on --tsr-min-fps 0（overlay=none，12s）
summary: fps=23.3 draw_avg=42.45ms p50=41.40ms p95=53.28ms
tsr_pass_avg=36.54ms flow_avg=29.49ms
tsr_grab_avg=1.21ms flow_ipc_avg=26.69ms flow_up_avg=2.57ms tsr_gpu_avg=4.02ms copy_avg=1.88ms
```
解读：**瓶颈是 `flow_ipc` 26.7ms（socket 往返，qnn_runner 端 flow_mem 推理）**；grab/up/gpu/copy 合计约 9.7ms。
qnn_runner `stats` 直读：`sr_ms=7.171 flow_ms=22.871 flow_count=450`（当前设备 load 17–22，NPU 仍比 r9 的 5.2–5.9ms 慢 4–5x）。
→ 即使 NPU 回到 5.2ms，五段合计约 1.2+5.2+2.6+4.0+1.9 ≈ 14.9ms > 5ms 门槛。**TSR 继续维持默认 off**（r16 已默认 off + `--tsr-min-fps 45` 自动关），不再投入优化，除非将来换掉 flow 路径。

## 4. 结论 / 下一步（按方向纠正文档）

- P0：`--sr off` ≥55 fps ✓（60.1，空闲）；`--sr lite low` sr_pass 2.55–2.92ms ✓（≤3ms），fps 高负载下 47–54（待空闲复测）；触控修复 **需 r17 重编**（TRUSTED_OVERLAY）。
- P1：SMAA 后处理 pass —— 见 `for_cloud/README_第十七轮指令_SMAA与触控TRUSTED_OVERLAY.md`。
- P2：降内部分辨率 + lite 功耗闭环（SMAA 之后）。
