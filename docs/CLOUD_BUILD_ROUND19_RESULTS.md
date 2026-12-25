# 第十九轮（r19）设备实测：flow 轻量化后插帧可跑

来源：`Doubao/wxpt_qnn_htp_v81_r19.zip`（12-25 17:52）。产物：cfss_rt.jar `a3fa2ac0…`、libcfss_rt.so `555de225…`、
models/flow.bin `e7c7dc31…`（140 264 B，128×64 网格）、flow_v79.bin、cfss_offline；qnn_runner `7093e494…` 不变。
已部署到 `/data/adb/modules/cfss_universal/backends/qcom_npu/`（r18 备份 `/data/local/tmp/r18_backup/`）。

## 1. flow 轻量化生效
`qnn_runner stats`（aweme sock，新 flow.bin）加载成功 `flow_loaded=1`；`cfss_rt` 日志：
```
fg pass ready: mode=mid res=1220x2656 maxflow=64.0 flow=128x64 npu=connected
```
NPU flow（`flow_mem`）耗时：**r18 23.2 ms → r19 ~3.4–4.3 ms**（约 1/6）。

## 2. 关键实测（设备 load 16–18，GPU 160–222MHz）

| 配置 | fps | flow_avg | fg_pass | fg_calls/present | sr_pass |
|---|---|---|---|---|---|
| `--overlay layer --sr lite --fg on`（core 拉起，17:56） | 40.6 | 4.2ms | 14.7ms | 2265 / 2264 | 3.8ms |
| `--overlay layer --sr lite --fg on --fg-off-if-slow 0`（手动） | 31.7 | 4.0ms | 11.0ms | 317 / 316 | 2.5ms |
| `--overlay none --sr off --fg on --fg-off-if-slow 0`（手动 10s） | 44.3 | 3.4ms | 7.8ms | 443 / 0（离屏无 swap） | 0 |

- **`fg_present > 0` 且 ≈ fg_calls** → 中间帧真的被 present 了（每源帧 1 个 mid + 1 个 cur，输出帧数约 2×）。
- 无 glError；`native failures` 全 0。

## 3. 设备侧发现并修掉的问题

1. **`--fg-off-if-slow` 默认 30 冷启动误伤**：cfss_rt 启动前 2 s 冷启动 fps 14 → 触发 `fg auto-off @frame=35`，
   之后整个运行期 fg 被关（`fg_calls=35/301`）。→ `rt_ctl.sh` 改为默认传 `--fg-off-if-slow 0`（不自动关）；
   要开用 `CFSS_FG_OFF_IF_SLOW=<fps>` 显式设。
2. **NPU sock 找错**：`findNpuSock()` 遍历 `/data/local/tmp/cfss_qnn_state` 第一个 sock，捡到残留的 `com.cfss.bench`
   → `npu flow init rc=-1`，fg 静默降级（npu=OFF）。→ core `cfss_rt_apply` 显式传 `CFSS_NPU_SOCK=/data/local/tmp/cfss_qnn_state/<pkg>/qnn_runner_<pkg>.sock`；
   并删掉残留的 `com.cfss.bench` sock 目录。
3. **cloud rt_ctl.sh 再次丢键**：`--seconds ${CFSS_RT_SECONDS:-86400}`、`CFSS_FG` 默认 on 被云端覆盖回默认（10s 退出 / fg off）。
   设备侧已重新补回。

## 4. 结论
- **插帧在 overlay 可见路径上能跑了**：flow 4ms、fg_pass 7.8–14.7ms，`--sr lite + --fg on` 40.6 fps（负载低时）；
  手动 31.7 fps（load 16–18）。距 60 fps 还差一点，但已从"不可用(21fps)"变成"可跑"。
- 下一步（r20 可选）：把这 10–14 ms 的 fg_pass 再压：
  - fg_pass 里含 grab(blit+readPixels 128×64) + flow ipc(4ms) + upload + mid pass + copy + 2nd present；
  - 可选：fg 与 SR 二选一时优先 SR（`--fg-only-when-sr-off`）；或 fg 隔帧（每 2 源帧 1 个 mid，省一半 flow）。
