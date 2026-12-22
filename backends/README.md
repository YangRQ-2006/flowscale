# Backends（可插拔后端）

每个子目录是一个后端，必须包含：

- `backend.sh`：实现 `probe / start / stop / status` 四个子命令。
- `backend.conf`：声明能力与安全属性（`ID`、`CAPABILITIES`、`REQUIRES_GAME_HOOK`、`ANTICHEAT_INJECTION` 等）。

核心会：

1. 仅在插件对应的游戏处于前台时调用 `probe` → `start`；
2. 游戏退出/切换时调用 `stop`；
3. 对声明 `REQUIRES_GAME_HOOK=1` 或 `ANTICHEAT_INJECTION=1` 的后端，只有在全局 `ALLOW_INJECTION=1` 且插件 `ALLOW_ANTICHEAT_INJECTION=1` 时才会启动；
4. 把运行时上下文写到 `$CFSS_RUNTIME_DIR/context.env`，并导出同名环境变量。

详细接口与算法拆解见 `../docs/BACKEND_API.md`。
`example/` 只是接口模板，`probe` 恒返回不可用。
