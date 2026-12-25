# 第十九轮指令（r18 代码已写入设备源码，只差云端编译）

## 背景
`FEATURE_FRAMEGEN` 之前完全没有实现：`rt_ctl.sh` 忽略它、`cfss_rt` 也没有插帧 pass。这一轮已经把
**帧生成（mid-frame synthesis）** 直接写进了 `backends/qcom_npu/build/rt/` 的源码（设备侧 + repo 都已更新），
现在需要云端**编译**出新的 `libcfss_rt.so` / `cfss_rt.jar`（`wxpt_qnn_htp_v81_r18.zip`）。

## 已改动的文件（设备侧源码，直接拿去编）
- `build/rt/cfss_rt_jni.c`
- `build/rt/CfssRt.java`

### 1. `cfss_rt_jni.c` 改动
- 新增 shader `FRAG_FG`：`mid(x,y) = 0.5*prev(x+0.5·d) + 0.5*cur(x−0.5·d)`（d=flow 低清像素→输出像素，clamp |d|≤uFgMaxFlow），
  与 `cfss_gpu/shaders/warp_blend.frag` 数学一致；HUD 遮罩区直接输出 cur（不 warp，防 UI 鬼影）。
- 新增全局：`g_fg_mode / g_fg_maxflow / g_progFG / g_fgTexPrev / g_fgTexCur / g_fgTexMid / g_fgFbo / g_fgCurFbo /
  g_fg_have_prev / g_fg_us_sum / g_fg_calls / g_fg_fail` 及 uniform 位置 `g_uFgPrev..g_uFgHudN`。
- `init_gl()` 末尾新增 `if (g_fg_mode) { ... }`：link `FRAG_FG`、建 `g_fgTexPrev/g_fgTexCur/g_fgTexMid`(RGBA8 g_w×g_h)、
  `g_fgFbo`(→Mid)、`g_fgCurFbo`(→Cur)，日志 `fg pass ready: mode=mid res=.. maxflow=.. flow=.. npu=connected|OFF`。
- 新增 helper（在 `nativeFrame` 之前）：
  - `fg_copy_to_cur(out_tex)`：prog2D 把最终输出纹理拷进 `g_fgTexCur`(FBO `g_fgCurFbo`)；
  - `fg_grab_lowres_from_cur()`：从 `g_fgCurFbo` blit 到 `g_lrFbo`(256×128) + readPixels → `g_lr_cur`；
  - `fg_render_mid()`：progFG 画 `g_fgFbo`（prev/cur/flow 三纹理 + uHud）；
  - `fg_present_mid()`：把 `g_fgTexMid` 画到 window 默认 FB 再 `eglSwapBuffers`（仅 auto/swap 路径有效）。
- `nativeFrame()`：
  - `direct_win = win_direct && !g_tsr_mode && !aa_on && !g_fg_mode`（fg 时强制走纹理 FBO）；
  - TSR 的 `out_fbo=(win_direct && !aa_on && !g_fg_mode)?0:g_fbo`；AA 的 `final_out=(win_direct && !g_fg_mode)?0:g_fbo`；
  - AA 之后、dump 之前插入 **FG 块**：`fg_copy_to_cur(out_tex)` → 若有 prev：`fg_grab_lowres_from_cur()` →
    `tsr_run_flow()`（复用 NPU flow_mem 客户端）→ `fg_render_mid()` → `fg_present_mid()`（先 present 中间帧）→
    交换 prev/cur 纹理并重建 `g_fgCurFbo` 绑定 → `g_fg_have_prev=1`；
  - present 段新增分支 `else if (win_direct && out_fbo != 0)`：prog2D 把 out_fbo 纹理画到 FB0 再 `eglSwapBuffers`
    （fg 时 out_fbo 不是 0，原来只有 out_fbo==0 的 swap 分支）。
- 新增 JNI：`Java_CfssRt_nativeGetFgMs()`、`Java_CfssRt_nativeGetFgCalls()`；
  `nativeInit(...)` 签名在末尾追加 `jint fgMode, jfloat fgMaxFlow`；`nativeClose` 释放 fg program/纹理/FBO。
- **依赖**：`fg` 需要 NPU flow —— Java 侧已在 `tsrMode!=0 || fgMode!=0` 时调 `nativeNpuInit`（qnn_runner 的 `flow_mem`）。
  若 NPU 不可用，`tsr_run_flow()` 返回 0 → 不 present 中间帧（安全降级）。

### 2. `CfssRt.java` 改动
- 新增参数 `--fg on|off`（默认 off）、`--fg-maxflow <float>`（默认 64.0）；
- `nativeInit(...)` 调用末尾加 `fgMode, fgMaxFlow`；`if (tsrMode != 0 || fgMode != 0)` 调 `nativeNpuInit`；
- 启动日志多一行 `fg=on maxflow=64`；
- stats 行新增 `fg_pass_avg=%.2fms fg_calls=%d`（`nativeGetFgMs/nativeGetFgCalls`），`--fg off` 时恒 0.00。

### 3. 模块侧（已改，非编译）
- `common/core.sh` 的 `cfss_rt_apply` 透传 `CFSS_FEATURE_FRAMEGEN`；
- `backends/qcom_npu/rt_ctl.sh`：`CFSS_FEATURE_FRAMEGEN=1 && CFSS_FG!=off` → `--fg on --fg-maxflow ${CFSS_FG_MAXFLOW:-64}`。

## 云端请做
1. 用改后的 `cfss_rt_jni.c` / `CfssRt.java` 编 `libcfss_rt.so` + `cfss_rt.jar`（`build_rt.sh`）。
2. 若编译报错（我没法在设备上编译，只做了括号平衡与人工检查），按报错修——**不要改算法**，改语法/类型即可。
3. 打包 `wxpt_qnn_htp_v81_r18.zip`；README 追加“第十八轮（frame generation）”章节。
4. 版本仍 v0.0.6。

## 设备侧验收（拿到 r18 后）
```sh
M=/data/adb/modules/cfss_universal/backends/qcom_npu
# 1) 语法回归：--fg off 应与 r17 完全一致（只多 fg_pass_avg=0.00 fg_calls=0）
$M/cfss_rt --overlay none --sr off --aa off --seconds 8 --stats-every 60
# 2) 开插帧（离屏，需 NPU flow：qnn_runner 起来）
$M/backend.sh start com.ss.android.ugc.aweme 2>/dev/null || true
$M/cfss_rt --overlay none --sr off --fg on --seconds 10 --stats-every 60
#    期望日志：fg=on maxflow=64 / fg pass ready: mode=mid ... npu=connected / stats 有 fg_pass_avg & fg_calls>0
# 3) overlay 档（可见）：--overlay layer --sr lite --aa smaa --fg on，观察屏幕（fps 应 ~2× 源帧率，无黑屏/无撕裂）
# 4) 眼睛：快速运动边缘是否有鬼影（可把 --fg-maxflow 降到 16~32 收窄）
```
**已知限制（如实）**：
- HUD 区不 warp（直接 cur）；大面积遮挡变化处可能有轻微鬼影（clamp 到 min/max ± margin 已缓解）。
- `--fg on` 与 `--sr-tsr on` 共用同一套 NPU flow / `g_lr_*` 缓冲，不建议同时开（TSR 默认 off）。
- 只支持 swap 路径（`--present lock` / ANativeWindow_lock 路径不二次 present）。
