# qcom_npu backend（占位）

本目录用于放置高通 Hexagon/ QNN HTP 的 NPU 插帧/超分原生后端。当前只有探测壳，`probe` 会检查：

- `qnn_runner` 是否可执行（需在 PC 上用 Android NDK + QNN/ORT QNN EP 编译，支持 HTP v79）
- `models/` 是否有模型上下文文件

未满足时 `probe` 返回非 0，模块自动回退到 GameManager 安全基线，不会启动任何东西。

设备实测与移植调研见 `../../docs/RESEARCH_NPU.md`，接口契约见 `../../docs/BACKEND_API.md`。

注意：

- 本后端默认 `REQUIRES_GAME_HOOK=0`、`ANTICHEAT_INJECTION=0`，只应做系统合成层采集/处理，不注入原神客户端。
- 不要用此模块做任何反作弊规避/隐藏；框架不会提供这类功能。
- 放入真实引擎后，先用 `sh tools/cfss.sh backend-list` 与 `apply/revert` 验证生命周期。
