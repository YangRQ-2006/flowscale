# 事故记录：2026-12-25 09:52 软重启（system_server Watchdog）+ 09:53 第二次

## 时间线（设备时钟，+0800）

| 时间 | 事件 |
|---|---|
| 09:40:56 | 开机（另一套工具 popsicle/timer_popsicle 在 09:41:48 做 root 恢复；不是本模块） |
| 09:41:49–09:42:37 | `popsicle.sh` / `timer_popsicle` 运行，`ksu_stage.sh` late-load；**09:42:31 `SYSTEM_RESTART`（第一次软重启，popsicle 引起）** |
| 09:51:40 附近 | Eta 跑 `webui_api.sh state`（当时 state 一次要 18.5 s），里面多次 `dumpsys display` |
| 09:51:52 | `Watchdog: WAITED_UNTIL_PRE_WATCHDOG`（system_server 线程挂起检测） |
| 09:52:04 | `Watchdog: Enter HALF_WATCHDOG`（half SWT） |
| 09:52:44 | `Watchdog: Enter WATCHDOG` + `Second set of traces taken from /data/anr/anr_2026-12-25_09-52-35-375` |
| 09:52:51 | `Watchdog: *** WATCHDOG KILLING SYSTEM PROCESS: Blocked in handler on PowerManagerService (PowerManagerService) for 71s` → `GOODBYE!` |
| 09:53:15 | `SYSTEM_RESTART@1798163595330`（第二次 SYSTEM_RESTART，随 system_server 被 Watchdog 杀后框架自动重启） |

## 根因（ANR trace `/data/anr/anr_2026-12-25_09-52-35-375`）

`PowerManagerService` 线程（tid 63）栈：

```
native: write+8
at java.io.FileOutputStream.write(...)
at com.android.internal.util.FastPrintWriter.flushBytesLocked(...)
...
at com.android.server.display.WakelockController.dumpLocal(WakelockController.java:420)
at com.android.server.display.DisplayPowerController.dumpLocal(DisplayPowerController.java:3515)
at com.android.server.display.DisplayPowerController.lambda$dump$11(...)
```

也就是说：**有人调用 `dumpsys display`**（binder `code 5f444d50`，`interface=android.hardware.display.IDisplayManager` `code=1598311760`），
`DisplayManagerService.dumpInternal` → `DisplayPowerController.dump` → 在 PowerManagerService 的 handler 线程上向下游写 dump 文本。
下游（我们的 shell 管道）读得慢 → `write()` 阻塞 → **PowerManagerService handler 线程卡住 71 s** →
Android Watchdog 判定「Blocked in handler on PowerManagerService for 71s」→ **杀 system_server → 框架软重启**。

发请求的进程：`PhantomProcessRecord {… 31543:13152:dumpsys/0}`（就是 `dumpsys` 进程本身），
耗时记录 `libbinder.BpBinder: PerfMonitor binderTransact: time=85977ms interface=android.hardware.display.IDisplayManager`。

数据侧佐证：`dumpsys display` 在这台机器上当时单次 **2–10 s**（正常也就 0.3 s），`webui_api.sh state` 因多次
调用 `cfss_refresh_supported_max / cfss_refresh_current`（都 pipe 到 sed）而**跑到 18.5 s**（修完缓存后实测还有 225 s 的一次）。

## 结论

**本模块（cfss_universal）的代码路径里大量调用 `dumpsys display | sed`（`webui_api.sh state` / `cfss_refresh_*`），
是在 system_server 的 PowerManagerService handler 上做阻塞式 dump 的「慢读端」，这是本次软重启的直接诱因**
（不是 `cfss_rt` / NPU / 刷新率写入本身）。第一次 09:42 的软重启来自另一套 root 工具 popsicle，与本模块无关。

## 修复（已实施，设备侧 + repo）

1. **彻底移除 routine 路径的 `dumpsys display`**：
   - `cfss_refresh_supported_max()`：改读 sysfs `/sys/class/drm/card0-DSI-1/modes`（`1220x2656x120cmd…` → 取最大 120），
     结果写 `data/state/hsr_max`（600 s 缓存）；兜底 `settings get system peak_refresh_rate`；再不行 120。
   - `cfss_refresh_current()`：改读 `data/state/refresh_rate`（由 `cfss_refresh_do_write` 写入，600 s 有效）
     或 `settings get secure user_refresh_rate / system peak_refresh_rate / min_refresh_rate`；**不再 dumpsys**。
   - `webui_api.sh cmd_state`：`REFRESH_RATE=` 改为读 `data/state/refresh_rate` 缓存，60 s 过期后用 `REFRESH_TARGET`，**不再 dumpsys display**。
   - `cfss_refresh_do_write()`：写入后记录 `data/state/refresh_rate`（值 + 时间）。
2. 实测：`webui_api.sh state` 从 **18.5 s（cold 225 s）→ 2.2 s**（load 高时的正常值；各小命令累计）。
3. 以后任何 `dumpsys display`（包括手动排查）都应在**终端前台交互**使用，不要放进 WebUI/shell 管道。

## 顺带修复

- `tools/hudmasks_rt.sh`：原来只认「一行一个 region」的 JSON，原神/抖音的**多行 region** 文件会被转成空 `{"masks":[]}`。
  改为与 `_masks_rows` 相同的状态机（多行/单行都支持）。实测原神 4 个、抖音 5 个 region 都能正确输出。

## 给 WebUI 白屏的关联

- WebUI 打不开/白屏的直接原因之一：`webui_api.sh state` 18.5 s+（KernelSU exec 卡/超时，前端 `reload()` 一直 pending，
  `loading` 遮罩不消失）。修完 dumpsys 后 state 2.2 s。
- 另一个已修：`hudmasks_rt.sh` 空输出。
