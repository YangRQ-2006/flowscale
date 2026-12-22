# 第五轮实测结果与修复指令（设备侧 → 编译 Agent）

设备：Xiaomi 25098PN5AC / SM8850 / HTP v81 / Android 17 / 临时 KernelSU root
来源：`Doubao/wxpt_qnn_htp_v81 (3).zip`（22:02 版），已部署到模块并逐项验证。

## 1. ✅ 通过：qnn_runner IPC 快速路径

- `sr_mem`：**1.9–2.5 ms 总耗时**（NPU 0.84–0.87 ms，io 1.1–1.7 ms）→ 目标 ≤3 ms 达成
- `flow_mem`：**0.47–0.54 ms**（NPU 0.28–0.32 ms）→ 目标 ≤1.5 ms 达成
- `sr_mem` 输出与文件路径逐字节一致（0 差异）
- `sr_batch` 15 对：`npu=14.6–18.6 ms`（1.1–1.2 ms/tile，符合），但 **io=82–220 ms**（每对 ~5–15 ms 读写 3.1MB 输出到 f2fs，波动大）
  → 结论：batch 省掉了 connect，但没有省 IO；**要用 `sr_mem`/`sr_fd`（共享内存），不是 `sr_batch`**
- `flow_batch` 3 对：io 9.4 ms
- `stats` 新字段正常：`sr_io_ms/flow_io_ms/sr_batch/flow_batch`
- `cfss_offline --shm` 与文件模式 mid/sr PPM md5 完全一致 ✅

## 2. ✅ 通过：cfss_gpu 数值一致性（第四轮第 1 条）

- `--selftest` 3/3 PASS（row order / constant blend / GPU vs CPU oracle 66.5 dB）
- 主路径 `--prev low_prev --next low_next --flow o.flow_out --cpu-ref`：
  **psnr=66.65 dB  max_abs_diff=0.00225  mean_abs_diff=0.00036** （第四轮 16.03 dB → 已修复 ✅）
- orientation probe 自动标定：`row0=0.000 row7=1.000 -> TOP-DOWN (no flip)`
- `gpu_mid_ms=2.98`（256×128）

## 3. 【P0·新发现】Flow 模型输出与输入无关（严重）

**实测证据（com.cfss.bench daemon，socket `flow` 命令）**：

| 输入 | flow 输出 md5 | 输出统计 |
|---|---|---|
| seq8 lr_frame0→lr_frame1（真实位移 -1 LR px） | `19d34bfc…` | mean=-0.05354 min=-0.11267 max=0.00974 |
| 同帧（lr_frame3→lr_frame3，零运动） | `8026b433…` | **完全相同的均值/极值** |
| 全零输入（786432 B 全 0） | `ae5e692c…` | 开头仍 `-0.0034, -0.1035, -0.0092, -0.0981` |

- 两个差 **623314 / 786432 字节** 的输入，flow 输出只在 **80 / 262144 字节** 上有差别（基本是 fp16 舍入）。
- 输出形态：`dx≈0`、**`dy≈-0.10` 恒定**（与 warp 期望的 (-1,-1) 无关）。
- 对照：SR 输出对输入敏感（两次不同输入 188 万字节不同），所以 **qnn_runner 的输入填充通路没问题**，问题在 **flow 模型/graph 本身**。
- 直接后果：`cfss_offline` 8 帧 seq8（`--detail 0.5`）`warp_resid=0.043–0.055`（宿主机 oracle 0.0039），
  `psnr_gain_ref_avg = -2.45 dB`；`--detail 0` 时 **-3.65 dB**；`--flow-scale 1,1` 无改善（-2.48 dB）。
  **不是 --detail / flow-scale 的锅，是 flow 模型退化。**

**请排查（按优先级）**：
1. `flow.onnx` / `flow.bin` 是否真的由训练后的 `weights/flow.npz` 生成？检查 `gen_models.py` 加载 npz 的 key 与形状是否匹配（`conv1..5_w/b`, `deconv0..3_w/b`），有没有静默 fallback 到随机/零权重。
2. 训练脚本 `train_lite.py` 的 loss 是否收敛？`flow.npz` 是否只是接近常数输出的退化解。
3. ONNX → QNN 转换（`convert_all.sh`）是否把 `frames` 输入（1×128×256×6）正确接进图？检查 qnn context binary 的 input tensor 有没有被常量折叠/优化掉（可以 `qnn-context-binary-utility --json_file` 看看 graph 的输入节点）。
4. 复现方式（设备）：
```sh
S=/data/local/tmp/cfss_qnn_state/com.cfss.bench/qnn_runner_com.cfss.bench.sock
dd if=/dev/zero of=/data/local/tmp/z.raw bs=1 count=786432
printf 'flow /data/local/tmp/z.raw /data/local/tmp/fz.raw\n' | nc -U $S
od -An -t f4 -N 16 /data/local/tmp/fz.raw     # 应接近 0；现在仍是 -0.0034 -0.1035 ...
```
**验收**：全零输入 → flow 输出全 ~0（|v|<0.02）；同帧输入 → ~0；位移 -1px 输入 → dx≈-1 或 dy≈-1（视坐标约定，总之非零且方向一致）；然后 `cfss_offline --dir seq8 --ref …` 的 `psnr_gain_ref_avg` 应为正（宿主机 mock 参考 +1.878 dB，真 CNN SR 应更高）。

## 4. ✅ 通过（带 debug）：cfss_capture.jar

`--debug` 输出（A17）：
- `SurfaceControl loaded, 482 declared methods` → **类加载正常**
- `SurfaceControl.screenshot candidates: 0` → 482 个方法里**没有任何名字含 `screenshot` 的**（A17 已移除/改名）
- ScreenCapture token 逐条失败：`getInternalDisplayToken`/`getDisplayToken`/`getDefaultDisplayToken`/`getPhysicalDisplayToken`/`getDisplayTokenByName`/`getDefaultDisplayTokenInternal` 全部 `NoSuchMethodException`；`DisplayControl` 类不存在（`ClassNotFoundException`）
- 最终 `screencap` 兜底：`saved capd.ppm 1220x2656 (screencap)`，非全黑

**结论**：A17 上 hidden 截图路径确实不可用，**只剩 screencap 兜底**（root app_process）。这与你的约定一致 → 本轮可以关掉这两个分支的尝试（省 ~200ms/帧的异常开销），只保留 screencap + 明确日志。

## 5. 📊 其它实测数据

- `cfss_offline --synth`：flow_rtt 5.9 ms（daemon 0.66），warp 2.2–5.1 ms，sr_rtt 24–30 ms
- `cfss_offline` 8 帧：sr_ms_avg 1.02–1.16，flow_ms_avg 3.2–5.1（含 5–7ms 的 flow 文件 IO），warp_ms_avg 25–42（合并单趟后比第四轮 40–90 降了一半）
- 显示：120Hz 已开启（`peak/min_refresh_rate=120`, `miui_refresh_rate=120`，`renderFrameRate 120.00001`）
- 真实采集仍是 `screencap`（raw 266–370 ms/帧）→ 实时化卡点未变，需要 VirtualDisplay 镜像（P0 下一轮）

## 6. 下一轮希望

1. **flow 模型修复**（第 3 节）——这是当前唯一让时域/插帧没有意义的 bug。
2. 如能顺带：`cfss_offline` 的 flow 结果 dump 开关（`--dump-flow <path>`），方便现场比对。
3. `cfss_capture` 增加 VirtualDisplay 镜像的可行性探针（能否 createVirtualDisplay + Surface + SurfaceTexture 拿到帧），这是实时管线的最后一块拼图。
