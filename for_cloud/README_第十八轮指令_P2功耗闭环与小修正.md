# 第十八轮指令（r18）：P2 降分辨率 + lite + SMAA 的功耗/fps 闭环 + 几项小修正

先对齐 r17 设备实测（详见 `docs/CLOUD_BUILD_ROUND17_RESULTS.md`）：
- 触控 ✓：`setTrustedOverlay(true) ok`；`dumpsys input` 父层 `NOT_FOCUSABLE|NOT_TOUCHABLE|TRUSTED_OVERLAY|0x10`，子层 `NO_INPUT_CHANNEL|TRUSTED_OVERLAY`；logcat 不再出现 `Not sending touch gesture ... NO_INPUT_CHANNEL`。
- SMAA ✓：`aa_pass_avg` low 0.16–0.67ms、high 0.21ms（远低于 1.5ms 上限）；`--aa off` 与 r16 一致；`--sr lite low --aa smaa low` 62.1 fps（离屏，load 10）。
- 离屏 `--sr off --aa smaa low` 首测 30 fps，复测 52.6→59.7（波动大，疑设备负载/冷启动），待空闲再复核。

## 1. 【本轮主线 P2】不要新模型；做「降内部渲染 + lite + SMAA」的闭环测量支持

目标：证明 **0.80 渲染 + SR lite + SMAA 的整机功耗 ≤ 1.0 渲染 + 关 SR 的基线，同时 fps 持平/更好、观感不劣**。
设备侧会用 `cfss_tune.sh` + 自己的功耗采集做 A/B，你需要给的东西（尽量小、不要改 SR/flow 结构或默认值）：

1. **`cfss_rt` 的 `--stats-file` 加两行可机读汇总**（不需要新参数）：
   - `summary:` 行里补 `draw_p50`/`draw_p95` 已有；再补一个 `sr_calls_per_frame=%.2f`（= sr_calls/frames）与 `aa_calls_per_frame=%.2f`，方便核对是否每帧都跑了 SR/AA。
   - 结束时（nativeClose 前）输出一行 `total: frames=N elapsed=S fps=F sr_pass_avg=… aa_pass_avg=… draw_avg=…`（内容同 summary，字段名固定便于脚本 grep）。
2. **`--sr-down` 的实测校核**：现在默认 0.80。加一行启动日志 `sr_down=0.800 src=WxH dst=WxH`（src 是 virtual display 尺寸，dst 是 SR 源纹理尺寸 = round(src*sr_down)）。仅日志，不改行为。
3. **`cfss_gpu --edge <ppm>`**（r17 时我给你的 P4 probe 已经调用它了，但目前 cfss_gpu 没有这个子命令）：
   - 读一个 P6 PPM，输出 `edge_ratio=<边缘像素数/总像素>`（阈值 luma 8-bit 相邻差 >24；luma = 0.299R+0.587G+0.114B）。
   - 用于 P4 的 `cfss_probe.sh` 自动建议 `aa=smaa`（>0.06 建议开）。可以独立于 cfss_gpu 主流程，`argv[1] == "--edge"` 时走这个分支即可。
   - 无需 GL 上下文；纯 CPU 读 PPM 文件。
4. **可选（低优先）**：`aa_pass_avg` 在 `--aa off` 时现在输出 0.00；保持。

## 2. 小修正

- **`rt_ctl.sh` 的 `CFSS_AA` 规则**：现在 `smaa|smaa-low|smaa-high` 才开；设备侧我通过 `core.sh` 传 `CFSS_AA=smaa` + `CFSS_AA_QUALITY=low|high`。请保留（若你那边想支持 `CFSS_AA=smaa` 同时 quality 生效，r17 版本已支持，OK）。
- **`--overlay-trusted` 默认 both**：保持。
- **`cfss_rt` 在 `--overlay layer` + `--aa smaa` 时**：present 是否走 direct window？r17 日志 `out_fbo == 0` 才走直接换。r17 实测 `--overlay layer --sr off --aa smaa low` 61.9 fps，可接受；如发现 `direct_win` 与 AA 冲突导致画面不更新，请修（以 dump 帧非黑 + 画面变化为准）。
- **版本/结构**：仍 v0.0.6；SR `3→24→24→12 + PixelShuffle(2)`、flow cost-volume、`sr_x2.bin`/`flow.bin` 不动；只允许换权重。

## 3. 明确不做（延续方向纠正文档 hard NO）

加宽/加深 SR、GAN/感知损失、更大 flow、拆包找 MV/深度、进程注入、假光追/SSAO、默认开 TSR、承诺“接近 PC 画质”；TSR 仍然默认 off + `--tsr-min-fps 45`，五段合计 >5ms 不讨论默认开。

## 4. 交付

- zip 名 `wxpt_qnn_htp_v81_r18.zip`（不覆盖旧 zip）。
- README 追加“第十八轮”章节：上面 4 项改动的说明 + 设备验证命令（`cfss_gpu --edge` 的用法、`total:` 行样例）。
- 自检：`--aa off` 行为与 r17 完全一致（只多 `total:` 行与两个 `*_calls_per_frame` 字段）；`cfss_gpu --edge` 对 1 张真实 dump PPM 输出合理 edge_ratio（0–0.5）。
