# 交接说明（r10 之后，给接手的 agent）

设备：Xiaomi 25098PN5AC / SM8850 / Android 17 / HyperOS 4 / 锁 BL + 临时 KernelSU root
云端产物位置：`/storage/emulated/0/Download/Doubao/wxpt_qnn_htp_v81_r*.zip`（最新 r10，17:52）
模块：`/data/adb/modules/cfss_universal/`；工作区：`/storage/emulated/0/Download/cfss_universal/`
仓库：https://github.com/YangRQ-2006/flowscale （本地镜像 `repo/`，推送脚本 `/data/local/tmp/ghpush.sh`）

## 当前状态（r10，已部署验证）

### ✅ 已验证可用
- `cfss_rt` stage0：VirtualDisplay 镜像 → HardwareBuffer → EGLImage → GL → SurfaceControl overlay（swap 成功，非降级）
  - 默认 `vflip=1`，屏幕镜像正立；`--dump-frame` 非黑（r9 起）。fps ~39–54，draw p50 2.5–4.5ms，age p50 ~5–7ms
  - `--stats-file` 默认写 `<module>/data/log/cfss_rt_stats.txt`
- `qnn_runner`：`sr_mem` 1.9ms、`flow_mem` 6.3ms；`qnn_runner` 由 `backend.sh start/stop` 管
- `cfss_offline`（8 帧 seq8 `psnr_gain_ref_avg=+1.533 dB`）、`cfss_gpu`（对比 66.65dB）、`cfss_capture.jar`（screencap 兜底）
- 模块层：自适应刷新率（`REFRESH_RATE` 插件键 / `ADAPTIVE_REFRESH` / `REFRESH_DEFAULT`）、`roms/` 多 ROM 适配、
  `collect_logs.sh`、`doctor.sh`、WebUI、温控基线、视频白名单
- 120Hz 已锁：settings peak/min/user/miui=120，`modeId 1 / renderFrameRate 120.00001`

### ❌ 待修（需要云端重新编译，设备无编译器）
1. **`--sr lite` 每帧 `glError 0x502` (GL_INVALID_OPERATION)**，`native failures tex=N`
   - 代码位置 `backends/qcom_npu/build/rt/cfss_rt_jni.c`
   - 已确认的一个 bug：`g_progSR = link_prog(FRAG_SR, &g_uSrSrc, &g_uSrSize)` 里 `link_prog` 查的是 `uTex`/`uFlip`，
     而 FRAG_SR 的 uniform 是 `uSrc`/`uOrig`/`uSrcSize`/... → `g_uSrSrc`、`g_uSrSize` 被设成 -1
     → `glUniform1i(g_uSrSrc,0)` / `glUniform2f(g_uSrSize,hw,hh)` 被忽略 → shader 里 uSrcSize=0。
   - 设备侧试过二进制补丁（把 FRAG_SR 里 `uSrc` → `uTex`，6 处，已在设备还原），**0x502 仍在** → 还有第二个来源。
   - 请在 sr block 每一步之间插 `glGetError()` 打印（现在只在整个 block 后读一次），以定位；
     重点怀疑 `glBlitFramebuffer(..., GL_LINEAR)` 和 `glUniform4fv(g_uSrHud, n, g_hud)`（`uHud[16]` 需用 `"uHud[0]"` 查）。
   - 另外：`uHud` 数组 uniform 建议 `glGetUniformLocation(p,"uHud[0]")`。
2. **`--hud-masks` 不认模块 hud_masks.json 格式**（`0 rect(s)`）
   - 设备侧已用转换器绕过：`tools/hudmasks_rt.sh`（regions/x1y1x2y2/enabled → `{"masks":[[...]]}`），
     `rt_ctl.sh` 里已接（start 时自动转换，输出 `data/log/hud_masks_rt.json`）。云端可直接做进 Java（兼容 `regions`）。
3. **未接**：NPU `flow_mem`/`sr_mem` + warp_blend 插帧；`cfss_rt` 挂 module 生命周期（`core.sh` 调 `rt_ctl.sh start/stop`）。

## 设备侧注意事项
- **不要用 `input keyevent 26`**（会关/开用户主屏）——用户明确说过。测试 `cfss_rt` 要屏幕 Awake：请让用户亮屏，或只测 `--overlay none`。
- 屏幕 2 分钟自动息屏（`screen_off_timeout=120000`）：Doze 时 `cfss_rt` 会 `exit 3`（正常，不是失败）。
- 设备无编译器（无 javac/d8/clang/python）；有 `od/xxd/readelf/strings/dexdump`。
- 改 `common/core.sh` 后要 `sh tools/webui_api.sh restart-service` 让服务重新加载。
- 测完记得停掉 cfss_rt/qnn_runner 进程、删掉临时 raw/ppm 文件。
- 内存：`/data/local/tmp` 里空间有限，大 raw 文件及时删。

## 关键文档
- `docs/CLOUD_BUILD_ROUND10_RESULTS.md`（r10 结果）、`for_cloud/README_第十轮实测与修复指令.md`（给云端的修复清单）
- `docs/ADAPTATION_FRAMEWORK.md`（多 ROM/多应用适配 + 日志）
- `docs/CLOUD_BUILD_ROUND{5..9}_RESULTS.md`、`DELETE`…
