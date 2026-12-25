# Bug：抖音评论区文字跳动（r19 插帧开启后）

## 现象
用户：`--fg on` 后，抖音评论区文字会跳。

## 根因（两个叠加）

### 1. HUD 掩码从来就没生效（最关键）
`rt_ctl.sh` 里：
```sh
HUD="${CFSS_HUD_MASKS:-}"            # 插件里写的是相对名 "hud_masks.json"
if [ -n "$HUD" ] && [ -f "$HUD" ]; then ARGS="$ARGS --hud-masks $HUD"; fi
```
`[ -f "hud_masks.json" ]` 在 cwd 下不存在 → **`--hud-masks` 从来没有传给 cfss_rt**。
日志长期是 `sr_lite pass ready ... hud=0`、`fg` 也没有 uHud。
→ SR / fg 的所有 HUD 保护（`uHud[16]`）都没起作用，整屏（含 UI/文字）都被 warp / 超分处理。

**修复**：`rt_ctl.sh` 把相对 HUD 名解析为绝对路径（`$CFSS_PLUGIN_DIR/$HUD` → `$MOD/plugins/<pkg>/$HUD`）。
重启后日志：`hud masks from .../plugins/com.ss.android.ugc.aweme/hud_masks.json: 6 rect(s)`、
`sr_lite pass ready ... hud=6`；fg 也带上 uHud（`fg pass ready` 的 uHud/uHudN 非 -1）。

### 2. 抖音 hud_masks 没有覆盖评论区
原 aweme 掩码只有：top_tabs(0–0.14)、right_actions、bottom_caption(y .76–.98, x 0–.8)、bottom_nav、subtitle_area、center_text(disabled)。
评论区是底部弹出的面板（约 y 0.40–1.0 全宽），**不在任何区域内** → 被 fg warp（两帧文字位置不同 = 双影/跳动）。

**修复**：给 aweme / livelite / bili 的 hud_masks 各加一条 `comment_panel`（x 1.0, y 0.40–1.0，enabled）：
```
sh tools/webui_api.sh masks-set <pkg> 0.0 0.40 1.0 1.0 comment_panel false true
```
fg 里 uHud 命中 → 直接输出 cur（不 warp）；SR 同样跳过。

### 3. 顺带修：`masks-set` 读单行 region 的 JSON 会把 regions 翻倍
`_masks_rewrite` 原来按「行」取 screen 段；aweme 的 hud_masks 是 `"screen": {...}, "regions": [...` 同一行 →
新的 screen 段里带上了整段 regions，重写后文件里出现两份 regions（hud rect 6→11 重复）。
改为逐字符扫描 `"screen": { ... }` 这一个对象后截断。aweme 的 hud_masks 已从备份重建（7 个 region，无重复）。

## 修复后实测（r19 + 上述修复）
```
hud masks ... aweme/hud_masks.json: 6 rect(s)
sr_lite pass ready: ... hud=6
stats @1020: fps=51.5 sr=2.83ms flow=3.40ms fg_pass=11.48ms fg_calls=1020 fg_present=1019
```
（修复前：hud=0，fps 42，评论区文字被 warp。）

## 仍需用户确认
- 打开抖音评论区看文字是否不再跳。
- 若评论面板顶部高于 y 0.40（例如从小窗拉起），可把 comment_panel 的 y1 再调小（0.30）。
