# 第十轮（r10）设备实测结果

设备：Xiaomi 25098PN5AC / SM8850 / Android 17 / HyperOS 4 / 锁 BL + 临时 KernelSU root
来源：`Doubao/wxpt_qnn_htp_v81_r10.zip`（17:52）。相对 r9：`CfssRt.java`/`cfss_rt_jni.c` 及产物 + `rt_ctl.sh`。

## ✅ 通过

### A. `--vflip` 默认 1 —— 屏幕画面方向正确
- 启动日志：`vflip default = 1 (round 10; ExternalOES v direction on this device)`
- overlay 截图确认：抖音界面正立、方向与真实屏幕一致（r9 默认 0 时是倒的）

### B. r10 无 sr 时 stage0 正常
```
dump frame 15: sampling sum=10679382 nonzero=33035 (readback from FBO, sr=0)
summary: frames=118 elapsed=3.0s fps=39.2 draw_avg=3.32ms p50=2.53ms p95=4.55ms p99=15.55ms age_p50=5.08ms age_p95=8.79ms
native failures: hb=0 clientbuf=0 eglImage=0 tex=0 swap=0 lock=0 lockpost=0 importSwitched=0 swapSwitched=0
```
- `--sr off` 时（默认）dump 非黑（mean 87.3 / nz 81.9% / max 255）
- overlay 默认 vflip=1 时 swap=0（成功），fps 54.2，draw p50 4.49ms

### C. `--stats-file` 默认写 `<module>/data/log/cfss_rt_stats.txt` ✅
- `rt_ctl.sh start/status/stop` 可用（start 会带 `--sr lite`，因为 aweme 插件 FEATURE_SUPERRES=1）
- `data/log/cfss_rt.log` 与 `cfss_rt_stats.txt` 内容正常

## ❌ bug 1（必修）：`--sr lite` 每帧 `glError 0x502` (GL_INVALID_OPERATION)

```
[cfss_rt] sr_lite pass ready: src 610x1328 -> out 1220x2656 sharp=0.35 ringLo=1.35 ringHi=2.35 hud=0
[cfss_rt] sr pass glError 0x502 (frame 0) (frame 1) (frame 2)
[cfss_rt] dump frame 30: sampling sum=9787958 nonzero=33406 (readback from FBO, sr=1)
native failures: ... tex=281 ...
```
**根因（代码里看得很明确）**：`g_progSR = link_prog(FRAG_SR, &g_uSrSrc, &g_uSrSize)` ——
`link_prog` 内部查的是 `uTex` / `uFlip` 两个名字（那是给主 OES/2D program 用的），
而 `FRAG_SR` 的 uniforms 叫 `uSrc` / `uOrig` / `uSrcSize` / `uSharp` / `uRingLo` / `uRingHi` / `uHud[]` / `uHudCount`。
→ `g_uSrSrc`、`g_uSrSize` 都被赋成 **-1**（`glGetUniformLocation(p,"uTex")`）。
→ 后面 `glUniform1i(g_uSrSrc, 0)`、`glUniform2f(g_uSrSize, hw, hh)` 全是 no-op（location -1 被忽略）。
→ shader 里 `uSrcSize` = 0 → `uv = ... / uSrcSize` 除零，`uSrc` 也没绑到 0 号纹理单元 → 渲染乱/报错
（`uOrig` 等其它 uniform 是直接 `glGetUniformLocation` 查的、是对的；`uHud` 数组用 `"uHud"` 名字在 GLES3 里可能需 `"uHud[0]"`，也建议用 `uHud[0]` 查）。
→ **修法**：`link_prog` 之后单独 `g_uSrSrc = glGetUniformLocation(g_progSR, "uSrc")`、
`g_uSrSize = glGetUniformLocation(g_progSR, "uSrcSize")`；不要用 `link_prog` 的出参。同时打印所有 uniform 的 location 便于自检。

## ❌ bug 2（必修）：`--hud-masks` 与模块现有的 `hud_masks.json` schema 不匹配

```
[cfss_rt] hud masks from .../plugins/com.ss.android.ugc.aweme/hud_masks.json: 0 rect(s)
```
- 模块的 `hud_masks.json` 格式是 `{"regions":[{"name":...,"x1":0.0,"y1":0.0,"x2":1.0,"y2":0.14,"enabled":true,...}]}`
- r10 的解析只认 `{"masks":[[x0,y0,x1,y1],...]}` 或 `[{"x0":..,"y0":..,"x1":..,"y1":..}]`（README 写的格式）
- **请兼容 `regions` 数组 + `x1/y1/x2/y2` 字段**（并尊重 `enabled` 字段）；这样所有内置插件 + new_plugin.sh 生成的掩码直接可用。

## ⚠️ 注意
- r10 的 `rt_ctl.sh start` 在 aweme 上会自动 `--sr lite`，而 `--sr lite` 有上面的 502 问题 →
  走 rt_ctl 起 cfss_rt 时屏幕是 sr pass 失败后的输出（dump sum 掉到 600万~970万，画面变暗/错）。
  建议修完 bug1/2 再让 core.sh 调 `rt_ctl.sh start`。
- 未接 NPU `flow_mem`/`sr_mem` + warp_blend（r10 未做，属下一轮）。
