# 原神插件说明

- 包名：`com.miHoYo.Yuanshen`
- 当前版本：7.3.0（以设备实际安装为准）
- 引擎：Unity / Vulkan（设备上存在 `UnityVulkanPSO` 缓存）
- 屏幕：物理竖屏 1220×2656，横屏游戏画面参考 2656×1220

## 当前默认启用的安全基线

通过 Android 系统 `GameManagerService` 的自定义游戏模式对原神做：

- 渲染降采样：0.80
- 帧率上限：60

作用相当于系统级“低分辨率渲染 + 系统放大”，降低 GPU 填充率与发热，不向游戏进程注入任何代码，不修改游戏文件，退出游戏自动 `cmd game reset` 还原。

你之前安装的 `io.rikka.genshinresolution` 属于强制拉高渲染分辨率的“超分”，GPU 负载会成倍上升，因此容易在 10 分钟内撞温控墙。本插件默认**不调用**它，只保留系统降采样；如果你仍想用它的界面手动调整，请自行权衡发热与耗电。

## 后端（真正的 NPU 插帧/超分）

文章中的 ChronoFlow SS 为 ColorOS 17 专用闭源方案，依赖一加/OPPO 的增强服务，无法直接搬到 HyperOS。本插件为未来后端预留了参数与 HUD 掩码；将后端放入 `backends/<id>/` 并通过 `backend.conf`、`backend.sh` 接入即可。

原神有在线反作弊，本插件默认设置 `ALLOW_ANTICHEAT_INJECTION=0`，会拒绝任何声明 `REQUIRES_GAME_HOOK=1` 或 `ANTICHEAT_INJECTION=1` 的后端。优先选择系统合成层（SurfaceFlinger）或显示服务级别的后端，避免 hook 游戏客户端。

## 关于光追

`RAY_TRACING_MODE="off"`。桌面级硬件光追需要游戏引擎提供 BVH/G-Buffer/光源数据与 RT 硬件支持，原神 Unity 渲染管线不提供这些接口，系统级 2D 后处理无法等价实现。后续若接入后端，仅支持屏幕空间近似（`screen_space`），且会额外消耗 GPU，建议保持关闭。

## 校准 HUD 掩码

1. 打开原神进入大世界。
2. 执行：`sh /data/adb/modules/cfss_universal/tools/cfss.sh collect com.miHoYo.Yuanshen`
3. 截图保存在 `/data/adb/modules/cfss_universal/data/collected/com.miHoYo.Yuanshen/`。
4. 按截图微调 `hud_masks.json` 中归一化坐标（0–1），尤其确认小地图、队伍栏、技能按钮区域。
