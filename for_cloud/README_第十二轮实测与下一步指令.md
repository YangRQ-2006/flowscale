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
