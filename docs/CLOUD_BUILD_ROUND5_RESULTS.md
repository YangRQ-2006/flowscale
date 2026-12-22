# 第五轮产物设备实测结果（v0.0.6 复核）

设备：Xiaomi 25098PN5AC / SM8850 / Android 17 / HyperOS 4 / 锁 BL + 临时 KernelSU root
来源：Doubao `wxpt_qnn_htp_v81 (3).zip`（22:02 版）
部署：`qnn_runner`(md5 7093e494…) `cfss_offline`(954910e5…) `cfss_gpu`(a1f5e141…) `cfss_capture.jar`(30542a0c…) + `tools/gen_seq8` 覆盖到模块，清 `/data/local/tmp/cfss_universal_qnn_runtime` 重新 staging。

## 1. qnn_runner IPC 快速路径 ✅

| 路径 | 实测 | 目标 |
|---|---|---|
| `sr_mem`（共享内存，256×256→512×512） | **总 1.9–2.5 ms**（NPU 0.84–0.87 / io 1.1–1.7） | ≤3 ms ✅ |
| `flow_mem` | **总 0.47–0.54 ms**（NPU 0.28–0.32 / io 0.19–0.22） | ≤1.5 ms ✅ |
| `sr_batch` 15 对 | npu **14.6–18.6 ms**（1.1–1.2/tile）；io **82–220 ms**（f2fs 写 3.1MB×15 波动大） | ≤25 ms ❌（io 拖累） |
| `flow_batch` 3 对 | io 9.4 ms | — |

- `sr_mem` 输出与文件路径逐字节一致（`cmp` 0 差异）。
- `cfss_offline --shm` 与文件模式：`*_mid.ppm` 与 `*_sr.ppm` md5 完全一致。
- **结论**：实时化应走 `sr_mem`/`flow_mem`（或 `sr_fd`），不要走 `sr_batch`（省了 connect 没省 f2fs 写入）。

## 2. cfss_gpu 数值一致性 ✅（第四轮 16.03 dB → 修复）

```
[gpu] orientation probe: readback row0=0.000 row7=1.000 -> TOP-DOWN (no flip)
[selftest] 1. row order  PASS   row0=0.0000 row1=1.0000
[selftest] 2. constant blend (0.2,0.8)->0.5  PASS  min=0.4998 max=0.4998
[selftest] 3. GPU vs CPU oracle  PASS  psnr=66.5 dB
主路径 --cpu-ref: psnr=66.65 dB  max_abs_diff=0.002252  mean_abs_diff=0.000364 (256x128)
gpu_mid_ms=2.98
```
达到验收门槛（≥45 dB、max_abs≤0.01）。

## 3. Flow 模型输出与输入无关 ❌（新发现，P0）

通过 `com.cfss.bench` daemon socket `flow` 命令对三组输入实测：

| 输入 | 输出 md5 | 统计 |
|---|---|---|
| seq8 lr_frame0→lr_frame1（真实 -1 LR px 位移） | `19d34bfc…` | mean=-0.05354 min=-0.11267 max=0.00974 |
| 同帧 lr_frame3→lr_frame3（零运动） | `8026b433…` | 同上 |
| **全零输入**（786432 B 全 0） | `ae5e692c…` | 首值仍 `-0.0034 -0.1035 -0.0092 -0.0981` |

- 两个差 623314 字节的输入 → 输出只差 80 / 262144 字节（fp16 舍入级别）。
- 输出形态 `dx≈0, dy≈-0.10` 恒定。
- 对照：SR 对输入敏感（两次不同输入 1,887,895 字节不同）→ runner 输入通路 OK，**问题在 flow 模型/graph**。
- 直接后果：`cfss_offline --dir seq8 --ref …`（`--detail 0.5`）`warp_resid=0.043–0.055`（宿主机 oracle 0.0039），`psnr_gain_ref_avg = -2.45 dB`；`--detail 0` 时 -3.65 dB；`--flow-scale 1,1` 无改善（-2.48 dB）。
- 已反馈编译 Agent（`for_cloud/README_第五轮实测与修复指令.md` §3）。

## 4. cfss_capture.jar `--debug` ✅（结论：A17 只剩 screencap）

```
[CfssCapture:dbg] SurfaceControl loaded, 482 declared methods
[CfssCapture] SurfaceControl.screenshot candidates: 0
[CfssCapture:dbg] ScreenCapture token getInternalDisplayToken/0: NoSuchMethodException ...
[CfssCapture:dbg] ... getDisplayToken / getDefaultDisplayToken / getPhysicalDisplayToken / getDisplayTokenByName / getDefaultDisplayTokenInternal 全部 NoSuchMethodException
[CfssCapture:dbg] DisplayControl.getDisplayToken: ClassNotFoundException
[CfssCapture] ScreenCapture: no display token (all lookups failed)
[CfssCapture] saved capd.ppm 1220x2656 (screencap)
```
A17 的 `SurfaceControl` 482 个方法里没有名字含 `screenshot` 的，`ScreenCapture` token API 全无 → hidden 路径不可用，screencap 兜底（root app_process，1220×2656 非全黑）。

## 5. 刷新率

已直接锁定 120Hz（用户要求）：
- `settings put system peak_refresh_rate 120` / `min_refresh_rate 120` / `secure miui_refresh_rate 120`
- `dumpsys display` → `renderFrameRate 120.00001`，`mDisplayModeSpecs ... render: (0.0 120.0)`
- 模块配置 `FORCE_HIGH_REFRESH=1` 已写入 `data/config.conf`（服务会保持 120Hz；`data/state/refresh_orig.env` 已修正为 90/空/90 以便关闭时还原）

## 6. 其它

- `cfss_offline` 8 帧：sr_ms_avg 1.02–1.16、flow_ms_avg 3.2–5.1、warp_ms_avg 25–42（单趟合并后比第四轮 40–90 降了一半）
- `tools/gen_seq8`：8 帧 LR 256×256 + HR 512×512 生成正常（每帧平移 -2 HR px）

## 7. 120Hz 锁定（用户要求，设备侧直接完成）

两层：

1. **模块层**（`common/core.sh` 的 `cfss_refresh_restore()` 补丁）：
   `FORCE_HIGH_REFRESH=1` 时"还原"不再改回 90，而是继续写 120（`cfss_log "high refresh pinned 120Hz"`）。
   原因：屏息/前台为空时服务会走 `stop_package → refresh_restore`，原逻辑会回到 90；
   现在全场景（含息屏唤醒、切前台间隙）都保持 120。
   配套：`data/config.conf` 写 `FORCE_HIGH_REFRESH=1`；`data/state/refresh_orig.env` 为 PEAK=90/MIN=null/MIUI=90（关闭开关时仍能正确还原到 90）。
2. **系统层**：`settings put system peak_refresh_rate 120`、`system min_refresh_rate 120`、`secure miui_refresh_rate 120`；
   并 `cmd display set-user-preferred-display-mode 1220 2656 120.0 0`（持久化的用户首选显示模式 = 120Hz 档 modeId 1）。

实测：亮屏后 `dumpsys display` → `modeId 1, renderFrameRate 120.00001`，
`mDisplayModeSpecs primary=physical:(120,120) render:(0,120)`，`get-user-preferred-display-mode` → `1220 2656 120.0`。
息屏（Dozing）时系统按 ARR 回落 60，亮屏即回 120 —— 这是系统行为，不是配置丢失。
