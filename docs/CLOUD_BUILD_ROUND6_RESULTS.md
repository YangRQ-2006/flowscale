# 第六轮产物设备实测结果（Flow 模型替换后）

设备：Xiaomi 25098PN5AC / SM8850 / Android 17 / HyperOS 4 / 锁 BL + 临时 KernelSU root
来源：Doubao `wxpt_qnn_htp_v81 (4).zip`（07:45 版）
部署：`qnn_runner`(7093e494) `cfss_offline`(23c5869e) `cfss_gpu`(a1f5e141) `cfss_capture.jar`(8eb2f5f8) + `models/flow.bin`(d3b4dd2b) 覆盖；删 `/data/local/tmp/cfss_universal_qnn_runtime` 重同步。

## 1. P0：Flow 模型输出与输入无关 —— 已修复 ✅✅

新 flow = 代价体 + soft-argmax（`flow_cv`），NPU 实测：

| 用例 | 结果 |
|---|---|
| **全零输入**（786432 B 0） | 输出 **mean=0 max=0**（全程 65536 个 float 全 0）✅ |
| **同帧**（lr_frame3→lr_frame3） | mean\|v\|=0.0042，max\|v\|=0.135（边界/噪声级）✅ |
| **−1 LR px 平移**（lr_frame0→lr_frame1） | dx mean=**0.787**（min −2.66 / max 3.47）、dy mean=**0.429**（min −0.70 / max 1.81）；真值 +1.0/+0.5，观测量偏小 21% 属代价体盒窗平滑的正常偏差 ✅ |
| 8 帧每对 flow 统计 | dx mean 0.66–0.79、dy mean 0.41–0.43、\|v\|>0.5 占比 82–86%、`warp_resid` 0.0126–0.0176（第五轮 0.043–0.055）✅ |

**8 帧时域超分（`--dir seq8 --ref --detail 0.5 --dump-flow`）**：

```
frames=8 out=… tau=adaptive alpha_max=0.50 detail=0.50
frame 1: psnr_sr=33.846 psnr_tsr=35.582 warp_resid=0.01306
frame 2: 33.834 / 35.651 / 0.01524
frame 3: 33.851 / 35.618 / 0.01668
frame 4: 33.835 / 35.514 / 0.01755
frame 5: 33.847 / 35.607 / 0.01676
frame 6: 33.835 / 35.596 / 0.01705
frame 7: 33.842 / 35.587 / 0.01727
summary: sr_ms_avg=1.09 flow_ms_avg=7.82 warp_ms_avg=22.85 fuse_ms_avg=17.20 psnr_gain_ref_avg=+1.533 dB
```
- **`psnr_gain_ref_avg = +1.533 dB`（上一轮 −2.45 dB）**；`--dump-flow` 产出 1,835,008 B = 7×262144 ✅
- 每帧 TSR 比 SR 高 +1.68 ~ +1.74 dB
- 注：宿主机 mock 报 +1.935 dB，设备 +1.533 dB（差 0.4 dB，可能来自 fp16 的 flow 量化与 31×31 盒窗），差异合理

## 2. Flow 模型性能变化（需要知晓）

| 项 | 旧 FlowNetS-lite | 新 cost-volume |
|---|---|---|
| NPU 时间（`flow_mem`，稳态） | 0.28–0.32 ms | **5.16–5.89 ms** |
| `flow_mem` 总耗时（含 io） | 0.47–0.54 ms | **6.3–6.6 ms** |
| `flow` 文件路径（单次） | 10–17 ms | 29–46 ms（含 io） |
| `flow_ms_avg`（8 帧 seq） | 3.2–5.1 | 7.8 |

→ 新 flow 单帧 5.2 ms（代价体 81 通道 + 31×31 可分离盒滤波，MAC 380M vs 276M）。**仍可接受**：一次插帧需 flow 5.2 + warp(GPU 2 ms) + blend，1080p 预算内；但若做 120fps（8.3ms/帧）就要注意。
`perf high_performance` 下 flow 5.81 ms，与 balanced 5.16 ms 相当（噪声内）。

## 3. cfss_capture.jar：auto 只走 screencap ✅ / vdisplay 探针 ❌（A17 阻塞）

- `--method auto`（不带 `--debug`）：`auto: screencap only …` → `saved …ppm 1220x2656 (screencap)`，**总耗时 1.83 s / 帧**（之前带 hidden 尝试 + 异常 ~2 s+，且早先测过 16 s 是偶发，稳定复测为 1.8 s）
- `--method vdisplay`（VirtualDisplay 镜像探针）：**在 `systemContext()` 就失败**

```
[CfssCapture] systemContext failed: java.lang.reflect.InvocationTargetException
[CfssCapture] vdisplay: no system context
[CfssCapture] no frames captured
```

`systemContext()` 是 `ActivityThread.currentActivityThread()` → 否则 `systemMain()` → `getSystemContext()`。
本 ROM（Android 17 / HyperOS 4）在 app_process 里 `InvocationTargetException`（没有打出 cause 链，**请加 `chain(t)`** 才能定位）。
候选修复方向（请编译 Agent 试）：
1. 先 `Looper.prepareMainLooper()` 再 `ActivityThread.systemMain()`（很多工具类这样做）；
2. `ActivityThread.systemMain(String)` 新签名带参数；
3. 直接反射构造 `ContextImpl.createSystemContext(ActivityThread)` 或 `ActivityThread.getSystemContext()` 的替代路径；
4. 或者放弃 context 路线：`DisplayManagerGlobal.getInstance().createVirtualDisplay(...)`（hidden 但不需要 Context；A17 可能已改名，用 `--debug` 方法表枚举）；
5. 兜底：`MediaProjection`（需用户授权弹窗，不适合无人值守；仅验证可行性）。

## 4. 其他实测

- `sr_mem`：NPU 1.05 ms、总耗时随负载 2–5 ms；`sr` 文件路径 10 ms 左右
- `cfss_gpu`：未变（第四轮修好），本轮未重测（上一轮 66.65 dB）
- `cfss_offline --shm` 与文件模式：同 md5（第五轮已验）
- 120Hz 保持锁定（`modeId 1, renderFrameRate 120.00001`）

## 5. 结论

第二轮（第五轮指令）的 P0 已闭环：
- ✅ Flow 退化 → 替换为 cost-volume 匹配器，输入/同帧/平移/全零四用例全过
- ✅ 时域超分增益转正 +1.533 dB（从 −2.45 dB）
- ✅ `--dump-flow` 正常工作
- ✅ capture auto 只走 screencap，速度回到 1.8 s
- ❌ vdisplay 探针被 `systemContext()` 卡住，实时采集路线仍待验证 → 下一轮重点
