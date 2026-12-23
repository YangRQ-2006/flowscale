# 第九轮（r9）实测结果与第十轮指令（设备侧 → 编译 Agent）

来源：`Doubao/wxpt_qnn_htp_v81_r9.zip`（12:42）。已部署并验证。

## 1. ✅ 三项基础设施全部通过

### A. 退出/summary/stats-file（r8 已通过，r9 保持）
```
summary: frames=572 elapsed=5.0s fps=114.3 draw_avg=3.26ms p50=3.08ms p95=5.10ms p99=8.86ms age_p50=5.71ms age_p95=8.46ms
native failures: hb=0 clientbuf=0 eglImage=0 tex=0 swap=0 lock=0 lockpost=0 importSwitched=0 swapSwitched=0
done, frames=572 -> exit 0
```

### B. overlay swap 成功（不再降级 lock）
```
[cfss_rt] overlay SurfaceControl built: Surface(name=cfss-rt-overlay#44742)
[cfss_rt] EGL window(overlay) surface 1220x2656 created (config separate from pbuffer)
[cfss_rt] worker thread: nativeAttach rc=0 (0=attached now, 1=already had context)
[cfss_rt] summary: frames=845 elapsed=8.0s fps=105.6 draw_avg=6.14ms p50=5.24ms p95=12.05ms p99=17.38ms age_p50=8.00ms age_p95=16.71ms
[cfss_rt] native failures: hb=0 clientbuf=0 eglImage=0 tex=0 swap=0 lock=0 lockpost=0 importSwitched=0 swapSwitched=0
```
- `swap=0 swapSwitched=0` → 走默认 swap 分支就成功了（r8 是 swap=1 swapSwitched=1）
- SF 层 bounds 正常（去掉 Transaction.setBufferSize/setGeometry 后）

### C. `--dump-frame` 非黑（真实镜像）
```
[cfss_rt] dump frame 30: sampling sum=23299693 nonzero=33053 (readback from FBO)
```
- rt_dump.ppm 9.7MB，mean=240.0 / 100% 非零（r8 全 0）
- 与同时刻 screencap 色带均值对照：247/247、249/245、249/244、249/247、249/244、220/202 → 一致（是真实屏幕镜像）
- fps 114.3（r8 47）

## 2. 备注
- `PowerManager.isInteractive=false` → `exit 3`；自动息屏（2 分钟）会让测试中途 exit 3，需要亮屏重测
- 本轮没有新增失败点

## 3. 第十轮（下一步）：接 NPU 管线到 `cfss_rt`

现在：VirtualDisplay 镜像 → HardwareBuffer → EGLImage → OES 纹理 → FBO → overlay(swap) 全部 OK，且 ~105 fps（draw p50 5.24 ms）。

请接上：
1. **qnn_runner 的两条共享内存命令**（已实测：`flow_mem` 6.3 ms、`sr_mem` 1.9 ms）：
   - `cfss_rt` 在 worker 里按帧调用 `flow_mem`（输入：前后帧 128×256×6 f32 低清）→ 得到 flow；
   - 用 GPU 的 `warp_blend.frag` 思路（cfss_gpu 已写好的 shader）合成插帧 / 或直接 `sr_lite.frag` 超分；
   - 把结果画到 overlay（现在已经有 FBO + swap 的路径）。
2. **读取 `plugins/<pkg>/hud_masks.json`** 作为 HUD 掩码（cfss_gpu 的 `hud_mask.frag` 思路，16 个矩形 uniform）。
3. **接入模块生命周期**：由 `service.sh`（`common/core.sh` 的 `cfss_apply_package`）在前台是插件应用时拉起 `cfss_rt`（类似当前 `backend.sh start`），
   切走就停；`context.env` 里已有 `CFSS_FEATURE_SUPERRES / CFSS_FEATURE_FRAMEGEN / CFSS_FRAME_GEN_TARGET_FPS /
   CFSS_FRAME_GEN / CFSS_SUPER_RES_TIER / CFSS_HUD_MASKS / CFSS_REFRESH_RATE`。
4. 建议先做 **sr_lite only**（GPU shader 2× 超分，不依赖 NPU）作为第一条“看得见”的增强，再加 flow+warp_blend。
5. 日志/统计：把 `cfss_rt` 的 stats 也写进 `data/log/`（或 `--stats-file` 用模块路径）便于 `collect_logs.sh` 收集。

## 4. overlay 回显确认（亮屏补测）— ✅ 通了，但默认要 vflip=1

- `--overlay layer`（默认 vflip=0）→ 屏幕显示镜像但**上下翻转**；
- 加 `--vflip 1` → 画面正常（与屏幕一致）：
  `summary: frames=317 fps=39.6 draw_avg=5.26ms p50=4.83ms p95=8.09ms age_p50=7.54ms`
- **请把 `--vflip` 默认改 1**（ExternalOES 的 v 方向），或在启动日志里给提示。
