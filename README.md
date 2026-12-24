# FlowScale

[English](README_en.md) | 简体中文

**面向 Android 的 NPU 插帧 / 超分图形增强框架。**

FlowScale 是一个面向已 root Android 设备的多 OS、插件化图形增强模块。核心理念很简单：把光流估计和轻量神经超分交给手机 **Hexagon NPU**，同时把系统集成做得安全、可回滚、可按应用扩展。

<p>
  <img alt="Version" src="https://img.shields.io/badge/version-0.0.6-blue.svg">
  <img alt="Platform" src="https://img.shields.io/badge/Android-10%2B-3DDC84.svg?logo=android&logoColor=white">
  <img alt="Root" src="https://img.shields.io/badge/root-KernelSU%20%7C%20Magisk-orange.svg">
  <img alt="NPU" src="https://img.shields.io/badge/NPU-Snapdragon%20HTP%20v81-8957e5.svg">
  <img alt="License" src="https://img.shields.io/badge/license-MIT-lightgrey.svg">
</p>

> [!IMPORTANT]
> **项目状态：早期开发（v0.0.6）。**
> QNN/HTP 推理后端和离线 `Flow -> warp/blend -> SR` 管线已在骁龙 8 Elite Gen 5 设备上验证通过；系统层采集/覆盖层回显管线**尚未接入**，因此目前不会改变屏幕上的视频或游戏画面。当前可用的功能是系统 GameManager 降采样基线。路线图见 [Roadmap](#roadmap)。

---

## 特性

- **高通 QNN / Hexagon HTP NPU 后端**
  - 轻量残差 ESPCN `SR x2`：`256x256 -> 512x512`，FP16，SM8850 上约 3.4 ms/tile
  - 轻量 `FlowNetS-lite` 光流：`128x256x6 -> 128x256x2`，约 1.1 ms/帧
  - 常驻 `qnn_runner` 守护进程，Unix socket 提供 `flow` / `sr` / `stats` / `stop`
- **按应用插件系统**
  - 每个游戏/视频应用独立开关和档位
  - 内置原神、哔哩哔哩、抖音、抖音极速版插件
  - 内置 HUD/UI 掩码模板（小地图、技能按钮、右侧操作栏、字幕、弹幕区等）
- **视频应用模式**
  - 视频应用不启用 GameManager 降采样，只走超分/插帧
  - 支持“仅全屏”或“信息流也生效”，并可保留 UI 层由后端按掩码保护
- **安全、可回滚的 root 生命周期**
  - 只写模块目录
  - 不修改 `/system`、`/vendor`、`/boot`、SELinux 或系统属性
  - 默认不注入游戏客户端；高风险后端由策略拦截
  - 退出应用或关闭模块时自动还原 GameManager 游戏模式
- **Miuix / HyperOS 风格 WebUI**
  - 纯本地离线资源，无 CDN
  - 游戏/视频分组、单应用详情页、全局开关、新建插件、后端状态、日志、NPU 只读探测
- **可扩展**
  - 用 `new-plugin` 添加新应用
  - 在 `backends/<id>/` 实现 `backend.sh` 契约即可接入新引擎

---

## 架构

```
FlowScale module
├── service.sh / common/core.sh       前台检测 + 插件生命周期
├── plugins/<package>/                每应用配置 + HUD/UI 掩码
├── webroot/                          本地 Miuix 风格 KernelSU WebUI
├── backends/
│   ├── qcom_npu/                     高通 QNN/HTP 后端
│   │   ├── qnn_runner                NPU 常驻推理守护进程
│   │   ├── cfss_offline              离线 Flow -> warp -> SR 验证工具
│   │   ├── models/                   QNN context 二进制（单独下载/构建）
│   │   ├── runtime/                  QNN 运行库 + Hexagon skel（不随仓库分发）
│   │   └── build/                    C 源码、ONNX 导出、转换脚本
│   └── example/                      后端模板
└── tools/                            CLI、插件生成、截图采集、诊断
```

### 当前推理链路

```
prev + next frame
      │
      ▼
  降采样 128x256x6
      │
      ▼
  qnn_runner (Hexagon HTP) ── Flow ──► 128x256x2 运动矢量
      │
      ▼
  warp/blend 中间帧（当前为 CPU 参考实现，下一步换 GPU shader）
      │
      ▼
  qnn_runner (Hexagon HTP) ── SR x2 ──► 2x 超分帧
```

### 计划中的显示链路

```
App / Game ──► SurfaceFlinger ──► 系统层镜像采集
                                      │
                                      ▼
                              GLES/Vulkan 合成器
                         (HUD 掩码、warp/blend、SR、VSync)
                                      │
                                      ▼
                              不可触摸覆盖层
```

设计文档：[`docs/P2_CAPTURE_OVERLAY_DESIGN.md`](docs/P2_CAPTURE_OVERLAY_DESIGN.md)

---

## 当前状态

| 组件 | 状态 |
|---|---|
| KernelSU/Magisk 模块生命周期 | ✅ 可用 |
| 按应用插件与 WebUI | ✅ 可用 |
| GameManager 安全降采样基线 | ✅ 可用并验证 |
| QNN/HTP 运行时探测 | ✅ SM8850（HTP v81）验证 |
| `qnn_runner` 单帧推理 | ✅ 验证 |
| `qnn_runner` 守护进程 IPC | ✅ 验证 |
| 离线 `Flow -> warp/blend -> SR` 管线 | ✅ 验证 |
| 真实权重 SR/Flow 模型 | ✅ 演示级权重（单独发布或自行构建） |
| 系统层采集 + 覆盖层回显 | 🚧 设计已完成，下一阶段实现 |
| 屏幕内游戏/视频实际增强 | ⏳ 等待采集/回显管线 |
| GPU shader warp/blend + HUD 掩码 | ⏳ 计划中 |
| 真实运动光流微调 | ⏳ 计划中（Sintel/KITTI） |

### 已验证设备

- Xiaomi 25098PN5AC（HyperOS 4 / Android 17 / Snapdragon SM8850）
- 临时 KernelSU root，BL 锁定
- HTP v81 运行库，v79 兼容模型

### 实测性能（v0.0.6）

| 阶段 | 结果 | 说明 |
|---|---:|---|
| SR x2 `qnn_runner run` | 稳态约 3.4 ms/tile | 20 次平均 4.28 ms（含预热） |
| Flow `qnn_runner run` | 稳态约 1.0–1.1 ms/帧 | 20 次平均 1.19 ms |
| Flow socket 往返 | 12.17 ms | 含文件 IO；daemon 纯 NPU 5.59 ms |
| CPU warp/blend（256x256） | 5.24 ms | 仅参考实现 |
| SR x2 socket 往返 | 22.11 ms | 含文件 IO |

这些不是最终产品延迟：离线工具通过 raw 文件读写，下一步会消除磁盘 IO 并把 warp/blend 搬到 GPU shader。

---

## 环境要求

- Android 10 及以上（推荐 Android 13+）
- Root：**KernelSU**（已测试）或启用 Zygisk 的 Magisk
- 架构：arm64-v8a
- NPU 后端：
  - 带 Hexagon HTP 的骁龙平台（已在 SM8850 / HTP v81 验证，附带 v79 context binary）
  - QNN/QAIRT 运行库与匹配的 Hexagon skel（本仓库不重新分发，见后端 README）
- 需要配置的游戏或视频应用

---

## 安装

1. 从 [Releases](../../releases) 下载模块 zip，或从源码构建。
2. 在 KernelSU/Magisk 管理器中刷入并重启（临时 root 设备重新获取 root）。
3. 将 NPU 资产放入 `backends/qcom_npu/`（见 [`backends/qcom_npu/README.md`](backends/qcom_npu/README.md)）。
4. 在 KernelSU 管理器打开模块 WebUI。
5. 选择游戏或视频应用，配置功能和档位，然后启动应用。

> [!NOTE]
> 本仓库**不分发**高通私有运行库（`libQnnHtp.so`、`libQnnHtpV*Skel.so` 等）或大型模型二进制。请使用自有 QAIRT SDK/授权来源，或使用 Releases 中允许分发的资产。

---

## 使用

### WebUI

打开 **KernelSU 管理器 -> 模块 -> FlowScale -> WebUI**。

- **游戏页**：紧凑应用列表，显示已开启功能标签；点击进入单应用详情页。
- **设置页**：模块总开关、后台服务状态、全局基线/后端/注入开关、轮询间隔。
- **状态页**：后端可用性、NPU 只读探测、最近日志。
- 单应用可配置：
  - 插件启用/禁用
  - 系统降采样基线开关
  - 超分开关与档位（`960p` / `1080p` / `2K`）
  - 插帧开关、目标帧率（`60` / `90` / `120`）、倍率（`1x`–`4x`）
  - 目标档位（`performance` / `balanced` / `quality`）
  - 光线追踪（`off` / `screen_space`，仅屏幕空间近似，不是桌面级光追）
  - 视频专用：仅全屏/信息流模式、保留 UI 层
  - 立即应用 / 还原 / 游戏内截图采集
  - 删除用户自建插件

### 命令行

```sh
sh /data/adb/modules/cfss_universal/tools/cfss.sh status
sh /data/adb/modules/cfss_universal/tools/cfss.sh apply com.miHoYo.Yuanshen
sh /data/adb/modules/cfss_universal/tools/cfss.sh revert com.miHoYo.Yuanshen
sh /data/adb/modules/cfss_universal/tools/cfss.sh disable
sh /data/adb/modules/cfss_universal/tools/cfss.sh enable

sh /data/adb/modules/cfss_universal/tools/cfss.sh new-plugin com.example.game "Example Game" 0.80 60 game
sh /data/adb/modules/cfss_universal/tools/cfss.sh new-plugin com.example.video "Example Video" 0.80 60 video
sh /data/adb/modules/cfss_universal/tools/cfss.sh collect com.miHoYo.Yuanshen
sh /data/adb/modules/cfss_universal/tools/cfss.sh backend-list
sh /data/adb/modules/cfss_universal/tools/npu_probe.sh
```

### 离线推理验证

```sh
sh /data/adb/modules/cfss_universal/tools/pipeline_selftest.sh
```

PPM 预览输出到 `/sdcard/Download/cfss_universal/offline_out/`。

---

## 插件配置

内置插件在 `plugins/<package>/`，用户插件在 `data/plugins/<package>/`。

```sh
PACKAGE=com.miHoYo.Yuanshen
DISPLAY_NAME="原神"
PLUGIN_ENABLED=1
PLUGIN_TYPE=game             # game | video
ENGINE="Unity/Vulkan"

FEATURE_BASELINE=1
FEATURE_SUPERRES=0
FEATURE_FRAMEGEN=0

BASELINE_DOWNSCALE=0.80
BASELINE_FPS=60

SUPER_RES_TIER="1080p"
FRAME_GEN_TARGET_FPS=60
FRAME_GEN_MULTIPLIER=1

TARGET_MODE="balanced"
RAY_TRACING_MODE="off"
HUD_MASKS="hud_masks.json"
ALLOW_ANTICHEAT_INJECTION=0
```

视频插件：

```sh
PLUGIN_TYPE=video
FEATURE_BASELINE=0
VIDEO_FULLSCREEN_ONLY=0
VIDEO_KEEP_UI=1
```

后端环境契约：[`docs/BACKEND_API.md`](docs/BACKEND_API.md)

---

## NPU 后端

`qcom_npu` 通过 QNN 使用高通 Hexagon HTP：

- `qnn_runner probe` 检查 QNN 库、模型和 HTP context
- `qnn_runner run --model sr_x2.bin --input tile.raw --output out.raw --repeat 50` 离线推理并打印纯 `graphExecute` 耗时
- `qnn_runner start <package>` 在 fork 后的子进程加载 SR 和 Flow，Unix socket 命令：
  - `sr <in.raw> <out.raw>` -> `ok <ms>`
  - `flow <in.raw> <out.raw>` -> `ok <ms>`
  - `stats`
  - `stop`

运行时注意：

- FastRPC 的 `ADSP_LIBRARY_PATH` 必须用分号 `;` 分隔
- 部分设备无法从 `/data/adb/modules` 加载 Hexagon skel，`backend.sh` 会自动镜像 runtime 和 runner 到 `/data/local/tmp/cfss_universal_qnn_runtime`
- Unix socket 路径需小于 108 字节，`backend.sh` 使用短状态目录
- 运行时文件为临时文件并自动重建，不修改 `/system`、`/vendor`、`/boot`

更多：[`backends/qcom_npu/README.md`](backends/qcom_npu/README.md) 和 [`docs/RESEARCH_NPU.md`](docs/RESEARCH_NPU.md)。

---

## 从源码构建

```sh
export ANDROID_NDK=/path/to/android-ndk-r27b
sh backends/qcom_npu/build/runner/build.sh build-arm64
sh backends/qcom_npu/pipeline/build_offline.sh build-arm64

python3 backends/qcom_npu/build/onnx/gen_models.py

export QAIRT_SDK_ROOT=/path/to/qairt/2.50.0.260828
sh backends/qcom_npu/build/scripts/convert_all.sh both
```

完整说明：[`docs/CLOUD_BUILD_REQUIREMENTS.md`](docs/CLOUD_BUILD_REQUIREMENTS.md)。

### 更多工具

```sh
# 一键体检：root / 模块 / 服务 / 插件 / 后端 / NPU / FastRPC / 游戏模式
sh /data/adb/modules/cfss_universal/tools/doctor.sh

# NPU 离线跑分（Flow + warp + SR；WebUI「状态」页也有同一按钮）
sh /data/adb/modules/cfss_universal/tools/cfss.sh bench

# 生成发布用模块 zip（需要 zip 命令，建议在云主机 / Termux 运行）
sh /data/adb/modules/cfss_universal/tools/pack_release.sh
```

WebUI「状态」页会显示当前运行中的 NPU 守护进程，并可一键运行离线跑分。

### P2 采集探针（下一轮云端编译）

`backends/qcom_npu/build/capture/CfssCapture.java` 是一个 root `app_process` 小工具，用于验证：通过 hidden API 创建镜像显示并把帧写入 `ImageReader`，再保存为 PPM。它不注入游戏，也不修改系统状态；编译脚本为同目录 `build_capture.sh`，运行方式：

```sh
CLASSPATH=/data/local/tmp/cfss_capture.jar app_process /system/bin CfssCapture \
  --out /data/local/tmp/cfss_cap --frames 2 --wait-ms 2000
```

Android 13–17 的 hidden API 签名可能不同，代码已全部走反射并逐步打印错误，方便在真机上定位。

---

## 路线图

- [x] 模块骨架、插件系统、安全 GameManager 基线
- [x] Miuix 风格 WebUI，支持按应用设置与新建插件
- [x] QNN/HTP 探测与单帧推理
- [x] `qnn_runner` 常驻 IPC（SR + Flow）
- [x] 离线 `Flow -> warp/blend -> SR` 验证
- [ ] P2.1 通过虚拟显示/SurfaceControl 进行系统层镜像采集
- [ ] P2.2 不可触摸覆盖层显示与干净退出
- [ ] P2.3 GLES/Vulkan warp/blend + HUD 掩码 + VSync 节奏
- [ ] P2.4 游戏低延迟模式与视频信息流模式
- [ ] Sintel/KITTI 真实光流微调
- [ ] 更好的 SR 训练与量化
- [ ] WebUI 显示每应用实时 FPS/延迟/NPU 耗时

---

## 安全与兼容性

- 面向**临时 root + 锁 BL** 设备设计：不触碰 boot/vendor/system 分区
- 默认不注入游戏客户端；声明 `REQUIRES_GAME_HOOK=1` 或 `ANTICHEAT_INJECTION=1` 的后端需全局与单应用策略同时允许才会启动
- FlowScale **不提供**反作弊规避、检测绕过或进程隐藏；系统级增强仍可能违反在线游戏条款，风险自负
- DRM/secure 视频层可能无法采集，后续实现必须回退原画面而不是黑屏
- “光线追踪”仅限可选屏幕空间近似，不等同于桌面 RTX 级硬件光追

---

## 命名说明

FlowScale 是独立项目，与 NVIDIA、AMD、高通、小米以及 ChronoFlow SS 作者无关。内部模块 id 保持 `cfss_universal`，以兼容已安装设备的数据目录。

---

## 贡献

欢迎 Issue 和 PR。新应用先用 `tools/new_plugin.sh` 和 `tools/collect_game.sh`；新引擎实现 `backends/<id>/backend.sh` 契约并在 `backend.conf` 声明能力。

请不要提交：
- 个人 token 或凭据
- 厂商私有运行库
- 设备私有路径或用户数据

---

## 许可证

项目代码采用 [MIT License](LICENSE)。第三方组件和厂商 SDK 遵循各自许可证。基于 DIV2K 训练的模型为演示资产，再分发前请确认数据集和模型许可。

---

## 重启与临时 Root

- WebUI「设置」页的「重启服务」只重启 FlowScale 后台服务，不会重启手机。
- 「系统重启」会自动区分 Root 模式：
  - **临时 Root**（锁 BL / KernelSU late-load）：执行 `/data/adb/ksud soft-reboot`，保留内核模块与 root；
  - **永久 Root**：执行普通系统重启。
- 检测依据：`ro.boot.flash.locked=1` / `verifiedbootstate=green|red` 或运行时 kernelsu LKM 无持久启动补丁。
- 命令行：`sh /data/adb/modules/cfss_universal/tools/cfss.sh reboot`（`--dry-run` 仅显示将执行的命令）。

---

## 系统视频增强白名单（VPP FRC / AIS / DVE）

HyperOS / MIUI 的视频超帧、超分、画质增强由 `vendor.xiaomi.hardware.videoservice` 根据
`/data/vendor/video/videobox.json` 中的白名单决定是否对某个应用生效。默认白名单包含 B 站
（`tv.danmaku.bili`）、爱奇艺、优酷等，但**不包含抖音**（`com.ss.android.ugc.aweme`）与抖音极速版
（`com.ss.android.ugc.livelite`），这就是视频工具箱的“超帧/超画”对抖音没效果的原因。

FlowScale 提供了可回滚的白名单独热工具：

```sh
# 查看某个应用是否在白名单
sh /data/adb/modules/cfss_universal/tools/cfss.sh videobox status com.ss.android.ugc.aweme

# 手动加入白名单（自动备份原文件到 data/backup/videobox.json.orig 并重启 videoservice）
sh /data/adb/modules/cfss_universal/tools/cfss.sh videobox apply com.ss.android.ugc.aweme

# 还原白名单
sh /data/adb/modules/cfss_universal/tools/cfss.sh videobox revert
```

- 只修改 `/data/vendor/video/videobox.json` 这一份运行数据，不改 `/system` `/vendor` 分区。
- 首次修改前自动备份原文件；`revert` 可完整还原。
- WebUI 中视频插件详情页会显示「系统视频增强白名单」状态并提供「加入」按钮；
  「设置」页可关闭 `系统视频增强白名单` 自动加入。
- 视频插件应用时若 `VIDEOBOX_PATCH=1`，会自动把该应用加入 FRC/AIS/DVE 三个白名单并重启 videoservice。
- 重启后若系统云端配置覆盖了该文件，可在应用重新进入前台时自动再次加入；也可手动 `videobox apply`。

---

## 温控自适应（移动端 DRS）

游戏插件默认 `ADAPTIVE_ENABLED=1`，核心每轮轮询读取 `dumpsys thermalservice` 与电池温度，自动调节 GameManager 降采样/帧率：

- 正常档 L0：使用插件设置（例如 0.80× / 60fps）
- 温控档 L1：皮肤 ≥47°C 或电池 ≥42°C 或 thermal status ≥2 → 降采样倍率 -0.05
- 温控档 L2：皮肤 ≥50°C 或电池 ≥45°C 或 thermal status ≥3 → 降采样倍率 -0.10，帧率上限 ≤45
- 降温后逐级恢复，避免来回抖动；退出游戏自动还原

WebUI 游戏详情页可开关“温控自适应”并查看当前档位；状态页显示实时温度、thermal status 与刷新率。

更完整的 DLSS-on-mobile 能力拆解与路线见 [`docs/DLSS_ROADMAP.md`](docs/DLSS_ROADMAP.md)。

---

## 高刷增强、档位预设与功耗监控

- **高刷增强（120Hz）**：设置页 `FORCE_HIGH_REFRESH=1` 后，插件前台时临时把 `peak_refresh_rate` / `miui_refresh_rate` / `min_refresh_rate` 设为 120，退出/关闭/卸载时自动还原原值（首次切换前保存到 `data/state/refresh_orig.env`）。实测本机可由 90Hz 切到 120Hz。
- **档位预设**：游戏详情页「应用档位预设」按 `TARGET_MODE` 写入 GameManager 基线：性能 `0.70×/45`、均衡 `0.80×/60`、画质 `0.90×/60`；命令行 `cfss.sh` 无直接预设命令时可用 `webui_api.sh preset <pkg> <mode>`。
- **温控 L2 联动后端**：自适应到 L2 档（皮肤≥50°C / 电池≥45°C / thermal ≥3）时自动暂停 NPU/GPU 增强后端，只保留降采样；温度下降回到 L0/L1 后重新启动后端。
- **功耗/频率监控**：状态页与 `webui_api.sh state` 输出 `BATTERY_POWER_MW`、`BATTERY_CURRENT_MA`、`BATTERY_CHARGING`、`GPU_FREQ_MHZ`、`GPU_BUSY`、`REFRESH_RATE` 及 `THERMAL_STATUS`/各温度。

---

## v0.0.6：温度趋势、一键低功耗、档位联动

- **温度历史**：后台每次轮询记录 `timestamp skin cpu gpu npu batt thermal_status` 到 `data/thermal_history.log`（保留约 120–200 行）；状态页显示最近 10 次皮肤温度趋势条。
- **一键低功耗**：设置页「一键低功耗」把除原神默认插件外的游戏插件切到性能预设（0.70×/45、TARGET_MODE=performance），并备份原配置；「恢复」还原备份。
- **目标档位联动**：游戏插件详情页切换「目标档位」时，会同步把降采样/帧率写成对应预设（性能 0.70×/45、均衡 0.80×/60、画质 0.90×/60）。
- **CLI**：`webui_api.sh history`、`webui_api.sh history-clear`、`webui_api.sh low-power on|off`。

---

## 第三轮云端产物（v0.0.6）

已接入并验证：

- **`qnn_runner`**：`perf_profile`（HTP 功耗档）、静止跳过（`flowdiff`、`flow ... <threshold>`）、`--in-fd/--out-fd`、socket `perf <profile>`、`stats` 扩展；设备 `probe` 显示 `htp ext OK perf_profile=balanced soc_model=87`
- **NPU 档位联动**：`backend.sh` 根据插件 `TARGET_MODE` / 温控档自动选择 HTP 档：`performance`→`balanced`、`quality`→`sustained_high_performance`、温控 L1→`balanced`、温控 L2→`power_saver`；可用 `CFSS_HTP_PERF_PROFILE` 强制覆盖
- **`cfss_gpu`**：EGL pbuffer + GLES3 `warp_blend` / `hud_mask` / `sr_lite` 离线合成可运行（本机约 1.8–2.0ms mid、3.7ms sr_lite/512×512）
- **`cfss_capture.jar`**：已编译，但在 Android 17 `app_process` 下 `DisplayManagerGlobal.getDisplay [int]` 签名变化导致 `NoSuchMethodException`，已在 `for_cloud/README_第三轮产物修复说明.md` 记录待云端修正
- **`cfss_offline` 多帧 CFTSR-lite**：设备上 `ch==1` 分支调用 3 通道 `sample_bilinear()` 越界导致 SIGSEGV，已定位并修复（新增 `sample_bilinear1()`），修复源码在 `backends/qcom_npu/pipeline/cfss_offline.c` 与 `for_cloud/cfss_offline_fixed.c`，待云端重编
- 后端热切换修复：配置变化重新应用时先停旧 `qnn_runner`，避免重复守护进程
- WebUI 状态页显示当前后端 HTP 档（如 `HTP 档 balanced`）

---

## 方向与边界（r16 / 方向纠正后）

主线目标：**把 overlay 基线修稳 60fps → 加后处理 SMAA（原神移动端无 AA，ROI 最高）→ 逐游戏 profile + 自适配工具链**。所有验收都带 fps 与电量/电流数据。

| 阶段 | 内容 | 状态 |
|---|---|---|
| P0 | r16 验证：`--sr off` ≥55fps；`--sr lite low` sr_pass ≤3ms；触控修复 | ✓ r17 实测：离屏 `--sr off` 89.9fps(load 10)；`sr_pass` 2.6–3.6ms；触控 r17 修复（`setTrustedOverlay(true) ok`，`dumpsys input` 父层 NOT_TOUCHABLE\|TRUSTED_OVERLAY，logcat 无 `Not sending touch gesture`） |
| P1 | SMAA 1x 后处理（`--aa off\|smaa`，默认 off，≤1.5ms） | ✓ r17 落地：low 0.16–0.67ms、high 0.21ms；`--sr lite low --aa smaa low` 62.1fps；`--aa off` 与 r16 一致（详见 `docs/CLOUD_BUILD_ROUND17_RESULTS.md`） |
| P2 | 降内部渲染精度（0.80）+ lite + SMAA 的 fps / 功耗闭环 | 下一轮（`for_cloud/README_第十八轮指令_P2功耗闭环与小修正.md`） |
| P3 | 域内微调 SR（只换权重，不改结构） | 待做（同结构 24/24 bilinear base，DIV2K val10 ≥32.7 回归） |
| P4 | profile 加载器 + `cfss_probe` + `cfss_tune` + WebUI masks 读写 | ✓ 已落地（`docs/P4_PROFILE_TOOLCHAIN.md`），3 个样例 profile 在 `data/profiles/` |

**明确不做（hard NO）**

| 不做 | 原因 |
|---|---|
| 加宽/加深 SR 网络、训 EDSR/transformer | 已证伪（+0.02 dB），MAC 预算不够 |
| GAN / 扩散 / 感知损失 | 本机无 GPU；编造纹理 = 闪烁、破坏 UI |
| 更大的 flow 网络 | 游戏负载下 flow 已 24ms；不解决 60fps |
| 拆包找运动矢量/深度、进程内注入 | 运行时缓冲不在 apk；网游反作弊 |
| 假光追 / SSAO / 单目深度 | 无准确 depth；halo + 假暗边 |
| 默认开 TSR | 实测 19.5–23fps；五段合计需 ≤5ms 才讨论（现约 36ms） |
| 承诺“接近 PC 画质” | 只能收回 AA / 清晰度 / 帧率三项，光影不可为 |

> TSR（时域超分）保留为实验档，默认 off，`--tsr-min-fps 45` 低于自动关。五段计时（r16，负载下）：
> `tsr_grab 1.21 / flow_ipc 26.69 / flow_up 2.57 / tsr_gpu 4.02 / copy 1.88 ms` —— 瓶颈是 NPU flow 推理。
