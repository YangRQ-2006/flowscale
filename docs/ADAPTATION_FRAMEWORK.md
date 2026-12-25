# 多 ROM / 多软件适配框架（给社区 PR 用）

FlowScale 只在一台机器（Xiaomi 25098PN5AC / SM8850 / HyperOS 4 / Android 17）上开发与验证。
为了让其他 ROM / 其他机型 / 其他应用能低成本接入，本文定义三层扩展点 + 一套日志采集规范，
目标是：**别人提 PR 时只需要改一个目录里的少数文件，或者只改一个 JSON**。

---

## 0. 设计原则

1. **能用数据表达的，不用代码**：ROM 差异 → `roms/<rom_id>/profile.conf`；能力差异 → `capabilities` 声明；
   应用差异 → `plugins/<pkg>/plugin.conf` + `hud_masks.json`。
2. **探测优先于硬编码**：每项能力都有 probe（可用/不可用），不可用时自动降级，绝不硬失败。
3. **一切都写日志**：每个决策（为什么跳过 / 为什么降级 / 用了哪个 profile）都进 `core.log`，
   并有 `collect_logs.sh` 一键导出。
4. **不改系统分区**：只写 `/data/adb/modules/cfss_universal` 与 `/data/local/tmp`；不碰 `/system /vendor /boot /props`。

---

## 1. 三层扩展点

```
plugins/<pkg>/        ← 第 3 层：应用（每个 App 一个目录，数据为主，不要代码）
roms/<rom_id>/        ← 第 2 层：ROM/机型（profile.conf：哪些 API 可用、怎么探测、刷新率怎么设）
backends/<id>/        ← 第 1 层：能力实现（NPU/GPU 后端、采集、覆盖层；代码为主）
common/core.sh        ← 框架（不随适配改动，除非新增通用机制）
```

### 1.1 第 1 层：backend（已有，见 `BACKEND_API.md`）
契约不变：`backend.conf` + `backend.sh {probe|start|stop|status}` + `context.env`。
**新增字段（可选，向后兼容）**：
| 字段 | 说明 |
|---|---|
| `SUPPORTED_ROMS` | 空格分隔 ROM id（`hyperos4 coloros15 aosp16 ...`）；空=任意 |
| `REQUIRES_ROOT_API` | 空格分隔，需要框架提供的 helper（如 `display.refresh display.vdisplay overlay.layer`） |
| `MIN_FRAMEWORK` | 需要的最低框架版本（`CFSS_VERSION`） |
| `PROBE_REASON` | probe 失败时 `backend.sh probe` 应把原因写到 stdout 的一行（`REASON=...`），框架记进日志 |

### 1.2 第 2 层：rom profile（本轮新增，数据驱动）

```
roms/
├── hyperos4/
│   ├── rom.profile        # id/name/match(prop 匹配)/继承
│   └── profile.conf       # 具体差异
├── coloros15/
├── aosp16/
└── default/               # 兜底（任何未匹配到的 ROM）
```

`rom.profile`（匹配规则；按顺序、第一条命中）：
```ini
CFSS_ROM_ID=hyperos4
CFSS_ROM_NAME="HyperOS 4 (MIUI 15+/Android 15-17)"
MATCH_PROP=ro.mi.os.version.name       # 非空即匹配
MATCH_PROP_CONTAINS=OS4                 # 可选，再约束值
MATCH_ANDROID=>=15                      # 可选
PRIORITY=100
```

`profile.conf`（差异项；全部可选，缺省用 default 的值）：
```ini
# —— 刷新率 ——
REFRESH_SETTINGS="system:peak_refresh_rate system:min_refresh_rate secure:miui_refresh_rate secure:user_refresh_rate"
REFRESH_DISPLAY_CMD="display set-user-preferred-display-mode %W %H %.1f 0"   # %W %H Hz，空=不支持
REFRESH_MAX_PROBE="dumpsys display | sed -n 's/.*supportedRefreshRates \\[\\([^]]*\\)\\].*/\\1/p'"  # 取最大
REFRESH_NEEDS_NUDGE=1            # 写入后若不生效，是否需要用邻近值扰动一次 user-preferred-display-mode
REFRESH_SMART_FPS_SETTING="system:is_smart_fps"   # 该设置=1 时会压过手动刷新率；空=无此项
REFRESH_LOCK_TO_MAX_ON_ENTER=1   # 进入未配置 REFRESH_RATE 的应用时锁最高

# —— 前台检测 ——
FG_PKG_CMDS="dumpsys activity activities|topResumedActivity= ; dumpsys window|mCurrentFocus="
FG_PKG_REGEX='u[0-9]+ ([^ /]+)/'   # 从该行提取包名

# —— 基线能力 ——
GAMEMODE_CMD=game            # cmd game set/reset/list-modes（Android 12+ GameManager）
GAMEMODE_SUPPORTED=1
VIDEOBOX_PATH=/data/vendor/video/videobox.json   # HyperOS VPP 白名单；空=无
THERMAL_SOURCE=thermalservice  # thermalservice | sysfs
TEMP_ZONES_SKIN=skin TEMP_ZONES_NPU=nsp7

# —— 系统层能力（探测式，存在即用） ——
HAS_VDISPLAY=1               # DisplayManager.createVirtualDisplay（A13+ 公开 API）
HAS_SURFACECONTROL_LAYER=1   # SurfaceControl.Builder + Transaction（hidden）
HAS_USER_PREFERRED_MODE=1    # cmd display set-user-preferred-display-mode
HAS_APPOP_OVERLAY=1          # appops SYSTEM_ALERT_WINDOW
HAS_SCREENCAP=1
```

框架的 `cfss_rom_load()`（在 `core.sh` 里）：
- 用 `MATCH_PROP` / `MATCH_PROP_CONTAINS` / `MATCH_ANDROID` 匹配 `roms/*/rom.profile`；
- 命中 → 读 `profile.conf` 覆盖默认值；未命中 → `roms/default/profile.conf`；
- 结果写进 `context.env`：`CFSS_ROM_ID=...`、`CFSS_ROM_PROFILE=...`，后端可直接读；
- 日志：`rom profile: hyperos4 (matched by ro.mi.os.version.name=OS4)`。

**新增 ROM 的 PR 只需要**：加一个 `roms/<id>/rom.profile` + `profile.conf`，不改任何代码。

### 1.3 第 3 层：plugin（已有，本轮补充 schema）

`plugin.conf` 新增：
| 字段 | 值 | 说明 |
|---|---|---|
| `REFRESH_RATE` | `auto` \| `60` \| `90` \| `120` \| ... | **进入该应用时锁定的屏幕刷新率**；`auto`/空 = 屏幕支持的最高帧率（本轮新增，已接好） |
| `HUD_MASKS` | 文件名 | 已有（`hud_masks.json`） |
| `PLUGIN_TAGS` | 空格分隔，如 `antcheat unity vulkan hdr` | 可选，WebUI/日志分组 |

`hud_masks.json` 已有 schema 不变：
```json
{ "screen": {"reference":"landscape","width":2656,"height":1220},
  "regions": [ {"name":"minimap","x1":0.015,"y1":0.02,"x2":0.165,"y2":0.27,"static":true,"enabled":true} ] }
```
**约定**：归一化到参考方向（游戏通常 landscape：x 0–1 从左到右、y 0–1 从上到下）。
`tools/collect_game.sh <pkg>` 可自动截图 + 写 meta（分辨率/方向），`tools/collect_logs.sh` 可打包。

---

## 2. 能力探测表（probe matrix）

每个 ROM 的 `profile.conf` 里的能力位，框架用下面这些命令探测（`cfss_probe_caps`，写进 `state` 输出）：

| 能力 | 探测 | 失败时行为 |
|---|---|---|
| `display.refresh` | `settings get system peak_refresh_rate` 有值 或 `cmd display get-user-preferred-display-mode` 可用 | 跳过刷新率模块，日志 `refresh: unsupported (no settings/cmd)` |
| `display.vdisplay` | `cmd display` 存在 + `getprop ro.build.version.sdk >= 33` | capture 降级 screencap |
| `overlay.layer` | `SurfaceControl` 类存在（app_process 探针） | overlay 降级 `none`（离屏） |
| `game.mode` | `cmd game list-modes <pkg>` 返回 0 | baseline 关闭 |
| `npu.htp` | `backend.sh probe` 的 `qnn libs OK` | 跳过 NPU 后端 |
| `thermal` | `dumpsys thermalservice` 有 `Thermal Status:` | 跳过温控自适应 |

`cfss_capabilities()` 输出一行 `kind=ok|no`，`state` 里输出 `CAP_<name>=1|0`，WebUI 可显示。

---

## 3. 日志规范（给 issue / PR 用）

### 3.1 必须写的日志（已有，统一格式）
`core.log` 每行：`<YYYY-MM-DD HH:MM:SS> <msg>`。关键事件：
- `service started (module=...)`
- `enter foreground: <pkg> (<plugin dir>)`
- `refresh: locked <N>Hz for <pkg> (ADAPTIVE_REFRESH=1)`
- `refresh: restored to <N>Hz (no plugin app)` / `refresh: pinned 120Hz (FORCE_HIGH_REFRESH=1)`
- `backend <id> started|failed for <pkg>`
- `thermal L<x> for <pkg> (...)` / `adaptive level a -> b`
- `plugin config changed for <pkg>, re-applying`
- 每次降级都要写原因：`backend qcom_npu skipped: <reason>`

### 3.2 一键导出（本轮新增）
```sh
sh /data/adb/modules/cfss_universal/tools/collect_logs.sh        # 默认 /sdcard/Download/cfss_universal/logs/
sh .../tools/collect_logs.sh <输出目录> --with-screenshot
sh .../tools/webui_api.sh export-logs    # WebUI 用
sh .../tools/cfss.sh export-logs
```
产物 `cfss_logs_<YYYYmmdd-HHMMSS>.tar.gz`（设备有 tar；没有则保留同名目录）包含：
```
meta.txt                 设备/ROM/Android/soc/root/SELinux/vbmeta
                         刷新率全套 settings + user-preferred-display-mode
                         supportedRefreshRates / renderFrameRate / mDisplayModeSpecs
                         thermal + battery
config.conf              全局配置
status.txt               cfss.sh status
doctor.txt               doctor.sh 输出
plugins/*_plugin.conf    所有插件配置
plugins_list.txt
core.log / backend-*.log
thermal_history.log
dumps/{activity,window,power,display,thermalservice,battery,SurfaceFlinger}.txt
dumps/sf_layers.txt / focus.txt
backends/<id>.status.txt / <id>.ls.txt / qnn_state.txt / qnn_runtime_cache.txt
processes.txt
screenshot.png           仅 --with-screenshot
```
**隐私**：不收集短信/联系人/账号/包名清单以外内容；dumpsys 只截取有界 400KB 段；
`screenshot.png` 仅在显式 `--with-screenshot` 时生成。发布前提示用户检查。

### 3.3 社区反馈模板（issue）
```
### 设备
- 机型/SoC/Android/HyperOS或ColorOS 版本：
- root 方式（KernelSU / Magisk / APatch；临时 or 永久）：
### 现象
- 哪个 App / 哪个功能（基线/NPU/插帧/超分/刷新率）：
### 日志
- 已附 `cfss_logs_YYYYmmdd-HHMMSS.tar.gz`（collect_logs.sh 生成）
### 是否愿意提 PR 适配
- [ ] 愿意：我已按 docs/ADAPTATION_FRAMEWORK.md 加了 roms/<id>/ 或 plugins/<pkg>/
```

---

## 4. 新 ROM 适配步骤（PR 指南，4 步）

1. `sh tools/collect_logs.sh --with-screenshot` 生成日志包，看 `meta.txt` 的 `supportedRefreshRates`、`user_preferred_display_mode`、`settings *refresh*`。
2. `cp -r roms/default roms/<your_rom_id>`，填 `rom.profile` 的 `MATCH_PROP`（如 `ro.build.version.oplusrom` = ColorOS），
   按 `meta.txt` 调 `profile.conf`：`REFRESH_SETTINGS` 哪些键有效、`REFRESH_DISPLAY_CMD` 是否存在、
   `REFRESH_NEEDS_NUDGE` 是否需要、`GAMEMODE_SUPPORTED` 是否可用。
3. 跑 `cfss.sh status` + 前台切一次应用，确认 `core.log` 里出现 `rom profile: <id>` 和 `refresh: locked ...`。
4. 提 PR：只带 `roms/<id>/`（+ 若需要新的应用：`plugins/<pkg>/plugin.conf`、`hud_masks.json`）。

## 5. 新应用适配步骤（PR 指南，3 步）

1. `sh tools/new_plugin.sh <pkg> "<显示名>" [降采样] [fps] [game|video]`
   → 生成 `data/plugins/<pkg>/plugin.conf` + `hud_masks.json`（骨架）。
2. 进入该应用 → `sh tools/collect_game.sh <pkg>` 截图 → 校准 `hud_masks.json` 的矩形；
   把 `REFRESH_RATE` 设为目标（或 `auto`）。
3. `sh tools/cfss.sh apply <pkg>` 试跑；`cfss.sh export-logs` 收集验证证据 → 提 PR 把 `plugin.conf`/`hud_masks.json` 放进 `plugins/<pkg>/`。
   在线游戏保持 `ALLOW_ANTICHEAT_INJECTION=0`、全局 `ALLOW_INJECTION=0`。

---

## 6. 当前设备已实现（本轮）

- `common/core.sh`：`cfss_refresh_supported_max / cfss_refresh_norm / cfss_refresh_target /
  cfss_refresh_do_write / cfss_refresh_apply / cfss_refresh_current / cfss_refresh_restore`
  - 进入生效应用 → 按 `REFRESH_RATE`（插件）或 `REFRESH_DEFAULT`（全局，`auto`=最高）锁刷新率
  - 写 4 个设置键 + `cmd display set-user-preferred-display-mode` + 清 `is_smart_fps`
  - 若不生效（DMD 不重估）→ 邻近值扰动一次
  - 离开应用 → 还原到 `REFRESH_DEFAULT`；`FORCE_HIGH_REFRESH=1` 时全场景 120
- `webui_api.sh`：`ADAPTIVE_REFRESH/REFRESH_TARGET/REFRESH_RATE` 状态、`set-global ADAPTIVE_REFRESH`、
  `set-plugin <pkg> REFRESH_RATE <v>`、`export-logs`
- `tools/collect_logs.sh`：一键日志包
- `plugins/*/plugin.conf`：4 个内置插件加 `REFRESH_RATE="auto"`
- `tools/new_plugin.sh`：新插件模板带 `REFRESH_RATE="auto"`

### 已知的 ROM 差异（在这台 HyperOS 4 实测）
- `settings` 里 `secure user_refresh_rate`、`system is_smart_fps` 会覆盖 `peak/min`；必须一起改。
- `cmd display set-user-preferred-display-mode` 写入后 DMD 才会重新评估；只有 settings 改动不够。
- 相同值重复写不触发重估 → 需要“邻近值扰动”。
- 息屏（Doze）时 `createVirtualDisplay` 给 0 帧（不是失败）→ 探针/管线必须先检查 `PowerManager.isInteractive`。

---

## 7. 刷新率模块实测补充（2026-12-23，HyperOS 4）

- **系统为什么会"锁 90"**：HyperOS 在 `settings secure` 里同时有 `user_refresh_rate=90`（系统设置里那个"刷新率"开关）
  和 `miui_refresh_rate`；`system is_smart_fps=1`（智能帧率）也会覆盖手动值。只写 `system peak/min` 会被盖掉。
  → `REFRESH_SETTINGS` 要包含 `secure:user_refresh_rate`，并 `REFRESH_SMART_FPS_SETTING=system:is_smart_fps` 置 0。
- **写 settings 不立刻生效**：本机实测 DMD（DisplayModeDirector）不一定马上重估；
  `cmd display set-user-preferred-display-mode <W> <H> <Hz>.0 0` 写"首选显示模式"能驱动切换；
  同值重复写不触发 → 用邻近值（Hz+1）扰动一次再写回目标（`REFRESH_NEEDS_NUDGE=1`）。
- **息屏 / Doze**：屏幕熄灭时 DMD 不重估（`mDisplayModeSpecs` 停在旧值），`dumpsys display` 的
  `renderFrameRate` 也不动。唤醒后才会应用。→ 测刷新率要把 `screen_off_timeout` 调长/亮屏。
- 说明：本轮在 11:50 前后观察到 `user-preferred-display-mode=60` + `settings=60` → `modeId 4 (60Hz)` 生效；
  但在另一些时刻（`mCurrentFocus=null`、Doze 前后）前者改 60 DMD 仍保持 `primary (120,120)`。
  推断需要真实的前台活动窗口或亮屏状态才重估；这是社区可继续调查的点（附 `collect_logs.sh` 里
  `dumps/display.txt` + `meta.txt` 即可分析）。
