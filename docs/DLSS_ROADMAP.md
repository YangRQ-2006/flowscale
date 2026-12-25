# FlowScale：对标 DLSS 的移动端能力路线（调研与实现清单）

本文回答两个问题：桌面 DLSS 到底由哪些能力组成；在“无引擎中间态、锁 BL、临时 root、手机 NPU”的条件下，哪些可以真正做出来、哪些只能放弃或降级。

## 1. 桌面 DLSS 的能力拆解

| 组件 | 输入 | 核心机制 | 硬件依赖 |
|---|---|---|---|
| DLSS Super Resolution | 低分辨率渲染帧、相机 jitter、每像素运动矢量（MV）、深度、曝光、历史帧，可选法线/粗糙度 | 时域累积 + 神经网络重建；历史帧 reproject、clamp/抑制鬼影；输出高分辨率帧并反馈历史 | Tensor Core；必须游戏引擎集成 NGX/SDK |
| DLSS Frame Generation | 前后两帧、引擎 MV、深度、相机参数、UI/HUD 掩码、光流 | 生成中间帧；HUD 分离后合成；配合 Reflex 控延迟 | 光流硬件/神经网络，引擎数据 |
| DLSS Ray Reconstruction | 光追的 G-Buffer、法线、光照、阴影原始信号 | 神经降噪/重建 | 光追管线 + G-Buffer |
| Reflex | 游戏队列、渲染提交 | 降低输入到显示的排队延迟 | 引擎集成 |

DLSS 画质上限的本质：**引擎中间态数据 + 专用张量硬件 + 大规模训练模型 + 游戏级适配**。纯系统层方案拿不到 MV/深度/jitter，也不能改游戏渲染管线；宣称“系统级 DLSS”是不诚实的。

## 2. 手机系统层能做什么（FlowScale 的定位）

在 Android 上，如果目标是“不改游戏、不注入客户端、不碰反作弊”，系统层只能基于**最终 2D 画面**做增强：

- 低分辨率渲染 + 系统合成放大：Android `GameManager` 的 `downscale` 已经是厂商提供的“动态分辨率/DRS”雏形。这是目前对功耗/帧率最实在的一档，且完全安全。
- 2D 光流插帧：低分辨率光流估计中间帧（NPU 合适），GPU 做 warp/blend + 遮挡掩码 + HUD 保护。
- 空间/时域超分：轻量 SR 模型 + Catmull-Rom/方向性锐化/防振铃；时域累积需要用光流重投影历史帧并做一致性 clamp（近似 CFTSR 思路）。
- 帧节奏/温控/白名单等系统配合：VSync 对齐、动态降档、厂商 VPP 白名单、GameManager 基线。

这与文章 ChronoFlow SS 的“纯 2D RGB + NPU 光流”路线一致；不是桌面 DLSS 的等价替代，但能在不碰游戏的前提下获得可见收益。

## 3. 本机已具备的底座（v0.0.2 实测）

- SM8850 / HTP v81，QNN 运行时 + Hexagon skel 可用
- QNN `qnn_runner`：常驻 IPC，`sr`（256×256→512×512 FP16）稳态约 3.4 ms/tile；`flow`（128×256×6）约 1.1 ms/帧
- 离线 `cfss_offline`：Flow → CPU warp/blend → SR 2× 全链路跑通；输出 PPM 供人工检查
- 插件/WebUI/HUD 掩码/视频插件/抖音 VPP 白名单已接入
- GameManager 基线：0.80 降采样 + 60fps，退出自动还原
- **本轮新增**：温控自适应降采样（见第 4 节）

## 4. 本轮已实现：温控自适应（移动端 DRS）

`ADAPTIVE_ENABLED=1`（游戏插件默认开启）：

- 每轮轮询读取 `dumpsys thermalservice` 与电池温度：皮肤、CPU、GPU、NPU、电池
- 温度档位：
  - 正常档 L0：使用插件设置的 `BASELINE_DOWNSCALE` / `BASELINE_FPS`
  - 温控档 L1：皮肤 ≥47°C 或 电池 ≥42°C 或 thermal status ≥2 → 降采样倍率 -0.05
  - 温控档 L2：皮肤 ≥50°C 或 电池 ≥45°C 或 thermal status ≥3 → 降采样倍率 -0.10，帧率上限 ≤45
- 降温恢复每次最多降一级，避免档位抖动
- 只通过 `cmd game set` 改 GameManager 自定义模式，退出游戏自动还原
- WebUI：游戏详情页有“温控自适应”开关与当前档位；状态页显示实时温度与 thermal status；`state` 接口输出 `THERMAL_STATUS`、`SKIN_TEMP`、`CPU_TEMP`、`GPU_TEMP`、`NPU_TEMP`、`BATTERY_TEMP`、`REFRESH_RATE`

这是目前“提升游戏体验 + 降低功耗”最确定、风险最低的功能：温度上来之前少降分辨率，温度上来后自动降档避免撞墙掉帧。

## 5. 下一步可加入并实现的功能（按优先级）

### P1 已可做（设备脚本/配置级，无需新二进制）

1. **按场景切换档位**：`TARGET_MODE` 映射到默认降采样/帧率（比如画质 0.85/60，均衡 0.80/60，省电 0.70/45），WebUI 一键切三档。
2. **温控曲线联动其他开关**：L2 时自动关闭/暂停 NPU 插帧后端以进一步降功耗（需要 WebUI/核心逻辑支持）。
3. **更细的功耗指标**：webui/状态页显示电池电流/功率（`dumpsys battery` / `battery_stats`）、GPU 频率（`/sys/class/kgsl/kgsl-3d0/gpuclk`）、NPU 温度趋势。
4. **刷新率提示**：当前系统峰值 90Hz；输出 120 需要系统模式切到 120Hz + 覆盖层请求。可加入检测与提示（不强行改系统设置）。

### P2 需要下一轮云端编译（已有源码骨架或设计）

1. **HTP 调频/功耗档（NPU chase-frame DVFS）**：
   - QNN HTP 扩展支持 `perf_profile`（`burst` / `balanced` / `sustained_high_performance` / `power_saver` / `low_power_saver` / `high_power_saver` / `extreme_power_saver`）与 `rpc_control_latency`
   - 云端在 `qnn_runner` 初始化时加载 QNN Htp 设备配置（QnnHtpPerfInfrastructure），按场景和温度在 socket 上可切档
   - 静止/零光流场景跳过 Flow 推理并释放 NPU vote
2. **时域超分原型（CFTSR-lite）**：`cfss_offline` 扩展为多帧输入，用 Flow 将历史高分辨率帧重投影，加 variance clamp / 颜色射线裁剪防鬼影，再与当前 SR 融合；先离线对比 PSNR/SSIM 和肉眼
3. **前后向一致性 / 遮挡掩码**：Flow 正反向各推理一次，误差大区域不插帧或走空间回退；避免角色边缘拉丝
4. **GPU shader 合成**：将 warp/blend、HUD 遮罩、CAS 锐化/防振铃搬到 EGL/GLES 或 Vulkan 多遍/单遍 shader；NPU 只做 Flow（和可选 SR），保证 1080p 下 GPU 增量可控
5. **静止检测/切镜检测**：帧间差小暂停插帧；直方图跳变/场景切换清空历史

### P3 决定成败的系统集成（需 app_process + 隐藏 API 探索，已给探针）

1. `CfssCapture.java` 验证虚拟显示镜像 + ImageReader 取帧
2. 不可触摸覆盖层回显 + 触摸穿透 + `setFrameRate(120)`
3. DRM/secure 层黑屏检测与回退
4. 低延迟模式：原神只开轻量 SR/关闭高倍率插帧；视频允许 2×/3× 插帧
5. 热控联动：L2 档自动降级/停插帧

### P4 模型质量（云端训练）

1. SR：DIV2K + 游戏/视频截图混合训练，L1 + 边缘/感知损失，避免过锐白边；INT8 量化降低 NPU 功耗
2. Flow：Sintel/KITTI + 真实游戏/视频帧微调，EPE 从 ~1.5px 降到 <0.5px；加入前后向一致性
3. 轻量帧生成网络或光流引导融合网络（类似 FSR3-FG 思路），但要控制 NPU 时间预算

## 6. 明确不做 / 不能宣称

- 不注入游戏进程、不读游戏内存、不绕过反作弊、不做隐藏/检测规避
- 不宣称为“桌面级 DLSS/RTX”：没有引擎 MV/深度/jitter、没有 Tensor Core 级训练模型、没有硬件 RT Core
- “光线追踪”只保留屏幕空间近似能力位，原神默认关闭；不宣传为硬件光追

## 7. 建议的验收指标

- 热控：连续游戏 20 分钟，温控档自动切换日志完整、无撞墙降频、退出后 `cmd game list-modes` 恢复 `standard`
- 画质：离线/SR 输出对比双线性 PSNR；插帧中间帧与真实中间帧对比（EPE/warp 误差）
- 性能：SR <10ms/tile、Flow <5ms/帧（当前 3.4/1.1ms 已达标）；GPU shader 合成增量目标 <3ms/1080p
- 功耗：温控档 L2 相对 L0 整机功耗降低，同时帧率不低于 45
- 安全：任何时刻 `kill` 服务、退出应用、重启都能还原 GameManager 模式、停止 daemon、清理 socket/pid
