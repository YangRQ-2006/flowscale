# 第四轮后优化方向调研（实测数据驱动）

设备：Xiaomi 25098PN5AC / SM8850 / Android 17 / HyperOS 4 / 锁 BL + 临时 KernelSU root
时间：2026-12-22 21:2x–21:4x（第四轮产物已部署、验证完毕后做的针对性探测）
目的：找出“离线管线 → 实时生效”之间的真正瓶颈，排出下一阶段的优先级。

---

## 0. 结论先行

| 环节 | 实测（本轮） | 判断 |
|---|---|---|
| NPU SR（256×256→512×512，稳态） | **0.84–1.14 ms/tile**（daemon `graphExecute`） | 极快，**不是瓶颈** |
| NPU Flow（128×256×6→×2，稳态） | **0.34–0.39 ms/帧** | 极快，**不是瓶颈** |
| daemon socket `sr` 往返 | **9–15 ms**（含读/写 raw 文件） | **是当前最大瓶颈：纯计算只占 1/10** |
| daemon socket `flow` 往返 | **10–17 ms** | 同上 |
| GPU `warp_blend`（GLES3，Adreno 840） | 256×128: 1.5–5 ms；1024×128: 1.9 ms；2048×128: 1.7 ms；4096×128: 2.3 ms | **几乎与像素数无关**（固定开销为主），1080p 不是问题 |
| GPU `sr_lite`（512×256 输出） | 3.0 ms | 可用 |
| GPU EGL 初始化 | 250–480 ms（进程/上下文创建+shader 链接） | 只在启动付一次，实时进程须常驻 |
| `screencap -d <id>` raw | **266–370 ms/帧**（12.96 MB，1220×2656 RGBA） | 只能用于截图/校准，**不能做实时采集** |
| `screencap -p` PNG | 1752 ms/帧 | 同上 |
| 系统显示 | 1220×2656，支持模式 120/90/60/45/40/30/24 Hz；当前 90Hz；`peak_refresh_rate=90` | 需要覆盖层 + 120Hz 才能体现 120 插帧 |
| 当前负载（测时） | load 12–13，抖音前台，skin 45.7°C，GPU 160MHz/14% | 测时机器并不空闲，CPU 侧数字偏保守 |

**一句话**：NPU 和 GPU 都已经快到“不是瓶颈”，真正卡住实时化的是 **①IPC+文件读写（每帧 10–15ms 的固定开销）** 和 **②系统层帧采集（screencap 266ms/帧，hidden API 在 A17 全灭）**。下一轮应集中攻这两点。

---

## 1. 瓶颈一：daemon IPC 的文件 I/O 路径（收益最大、最容易改）

### 现状
`qnn_runner` 的 socket 命令是 `sr <in.raw> <out.raw>` / `flow <in.raw> <out.raw>`：
每条命令在 daemon 里 `read_file()` → `fill_input()` → `graphExecute` → `dump_output()`（写 raw 文件），
调用方再 `read_raw()` 读回。**每帧要落盘/回读 3–4 次**：
- Flow：写 0.78 MB 输入 → daemon 读 0.78 MB → 写 0.26 MB → 调用方读 0.26 MB
- SR：写 0.39 MB 输入 → daemon 读 → 写 3.1 MB 输出 → 调用方读 3.1 MB

实测纯 `graphExecute` 是 0.35/0.87 ms，而往返是 10–15 ms → **约 90% 时间花在 open/read/write/close 和 tmpfs 拷贝上**。

### 建议（按性价比）
1. **`sr <in> <out>` 之外增加共享内存路径**：`sr_mem <shm_name>` / `flow_mem <shm_name>`，
   用 `ASharedMemory`（Android 的 memfd，`/dev/ashmem` 或 `memfd_create`）做一块固定大小的输入+输出区，
   双方 mmap，daemon 直接 `fill_input(mmap_ptr)`，输出写回同一块内存，只回一行 `ok <ms>`。
   - 协议：`shm_open("/cfss_<pkg>_sr", ...)`（Android 上走 `android_create_memfd`/`memfd_create` 或直接用 `/dev/shm`？Android 没有 /dev/shm → 用 `ashmem` 或 `memfd_create` + `/proc/self/fd` 传递；最简单的替代是 **`/data/local/tmp/cfss_shm/<pkg>_sr.bin` 文件 + mmap(MAP_SHARED)**，同样避免 read/write 拷贝，只是保留一个文件）
   - 验收：同一次推理 `sr` 往返从 ~12 ms 降到 **≤3 ms**；`flow` 降到 **≤1.5 ms**
2. **`--in-fd/--out-fd` 已有（`run` 命令），但 daemon socket 还没接**：把 `run_one()` 里的 `read_file/dump_output` 换成 fd 版本，socket 命令加可选参数 `sr_fd <in_fd> <out_fd>`（通过 `SCM_RIGHTS` 传 fd，QNN daemon 与调用方在同一 uid=0 下可行）。
3. **批处理**：`sr_batch <in1> <out1> <in2> <out2> ...` 一次连接跑多 tile（1080p 要 12–15 个 tile），把 15×15 ms 的往返摊成 1 次连接 + 15 次纯推理（15×0.9=13.5 ms）。**这条即使不做共享内存也能立刻把 SR 全帧从 ~180 ms 降到 ~30 ms**。
4. `stats` 里加 `sr_io_ms` / `flow_io_ms`（读+写+回读的耗时）方便回归对比。

### 预期收益
若 ①+③ 都做：一帧 1080p 的 NPU 部分（Flow 1 次 + SR 12–15 tile）从 **~200 ms 降到 ~20–25 ms**，才谈得上 30–60 fps 实时。

---

## 2. 瓶颈二：系统层帧采集（真正决定能否上线）

### 本轮实测
- `screencap -d <display_id> <raw>`：**266–370 ms/帧**，输出 16 B 头 + 1220×2656×4（RGBA，12.96 MB）。内容非全黑（抽样 35.9% 字节 >8）。
- `screencap -p`（PNG）：1752 ms/帧。
- `cfss_capture.jar`：`SurfaceControl.screenshot` 候选 0、`ScreenCapture` 无 display token，最终靠 `screencap` 兜底。
- 设备有 2 个物理显示（`4630946949513469331` 主屏、`...332` 副屏），不指定 `-d` 会有警告。

### 判断
`screencap` 走 SurfaceFlinger 的 screenshot 路径（GPU 读回 + 同步等待），**每帧 300 ms 的延迟对插帧没有意义**（插帧要在 8.3ms/16.6ms 内完成）。
要做实时，必须拿到 **VirtualDisplay 镜像 + SurfaceTexture/ImageReader 的 OES 纹理**，全程不落盘、不经过 CPU。

### 建议的实时采集路径（按优先级）
1. **VirtualDisplay 镜像（scrcpy 同款）**：
   `DisplayManagerGlobal.createVirtualDisplay(...)` + `Surface`（app_process 下 root 权限）。
   在 Android 17 上 `SurfaceControl.createDisplay` 已变签名，且 `SurfaceControl.<clinit>` 在 app_process 里可能失败——`CfssCapture` 已经踩过。
   替代：**`SurfaceControl.createVirtualDisplay` + `Transaction.setDisplaySurface`**（A14+ 新 API），或直接走 `MediaProjection`（需要一次授权弹窗，但兼容性最好；授权结果可持久化）。
2. **一旦有输入 Surface**：用 `SurfaceTexture.OnFrameAvailableListener` 把帧拉到 GL 线程 → 外部 OES 纹理 → 直接进 GPU shader 管线（零拷贝、VSync 驱动）。
3. **验证最小闭环**：先只做“镜像 → 覆盖层 blit 回显”（不做任何处理），确认：延迟、触摸穿透、旋转、DRM 黑屏回退。
   这一步过了，才谈插帧/超分接进实时管线。

### 关于覆盖层
- `WindowManager.addView(TYPE_APPLICATION_OVERLAY)` 需要 `SYSTEM_ALERT_WINDOW` appop；当前只有抖音是 allow，B 站是 ignore、原神是 default。
  在 app_process（root）里可以 `appops set <pkg> SYSTEM_ALERT_WINDOW allow`，但那是改系统设置，属于“用户可见的修改”，需要用户同意；也可用 `SurfaceControl` 直接 createLayer 挂到 display 根层（风险更高，仅备选）。
- 更安全的做法：**不改 appop**，用 `SurfaceControl`（root 权限，无需 appop）创建 `BufferQueueLayer` 并 `setLayer` 到 display 之上、`setTrustedOverlay`。

---

## 3. 瓶颈三：分辨率与算力预算（决定“能开到什么档”）

以原神横屏 2656×1220（约 3.24 MP）为例，按实测单 tile：

| 项目 | 单位成本 | 1080p 级 (1920×1080) | 2K 级 (2656×1220) |
|---|---|---|---|
| SR 2×（256×256→512×512） | ~0.9 ms/tile | 4×3=12 tile → **~11 ms** | 6×3=18 tile → **~16 ms** |
| Flow（128×256，固定输入） | ~0.35 ms | 单次 0.35 ms（若需覆盖全屏则按低清网格切块） | 同左 |
| GPU warp_blend | ~2 ms（与尺寸弱相关） | ~2 ms | ~2 ms |
| GPU sr_lite | 3 ms (512×256) | 按输出面积线性 ≈ 12–15 ms | ≈ 18–22 ms |
| IPC 现状（未优化） | ~12 ms/次 | 12×12=**144 ms**（不做批处理必超预算） | 18×12=216 ms |

→ **结论：只要 IPC 批处理/共享内存做好，SR 在 1080p 是 11–16 ms，可以做到 60fps（16.6ms 预算内很紧）或 30fps 很宽松；2K 只适合视频/静止画面。**
→ 实时游戏的合理默认：**SR 只在 1080p 档 + 30/45fps 输出；插帧（Flow+warp）单独跑在 60/120fps，SR 作为可选**。

---

## 4. 其他可改进点（小收益但确定性高）

1. **`qnn_runner` socket 一次只服务一个连接**（`accept` → 处理 → `close`，串行）。实时管线里 Flow 与 SR 会交替请求；改成 `poll` 多连接或直接用一个长连接协议（`cmd\n` 多行读写）可减少连接建立开销（每连接 ~2–5 ms 的 connect/close 在本机 TCP-like 不走网络，但仍有 fork/调度开销）。
2. **`perf_profile` 实测差异不大**：`balanced`/`high_performance`/`power_saver`/`extreme_power_saver` 下 SR 分别是 ~1.1–1.2 / 1.0–1.2 / 1.2–1.3 / 1.2–1.3 ms（噪声范围内）。说明 **SR 太短，profile 对延迟几乎无感**；profile 的价值在长时功耗而非单帧延迟，**不要指望靠它“加速”**。
3. **GPU 初始化 250–480 ms**：实时进程必须常驻（服务启动时初始化一次，绝不要每帧起进程）。
4. **显示刷新率**：系统当前 90Hz（`supportedRefreshRates [120, 90, 60, 45, 40, 30, 24]`）。要真看到 120 插帧，必须先切 120Hz 模式（已有 `FORCE_HIGH_REFRESH` 开关）；否则插帧只在一个 90Hz 面板上“自我安慰”。可考虑：覆盖层 `Surface.setFrameRate(120, FRAME_RATE_COMPATIBILITY_DEFAULT)` + `settings put system peak_refresh_rate 120`。
5. **温控档位**：L2 时暂停后端已有实现；实测测时 skin 45.7°C（已接近 L1 阈值 47），说明**长时间开插帧会很快触发 L1/L2**。建议把“插帧/SR 只在充电或温度 <44°C 时默认开启”写进插件默认值/WebUI 提示。
6. **模型质量**：SR 31.43 dB 略低于 bicubic 31.85 dB、Flow EPE≈1.5px——目前是“链路通”不是“画质好”。下轮编译 Agent 增加真实运动序列 + HR 真值后，才能评估 CFTSR-lite 时域增益是否值得（本轮静止序列 0.865 dB 只证明了数值自洽）。
7. **HUD 掩码**：`cfss_gpu --hud "0,0,0.25,0.25"` 路径本轮未单独跑；GPU 已有 `hud_mask.frag`，代价可忽略，属于“接上就行”。

---

## 5. 建议的下一轮优先级（给编译 Agent / 设备侧）

| 优先级 | 事项 | 验收 |
|---|---|---|
| P0 | `qnn_runner` socket 增加 `sr_batch` / `sr_mem`（共享内存或 fd 传递）；`stats` 增加 `sr_io_ms/flow_io_ms` | 单次 SR 往返 ≤3 ms；15 tile 全帧 ≤30 ms |
| P0 | `cfss_capture` 的 VirtualDisplay 镜像（或 MediaProjection）最小闭环：拿到 OES 纹理并回显到覆盖层 | 采集延迟 <16 ms、触摸穿透、退出清理干净 |
| P1 | `cfss_gpu` 修正（PSNR≥45dB 对比通过；行序/flow 尺寸约定写进 README） | 已有 `CLOUD_BUILD_ROUND4` 指令 §1 |
| P1 | 8 帧真实平移序列 + HR 真值（测 CFTSR-lite 真实增益） | `psnr_gain_ref_avg` 数字 |
| P2 | 覆盖层 `setFrameRate(120)` + 120Hz 模式联动；HUD 掩码实跑；`sr_lite` 实时接管线 | 目视/录屏对比 |
| P2 | warp 优化（`warp_history_hr` 5×5 box blur、双线性 2×2 近似）：当前 40–90 ms 是 CPU 参考实现，GPU 化后不再是问题，可只做“够用即可” | warp_ms_avg < 20 ms |

---

## 6. 本轮实测原始数据（便于复核）

```
# daemon 稳态（com.cfss.bench）
sr:  ok 2.818 wall=27ms | 0.950 wall=14ms | 1.135 wall=15ms | 0.864 wall=10ms | 0.842 wall=9ms | 0.906 wall=10ms | 0.871 wall=10ms | 0.868 wall=11ms
flow: ok 0.925 wall=17ms | 0.350 wall=13ms | 0.343 wall=15ms | 0.382 wall=14ms | 0.391 wall=10ms
stats: sr_ms=0.868 flow_ms=0.391 sr_count=8 flow_count=5 perf_profile=balanced ext=1

# perf_profile 切换（SR 单次 ms）
balanced 1.883/1.215/1.143 | high_performance 1.492/1.005/1.195 | power_saver 1.998/1.267/1.274 | extreme_power_saver 1.927/1.286/1.158

# GPU（Adreno 840 / GLES 3.2 V@0842.56）
256x128: gpu_mid_ms=1.52–5.09  sr_lite_ms=3.04 (512x256)  total_ms≈330–480（含 EGL 初始化）
1024x128: 1.87 | 2048x128: 1.69 | 4096x128: 2.29
（--compare 仍 PSNR 16.03 dB，见第四轮修复指令）

# screencap
raw -d 4630946949513469331: 266–370 ms, 12,961,296 B (16B header + 1220*2656*4 RGBA)
png: 1752 ms, 790,166 B
抽样非零字节 35.9%（dd 192000 bytes >8）

# 显示
modeId 3 = 90Hz 当前；supportedRefreshRates [120, 90, 60, 45, 40, 30, 24]；peak_refresh_rate=90

# 负载/温度（测时）
load 12–13，抖音前台，skin 45.7°C，battery 38°C，GPU 160MHz/14%，battery current 589 mA（放电）
```
