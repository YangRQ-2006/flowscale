# 第十四轮指令：如何真正“增加画面细节”（不是拉锐化/饱和度）

用户反馈：`--sr-sharp`/饱和度只是把已有对比放大，不算“增加细节”。调研结论见 `docs/DETAIL_GAIN_RESEARCH.md`。
一句话：**单帧 + 锐化永远不可能真的增加细节；能增加细节的是“时域多帧累积（CFTSR）”和“更强的 SR 模型”。**

## 请做（优先级从高到低）

### P0：把 CFTSR（时域超分）接进 `cfss_rt` —— 唯一已在设备验证的“真增细节”方法

本机已有验证数据（`cfss_offline --dir seq8 --ref --detail 0.5`）：**psnr_gain_ref_avg = +1.533 dB**（对照 HR 真值），
每帧 TSR 比 SR 高 1.68–1.74 dB。算法实现在 `pipeline/cfss_offline.c`（`warp_history_hr2` / box_blur / 融合 / `detail` 回注）。

要在 `cfss_rt` 里做（GPU shader + NPU flow）：
1. **状态**：保留上一帧的 TSR 输出（RGBA16F 纹理）+ 上一帧方差图（R16F 纹理），尺寸 = 输出分辨率。
2. **每帧**：
   - 取 `flow_mem`（128×256×6 f32，前后 LR 帧；已有命令 `flow_mem <shm>`，6.3ms）；
   - `warp` shader：用 flow（上采样到输出网格，尺度按 W/FW、H/FH）把 prevTSR + prevVar 重投影到当前时刻；
   - `fuse` shader：d = |SR_cur − warped|（5×5 局部均值，用 9-tap/分离近似即可）；
     w = aMax·1/(1+(d/τ)²)·1/(1+0.5·var/τ²)（τ 自适应：1.2×mean|SR−warped| 钳 [0.010,0.060]；aMax 0.5）；
     TSR = w·warped + (1−w)·SR；var_cur = 0.85·warped_var + 0.15·|SR−TSR|²/3；
   - `detail` 回注：TSR += k·(SR − blur5(SR))，k=0.5；
   - **防鬼影**：3×3 邻域 min/max clamp 历史（对 warped 的值限制在邻域 min/max ± 一点余量）；
     HUD 掩码内直接 uOrig（不参与融合）；遮挡/越界 valid=0 时 w=0。
3. 输出：TSR 作为最终帧（送 overlay / dump）。`--sr-tsr` 开关（默认开，可与 sr_lite 二选一或叠加）。
4. 统计：加 `tsr_ms`、`psnr`（如有 ref）。

**成本估算**：flow_mem 6.3ms + warp/fuse GPU ~2–3ms ≈ 9–10ms/帧（+ 现有 sr_lite low 2.5ms → ~12ms，仍在 16.6ms 预算内）。
若做起来太重，可先只做 warp+fuse（不加 detail、不加 var），再逐步加。

### P1：SR 模型太弱（31.43 dB < bicubic 31.85 dB）—— 换模型/训练

现在的 `sr_x2`（8,484 参数、45 张 DIV2K、L1、残差 ESPCN）**PSNR 比 bicubic 还低 0.41 dB**，不可能“增细节”。
- 换更强的网络（EDSR/RCAN 类 或 ESPCN 加宽），用**感知损失（VGG）或 GAN** 训练 —— 那才会“多出细节”（感知质量）。
- 数据换成游戏/视频帧（DIV2K 是自然图像，跟游戏不一样）。
- 代价：NPU 时间会上去（当前 256×256→512×512 1.05ms/tile，1080p 15 tile = 16ms）。
  → 建议只在低帧率场景（30fps/视频/静止）或小分辨率 tile 上用大模型；60fps 游戏走 P0 的时域路线。
- 若不方便训练：至少把 `--sr-down` 与 GameManager `BASELINE_DOWNSCALE` 对齐（0.8），让 SR 的输入**真的**是低清
  （游戏以 0.8× 渲染时，屏幕帧 = 0.8× 放大，细节本来就在那里）。

### P2：HDR / 色深（可选，看源）
- 设备支持 HDR types 1–4、3200 nit、DISPLAY_P3。如果游戏/视频本身是 HDR，overlay 改成 HDR dataspace（BT2020/PQ）能显真细节；现在 overlay 是 SDR RGBA8。

### 不要做
- 继续加大 unsharp / 饱和度（只会 halo、过冲、假细节）。
- 帧内自相似 SR（成本高、易错）。

## 验收
1. `cfss_rt` 里 `--sr-tsr`（时域）跑起来：dump 与截图对比同一帧的 `--sr off` vs `--sr lite` vs `--sr-tsr`，
   看文字/纹理边缘是否更清晰（不是锐化糊）。
2. 打印 `tsr_ms` 与每帧耗时，确保 < 16.6ms 总预算。
3. 最好有 HR 真值（可用 `gen_seq8` 生成的 seq8）离线对比 PSNR（预期 +1.5 dB 左右）。
