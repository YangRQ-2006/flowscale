# NPU 方案调研与可行性论证（SM8850 / HyperOS 4 / 临时 Root）

本文记录针对“用 NPU 做插帧 + 超分，避免 GPU 超分高功耗”的设备实测、GitHub 开源方案调研与桌面 DLSS 原理对照结论。所有设备侧操作均为只读，未修改系统分区、SELinux 或厂商服务。

## 1. 本机硬件与系统现状（实测）

| 项目 | 结果 |
|---|---|
| SoC | Qualcomm SM8850（board `canoe`，骁龙 8 Elite Gen 5 级） |
| GPU | Adreno（`kgsl-3d0`） |
| NPU | Hexagon NPU / HTP，厂商 DSP 库字符串含 `libQnnHtpV79.so`（HTP v79 代） |
| Android | 17 / HyperOS OS4.0.10.0 |
| Root | 临时 KernelSU（uid 0，context `u:r:ksu:s0`），BL 锁定（verified boot green） |
| SELinux | Enforcing |
| FastRPC 节点 | `/dev/fastrpc-cdsp`、`/dev/fastrpc-nsp1000`、`/dev/fastrpc-adsp*` 等 |
| 编译环境 | 设备上无 clang/gcc/NDK/python；Linux chroot 未安装 |
| NNAPI | Android 17 上无 `neuralnet` 服务（`cmd neuralnet` 不存在） |

### 厂商已有的 NPU/视频增强资产（只读发现）

- `/vendor/lib64/rfs/dsp/libVppFrcQnnHtp.so`（11.5MB，Hexagon ELF，含 QNN HTP v79）
- `/vendor/lib64/rfs/dsp/libHexlpQnnHtp.so`、`libHexlpQnnSystem.so`
- `/vendor/lib64/rfs/dsp/libvpp_frc.so`、`libvpp_gfrc_networks.so`
  - 后者包含多分辨率 `SRGAN/SR` 网络与 1.5×/2× 超分权重符号（如 `AIS_2x_AA_plus_StrongerTextureV4`、`LowerPower_1p5x_LumaNet`）
- `/vendor/lib64/rfs/dsp/libnspextensionfrcprovider.so`（帧率转换 NSP 扩展）
- `/vendor/lib64/rfs/dsp/libnspextensionsuperresolutionprovider.so`（超分 NSP 扩展）
- `/vendor/lib64/libnspframework.so`、`libnspextensionfrcservice.so`、`libnspextensionsuperresolutionservice.so`
- `/vendor/data/model/realesr_8850_fp16_qnn2.33.0.minn`（2.9MB，QNN 2.33 FP16 Real-ESRGAN 模型）
- 服务：`vendor.qti.hardware.vpp.IVppService`（`/vendor/bin/vppservice`，运行于 `mediacod`）、`vendor.xiaomi.hardware.videoservice.IVideoService`、`vendor.qti.hardware.display.postproc.IDisplayPostproc`、`vendor.xiaomi.hardware.displayfeature_aidl.IDisplayFeature`

### 关键限制

1. 这些 QNN/HTP 库只存在于 **Hexagon DSP 侧 rfs**，HLOS 侧 `/vendor/lib64` 只有旧版 `libSNPE.so` 与 NSP/VPP service 包装库，**没有可供普通进程直接 dlopen 的 `libQnnHtp.so`**。
2. 厂商 VPP/FRC/NSP 接口是**私有视频管线**（YUV/UBWC、mediacod 权限、SELinux Enforcing），没有公开 NDK API，也未发现面向 RGBA/Vulkan 游戏帧的入口。
3. `realesr_8850_fp16_qnn2.33.0.minn` 是图片级 Real-ESRGAN 模型（QNN 2.33），没有公开输入/输出描述与配套推理进程；逐帧 1080p 实时性与时序稳定性未知。
4. 锁 BL + 临时 root：只能写 `/data/adb`；不能刷 vendor/boot、不能改 SELinux、不能用需要解锁 BL 的 NPU 解锁补丁。

## 2. GitHub 开源方案调研（2026-12）

| 项目 | 技术路线 | 对本机的可用性/结论 |
|---|---|---|
| [puzzled-pancake/fsr4-hexagon](https://github.com/puzzled-pancake/fsr4-hexagon)（MIT） | 在 Winlator/GameNative 的 Wine+DXVK 环境拦截 DLSS/NGX 调用，把颜色+运动矢量送给原生 daemon；QNN/HTP 跑 FSR4 W8A8 神经网络 + GPU 计算着色器合成；含零拷贝 dma-buf GPU↔NPU 版本（gen2 implicit Vulkan layer）。RP6（骁龙 8 Gen 2，HTP v73）实测 1080p +22% fps、低档能效基本持平 | **目前最接近“手机 NPU 神经超分”的公开实现**，证明 QNN/HTP 上跑神经超分可行。但：(a) 依赖 Windows 游戏的 DLSS/NGX 拦截，原神 Android 没有 DLSS 可拦；(b) 需要 PC 上用 QAIRT SDK 2.50 + FidelityFX SDK 2.0 + NDK r28 重新编译 HTP v79 的上下文模型（作者不附权重）；(c) RP6 还需解锁 BL 的 npu-unlock 补丁；本机无法直接套用，只能借鉴架构与 QNN 调用方式。 |
| [Snowapril/fsr3-android](https://github.com/Snowapril/fsr3-android) | AMD FidelityFX FSR 3.1 的 Vulkan/arm64 移植，含空间/时域超分、光流与插帧测试 App | **GPU 计算**，不是 NPU 方案；仍依赖深度/运动矢量或 GPU 光流，正是功耗高的问题所在；可作为对照与回退参考。 |
| [thedevguy/whisper-htp-android](https://github.com/thedevguy/whisper-htp-android) | 普通 Android App 通过 ONNX Runtime QNN EP + `com.qualcomm.qti:qnn-runtime` Maven AAR 在 HTP 上推理；Manifest 声明 `uses-native-library libcdsprpc.so` 即可访问 FastRPC | **重要工程路径**：说明不必自建整套 QAIRT 运行时，可用 ORT QNN EP + qnn-runtime AAR（含 HTP stub/skel v68–v81）。但仍需匹配 HTP v79 的预编译上下文模型，且要在 PC 上构建 APK/so。 |
| [Parasaran-Python/diffuse-npu](https://github.com/Parasaran-Python/diffuse-npu) | Android Kotlin/NDK + QNN/HTP 跑 Stable Diffusion 与 Real-ESRGAN | 证明 Real-ESRGAN 类超分可上 HTP；但偏单图离线推理，未解决 120fps 时序稳定、HUD 保护与帧节奏。 |
| [OpenFGG/openfg-app](https://github.com/OpenFGG/openfg-app)、[FrankBarretta/LSFG-Android](https://github.com/FrankBarretta/LSFG-Android) | 闭源二进制；Android 游戏插帧 | **GPU 光流/插帧**，非 NPU；OpenFG 明确警告在线反作弊游戏可能被标记；未发现开源的 Android NPU 光流/插帧模块。 |
| 搜索 `QNN optical flow / frame interpolation / MEMC android npu` | — | 未发现成熟开源实现；现有开源光流多为桌面/服务器 Python 模型（RAFT/PWC/FlowNet 等），需要自行量化、转 QNN/ONNX 并做时序工程。 |

**结论：不存在可直接安装的“开源手机 DLSS（NPU 版）”模块。** 最接近的是 fsr4-hexagon 的 NPU 神经超分栈，但它绑定 Wine+DLSS 拦截和特定 HTP 代际；本机需要移植其 QNN/HTP 调用与模型编译流程，而不是简单复用。

## 3. 桌面端 DLSS 原理与手机移植边界

### 3.1 桌面 DLSS 真正依赖什么

- **DLSS Super Resolution（2/3/4）**：时域超分。输入是低分辨率渲染帧 + 相机抖动（jitter）+ 引擎提供的每像素运动矢量（MVs）+ 深度 + 曝光 + 历史帧 + 可选法线/粗糙度；神经网络（Tensor Core）输出高分辨率帧并反馈历史缓冲。需要游戏引擎集成 DLSS SDK/NGX，且模型经过大量游戏数据训练。
- **DLSS Frame Generation（3/4）**：需要光流（桌面硬件 OFA 或神经网络）+ 深度/运动矢量 + 相机参数 + UI/HUD 分离掩码，生成中间帧；同时依赖 Reflex 控制延迟。
- **DLSS Ray Reconstruction**：神经降噪器，需要光线追踪的 G-Buffer/光照/阴影原始输入。
- 结论：DLSS 的“画质上限”来自**引擎中间态数据 + 专用张量硬件 + 训练模型 + 游戏适配**，不是纯 2D 后处理能复制的。

### 3.2 手机 NPU 可移植的部分

在原神这类无引擎中间态、又不能注入客户端的前提下，只能走文章 CFSS 的“纯 2D RGB + 估计光流”路线：

1. **NPU 光流**：低分辨率（如 384×192 INT8）输入前后两帧 RGB，估计局部运动；配合全局 6 自由度透视预对齐、3×3 切镜检测、HUD 锁零矢量、遮挡/空洞裁决。
2. **NPU 轻量超分**：低分辨率帧（或光流引导的特征）走轻量 ESRGAN/ESPCN/EDSR 类网络，NPU 只处理亮度/低分辨率块，GPU 做轻量重建、去振铃与合成（文章 CFSR/CFTSR）。
3. **时域复用与共享 MV**：光流与 HUD 掩码共享给超分和插帧；低分辨率重投影、≤2-Tap 快返，控制 SLC/LPDDR 带宽。
4. **NPU 追帧调频**：按每帧预算选最低可用档，避免锁高频带来的发热；帧间快速下电。

**能移植的**：光流/超分模型推理、时域合成算法、帧节奏与 NPU 调频。**不能移植的**：引擎 MVs/深度、Tensor Core 级吞吐、DLSS 4 训练模型与光线重建。

### 3.3 三条可落地路线的评估

| 路线 | 做法 | 优点 | 风险/阻塞 |
|---|---|---|---|
| A. 自建 QNN/ORT NPU 后端 | PC 上用 QAIRT/QNN 或 ORT QNN EP 编译 HTP v79 的 INT8 光流+超分模型；Android 端原生 daemon（NDK 构建）通过 FastRPC 调用；系统层采集合成帧（SurfaceFlinger/EGL 层，不注入游戏进程） | 最接近文章方案；不改系统分区；可用插件按游戏扩展 | 设备无编译环境，必须借助 PC/NDK；需自行训练/量化模型；系统层采集与 dma-buf 零拷贝工程量大；锁 BL 下 SELinux/FastRPC 权限需验证 |
| B. 复用厂商 VPP/FRC/SR 服务 | 调 `IVppService` / `IVideoService` / `IDisplayPostproc`，利用现成 `libVppFrcQnnHtp.so`、SRGAN 网络与 `realesr` 模型 | 免模型编译、直接吃 HTP 硬件 | API 未公开、面向 YUV 视频且运行在 mediacod；对游戏 RGBA/Vulkan 缓冲接入困难；SELinux Enforcing；改动/绕过厂商服务可能影响相机/视频/显示稳定性，且无法确认合规性 |
| C. 移植 fsr4-hexagon 思路 | 复用其 QNN/HTP 推理与 dma-buf 零拷贝结构；把 DLSS 拦截替换为系统合成层采集；用 FSR4 W8A8 超分模型 | 有实测能效与代码参考（MIT） | 原项目针对 HTP v73 + Wine/NGX；需重编 v79 模型与层；无运动矢量/光流插帧；仍需 PC 工具链 |

**当前推荐**：短期保持安全基线（GameManager 降采样，已降低 GPU 功耗）；中期走路线 A/C（PC 工具链构建 NPU 后端，先离线帧测试再系统层实时接入）；不建议直接动厂商 VPP 服务。

## 4. 与本模块的衔接

- 本模块已提供后端接口与生命周期，`backends/qcom_npu/` 是 NPU 后端占位：只有放入真实 `qnn_runner`/模型并 `probe` 通过才会启动，否则自动回退安全基线。
- `tools/npu_probe.sh` 可随时只读盘点设备 QNN/HTP/厂商服务现状，结果写入 `/data/adb/modules/cfss_universal/data/npu_report.txt`。
- 反作弊边界：**不实现任何“规避反作弊审查/隐藏注入/绕过检测”的功能**。安全架构是只处理系统合成层帧数据、不修改游戏进程/内存/文件；任何声明 `REQUIRES_GAME_HOOK=1` 或 `ANTICHEAT_INJECTION=1` 的后端默认被策略拦截，原神插件保持 `ALLOW_ANTICHEAT_INJECTION=0`。即便不注入，使用系统级增强仍可能违反游戏条款或带来账号风险，需用户自行判断。

## 4.5 微玄（WeiXuan）现有资产实测（关键进展）

用户自有项目“微玄”已经解决 NPU 运行时与加载问题，设备上实测确认：

### 4.5.1 ggml Hexagon 后端（`wxpt_htp_v79.zip`）

- 包内 `libggml-hexagon.so`（arm64 host，含 FastRPC/dspqueue/VTCM/HMX 管理）+ `libggml-htp-v79.so`（Hexagon DSP skel，含 `op_conv_2d`、`op_conv_2d_dw`、`op_im2col`、`op_pool_2d`、`op_upscale`、`op_matmul`、`op_softmax`、`op_binary`、`op_concat` 等）
- 依赖 App 的 `libqti_dsp_v1_ndk.so` 与 `libcdsprpc_hex.so` shim；按 `wx_env.sh` 环境（`LD_LIBRARY_PATH`、`ADSP_LIBRARY_PATH`）运行 `llama cli --list-devices` 成功枚举 **`HTP0: Hexagon`**
- 结论：本机锁 BL + 临时 root 下可以自由加载自编译 DSP 代码并访问 HTP，NPU 路线可行

### 4.5.2 QNN 运行时与 Real-ESRGAN 模型

微玄 App `cn.yangrq.weixuan` 的 `lib/arm64/` 自带完整 QNN HTP 运行时：

- `libQnnHtp.so`、`libQnnHtpV79.so`、`libQnnHtpV81.so`、对应 Stub/Skel、`libQnnSystem.so`、`libQnnHtpNetRunExtensions.so`
- `libweixuan_qnn.so` 通过 JNI 提供 `nativeCreate / nativeRunUnet / nativeRunVae / nativeRunTe / nativeRunEsr`
- 设备 `/data/local/tmp/qnn/` 有 `qnn_cli`、`qnn-net-run`、`lib/`、`skel/libQnnHtpV81Skel.so`
- 模型：`esrgan.bin`（graph `esrgan_x4_512`，输入 `image` 512×512×3 fp32 RGB，输出 `out_image` 2048×2048×3 fp32 RGB），由 QAIRT 2.50.0.260828 编译，`soc_type=SM8850;arch=81`

实测耗时（本机，HTP）：

| 场景 | 结果 |
|---|---|
| 单次 512×512 → 2048×2048 | 约 1831 ms（含约 206 ms 进程初始化） |
| 同进程连续 5 次 | 约 18.93 s，平均 3786 ms/次 |

结论：**Real-ESRGAN x4 QNN 模型可在 HTP 上正确跑通，证明 NPU 超分可用；但该模型是离线图片级重模型，1.8–3.8 s/tile，无法用于 60fps 实时游戏。** 实时方案必须换轻量 1.5×/2× SR 模型（luma/RGB 小 tile）并补充轻量光流模型。

### 4.5.3 云端编译产物实测（2026-12-22 更新，已跑通）

云端（Doubao 目录 `wxpt_qnn_htp_v81.zip`）已交付轻量 SR/Flow 模型、真实权重与修复后的 `qnn_runner`，并接入模块 `backends/qcom_npu/`：

- SR 2×：残差 ESPCN（bilinear2x + PixelShuffle，8484 参数），输入 1×256×256×3 NHWC FP16 → 输出 1×512×512×3 FP16；DIV2K 训练，PSNR 31.43 dB（略低于 bicubic 31.85 dB，演示级）
- Flow：FlowNetS-lite（34946 参数），输入 1×128×256×6 → 输出 1×128×256×2；合成平移训练，EPE≈1.5px
- 修复了 `qnn_runner.c` 的 tensor 元数据浅拷贝悬空 bug（graphExecute `dim mismatch`）
- 设备实测（SM8850 HTP v81，`--repeat 20`）：
  - SR 2×：稳态约 3.4 ms/tile，平均 4.28 ms（含首轮 12ms）
  - Flow：稳态约 1.0–1.1 ms/帧，平均 1.19 ms
  - 输出非零、尺寸正确（SR 3,145,728 bytes，Flow 262,144 bytes）
- 设备侧适配：FastRPC `ADSP_LIBRARY_PATH` 需分号；runtime/runner 镜像到 `/data/local/tmp/cfss_universal_qnn_runtime`；短 socket 目录 `/data/local/tmp/cfss_qnn_state/<pkg>/`；start/stop 幂等
- 结论：NPU 推理链路与耗时目标已达成；下一步是实现帧采集/覆盖层回显、GPU warp/合成与 HUD 掩码，才能真正在游戏/视频中生效

### 4.5.4 常驻 IPC 与离线帧管线实测（2026-12-22 18:00 更新，已跑通）

云端第二轮产物（`wxpt_qnn_htp_v81 (1).zip`）已接入：

- `qnn_runner start` 现在在 fork 后的子进程加载 SR + Flow 两个模型，Unix socket 支持 `sr <in> <out>`、`flow <in> <out>`、`stats`、`stop`
- 新增 `cfss_offline`：两帧 256×256×3 → 降采样 128×256×6 → NPU Flow → CPU 双线性 warp/blend → NPU SR 2× → 输出 PPM/raw
- 设备实测 `pipeline_selftest.sh --synth`（256×256 测试帧）：
  - Flow socket 往返 12.17 ms，daemon 返回纯 NPU 5.586 ms
  - CPU warp/blend 5.24 ms
  - SR 2× socket 往返 22.11 ms（含读盘写盘；纯 NPU 约 3.4 ms/tile）
  - 输出 `cfss_off_prev.ppm`（256×256）、`cfss_off_mid.ppm`（256×256 插帧中间帧）、`cfss_off_sr.ppm`（512×512 SR）
  - `flow_abs_mean=0.0537`、`sr_abs_mean=0.417`，输出非零
- 产物保留在 `/sdcard/Download/cfss_universal/offline_out/` 供查看

说明：离线链路验证了“NPU Flow + GPU/CPU warp + NPU SR”在设备上真实可跑；实际 1080p/120fps 需要把 warp/blend 与 HUD 掩码搬到 GPU shader，并接入系统层采集/覆盖层（见 `P2_CAPTURE_OVERLAY_DESIGN.md`）。

## 5. 参考资料

- 酷安原文：https://www.coolapk.com/feed/75685454
- fsr4-hexagon：https://github.com/puzzled-pancake/fsr4-hexagon
- fsr3-android：https://github.com/Snowapril/fsr3-android
- whisper-htp-android：https://github.com/thedevguy/whisper-htp-android
- diffuse-npu：https://github.com/Parasaran-Python/diffuse-npu
- OpenFG：https://github.com/OpenFGG/openfg-app
- Snapdragon Game Super Resolution（需游戏引擎集成，非 NPU）：https://github.com/SnapdragonGameStudios/com.qualcomm.snapdragon.sgsr.for.unity
