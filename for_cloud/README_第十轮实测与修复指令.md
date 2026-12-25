# 第十轮（r10）实测结果与第十一轮修复指令

来源：`Doubao/wxpt_qnn_htp_v81_r10.zip`（17:52）。已部署并验证。

## ✅ 通过
- `--vflip` 默认 1：overlay 截图确认画面正立正确（r9 默认 0 时是倒的）
- `--sr off` 时 stage0 正常：dump 非黑（mean 87.3 / nz 81.9% / max 255），swap=0 成功，fps 39–54，draw p50 2.5–4.5ms
- `--stats-file` 默认写 `<module>/data/log/cfss_rt_stats.txt`；`rt_ctl.sh start/status/stop` 可用；`cfss_rt.log` 正常

## ❌ bug 1（必修）：`--sr lite` 每帧 `glError 0x502`

```
sr_lite pass ready: src 610x1328 -> out 1220x2656 sharp=0.35 ...
sr pass glError 0x502 (frame 0/1/2)
native failures: ... tex=281 ...
```
**根因**：`g_progSR = link_prog(FRAG_SR, &g_uSrSrc, &g_uSrSize);` ——
`link_prog()` 里查的是 `uTex` / `uFlip` 两个名字（是给主 OES/2D program 用的），
而 `FRAG_SR` 的 uniform 叫 `uSrc` / `uOrig` / `uSrcSize` / `uSharp` / `uRingLo` / `uRingHi` / `uHud[]` / `uHudCount`。
→ `g_uSrSrc`、`g_uSrSize` 变成 -1 → 后面的 `glUniform1i(g_uSrSrc,0)` / `glUniform2f(g_uSrSize,hw,hh)` 全被忽略
→ shader 里 `uSrcSize=0`（除零），`uSrc` 没绑 → 渲染错误/乱。
**修法**：
```c
g_progSR = link_prog(FRAG_SR, &dummy1, &dummy2);   // 或新写 link_prog_sr
g_uSrSrc  = glGetUniformLocation(g_progSR, "uSrc");
g_uSrSize = glGetUniformLocation(g_progSR, "uSrcSize");
```
顺便：`uHud[16]` 数组在 GLES3 用 `glGetUniformLocation(p, "uHud[0]")` 更稳；把每个 uniform 的 location 打日志自检（-1 就报）。
另外把 `glGetError` 的读取点放在 sr 块里的每一步之间（或至少 sr pass 前后各一次），这样能直接看到是哪一步 0x502。

## ❌ bug 2（必修）：`--hud-masks` 不认识模块的 hud_masks.json 格式

```
hud masks from .../plugins/com.ss.android.ugc.aweme/hud_masks.json: 0 rect(s)
```
模块现有 schema 是：
```json
{ "screen": {...}, "regions": [ {"name":"top_tabs","x1":0.0,"y1":0.0,"x2":1.0,"y2":0.14,"static":true,"enabled":true}, ... ] }
```
r10 只认 `{"masks":[[x0,y0,x1,y1],...]}` / `[{"x0":...}]`。
**请兼容 `regions` + `x1/y1/x2/y2` + `enabled`（false 的跳过）；内置插件和 new_plugin.sh 生成的都是这个格式。**

## ⚠️ 提醒
- `rt_ctl.sh start` 在 aweme 上会自动带 `--sr lite`（CFSS_FEATURE_SUPERRES=1）→ 在 bug1 修好前，走 rt_ctl 起的 cfss_rt 输出是坏的（dump sum 从 1000 万掉到 600~970 万、画面变暗/错）。修好再挂 core.sh。
- 10 个内置插件里 video 类（bili/aweme/livelite）FEATURE_SUPERRES=1，game（原神）是 0 → 修好 bug1 后 aweme 会立刻走 sr lite。

## 下一轮
1. 修 bug1、bug2
2. （可选）`--sr` 加 stats 输出（sr pass 每帧耗时）
3. 然后才是 NPU `flow_mem` / `sr_mem` + warp_blend 插帧
