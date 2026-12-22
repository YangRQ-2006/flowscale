# CFSS Universal 后端接口与接入指南

本文档定义 `backends/` 插件的调用契约，并把酷安文章中的 ChronoFlow SS 原理拆成可实现的模块边界，方便后续开发者直接填入原生引擎，而不用重写插件/前台/生命周期框架。

## 1. 后端目录与 backend.conf

```
backends/<id>/
├── backend.conf
├── backend.sh          # 必须可执行，/system/bin/sh 兼容
└── ...                 # 原生 .so / 着色器 / 模型 / 配置等
```

`backend.conf` 字段（`KEY=VALUE`，字符串可加引号）：

| 字段 | 说明 |
|---|---|
| `ID` | 后端唯一 id |
| `NAME` | 显示名 |
| `VERSION` | 版本 |
| `CAPABILITIES` | 空格分隔：`npu.flow npu.sr gpu.flow gpu.sr hud.mask shared.mv vsync.pacing rt.screen_space` 等 |
| `REQUIRES_GAME_HOOK` | `1` = 需要 hook/注入游戏进程；默认策略会拦截 |
| `ANTICHEAT_INJECTION` | `1` = 可能触发游戏反作弊；默认策略会拦截 |
| `SUPPORTED_SOC` | 可选，如 `SM8850 MT6991` |
| `SUPPORTED_ANDROID` | 可选，如 `>=15` |

**安全策略**：只要 `REQUIRES_GAME_HOOK=1` 或 `ANTICHEAT_INJECTION=1`，必须同时满足全局 `ALLOW_INJECTION=1` 且插件 `ALLOW_ANTICHEAT_INJECTION=1` 才会被启动。原神插件默认是 `0`。

## 2. backend.sh 子命令契约

核心调用（工作目录不保证，请用 `$0` 定位自身目录）：

```sh
backend.sh probe  [package]   # 返回 0=当前设备可用；非 0=跳过
backend.sh start  <package>   # 启动；返回 0=成功
backend.sh stop   <package>   # 停止并清理；应幂等
backend.sh status [package]   # 打印状态
```

核心在调用前导出环境变量，并写入 `$CFSS_RUNTIME_DIR/context.env`：

- `CFSS_PACKAGE`：目标游戏包名
- `CFSS_PLUGIN_DIR`：插件目录（含 `plugin.conf`、`hud_masks.json`）
- `CFSS_RUNTIME_DIR`：该后端专属运行目录，日志/pid/socket 放这里
- `CFSS_MODULE_DIR`：模块根目录
- `CFSS_ENGINE`：插件声明的引擎（如 `Unity/Vulkan`）
- `CFSS_PLUGIN_TYPE`：`game` 或 `video`
- `CFSS_FEATURE_BASELINE`：是否启用系统降采样基线（0/1；video 恒为 0）
- `CFSS_FEATURE_SUPERRES`：是否启用超分（0/1）
- `CFSS_FEATURE_FRAMEGEN`：是否启用插帧（0/1）
- `CFSS_SUPER_RES_TIER`：超分输出档位 `960p` / `1080p` / `2k`
- `CFSS_FRAME_GEN_TARGET_FPS`：插帧目标帧率 `60` / `90` / `120`（WebUI 还允许 144）
- `CFSS_FRAME_GEN`：插帧倍率（1=关闭，2/3/4...）
- `CFSS_TARGET_MODE`：`performance` / `balanced` / `quality`
- `CFSS_RAY_TRACING`：`off` / `screen_space`（仅屏幕空间近似，不是桌面硬件光追）
- `CFSS_VIDEO_FULLSCREEN_ONLY`：视频类型专用；`1`=仅全屏/横屏，`0`=信息流/竖屏也尝试处理
- `CFSS_VIDEO_KEEP_UI`：视频类型专用；`1`=保留 App UI 层（后端需用 hud_masks 保护文字/按钮/弹幕）
- `CFSS_HUD_MASKS`：HUD/UI 掩码文件名（位于插件目录）

后端应根据 `CFSS_FEATURE_SUPERRES` / `CFSS_FEATURE_FRAMEGEN` 判断是否真正启用对应管线，并读取档位参数；若某项关闭则跳过该管线。没有开启任何增强功能（超分/插帧/光追全关）时核心不会启动后端。

### 视频应用与信息流（新增）

视频插件（`CFSS_PLUGIN_TYPE=video`）不启用 GameManager 降采样。后端应：

1. 通过系统合成层/视频层采集（SurfaceControl/SurfaceFlinger、MediaProjection 或虚拟屏），不要 hook 抖音/B 站客户端；
2. 按 `CFSS_VIDEO_FULLSCREEN_ONLY` 决定是否处理信息流/竖屏滑动；`0` 时信息流也处理；
3. 信息流 UI 密集：若 `CFSS_VIDEO_KEEP_UI=1`，优先分离视频层与 UI 层，至少按 `hud_masks.json` 保护右侧按钮、底部文案、顶部导航、字幕/弹幕区；
4. 检测滑动/切视频/暂停时重置光流历史并暂停插帧，避免鬼影与无效功耗；
5. 视频源常见 24/30/60fps：按源帧率选择整数倍 cadence（30→60/90/120，24→60/120 需 2.5×/5× 节奏或帧重复策略），处理音画同步；
6. 遇到 DRM/secure 视频层无法采集时直接回退，不黑屏、不崩溃。

要求：

1. `start` 必须快速返回（不要阻塞核心轮询）；后台守护进程请自行 daemon 化并把 pid 写入 `$CFSS_RUNTIME_DIR`。
2. `stop` 必须能终止所有子进程、释放共享内存/图形缓冲、删除临时 socket，可重复调用。
3. 进程被 `kill -9` 时也不能留下持久的系统修改；下次启动时核心会调用 `stop` 清理残留。
4. 不写 `/system`、`/vendor`、`/boot`；不改 SELinux/系统属性；不联网。
5. 日志写到 `$CFSS_RUNTIME_DIR/*.log` 或 stderr（核心会重定向到 `/data/adb/modules/cfss_universal/data/log/backend-<id>.log`）。

## 3. 插件格式

`plugin.conf`（shell 变量；内置插件在 `plugins/<pkg>/`，WebUI 新建插件在 `data/plugins/<pkg>/`）：

```sh
PACKAGE=com.miHoYo.Yuanshen
DISPLAY_NAME="原神"
PLUGIN_ENABLED=1
ENGINE="Unity/Vulkan"
FEATURE_BASELINE=1          # 单个游戏降采样基线开关
FEATURE_SUPERRES=0          # 单个游戏超分开关
FEATURE_FRAMEGEN=0          # 单个游戏插帧开关
BASELINE_DOWNSCALE=0.80     # 0.3~0.9 或 disable
BASELINE_FPS=60             # 数字或 disable
SUPER_RES_TIER="1080p"      # 960p / 1080p / 2k
FRAME_GEN_TARGET_FPS=60     # 60 / 90 / 120
FRAME_GEN_MULTIPLIER=1      # 1=关闭，2/3/4
TARGET_MODE="balanced"
RAY_TRACING_MODE="off"      # off / screen_space
HUD_MASKS="hud_masks.json"
ALLOW_ANTICHEAT_INJECTION=0
PLUGIN_NOTES="..."
```

`hud_masks.json`（归一化坐标，横屏参考）：

```json
{
  "screen": {"reference": "landscape", "width": 2656, "height": 1220},
  "regions": [
    {"name": "minimap", "x1": 0.015, "y1": 0.02, "x2": 0.165, "y2": 0.27,
     "static": true, "enabled": true}
  ]
}
```

- `static: true`：常驻 HUD，后端应锁定零运动矢量并给予最高权重。
- `dynamic: true` / `static: false`：仅部分时间出现的 UI（Boss 血条、聊天窗），后端需先做可见性/高频检测，避免 UI 隐藏时冻结背景。
- 半透明文字/聊天区域：建议高低频分离 + 边缘吸附保护（见文章）。

## 4. 文章算法拆解（后端实现蓝图）

### 4.1 三个管线

- **CFFG（异构帧生成）**：纯 2D RGB 估计光流，在真实帧之间插入中间帧。
- **CFSR（零振铃空间超分）**：单遍 Catmull-Rom 重建 + 自适应 1.35×–2.35× 方向性斜坡去糊 + 双带限幅防振铃。
- **CFTSR（轻量时空超分）**：带亚像素抖动的时域超分，需防滞后双锚校验、5-Tap 防振铃历史采样、色域射线裁剪。

### 4.2 关键设计（文章给出的数值可作为后端调参起点）

- **带宽/缓存预算**：NPU 光流源图 384×192、超分降采样图 256×128，按 4KB 内存页对齐；核心合成着色器 ≤32KB 指令缓存；70%–85% 平缓区域走 ≤2-Tap 快返。
- **全局预对齐**：整帧 6 自由度透视拟合 + 历史帧刚性预对齐，NPU 只在 ±1–4px 窗口算局部残差；极端超时回退轻量 GPU 光流（约 0.08ms 量级）。
- **切镜检测**：3×3 九宫格；过场/瞬移断开历史防鬼影；纯 2D 滚动/3D 纯旋转走解析旁路。
- **前景遮挡**：低分辨率重投影阶段用原子操作做前景遮挡裁决与去遮挡空洞标记。
- **HUD 保护**：非屏幕中心静态 UI 运动矢量归零并锁最高权重；半透明聊天窗/小字做高低频分离与边缘吸附。
- **多倍插帧复用**：2×/3×/4× 共用同一份光流与重投影结果，避免倍率线性增加开销；合成同遍可选 Inline SR 轻度锐化。
- **Shared-MV**：CFTSR 去抖后的运动矢量与 HUD 掩码共享给 CFFG，避免插帧把亚像素抖动误判为全屏震颤。
- **帧节奏**：原生层对齐 SurfaceFlinger 硬件 VSync 采样窗口中点，避免软定时器漂移与缓冲区堆积。
- **NPU 追帧调频**：每帧按源帧间隔、倍率、下游 GPU 耗时、是否双任务并发计算 NPU 时间预算；反馈只采样纯 NPU 执行时间；升档后连续 4 帧加速不足 6% 则屏蔽该档 180 帧；静止/零 NPU 旁路 4 帧回落省电档；帧间快速下电。
- **跨平台**：不依赖 ColorOS 私有服务；GPU 路径兼容 Vulkan 1.x / GLES 3.x、90° 预旋转、平板高分辨率差；NPU 侧高通可用 QNN/Hexagon HTP，联发科用 MDLA，需准备回退路径。

### 4.3 建议的后端架构

1. **采集层**（系统级优先）：通过 SurfaceFlinger / 合成层或 EGL 交换链接入，获取真实帧与目标 Surface；不修改游戏客户端。
2. **运动估计**：全局单应预对齐（CPU/GPU）→ NPU 局部光流（QNN/SNPE 或厂商 NPU SDK，INT8）→ 失败回退 GPU 光流。
3. **重投影/遮挡/HUD**：低分辨率重投影 + 遮挡裁决 + HUD 掩码锁零 + 动态 UI 检测。
4. **合成层**：CFSR / CFTSR / CFFG 合成，共享 MV；按 VSync 提交。
5. **控制层**：按插件 `FRAME_GEN_MULTIPLIER`、`TARGET_MODE`、HUD 掩码与设备能力调参；所有状态放 `$CFSS_RUNTIME_DIR`。

> 注意：没有真实模型权重/着色器/驱动接口时，不要假装已经实现 NPU 管线；后端 `probe` 应在缺少运行库或模型时返回非 0，让核心自动回退到安全基线。

### 4.4 关于光线追踪（对标 NVIDIA RTX 的边界）

- 桌面 DLSS Ray Reconstruction / RTX 光追依赖：引擎提供场景 BVH/几何、法线/粗糙度/金属度等 G-Buffer、光源列表、深度与相机参数，以及 GPU 的专用 RT 单元。系统模块只拿到最终 2D RGB（或最多合成层缓冲），无法恢复被光栅化丢弃的 3D 场景信息。
- 因此本框架**不承诺**在任意游戏里实现桌面级光追。`RAY_TRACING_MODE=screen_space` 只表示允许后端在 2D/深度可用时尝试屏幕空间近似（SSR 反射、SSAO、屏幕空间 GI、光线步进反射等），其遮挡/离屏信息缺失、开销与画质均不能与桌面硬件光追等价。
- 如果未来某游戏原生支持 Vulkan Ray Tracing / 引擎光追，后端应走游戏/驱动原生接口，而不是后处理猜测；原神（Unity）当前不提供该路径，插件默认 `off` 以保护帧率与温控。
- 原神有在线反作弊，任何注入游戏客户端去改渲染管线的“光追”方案风险极高，本框架默认策略会拦截 `REQUIRES_GAME_HOOK=1` / `ANTICHEAT_INJECTION=1` 的后端。

## 5. 新游戏接入流程（给后续用户）

```sh
# 1) 生成插件骨架（写入 /data/adb/modules/cfss_universal/data/plugins/<pkg>/）
sh /data/adb/modules/cfss_universal/tools/cfss.sh new-plugin com.example.game "示例游戏" 0.8 60

# 2) 打开游戏，采集截图与设备元数据
sh /data/adb/modules/cfss_universal/tools/cfss.sh collect com.example.game

# 3) 按截图校准 hud_masks.json 中的常驻 HUD 区域

# 4) 将后端放入 backends/<id>/ 并实现 backend.sh / backend.conf

# 5) 验证
sh /data/adb/modules/cfss_universal/tools/cfss.sh backend-list
sh /data/adb/modules/cfss_universal/tools/cfss.sh apply com.example.game
sh /data/adb/modules/cfss_universal/tools/cfss.sh revert com.example.game
```

## 6. 测试清单

- `probe` 在缺依赖/不支持 SoC 时返回非 0，不崩溃。
- `start` 不阻塞；`stop` 幂等且无残留进程/共享内存/图形缓冲。
- 游戏退出、切后台、强制停止、重启后均不残留系统设置（可用 `cmd game list-modes <pkg>` 验证）。
- 不向游戏进程注入代码（除非用户显式开启 `ALLOW_INJECTION=1` 且自行承担封号风险）。
- 长时间运行不修改 `/system`、`/vendor`，不触发额外环境检测。
