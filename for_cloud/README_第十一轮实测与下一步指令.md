# 第十一轮（r11）实测结果与第十二轮指令

来源：`Doubao/wxpt_qnn_htp_v81_r11.zip`（18:10）。已部署并验证（libcfss_rt.so 5e33800b… / cfss_rt.jar e749d555…）。

## ✅ 两项已通过

### 1. `--sr lite` 0x502 修好
```
sr_lite uniforms: uSrc=22 uSrcSize=1 uOrig=23 uSharp=2 uRingLo=3 uRingHi=4 uHud=5 uHudCount=21
sr_lite pass ready: src 610x1328 -> out 1220x2656 sharp=0.35 ringLo=1.35 ringHi=2.35 hud=0
dump frame 30: sampling sum=14394734 nonzero=32958 (readback from FBO, sr=1)
native failures: hb=0 clientbuf=0 eglImage=0 tex=0 swap=0 lock=0 lockpost=0 importSwitched=0 swapSwitched=0
done, frames=180 -> exit 0
```

### 2. HUD 掩码支持模块的 hud_masks.json（regions）
```
hud region skipped (enabled=false) at 999
hud masks from .../plugins/com.ss.android.ugc.aweme/hud_masks.json: 5 rect(s)
sr_lite pass ready: ... hud=5
```
- `--overlay layer --sr lite` 运行中 screencap：屏幕显示正常（抖音内容，方向对）

## ⚠️ 性能问题（第十二轮重点）：sr_lite pass 14ms，超 60fps 预算

| 模式 | fps | draw 平均 | sr_pass 平均 |
|---|---|---|---|
| `--sr off` | 39–54 | 2.5–4.5 ms | — |
| `--sr lite` overlay none | 44.9 | 16.7 ms | **14.19 ms** |
| `--sr lite` overlay layer | 48.4 | 18.7 ms | **13.88 ms** |

请优化 `sr_lite.frag`（当前 Catmull-Rom 4×4 16 次 texture + 方向性锐化 gx/gy 再 4 次 cr_tap + 双带限幅，全分辨率输出）：
1. 把 `cr_tap` 的 16 次采样换成 2×2 双线性 + 少量锐化（或 9 次 bicubic 近似）；
2. 方向性锐化只在局部做，或去掉 gx/gy 的 cr_tap（用 3×3 邻域差分）；
3. 可选：srDown 0.5× 已做；再降（0.25×）或只做 luma；
4. 目标 sr_pass ≤ 5ms（或给个可选 `--sr-quality low|high`）。

## 下一步（顺序）
1. 优化 sr_lite 性能（上表）
2. 接 NPU `flow_mem` / `sr_mem` + warp_blend 插帧（之前已测 flow_mem 6.3ms / sr_mem 1.9ms）
3. 把 cfss_rt 挂 module 生命周期：`common/core.sh` 的 `cfss_apply_package` 里启动 `rt_ctl.sh start`，切走时 `rt_ctl.sh stop`
   （rt_ctl.sh 现在会读 CFSS_FEATURE_SUPERRES → `--sr lite`，CFSS_HUD_MASKS → `--hud-masks`）
4. 之后 `cfss_rt` 的 stats 已落 `data/log/cfss_rt_stats.txt`，`collect_logs.sh` 可收集。
