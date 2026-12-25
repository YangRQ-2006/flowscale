# P2 系统层帧采集 / 覆盖层回显设计方案

目标：不注入原神/抖音，通过 root 系统层镜像采集前台画面，在 GPU/GPU+NPU 处理后显示在最上层，支撑视频（优先）与原神超分/插帧。

## 总体结构

```
┌──────────────────────────── Android 系统 ────────────────────────────┐
│ SurfaceFlinger  主显示（App 合成后的帧）                              │
│        │ 镜像（VirtualDisplay/DisplayManagerGlobal）                 │
│        ▼                                                             │
│  CfssPipelineServer (Java, app_process, root)                        │
│    ├─ 创建虚拟显示 + Surface（输入）                                  │
│    ├─ 创建覆盖层 SurfaceView/Window（输出）                           │
│    └─ JNI → libcfss_pipeline.so（EGL/GLES 渲染线程）                  │
│             ├─ 读取输入帧纹理（OES/普通纹理）                          │
│             ├─ HUD 掩码 / UI 保护着色器                               │
│             ├─ 光流 warp/blend（2×/3× 插帧复用一份 flow）              │
│             ├─ 轻量超分着色器（或 NPU SR 结果纹理）                     │
│             └─ 按 VSync 输出到覆盖层 Surface                          │
│  qnn_runner 守护进程（QNN/HTP v81）                                   │
│    └─ Unix socket: flow / sr 推理                                    │
└──────────────────────────────────────────────────────────────────────┘
```

## 关键 API（Android 17 / HyperOS 4 需实测）

1. **镜像采集**：`DisplayManagerGlobal.createVirtualDisplay`（hidden API）+ `Surface`，或 scrcpy 同款 `SurfaceControl` 镜像。输出用 `SurfaceTexture` 接入 GL 作为外部 OES 纹理，避免每帧 CPU 拷贝。
   - 备选：`MediaProjection`（需授权，但兼容性好）。
2. **覆盖层**：`WindowManager.addView` 的 `TYPE_APPLICATION_OVERLAY` + `SurfaceView`；root/app_process 需通过 `appops set` 授予 `SYSTEM_ALERT_WINDOW`（或用 SurfaceControl 直接挂到显示根层，风险更高，仅作备选）。
   - 覆盖层必须 `FLAG_NOT_TOUCHABLE | FLAG_NOT_FOCUSABLE | FLAG_LAYOUT_IN_SCREEN`，触摸仍落到下面 App。
3. **VSync/刷新率**：覆盖层 `Surface.setFrameRate(120, ...)`，必要时用 `service call SurfaceFlinger` 或 `settings`/DisplayManager 切到 120Hz 模式。
4. **采集控制**：仅在 `service.sh` 检测到已启用插件的前台包名时启动 daemon；退出即 stop。DRM/secure 层检测黑帧自动回退显示原画面。

## 原生库 shader 计划

- `hud_mask`: 读取插件目录 `hud_masks.json` 生成矩形遮罩纹理；静态区输出原像素，动态文字区做高频检测后局部旁路。
- `warp_blend`: 输入 prev/next 纹理与 Flow 输出（128×256 上采样到全屏），在 0.5 位置双线性采样；带遮挡/一致性检测（前后向误差大则不插帧）。
- `sr_lite`: 单遍 Catmull-Rom + 方向性锐化 + 双带限幅防振铃（GPU 2–3ms 级）；NPU SR 可先用于 30fps 视频离线/低倍率路径，实测后再决定是否主用。
- 帧节奏：按源帧 cadence（30fps→2×/3×/4× →60/90/120；24fps→2.5×/5×）在 VSync 中点提交；切镜/滑动/暂停清历史。

## 分阶段落地

1. **P2.1 采集打通**：Java `app_process` 启动 → 虚拟显示镜像 → ImageReader/SurfaceTexture 拿到帧 → dump 一帧到 `/data/local/tmp/cfss_capture.ppm`，验证 Android 17 权限/API 可用性。
2. **P2.2 回显打通**：创建不可触摸覆盖层 SurfaceView，把输入帧直接 blit 上去，验证触摸正常、延迟可接受、退出清理干净。
3. **P2.3 接入处理**：JNI 初始化 EGL/GLES；接 qnn_runner 做 Flow；光流 warp/blend 2× 插帧；HUD 掩码；视频插件先启用。
4. **P2.4 游戏 + 调度**：原神低延迟模式；热控降档；WebUI 显示实际运行状态与 FPS/延迟。

## 设备侧注意

- 本机 FastRPC 需要 `ADSP_LIBRARY_PATH` 用分号、runtime 镜像到 `/data/local/tmp`；若 pipeline 进程直接链接 QNN，也需遵守。
- 临时 root 重启即失效：`service.sh` 在 root 重新拉起后按前台包名启动/停止 pipeline，不写系统分区。
- 不 hook 游戏客户端；只处理系统层帧，保持原神插件 `ALLOW_ANTICHEAT_INJECTION=0`。
