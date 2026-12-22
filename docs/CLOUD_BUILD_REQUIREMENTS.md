# 云端 Linux 编译需求清单（给编译 Agent）

> 状态（2026-12-22 17:30）：云端已完成修复版 runner 与真实权重模型；设备实测 SR 2x 约 3.4 ms/tile、Flow 约 1.2 ms/帧，probe/run/start/stop 均通过。

本机：Xiaomi 25098PN5AC，SM8850（HTP v81 硬件，QNN 运行时兼容 v79/v81），Android 17，arm64-v8a，锁 BL + 临时 KernelSU root。

已确认可用资产（设备上现成，不必重编）：

- 微玄 App `cn.yangrq.weixuan` 的 `lib/arm64/` 里有完整 QNN HTP 运行时：
  `libQnnHtp.so`、`libQnnHtpV79.so`、`libQnnHtpV81.so`、`libQnnHtpV79Stub.so`、`libQnnHtpV79Skel.so`、`libQnnHtpV81Stub.so`、`libQnnHtpV81Skel.so`、`libQnnSystem.so`、`libQnnHtpNetRunExtensions.so`
- `/data/local/tmp/qnn/` 有 `qnn_cli`、`qnn-net-run`、`lib/`、`skel/libQnnHtpV81Skel.so`、`htp_ext.json`、`ctx_config.json`
- 已实测：`qnn_cli` 跑 `esrgan.bin`（graph `esrgan_x4_512`，输入 `image` 512×512×3 float32 RGB，输出 `out_image` 2048×2048×3 float32 RGB）成功，约 1.8 秒/tile；5 次连续约 3.8 秒/次。**可用但太重，不能实时 60fps。**
- `/data/local/tmp/wxpt/` 的 `libggml-hexagon.so` + `libggml-htp-v79.so` 已实测可枚举 `HTP0: Hexagon`（需要 App 的 `libqti_dsp_v1_ndk.so` 和 `libcdsprpc_hex.so` shim）。

## 需要云端编译交付的东西

### 1. 轻量 NPU 模型（QNN context binary，HTP v81，可选 v79）

用 QAIRT/QNN SDK 2.50.x（与现有 context 一致）在 x86 Linux 上转换/量化/编译：

- **超分模型（SR）**：1.5× 或 2×，轻量（ESPCN / FSRCNN / EDSR-tiny / Real-ESRGAN-general-x2 剪枝版均可），输入建议 256×256 或 512×288 RGB（或仅亮度），输出对应放大结果。
  - 目标：单 tile < 10 ms（越轻越好），量化 INT8/FP16 均可，给出输入/输出张量名、dims、量化参数。
  - 交付：`sr_x2.bin`（或 `sr_x15.bin`）+ 元数据 json。
- **光流模型（Flow）**：轻量（SpyNet / FlowNetS-lite / PWC-tiny / RAFT-small），输入前后两帧低分辨率 RGB（例如 256×128 或 384×192），输出光流（2 通道）。
  - 目标：单次 < 3–5 ms；可 INT8/FP16。
  - 交付：`flow.bin` + 元数据 json（输入输出名/dims/量化参数）。
- 编译工具参考：`qnn-onnx-converter` → `qnn-model-lib-generator` / `qnn-context-binary-generator`（或 `qairt-converter`），指定 `--target_device HTP --htp_arch v81`（v79 可选），`--quantization_overrides` 按需。

> 如果光流模型短期难产，可先只交付 SR 模型 + runner；光流先用 CPU/GPU 轻量算法占位，但主线仍是 NPU。

### 2. 原生 runner：`qnn_runner`（arm64-v8a Android 可执行文件）

NDK r27b/r28 + QAIRT 2.50 头文件与 aarch64 运行库编译；不要静态打包 `libcdsprpc.so`（用设备上的），可动态加载 App 的 QNN 运行时或随 runner 携带 QAIRT 运行时。

必须实现 `backends/qcom_npu/backend.sh` 的契约：

```sh
qnn_runner probe [package]      # 返回 0 表示设备/HTP/模型可用
qnn_runner start <package>      # 启动处理循环（daemon 化，pid 写 $CFSS_RUNTIME_DIR）
qnn_runner stop  <package>      # 幂等停止，释放 QNN context/缓冲/socket
qnn_runner status               # 打印状态
```

建议 CLI 参数/环境变量：

- `--qnn-lib-dir <dir>`：QNN 运行库目录（默认 `/data/local/tmp/qnn/lib` 或模块 `runtime/`）
- `--models-dir <dir>`：模型目录（`sr_*.bin`、`flow.bin`）
- `--mode sr|flow|fg`、`--scale 1.5|2`、`--tile 256x256`
- `--input <raw>` / `--output <raw>`：先支持离线单帧测试（先验证 NPU 推理链路与耗时）
- `--ipc <unix socket>`：后续与系统采集/合成进程通信

第一阶段（最优先）：**离线单帧工具**
- 读取 512×512 或 256×256 的 raw RGB/RGBA 帧
- 在 HTP 上跑 `sr_x2.bin` / `sr_x15.bin`，输出放大后的 raw
- 打印每 tile 的纯 NPU 耗时（`QnnProfile` 或单调时钟），验证 < 10 ms 目标
- 提供 `--repeat N` 连续跑，测稳态耗时与温度

第二阶段：**实时管线**（可后续再做）
- 帧采集：优先 SurfaceFlinger 合成层 / `ImageReader` / 虚拟屏，不注入原神进程
- 与 `flow.bin` 结合做 2× 插帧 + SR；HUD 掩码读 `plugins/<pkg>/hud_masks.json`
- 对齐 VSync 提交；支持 `stop` 完整清理
- 反作弊边界：不 hook/修改游戏进程、不读游戏内存；只处理系统层帧数据

### 3. 交付目录

```
backends/qcom_npu/
├── qnn_runner              # arm64 可执行
├── models/
│   ├── sr_x2.bin (或 sr_x15.bin)
│   ├── sr.json
│   ├── flow.bin
│   └── flow.json
├── runtime/                # 可选：QAIRT aarch64 运行库
└── build/                  # 可选：源码与构建脚本
```

## 验证命令（设备侧）

```sh
sh /data/adb/modules/cfss_universal/tools/cfss.sh backend-list
sh /data/adb/modules/cfss_universal/tools/cfss.sh apply com.miHoYo.Yuanshen
sh /data/adb/modules/cfss_universal/tools/cfss.sh revert com.miHoYo.Yuanshen
sh /data/adb/modules/cfss_universal/tools/npu_esr_test.sh   # 现有重模型基线
```

注意：云端编译产物不要在设备上修改 `/system`、`/vendor`、`/boot`；临时 root 重启失效后由 KernelSU 重新拉起模块服务即可。
