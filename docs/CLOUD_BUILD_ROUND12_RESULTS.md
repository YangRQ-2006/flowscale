# 第十二轮（r12）设备实测结果 —— sr_lite 性能修复 + 接入服务生命周期

来源：`Doubao/wxpt_qnn_htp_v81_r12.zip`（18:21）。产物 md5：libcfss_rt.so `354e8d66…`、cfss_rt.jar `c4360aa6…`。

## 1. ✅ `--sr-quality low`（默认）把 sr_pass 从 14ms 降到 2.3–2.5ms

| 模式 | fps | draw 平均 | sr_pass 平均 | 备注 |
|---|---|---|---|---|
| `--sr off` | 39–54 | 2.5–4.5 ms | — | 纯 mirror |
| `--sr lite`（默认 low） | 46.9 | 6.08 ms | **2.51 ms** | r11：14.19 ms → 现在 2.5 ms |
| `--sr lite --sr-quality high` | 50.2 | 15.95 ms | 13.24 ms | 与 r11 相同（4×4 CR 全质量） |

- 日志：`sr_lite quality=low (5-tap bilinear + unsharp + anti-ring (fast))`；`uRingHi=-1`（fast 路径不用）正常
- `native failures: ... tex=0 swap=0` 全部 0
- dump：mean 56.3 / nz 81.0% / max 255（有内容）
- overlay + sr low：截图画面正常（抖音内容，正立）；fps ~33（overlay 时更慢，因为等 swap）

**剩余风险**：overlay 下 fps 33（draw p50 7.1ms、age p50 10.1ms）比目测的 60fps 预算还差；
其中 `--overlay none` 是 46.9fps；overlay 的额外开销（blit + swap + 等待）还没优化。
（也可考虑：放弃 overlay 走屏幕内「覆盖层 + 系统低刷」的其它路径，或者 `eglSwapInterval(1)` 不阻塞。）

## 2. ✅ 已接入模块生命周期（设备侧改动，`common/core.sh`）

- `cfss_apply_backends`（进入插件应用时）→ 调 `cfss_rt_apply "<pkg>"` → `rt_ctl.sh start`
- `cfss_stop_backends_only` / `cfss_stop_package`（切走/退出）→ `cfss_rt_stop` → `rt_ctl.sh stop`
- `rt_ctl.sh` 改：读 `context.env`（`CFSS_CONTEXT_FILE` 或按 `/data/runtime/<pkg>/context.env` 自动找），
  用 `CFSS_FEATURE_SUPERRES` 决定 `--sr lite`，`CFSS_HUD_MASKS`（相对名按 `CFSS_PLUGIN_DIR` 解析）决定 `--hud-masks`。

**端到端实测**（前台切到抖音）：
```
18:26:20 enter foreground: com.ss.android.ugc.aweme
18:26:25 backend qcom_npu started for com.ss.android.ugc.aweme
18:26:25 started pid=31084
18:26:25 rt cfss_rt started for com.ss.android.ugc.aweme
... 截图: 屏幕显示抖音内容（overlay+sr lite）
18:26:51 rt cfss_rt stopped        (切到桌面后)
18:26:57 refresh: restored to 120Hz (no plugin app)
qnn_runner 也停（无残留）
```
- 进程检查：`CfssRt` pid 31084 运行中，切走后 0 个；`/data/local/tmp/cfss_rt.pid` 清理干净
- `data/log/cfss_rt_stats.txt` 里有 `sr_pass_avg=2.3–2.9ms sr_calls=N`

## 3. 待办（下一轮）
- overlay 下 fps 33 → 需要优化（当前 `--overlay none` fps 47；overlay 额外 ~5ms）
- 读 `hud_masks.json` 的 region 名字/动态区域（目前全 enabled 都当静态处理）
- NPU `flow_mem`/`sr_mem` + warp_blend 插帧（还没接）

## 4. 重要澄清：“画质增强效果看不出来”的原因（用户反馈，18:3x）

用户实测：开了 sr lite 后**看不出画质变好**。查了 shader 管线：

```
源帧 1220x2656 → glBlitFramebuffer 0.5x 降采样到 610x1328 → sr shader 双线性放大回 1220x2656 + unsharp(0.35) + clamp
```

**这是“降半天又放回来”，输入本身已是全分辨率屏幕帧**（镜像是屏幕原生像素），没有任何低分辨率信息可超。
净效果 ≈ 原画面 + 轻锐化 → 肉眼看不出变化，符合实际。

**真正能产生“增强”的做法**是让源帧本身是低清：
- 游戏：GameManager `downscale 0.80`（原神插件已配 `BASELINE_DOWNSCALE=0.80`）→ 游戏以 0.8× 渲染、系统放大到屏幕 → 这时屏幕帧是低清的，系统层 SR 才有意义。
  但注意：现在是“先 0.8× 再屏幕放大”，屏幕帧仍是 1220×2656；要 SR 必须知道源分辨率（0.8× ≈ 976×2125），
  而 cfss_rt 只看到最终 1220×2656 画面 → 必须由 `cfss_rt` 自己再缩回 0.8× 再 SR 2× 回 1220×2656（和现在 0.5× 一样只是系数不同）。
  即：**必须先用 downscale（FEATURE_BASELINE=1）让游戏降分辨率，再对低清帧做 SR**；单独的 SR 不改变清晰度。
- 视频：源比特率/分辨率低于屏幕才有空间（如 720p 视频在 1220×2656 屏）。

**结论**：现在的 `--sr lite` 对“本身已是全分辨率的帧”做的是 downsample→upsample+unsharp，等于没做，
**不是 bug 而是输入没有可超分的余地**。真要“看得出”：需要游戏/视频本身以低分辨率渲染（GameManager downscale 或视频源低清），
并且 `sr_lite` 的 srDown 系数应跟 `BASELINE_DOWNSCALE`（0.80）一致、而不是固定 0.5×。
（另：sharp 0.35×1.5=0.525 的 unsharp 也偏弱；可提到 1.0 并让用户可调。）
