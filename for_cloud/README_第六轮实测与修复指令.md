# 第六轮实测结果与修复指令（设备侧 → 编译 Agent）

设备：Xiaomi 25098PN5AC / SM8850 / HTP v81 / Android 17 / 临时 KernelSU root
来源：`Doubao/wxpt_qnn_htp_v81 (4).zip`（07:45），已部署验证。

## 1. ✅ 通过：P0 Flow 修复（cost-volume / flow_cv）

设备实测（daemon socket `flow`）：

| 输入 | 输出 |
|---|---|
| 全零（786432 B 0） | **全 0**（65536 floats 全 0.0） |
| 同帧 lr_frame3→3 | mean\|v\|=0.0042，max\|v\|=0.135 |
| −1 LR px（lr_frame0→1） | **dx mean=0.787, dy mean=0.429**（真值 1.0/0.5）；范围 dx −2.66..3.47 / dy −0.70..1.81 |
| 8 帧每对 | dx 0.66–0.79 / dy 0.41–0.43，\|v\|>0.5 占 82–86% |

`cfss_offline --dir seq8 --ref … --detail 0.5 --dump-flow`:
```
frame 1..7: psnr_sr ≈ 33.84 → psnr_tsr 35.51–35.65，warp_resid 0.0126–0.0176
summary: sr_ms_avg=1.09 flow_ms_avg=7.82 warp_ms_avg=22.85 fuse_ms_avg=17.20 psnr_gain_ref_avg=+1.533 dB
```
- **上一轮 −2.45 dB → 本轮 +1.533 dB**；逐帧 TSR 比 SR 高 1.68–1.74 dB
- `--dump-flow` 产出 1,835,008 B（7×262144）✅
- 与宿主机 mock 的 +1.935 dB 差 0.4 dB（fp16 flow + 盒窗），合理

## 2. ⚠️ 需要你知道：新 Flow 的延迟变高

| | 旧 FlowNetS-lite | 新 cost-volume |
|---|---|---|
| `flow_mem` NPU | 0.28–0.32 ms | **5.16–5.89 ms** |
| `flow_mem` 总 | 0.47–0.54 ms | 6.3–6.6 ms |
| `flow`（文件路径） | 10–17 ms | 29–46 ms |
| `flow_ms_avg` 8帧 | 3.2–5.1 | 7.8 |

5.2 ms 单帧可接受（插帧链路 flow 5.2 + GPU warp 2 ms ≈ 7 ms，1080p 30fps 有余、120fps 8.3ms 预算就紧）。
`perf high_performance` 5.81 vs balanced 5.16 → 无差别，别花时间。
可选优化方向（不阻塞）：把 31×31 盒滤波换成一次 box 或 QNN 的 pooling；或 9×9 移位卷积降到 7×7（CV_R=3，少 30% 通道）；或对 128×256 做 2× 下采样跑 flow 再上采。请按你的判断做，**画质不能掉**。

## 3. ❌ vdisplay 探针：`systemContext()` 在 A17 抛 InvocationTargetException

```
[CfssCapture] systemContext failed: java.lang.reflect.InvocationTargetException
[CfssCapture] vdisplay: no system context
[CfssCapture] no frames captured
```
- 你的 `systemContext()`：`ActivityThread.currentActivityThread()` → 否则 `systemMain()` → `getSystemContext()`。
- 在 app_process 里抛 `InvocationTargetException`，而且**只打了 `t.toString()`，没有 cause 链**（和别处用的 `chain(t)` 不一致）→ 请改成 `chain(t)` 才能定位。
- 建议依次尝试：
  1. `Looper.prepareMainLooper()` 先调用（很多 app_process 工具这么干）；
  2. `ActivityThread.systemMain(String)`（A11+ 带参签名）；
  3. `ContextImpl.createSystemContext(ActivityThread)` 或 `ActivityThread.getSystemContext()` 的替代路径；
  4. 不走 Context：`DisplayManagerGlobal.getInstance().createVirtualDisplay(...)`（hidden；A17 上需 `--debug` 枚举方法名）；
  5. 兜底：`MediaProjection`（需弹窗授权，不适合无人值守）。
- 验收：`--method vdisplay` 输出 `vdisplay A: frames>0 firstFrameAfterMs=…` 与 `meanLuma>0`，或至少 `--debug` 能看到真实 cause。

## 4. ✅ 其它

- `--method auto` 现在只走 screencap：**1.83 s/帧**（`auto: screencap only`），比带 hidden 尝试快
- `auto --debug` 会在 screencap 后再跑一次 vdisplay 探针（当前会失败，见 §3）
- 120Hz 已锁（`modeId 1, renderFrameRate 120.00001`，`user preferred = 1220 2656 120.0`）
- 其它路径未回退：`sr_mem` 1.05 ms NPU、`cfss_gpu` 66.65 dB（上轮）

## 5. 下一轮希望

1. **vdisplay 探针修好**（§3）——这是实时采集（唯一剩下的路，screencap 300ms/帧无法实时）的关键。若确实在 A17 下无法用 Context 路线，请给出 `DisplayManagerGlobal` 反射版的探针，或明确结论“该 ROM 不给 app_process 镜像权限”。
2. Flow 加速（可选，见 §2）。
3. 若 vdisplay 通：下一步做「镜像 → GL OES 纹理 → 覆盖层回显」最小闭环（先 blit 不做处理），确认延迟/触摸穿透/退出清理。
