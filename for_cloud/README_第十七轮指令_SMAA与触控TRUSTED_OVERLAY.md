# 第十七轮指令（r17）：① 触控 TRUSTED_OVERLAY 修复（必修）② P1 SMAA 1x 后处理 pass（新功能）

对应方向纠正文档（`FlowScale_方向纠正_给执行Agent.md`）的 P0 收尾 + P1。**不要**改 SR/flow 模型结构，不要默认开 TSR，不做 MV/深度/光追。

## 1. 【必修，小改】触控修复没生效：缺 `TRUSTED_OVERLAY`

设备 r16 实测：`overlay InputWindowInfo set (...)` 日志成功，但运行中 `dumpsys input` display 0 的 cfss 层仍是
`inputConfig=NO_INPUT_CHANNEL`（无 NOT_TOUCHABLE / TRUSTED_OVERLAY），抖音触控被 `Not sending touch gesture to %s because it has config NO_INPUT_CHANNEL` 丢弃。
`InputWindowInfo.inputConfig` 字段设了也没用：SF 只在 layer 是 trusted overlay 时才把 inputConfig 同步给 InputDispatcher。

我的设备侧 `CfssRt.java` 已改（在 `build/rt/CfssRt.java`，直接合并进云端源码即可）：
```java
private static final int INPUT_TRUSTED_OVERLAY = 16;
boolean okCfg = setIntField(iwhC, iwh, "inputConfig",
        INPUT_NOT_TOUCHABLE | INPUT_NOT_FOCUSABLE | INPUT_TRUSTED_OVERLAY);   // = 28
...
Method m = txn.getClass().getDeclaredMethod("setInputWindowInfo", sc, iwhC);
m.setAccessible(true); m.invoke(txn, sctl, iwh);
try {   // r16b: SF 侧标 trusted overlay（A17 Transaction 有两个重载）
    Method tm = txn.getClass().getDeclaredMethod("setTrustedOverlay", sc, boolean.class);
    tm.setAccessible(true); tm.invoke(txn, sctl, Boolean.TRUE);
    log("overlay setTrustedOverlay(true) ok");
} catch (Throwable tt) {
    log("overlay setTrustedOverlay: " + chain(tt));
    try { Method tm2 = txn.getClass().getDeclaredMethod("setTrustedOverlay", sc, int.class);
          tm2.setAccessible(true); tm2.invoke(txn, sctl, Integer.valueOf(2));   // TrustedOverlay::TRUSTED
          log("overlay setTrustedOverlay(int 2) ok"); } catch (Throwable tt2) { log("overlay setTrustedOverlay(int): " + chain(tt2)); }
}
```
注意：`setTrustedOverlay` 在 framework 里是 hiddenapi BLOCKED，但 app_process(root) 下反射可调（同 setInputWindowInfo）。
若 bool 重载内部就是 `setTrustedOverlay(sc, isTrusted ? 2 : 0)`（dexdump 确认），优先 bool=true。

**验收**：日志含 `overlay setTrustedOverlay(true) ok`；`dumpsys input` 中 cfss 行出现 `NOT_TOUCHABLE` 与 `TRUSTED_OVERLAY`；抖音可触控。
**若仍不生效的备选**（请一并实现，用 `--overlay-trusted auto|input|trusted|both` 可选，默认 both）：
- 只调 `setTrustedOverlay` 不调 `setInputWindowInfo`？不行（inputConfig 还得靠 InputWindowHandle）。
- 备选 B：设 `InputWindowHandle.layoutParamsType = 2038 (TYPE_APPLICATION_OVERLAY)`、`layoutParamsFlags = FLAG_NOT_TOUCHABLE(16) | FLAG_NOT_FOCUSABLE(8)`（把 Java 侧 WindowManager.LayoutParams 的语义也写上），`ownerPid = Process.myPid()`、`ownerUid = Process.myUid()`、`packageName = "android"`、`token` 用 `new Binder()`（`InputWindowHandle.setWindowToken(IBinder)` 可行）。这些都包 try/catch。
> 顺带：r16 日志里 `applicationInfo.name=`、`token=0`、`ownerPid/ownerUid` 正常。

## 2. 【新功能 P1】SMAA 1x 后处理（`--aa off|smaa`，默认 off）

目标：对**合成后输出帧**做 SMAA 1x（不依赖深度/MV，纯后处理），1080p/Adreno ≤ 1.5 ms，复用现有 FBO 链路不增加额外拷贝。
- 位置：`cfss_rt_jni.c` 输出前：sr/fuse 结果画到 `out_fbo` 后，若 `aa=smaa` 则 `out_fbo -> smaa_edge_fbo -> smaa_blend_fbo -> window`（或 edge+blend 合为 2 pass；不可合并为 1 pass 时 2 pass 亦可）。
- 实现要点（GLES3，全屏 quad，输入是 RGBA8 2D 纹理）：
  1. **Edge pass**（分辨率可降到输出 1/2 或 1/1，择优）：standard SMAA edge detection：
     `L = luma(center)`、上下左右 luma，`d = |l - lN| + |l - lS|` 等；`edges = smoothstep(edgeThreshold, edgeThreshold+localContrast, d)`；
     最终输出 `float2(horizontalEdge, verticalEdge)`（或打包成 RG8）。公式按 SMAA 论文 3.1：
     ```
     float2 L = { luma(c + left), luma(c + right) };  // 只取左右/上下 4 个邻居
     float2 edges = step(threshold, abs(L.x - L.y));  // 简化版：d > threshold
     edges = smoothstep(threshold, threshold + 0.1, abs(L.x - L.y));
     ```
     采用 SMAA 官方 `SMAAColorTex` 里 edge 函数（`luma` 用 Rec.709 或简单 `(r+g+b)/3`；`threshold` 0.1，`localContrast` 0.2 可选）。
  2. **Blend pass**：对每个像素用 edge 图做邻居搜索（SMAA 的 `search` 是 4 步步长 1.0 的固定查找，用 `SMAASearchTex` 128x16 纹理；然后用 `SMAAAreaTex` 256x256 纹理查 area），无查找表时可用"简化 FXAA/edge-aware 3x3 anisotropic blend"作为 fallback（但要满足无闪烁）。
     推荐直接内嵌两张 LUT 的**程序化生成**（在 init 时 CPU 生成 RGBA8 纹理）：
     - SearchTex 128x16（RGBA8，8bit，按 SMAA 版本 `smaa_search_texture` 生成；公式：`e = (x 方向 边沿 + y 方向) / ...`，见 Jimenez 2012 附录）
     - AreaTex 160x560（RGBA8）；面积纹理较大，若实现风险高可先用**无 AreaTex 的简化版**（见下）。
  3. **简化可行版（不依赖 LUT，先落地）**：3x3/5x5 edge-aware 方向滤波：
     把 edge pass 输出的 `(eH, eV)` 作为方向权重，沿 edge 方向做 3–5 tap 线性混合（类 FXAA 3.11 的 `dir` 计算 + `smoothstep`），
     最终 `color = mix(c, avgAlongEdge, weight)`，`weight` 取 `min(1, |eH-eV| * sharpness)`。edge threshold 0.05–0.15；仅对可能是锯齿的像素混合，避免糊字。
     要求：**不对 HUD mask region 内的像素做 AA**（用现有 hudRects 跳过或 weight=0）；不动 `--sr ring`。
- 参数：`--aa off|smaa`（默认 off）、`--aa-edge 0.1`（可选，默认 0.1）、`--aa-quality low|high`（low=简化版 3x3；high=完整 SMAA 1x LUT）。
- 接线：
  - `CfssRt.java`：新增参数 `--aa`，传入 `nativeInit(...)` 新增 `int aaMode`（区分 smaa-low=1 / smaa-high=2）与 `float aaEdge`；
  - JNI `nativeInit` 签名加两个参数（Java 侧调用处同步改）；
  - `rt_ctl.sh`：读 `context.env` 的 `CFSS_AA`（模块 `config.conf` 新增 `AA_MODE=off`，默认 off；`cfss.sh` / `webui_api.sh` 加对应键 `AA_MODE`）；
  - stats 新增 `aa_pass_avg=%.2fms`（和 `sr_pass_avg` 同级），`--stats-every` 输出；无 aa 时 0.00。
- 验收：日志 `aa=smaa/low edge=0.10`；`aa_pass_avg ≤ 1.5ms`（1080p/1220x2656）；`--dump-frame` 出图后可用脚本对比：边缘台阶（如 3x3 梯度方向突变计数）相对 off 下降、无闪烁（连续 60 帧差分均值不升高 >10%）；`--aa off` 时耗时回归 0 变化。
- 打包：产物打成 `wxpt_qnn_htp_v81_r17.zip`（新名，不覆盖旧 zip），README 追加"第十七轮"章节：设备验证命令 + 预期数字。

## 3. 同时（不改代码的小事项）

- README 里加一段"为什么不做 MV/深度/光追/大模型/默认 TSR"（照抄方向纠正文档 §4 的 hard NO 表即可），避免后续再绕回去。
- `--sr-tsr` 默认 off 保持；`--tsr-min-fps 45` 保持；不要为 TSR 再花时间（r16 五段：grab 1.21 / flow_ipc 26.69 / flow_up 2.57 / tsr_gpu 4.02 / copy 1.88 ms，瓶颈是 NPU flow，已记录在 `docs/CLOUD_BUILD_ROUND16_RESULTS.md`）。
- 版本号仍 **v0.0.6 / versionCode 6**，别升。

## 4. 云端自检清单
- [ ] `build_rt.sh` 能编出 `libcfss_rt.so`（新增 shader 不能有 GLSL ES 3.0 语法错误；unif orm 名称别写错——r11 的 glError 0x502 就因 uniform 名错）。
- [ ] `--aa off` 时与 r16 行为字节级一致（除了多一个 `aa_pass_avg=0.00` 字段）。
- [ ] `--aa smaa` + `--sr off/lite` 都能跑；`--overlay layer` 跑 10s 无 `glError`。
- [ ] 输出 zip 名 `wxpt_qnn_htp_v81_r17.zip`。
