# 第十八轮（r18）设备实测结果：帧生成（frame generation）接入 cfss_rt

来源：`Doubao/wxpt_qnn_htp_v81_r18.zip`（12-25 11:23）。产物：cfss_rt.jar `d1383c8a…`、libcfss_rt.so `fa48fe4b…`、rt_ctl.sh `b10e5eaf…`（云端版）。
已部署到 `/data/adb/modules/cfss_universal/backends/qcom_npu/`（r17 备份 `/data/local/tmp/r17_backup/`）。

## 1. 编译结果 ✓
- 云端编出 `cfss_rt.jar`（dexdump 有 `nativeGetFgMs`）+ `libcfss_rt.so`（strings 有 `fg pass ready` / `nativeGetFgMs`）。
- 设备侧把云端 `rt_ctl.sh` 的 2 处丢键补回：`--seconds ${CFSS_RT_SECONDS:-86400}`（否则 10 秒退出）、`CFSS_FG` 默认改 `on`。

## 2. `--fg off` 回归 ✓（与 r17 一致）
```
--overlay none --sr off --aa off --fg off 8s
summary: fps=88.1 draw_avg=4.58ms sr_pass_avg=0.00 aa_pass_avg=0.00 fg_pass_avg=0.00ms fg_calls=0
```
只多了 `fg_pass_avg=0.00ms fg_calls=0` 两个字段。

## 3. `--fg on` 实测

### 3a. 无 NPU flow（默认找错 sock = com.cfss.bench 旧 sock）
```
npu flow init rc=-1  →  fg pass ready: mode=mid res=1220x2656 maxflow=64.0 flow=256x128 npu=OFF
summary: fps=87.8 fg_pass_avg=2.88ms fg_calls=878 flow_avg=0.00
```
→ fg 资源/着色器正常（2.88ms/帧）；npu=OFF 时 `tsr_run_flow()` 返回 0 → 不 present 中间帧（**安全降级，画面不变**）。

### 3b. NPU flow 连上（`--npu-sock .../com.ss.android.ugc.aweme/...sock`，qnn_runner pid 31492）
```
fg pass ready: mode=mid res=1220x2656 maxflow=64.0 flow=256x128 npu=connected
summary: frames=215 elapsed=10.0s fps=21.4 draw_avg=45.82ms fg_pass_avg=40.12ms flow_avg=31.58ms
tsr_grab_avg=0.00 flow_ipc_avg=28.03 flow_up_avg=… tsr_gpu_avg=… copy_avg=…
qnn_runner stats: flow_ms=23.232  flow_io_ms=3.041  flow_count=214   (perf_profile=balanced)
```
- **链路通了**：NPU flow + warp + present 中间帧都在跑（fg_calls=215 = 每个源帧 1 个 mid）。
- **但太慢**：`flow_ipc_avg 28ms`（qnn_runner 的 `flow_mem` 纯 NPU 23ms）+ `fg_pass 40ms` → **21 fps**（`--overlay layer` 下 18.4 fps，无 glError / 无崩溃）。
- 当时设备：load 16、GPU 160MHz（最低频）、电池 385mA 放电；r9 时 flow_mem 是 5.2–5.9ms。→ 与 TSR 同一瓶颈：
  **NPU 在被负载/降频时 flow 推理 23ms，帧生成不达实时**。

## 4. 结论
- 帧生成代码路径已打通（`--fg on` → 中间帧渲染 + 二次 present），`--fg off` 与 r17 一致，无 NPU flow 时安全降级。
- **当前不算“可用”**：瓶颈在 NPU flow（23ms）。要实时需先让 flow 在游戏/视频负载下 <5ms：
  - flow 模型是 cost-volume 版（r6 换的），556M MAC 的 SR 才 ~1–3ms；这版 flow 比 SR 重很多。
  - 下一步只能降低 flow 成本：缩小 flow 网格（如 128×64）、减少 cost-volume 位移范围/盒滤波半径（改 `flow.bin` 结构 → 要重转 QNN），
    或改用更小的 flow 模型（例如分辨率减半 + 2 级粗到细）；**不是本轮的代码问题**。
- 设备侧 `rt_ctl.sh` 已保留 `--fg on`（FEATURE_FRAMEGEN=1 时自动），但实际 fps 低；建议先 `CFSS_FG=off` 用回 r17 的 SR+SMAA 档。

## 5. 建议云端（r19 候选）
1. **flow 轻量化**（唯一能让插帧实时的路）：目标 `flow_mem < 5ms` @ 游戏负载。
   - 方案 A：flow 输入网格从 256×128 降到 128×64（cost-volume 的 MAC 直接 /4）；
   - 方案 B：cost-volume 的 31×31 盒滤波改为 2 次 9×9 或更小的可分离卷积；位移范围 9×9→5×5；
   - 方案 C：每次 flow 只算 1 次（隔帧）+ 复用。
   - 任一方案改完需重转 `flow.bin`（`gen_models.py` + `convert_all.sh`），再在设备上量 `flow_mem`。
2. 让 `cfss_rt` 的 `--fg` 支持 `--fg-off-if-slow <fps>`（低于阈值自动关 fg，像 `--tsr-min-fps`）。
3. 同时把 `--fg on` 的中间帧 present 成功与否记入 stats（新字段 `fg_present`），便于确认。
