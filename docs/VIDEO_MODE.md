# 视频应用与抖音信息流增强说明

## 结论

框架可以复用到抖音、B 站等视频软件。视频场景没有游戏引擎的反作弊和实时渲染限制，内容多为固定 24/30/60fps，2D 光流插帧与轻量超分的收益比游戏更明显。但视频插件是独立类型：`PLUGIN_TYPE=video`，**不启用 GameManager 降采样基线**，只走视频后端。

抖音可以强制信息流（非全屏）也尝试增强：内置抖音插件默认 `VIDEO_FULLSCREEN_ONLY=0`。但这有几个现实约束：

1. 信息流画面由视频层 + App UI 层叠加而成；系统级采集通常拿到合并后的画面，文字、按钮、头像、进度条也会一起被插帧/超分，容易产生文字鬼影或按钮模糊。
2. 因此默认 `VIDEO_KEEP_UI=1`，后端应优先只处理视频层，或至少按 `plugins/com.ss.android.ugc.aweme/hud_masks.json` 保护右侧按钮、底部文案、顶部导航与字幕区域。
3. 信息流上下滑动会频繁切视频，光流历史必须立即重置；暂停/静止画面应跳过计算省电。
4. 部分 DRM/secure 视频层无法采集，后端应回退到原画面，不黑屏不崩溃。
5. 不 hook 抖音客户端、不修改其内存/文件；只做系统层采集与合成，避免风控与兼容性问题。

## 视频后端最少需要实现的能力

- 读取 `$CFSS_RUNTIME_DIR/context.env`：
  - `CFSS_PLUGIN_TYPE=video`
  - `CFSS_FEATURE_SUPERRES` / `CFSS_FEATURE_FRAMEGEN`
  - `CFSS_SUPER_RES_TIER`（960p / 1080p / 2k）
  - `CFSS_FRAME_GEN_TARGET_FPS`（60 / 90 / 120）
  - `CFSS_FRAME_GEN`（倍率 1–4）
  - `CFSS_VIDEO_FULLSCREEN_ONLY`（0=信息流也处理，1=仅全屏）
  - `CFSS_VIDEO_KEEP_UI`
  - `CFSS_HUD_MASKS`
- 判断当前前台 App 是否全屏播放/信息流滑动/暂停；信息流滑动或切视频时清空历史帧。
- 选择 cadence：30fps 源 → 60/90/120（2×/3×/4×）；24fps 源 → 60/120（2.5×/5× 或帧重复）；60fps 源 → 120（2×）。
- 输出保持音画同步；插帧失败时回退原始帧率。
- 仅写 `$CFSS_RUNTIME_DIR`，`stop` 时释放采集/图形缓冲并退出。

## 当前基座状态

- NPU 推理已验证可用：SR 2× 约 3.4 ms/tile、Flow 约 1.2 ms/帧（HTP v81，真实权重，演示级画质）
- 离线帧管线已跑通：Flow → CPU warp/blend → SR 2× 输出 PPM，测试帧结果在 `/sdcard/Download/cfss_universal/offline_out/`
- 已内置视频插件：`tv.danmaku.bili`、`com.ss.android.ugc.aweme`、`com.ss.android.ugc.livelite`
- 已内置对应 `hud_masks.json`（顶部导航、右侧按钮、底部文案、字幕/弹幕区等，需进 App 截图后校准）
- WebUI「游戏」页已分「游戏 / 视频应用」两组，视频详情页可调超分档位、插帧帧率、仅全屏生效、保留 UI 层
- 云端 `qnn_runner` 尚未就绪时，视频插件只写入配置，不会凭空生效；后端接入后直接按 `context.env` 读取即可

## 现有厂商视频工具箱为何可能“没感觉”

本机实测当前显示模式为 90Hz（非 120Hz），且系统虽有 `videoservice` / `displayfeature` / QTI VPP 等视频增强服务，但视频工具箱通常只对白名单 App、全屏播放器、可直通的视频层生效；抖音信息流、B 站竖屏/半屏与弹幕层可能被直接跳过。厂商“超画”也可能主要做 SDR2HDR/锐化/色彩而非真正补帧。验证时建议全屏、关弹幕、系统刷新率设 120Hz，再用慢动作相机逐帧对比。
