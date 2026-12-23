# 第十一轮（r11）设备实测结果 —— `--sr lite` 打通，首次屏幕可见

设备：Xiaomi 25098PN5AC / SM8850 / Android 17 / HyperOS 4 / 锁 BL + 临时 KernelSU root
来源：`Doubao/wxpt_qnn_htp_v81_r11.zip`（18:10）。产物 md5：libcfss_rt.so `5e33800b…`、cfss_rt.jar `e749d555…`。

## ✅ 1. `--sr lite` 0x502 修好了

```
[cfss_rt] sr_lite uniforms: uSrc=22 uSrcSize=1 uOrig=23 uSharp=2 uRingLo=3 uRingHi=4 uHud=5 uHudCount=21
[cfss_rt] sr_lite pass ready: src 610x1328 -> out 1220x2656 sharp=0.35 ringLo=1.35 ringHi=2.35 hud=0
[cfss_rt] dump frame 30: sampling sum=14394734 nonzero=32958 (readback from FBO, sr=1)
summary: frames=180 elapsed=4.0s fps=44.9 draw_avg=16.71ms p50=16.12ms p95=26.01ms p99=29.68ms age_p50=19.78ms age_p95=36.94ms sr_pass_avg=14.19ms sr_calls=180
native failures: hb=0 clientbuf=0 eglImage=0 tex=0 swap=0 lock=0 lockpost=0 importSwitched=0 swapSwitched=0
```
- uniform 全部有效；**无 `sr pass glError`、`tex=0`**
- dump 正常：mean 88.4 / nz 80.4% / max 255

## ✅ 2. HUD 掩码兼容模块 schema

```
[cfss_rt] hud region skipped (enabled=false) at 999
[cfss_rt] hud masks from .../plugins/com.ss.android.ugc.aweme/hud_masks.json: 5 rect(s)
[cfss_rt] sr_lite pass ready: ... hud=5
```
- aweme 的 hud_masks.json 直接吃（5 个 enabled region，center_text 的 enabled=false 正确跳过）
- `--hud` 行内写法仍可用

## ✅ 3. overlay + sr lite 上屏（截图确认）

`cfss_rt --seconds 6 --overlay layer --sr lite` 运行中 screencap：抖音内容正常显示（方向正立，非黑，非镜像）。

## ⚠️ 性能：sr lite 超预算

| 模式 | fps | draw 平均 | sr_pass 平均 |
|---|---|---|---|
| `--sr off`（stage0 mirror） | 39–54 | 2.5–4.5ms | — |
| `--sr lite` (overlay none) | 44.9 | 16.7ms | **14.19ms** |
| `--sr lite` (overlay layer) | 48.4 | 18.7ms | **13.88ms** |

**sr_lite pass 平均 14ms**，draw 整体 18.7ms → fps ~48，低于 60fps 的 16.6ms 预算。
原因：sr_lite shader 是 Catmull-Rom 4×4（16 次 texture）+ 方向性锐化（再多 4×cr_tap）+ 双带限幅，
在全分辨率 1220×2656 输出上做 → Adreno 840 也要 ~14ms。
**可选优化（建议下一轮）**：
1. Catmull-Rom 16 次采样 → 用 `GL_LINEAR` 双线性 + 单次锐化（省 4×）；
2. 把方向性锐化（gx/gy 4 次 cr_tap）去掉或改为单次 3×3 近似；
3. 先只对 luma 做，或 1.5× 输出而不是 2×；
4. 加 `--sr-strength` 降分辨率（srDown 0.5× 已有；可 0.25×）。
目标：sr_pass ≤ 5ms（1080p 60fps 下可接受）。

## 备注
- 设备无编译器；r11 的修（uniform 名字、hud regions 解析、sr_ms 统计）都是云端做的，设备仅验证。
- 设备侧额外加了 `tools/hudmasks_rt.sh`（把 regions → masks 格式的转换），并把它接到 `rt_ctl.sh`（start 时自动转换输出 `data/log/hud_masks_rt.json`）。
  r11 已原生支持 regions，该转换器保留兼容旧 cfss_rt。
