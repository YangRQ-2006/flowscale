# 第二十轮指令（r19）：flow 轻量化（插帧实时的唯一瓶颈）+ `--fg` 保护

r18 设备实测（`docs/CLOUD_BUILD_ROUND18_RESULTS.md`）：
- `--fg off` 与 r17 一致 ✓。
- `--fg on` 链路通（`fg pass ready ... npu=connected`、`fg_calls=215`、中间帧渲染+present、无 glError），
  但 `flow_ipc_avg 28ms`（`qnn_runner stats: flow_ms=23.232`）→ `fg_pass 40ms` → **21 fps**（`--overlay layer` 18.4 fps）。
- 当时设备 load 16、GPU 160MHz、电池放电；r9 时 flow_mem 5.2–5.9ms。
- 结论：**瓶颈 = NPU flow 推理 23ms**。插帧要实时，必须先把 `flow_mem` 压到 <5ms（游戏/视频负载下）。

## 1. 【主线】flow 轻量化（目标 flow_mem ≤5ms @ 负载）
现在的 flow 是 cost-volume gen2（256×128 网格）：luma 1×1 → 9×9 移位 conv → 1→81 → 可分离 31×31 盒滤波 → softmax → soft-argmax。
代价主要在：81 通道 × 31×31 可分离盒滤波（两遍 31-tap depthwise conv）。可选削减（按收益排序）：

- **A. 网格减半**：FLOW 256×128 → **128×64**（`gen_models.py` 的输入 `frames` 改 1×64×128×6，输出 1×64×128×2；
  `cfss_rt` 的 `tsr_grab_lowres` / `g_lr_*` / `FLOW_FW/FH` 改 128×64；`cfss_offline` / `qnn_runner` 的 flow 形状同步）。
  MAC 直接 /4，且盒滤波的像素数也 /4。**flow 精度会略降**（位移精度 2× 粗），但对插帧够用（maxflow 64 输出像素级）。
- **B. 盒滤波半径 31→15（或 9）**：`gen_models.py` 里 `radius=15/7`。31×31→15×15 是 /4。
- **C. 位移范围 9×9→5×5（±4→±2）**：shift conv 通道 81→25，cost-volume 的后续所有 81 通道操作 /3.2。
- **D. luma 1×1 conv 保留**（必要）。
建议 A+B+C 一起做（256×128→128×64、31→15、±4→±2），MAC 降到 ~1/12–1/16；先做 A（改动最小）。

**注意**：改流形状要同步 4 处：`gen_models.py`（导出 flow.onnx）、`convert_all.sh`（转 `flow.bin` + `flow_v79.bin`）、
`qnn_runner.c`（`flow_mem` 的输入/输出字节数、`frames [1,H,W,6]`、`flow [1,H,W,2]`）、
`cfss_rt_jni.c`（`FLOW_FW/FLOW_FH`、`g_lr_*` 大小 3×W×H float、`g_flow_data` 2×W×H、shm 总字节 `W*H*6 + W*H*2`）、
`cfss_offline.c`（flow 网格）。**不要改 `sr_x2`**。

**验收**：设备上 `qnn_runner stats` 的 `flow_ms`（`flow_mem` 纯 NPU）在**同一负载条件**下 ≤5ms；
`cfss_rt --overlay none --sr off --fg on` 的 `flow_ipc_avg ≤5ms`、`fg_pass_avg ≤8ms`、`fps ≥ 40`（离屏）。
离屏 + `--sr lite`：`sr + fg` 仍 ≥ 30fps。

## 2. `--fg` 的保护与统计（小改）
- `--fg-off-if-slow <fps>`（默认 30，0=不启用）：像 `--tsr-min-fps` 一样，fps 连续 2s 低于阈值 → 运行时关 fg（并 log + stats 行 `fg auto-off @frame=N`）。
- stats 新字段 `fg_present=N`（中间帧成功 present 次数，`fg_present_mid()` 返回 1 的次数），便于确认“真的多送了一帧”。
- 保留 `--fg off` 默认；`--fg on` 仍由 `rt_ctl.sh` 的 `CFSS_FG=on` + 插件 `FEATURE_FRAMEGEN=1` 驱动（设备侧已置）。

## 3. hard NO（沿用）
不加大网络（SR/flow 都只减不加）、不做 GAN、不默认开 TSR、不搞注入/拆包拿 MV。

## 4. 交付
- `wxpt_qnn_htp_v81_r19.zip`；README 追加“第十九轮（flow 轻量化）”章节含 `flow_ms` 数字对比。
- 版本仍 v0.0.6。
