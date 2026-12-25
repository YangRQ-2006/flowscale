# P4：逐游戏 profile 工具链（probe / tune / masks）

对应方向纠正文档 P4 的两步，**只做这两步**：profile 加载器 + 探测/调档 CLI + WebUI 写回 masks。
不需要 profile 也能工作 —— **没有 `data/profiles/<pkg>.json` 时就一个 `[ -f ]` 判断，不 fork 任何进程**。

## 1. profile 文件

`data/profiles/<pkg>.json`（样例在仓库 `data/profiles/`，直接拷到模块目录即可用）：

```json
{
  "pkg": "com.miHoYo.Yuanshen",
  "engine": "Unity/Vulkan",
  "downscale": "0.80",
  "fps": "60",
  "sr": "off",
  "sr_quality": "low",
  "aa": "off",
  "aa_edge": 0.10,
  "hud_masks": "hud_masks.json",
  "refresh_rate": "auto",
  "source": { "engine": "none", "risk": "high", "enabled": false }
}
```

字段 → 生效点（`common/core.sh` 的 `cfss_profile_load`，由 `cfss_load_plugin` 调用）：

| 字段 | 覆盖的插件变量 | 说明 |
|---|---|---|
| `downscale` | `BASELINE_DOWNSCALE` | `0.3–0.9` 或 `disable` |
| `fps` | `BASELINE_FPS` | `24–144` 或 `disable` |
| `sr` | `FEATURE_SUPERRES` | `lite` → 1；`off` → 0 |
| `aa` | `CFSS_AA`（→ `rt_ctl.sh` 的 `--aa`） | `off` / `smaa`；**r17 之前二进制忽略该参数** |
| `refresh_rate` | `REFRESH_RATE` | `auto` 或数字 |

`context.env` 追加 `CFSS_AA=` 与 `CFSS_PROFILE=`（路径），`rt_ctl.sh` 据此给 cfss_rt 加 `--aa smaa`。
`cfss_plugin_sig` 里带 `CFSS_AA`，所以改 profile 后后台轮询会自动重新应用。

### `source.engine` 规则（硬约束，代码里强制执行）

- 只允许单机 / Unity Mono / 开源引擎的 adapter；profile 里必须 `"risk": "high"` 且 `"enabled": false`。
- 违反其中之一（或写到在线网游）→ **整条 `source.engine` 被忽略**并写 `core.log`；
  本构建里 risky adapter **根本没有实现**，它只是元数据，不会加载任何注入代码。
- 主线代码中**没有** Zygisk / LSPosed / Frida 调用（grep 可验证）。

## 2. `cfss_probe.sh <pkg>` —— 生成 profile 骨架

```
tools/cfss_probe.sh com.miHoYo.Yuanshen            # 打印 JSON 骨架（不写盘）
tools/cfss_probe.sh com.miHoYo.Yuanshen --write    # 写到 data/profiles/<pkg>.json（已存在则拒绝，--force 覆盖）
tools/cfss_probe.sh com.miHoYo.Yuanshen --frames 0 # 跳过截图/锯齿率
```

做的事（全部只读）：① `dumpsys SurfaceFlinger --list` 找层名；② `/proc/<pid>/maps` 猜引擎/Vulkan；
③ `dumpsys package` 取版本；④（可选，屏幕亮时）`cfss_capture.jar` 抓 1 帧 + `cfss_gpu --edge`（r17 起提供该子命令）
算边缘率 >0.06 时建议 `aa=smaa`；⑤ 以插件现有配置填 `downscale/fps/refresh_rate`。
**没有 profile 的包不会被探查**，probe 只在手动运行时发生。

## 3. `cfss_tune.sh <pkg>` —— 三档 A/B

```
tools/cfss_tune.sh com.miHoYo.Yuanshen [--seconds 8] [--modes off,lite,lite+smaa] [--write]
```

- 三档固定：`off` = `--sr off --aa off`；`lite` = `--sr lite --sr-quality low`；`lite+smaa` 再加 `--aa smaa`。
- 每档用 `--overlay none`（离屏，不挡触控）跑 `--seconds` 秒，读自己 stats-file 的 `summary:` 行：
  `fps / draw_avg / sr_pass_avg / aa_pass_avg`，打印表并写 `/data/local/tmp/cfss_tune_<pkg>/result.txt`。
- 推荐规则：`lite` fps ≥55 才考虑；`lite+smaa` 需要 fps ≥55、`aa_pass ≤ 1.5 ms`、且 fps 不低于 lite−3。
- `--write` 把 `sr/aa` 写进 `data/profiles/<pkg>.json`（已有 probe 骨架则原地改这两字段 + `tuned_at`）。
- 屏幕熄灭（Doze）时直接 `exit 3`（cfss_rt 一样会 exit 3，不要当失败）。

**实测（r16 二进制，SMAA 尚未编入 → `--aa smaa` 被忽略）：见 `docs/CLOUD_BUILD_ROUND16_RESULTS.md` §2 的表。**

## 4. HUD 遮罩（WebUI 读写）

WebUI API（`tools/webui_api.sh`）新增：

| 命令 | 作用 |
|---|---|
| `masks-list <pkg>` | 列出 region 名（`MASK=…`） |
| `masks-get <pkg>` | 元数据 + 原始 JSON（`MASKS_JSON_BEGIN…END`） |
| `masks-set <pkg> <x1> <y1> <x2> <y2> [name] [static] [enabled]` | 新增或更新（同名覆盖）；坐标 0–1 校验、小数自动排序 |
| `masks-del <pkg> <name>` | 删除 |

- 读多行 JSON、写回时**规范化为一行一个 region**（保留 `screen` 宽高；`hudmasks_rt.sh` 可转换验证）。
- 文件仍是插件目录 `hud_masks.json`，`hudmasks_rt.sh` → `{"masks":[[x0,y0,x1,y1],...]}`（只取 `enabled!=false`）。
- WebUI（`webroot/app.js`）游戏详情页新增「HUD 遮罩」卡片：加载遮罩 → 每个 region 显示坐标 + 删除；
  输入 `x1,y1,x2,y2`（+名称）添加。**不拖框**（避免触摸注入/精度问题），改坐标用添加或手改 JSON。

## 5. 手工示例（3 个样例，都在仓库 `data/profiles/`）

| 包 | 引擎 | 建议档 | 备注 |
|---|---|---|---|
| `com.miHoYo.Yuanshen`（原神） | Unity/Vulkan | downscale 0.80 + fps 60，`sr=off`、`aa` 待 tune | 默认只降采样基线；SR/AA 需手动开 |
| `com.ss.android.ugc.aweme`（抖音） | video 插件 | downscale/fps disable，`sr=lite` | 视频应用不走 GameManager |
| `com.ss.android.ugc.livelite`（抖音极速版） | video 插件 | 同上 | |

> 这些样例来自 `cfss_probe.sh --frames 0`（`pid`/`probed_at`/`version` 是采集时的值，无副作用）。

## 6. 自检

```sh
sh tools/profile.sh com.miHoYo.Yuanshen --dump        # 看 profile 被正确解析
sh tools/webui_api.sh masks-list com.miHoYo.Yuanshen
sh tools/webui_api.sh masks-set com.miHoYo.Yuanshen 0.1 0.2 0.3 0.4 demo true true
sh tools/hudmasks_rt.sh plugins/com.miHoYo.Yuanshen/hud_masks.json   # 应包含上面那行
sh tools/webui_api.sh masks-del com.miHoYo.Yuanshen demo
```
