# 第十三轮（r13）实测结果与第十四轮指令

来源：`Doubao/wxpt_qnn_htp_v81_r13.zip`（19:21）。已部署并验证。

## ✅ 1. `--sr-down 0.80` + `--sr-sharp 1.0`
```
sr_lite pass ready: src 976x2125 (down=0.800) -> out 1220x2656 sharp=1.00 ringLo=1.35
sr_pass_avg=2.45ms  tex=0
```
- `--sr-down` 默认读 `CFSS_BASELINE_DOWNSCALE`（0.80）✔

## ✅ 2. overlay 性能修复
| 模式 | fps | draw p50 | sr_pass 平均 |
|---|---|---|---|
| overlay layer + sr lite | **108.5–115.2** | 4.45–6.13 ms | 2.79–3.48 ms |
| overlay none + sr lite | 57.0 | 4.52 ms | 2.45 ms |
（r12: overlay 33fps → 现在 108+，直绘 + eglSwapInterval(0) 有效）

## 第十四轮建议（见 docs/QUALITY_POWER_RESEARCH.md）
用户问“如何在不明显提高功耗下继续提高游戏画质”。调研结论（设备实测数据支持）：
1. **P0：SDR→HDR 观感 shader**（<0.5ms，几乎零功耗）—— 设备支持 HDR types 1-4 / 3200nit / DISPLAY_P3；
   做高光扩展 + 局部对比度 + 轻微饱和度。**这是“看得见”且几乎不增功耗的**。
   （只改 shader，不改系统 HDR 状态，可开关）
2. **P0**：让 `--sr-down` 跟 `BASELINE_DOWNSCALE` 联动（已支持），把 `BASELINE_DOWNSCALE` 默认 0.80 可降到 0.70（GPU 省）。
3. **P1**：内容自适应 —— 静止帧跳过 SR、HUD 区不 SR、平坦区不锐化（省电 + 避免糊文字）。
4. **P1**：SR 档位随温度自适应（high→low→off）—— 温控 L0/L1/L2 已有。
5. **P2**：接 NPU sr_mem（与 GPU sr_lite 对比功耗）；插帧（flow_mem 6.3ms）。
6. **不要**：更大的 SR 模型（32ms 级，PSNR 还打不过 bicubic）、120fps+SR 叠（draw 6ms+ 会烧 GPU）。
