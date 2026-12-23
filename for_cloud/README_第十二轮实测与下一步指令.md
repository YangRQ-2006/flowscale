# 第十二轮（r12）实测结果与第十三轮指令

来源：`Doubao/wxpt_qnn_htp_v81_r12.zip`（18:21）。已部署并验证。

## ✅ 1. sr_lite low 性能修复生效

| 模式 | fps | draw 平均 | sr_pass 平均 |
|---|---|---|---|
| `--sr off` | 39–54 | 2.5–4.5 ms | — |
| `--sr lite`（默认 low） | 46.9 | 6.08 ms | **2.51 ms** |
| `--sr lite --sr-quality high` | 50.2 | 15.95 ms | 13.24 ms |
- `sr_lite quality=low (5-tap bilinear + unsharp + anti-ring (fast))`；`uRingHi=-1` 正常（fast 路径）
- `tex=0 swap=0`，dump mean 56.3 / nz 81.0%，overlay 截图画面正常
- `sr_pass_avg` 已进 stats/summary

## ✅ 2. 已在设备侧接入模块生命周期（不需要云端）

`common/core.sh`：`cfss_apply_backends` → `cfss_rt_apply`（→ rt_ctl.sh start）；`cfss_stop_backends_only`/`cfss_stop_package` → `cfss_rt_stop`。
`rt_ctl.sh` 改为读 context.env（CFSS_CONTEXT_FILE / 自动找），`CFSS_HUD_MASKS` 相对名按插件目录解析。
端到端：进抖音 → backend started → cfss_rt started（pid 31084）→ 屏幕显示 sr 画面 → 按 HOME → cfss_rt stopped → qnn_runner 也停。

## ⚠️ 遗留问题（第十三轮请处理）
1. **overlay 下 fps 只有 33**（draw p50 7.1ms / age p50 10.1ms），`--overlay none` 是 46.9fps。
   overlay 的额外开销（FBO blit + swap + 等 vsync）还没优化。
   建议排查：`eglSwapInterval(0)`（或 1）是否在阻塞；`glBlitFramebuffer` 全屏 RGBA8 1220×2656 的成本；
   可否直接把 sr 渲染到 window surface 的默认 FBO（不做 FBO→window 的 blit）——把 sr 最后一步画到 0 号 FBO。
2. **sr 的 HUD 掩码目前把所有 enabled region 都当静态**（包括 dynamic=true 的）；可以后续细化（动态区只在可见时保护）。
3. **NPU `flow_mem`/`sr_mem` + warp_blend 插帧**还没接（下一步主线）。
4. 另：overlay 画面里顶部有小块重影（截图看到状态栏区域），可能是 HUD 掩码的坐标/朝向问题，建议核对 `huv.y = 1 - vUv.y` 与面板实际方向。

---

## 5. ⚠️ 用户反馈：开了 sr lite 看不出画质增强（必须处理）

设备侧查了管线：

```
源帧 1220x2656 → glBlitFramebuffer 0.5x → 610x1328 → sr shader 双线性放大回 1220x2656 + unsharp(0.35) + clamp
```

**这是“把全分辨率帧降 0.5× 又放回来”，没有任何低清信息 → 净效果 ≈ 原画面 + 轻锐化，肉眼看不出来。不是 bug，是输入没有可超分的余地。**

正确做法（请改 `cfss_rt` 的 sr 管线 / 参数）：
1. **srDown 系数应跟 GameManager 的降采样一致**：游戏插件 `BASELINE_DOWNSCALE=0.80`（原神）/ 视频不降采样。
   现在的 0.5× 是随便定的，跟实际渲染分辨率无关。
   → 建议给 `cfss_rt` 加 `--sr-down <factor>`（或读 `CFSS_BASELINE_DOWNSCALE`），从 1220×2656 缩到 `1220*0.8 × 2656*0.8` 再 SR 回全屏。
2. **锐化强度太弱**：现在 `uSharp=0.35`、`s = c + uSharp*1.5*(c-avg)` → 有效 0.525。可以提到 1.0（并给 `--sr-sharp` 让用户/WebUI 调）。
3. **真正的“低清输入”来源**：
   - 游戏：`cmd game set --downscale 0.80`（GameManager）→ 游戏以 0.8× 渲染，屏幕被系统放大 → 此时屏幕帧确实是“被放大的低清”（1220×2656 里包含 976×2125 的信息）。
     → SR 应识别这点并按 0.8× 反算源分辨率后再超分。
   - 视频：源分辨率低于屏幕时才有意义（可读 MediaMetadata 或用 `--sr-down`）。
4. **验证“看得见”**：拿同一静止帧做 A/B：`--sr off` vs `--sr lite --sr-down 0.8 --sr-sharp 1.0`，
   比较 edge/PSNR，并在屏幕上截同一帧看锐度差异。
5. 可选：`--sr-quality high`（Catmull-Rom 4×4）的锐度更强但 13ms，超预算；低档 low 可把 sharp 提到 1.0~1.5 试。

**另**：用户已确认“状态栏重影”是原视频内容（不是 bug）。
