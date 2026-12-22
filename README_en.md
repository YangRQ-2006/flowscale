# FlowScale

English | [简体中文](README.md)

**NPU-accelerated frame generation and super resolution framework for Android.**

FlowScale is a multi-OS, plugin-driven graphics enhancement module for rooted Android devices. It is designed around a simple idea: use the phone's **Hexagon NPU** for optical flow and lightweight neural super resolution, while keeping system integration safe, reversible, and extensible through per-app plugins and replaceable backends.

<p>
  <img alt="Version" src="https://img.shields.io/badge/version-0.0.6-blue.svg">
  <img alt="Platform" src="https://img.shields.io/badge/Android-10%2B-3DDC84.svg?logo=android&logoColor=white">
  <img alt="Root" src="https://img.shields.io/badge/root-KernelSU%20%7C%20Magisk-orange.svg">
  <img alt="NPU" src="https://img.shields.io/badge/NPU-Snapdragon%20HTP%20v81-8957e5.svg">
  <img alt="License" src="https://img.shields.io/badge/license-MIT-lightgrey.svg">
</p>

> [!IMPORTANT]
> **Project status: early development (v0.0.6).**
> The QNN/HTP inference backend and the offline `Flow -> warp/blend -> SR` pipeline are verified on a Snapdragon 8 Elite Gen 5 device. The system-level frame capture / overlay presentation pipeline is **not wired yet**, so FlowScale does not change on-screen video or game rendering at this moment. The built-in GameManager downscale baseline is functional today. See [Roadmap](#roadmap).

---

## Features

- **NPU inference backend (Qualcomm QNN / Hexagon HTP)**
  - Lightweight residual ESPCN `SR x2` model: `256x256 -> 512x512`, FP16, ~3.4 ms per tile on SM8850.
  - Lightweight `FlowNetS-lite` optical flow model: `128x256x6 -> 128x256x2`, ~1.1 ms per frame.
  - Long-running `qnn_runner` daemon with a small Unix-socket inference protocol (`flow`, `sr`, `stats`, `stop`).
- **Per-app plugin system**
  - Independent switches and presets per game or video app.
  - Built-in plugins for Genshin Impact, Bilibili, Douyin and Douyin Lite.
  - HUD/UI mask templates for protecting static controls, captions, subtitles and danmaku.
- **Video-aware profile**
  - Video apps use super resolution / frame generation without the GameManager downscale baseline.
  - Supports full-screen-only mode or feed mode (for Douyin/TikTok-style feeds), with UI-layer preservation and mask guidance.
- **Safe, root-friendly lifecycle**
  - Writes only inside the module directory.
  - Does not modify `/system`, `/vendor`, `/boot`, SELinux or system properties.
  - Does not inject into game clients by default; risky backends are blocked by policy.
  - Reverts GameManager game modes automatically when leaving an app or disabling the module.
- **Miuix / HyperOS-style WebUI**
  - Local-only, offline assets (no CDN).
  - Game / Video app sections, per-app detail pages, global switches, plugin creation, backend status, logs and read-only NPU probe.
- **Extensible architecture**
  - Add a new app with `new-plugin`.
  - Add a new engine by implementing a small `backend.sh` contract in `backends/<id>/`.

---

## Architecture

```
FlowScale module
├── service.sh / common/core.sh       Foreground detection + plugin lifecycle
├── plugins/<package>/                Per-app configuration + HUD/UI masks
├── webroot/                          Local Miuix-style KernelSU WebUI
├── backends/
│   ├── qcom_npu/                     Qualcomm QNN/HTP backend
│   │   ├── qnn_runner                Resident NPU inference daemon
│   │   ├── cfss_offline              Offline Flow -> warp -> SR validator
│   │   ├── models/                   QNN context binaries (downloaded/built separately)
│   │   ├── runtime/                  QNN runtime + Hexagon skel (not redistributed)
│   │   └── build/                    C sources, ONNX export, conversion scripts
│   └── example/                      Backend template
└── tools/                            CLI, plugin generator, capture, diagnostics
```

### Inference pipeline (current)

```
prev frame + next frame
        │
        ▼
  downscale to 128x256x6
        │
        ▼
  qnn_runner (Hexagon HTP) ── Flow ──► 128x256x2 motion vectors
        │
        ▼
  warp / blend intermediate frame (currently CPU reference; GPU shader next)
        │
        ▼
  qnn_runner (Hexagon HTP) ── SR x2 ──► 2x upscaled frame
```

### Planned presentation pipeline

```
App / Game ──► SurfaceFlinger ──► system-level mirror capture
                                      │
                                      ▼
                              GLES/Vulkan compositor
                         (HUD mask, warp/blend, SR, VSync)
                                      │
                                      ▼
                              non-touchable overlay
```

Design notes: [`docs/P2_CAPTURE_OVERLAY_DESIGN.md`](docs/P2_CAPTURE_OVERLAY_DESIGN.md)

---

## Current status

| Component | Status |
|---|---|
| KernelSU/Magisk module lifecycle | ✅ Working |
| Per-app plugins and WebUI | ✅ Working |
| GameManager safe downscale baseline | ✅ Working and verified |
| Qualcomm QNN/HTP runtime probing | ✅ Verified on SM8850 (HTP v81) |
| QNN `qnn_runner` single inference | ✅ Verified |
| QNN daemon IPC (`flow` / `sr`) | ✅ Verified |
| Offline `Flow -> warp/blend -> SR` pipeline | ✅ Verified |
| Real trained SR/Flow models | ✅ Demo-level weights included separately/available via release or build |
| System-level capture + overlay presentation | 🚧 Design ready, implementation next |
| On-screen game/video enhancement | ⏳ Pending capture/overlay pipeline |
| GPU shader warp/blend + HUD masking | ⏳ Planned |
| Real motion optical flow fine-tuning | ⏳ Planned (Sintel/KITTI) |

### Verified device

- Xiaomi 25098PN5AC (HyperOS 4 / Android 17 / Snapdragon SM8850)
- Temporary KernelSU root, bootloader locked
- HTP v81 runtime with v79 fallback models

### Measured performance (v0.0.6)

| Stage | Result | Notes |
|---|---:|---|
| SR x2 `qnn_runner run` | ~3.4 ms / tile steady | 20-iteration average 4.28 ms incl. warm-up |
| Flow `qnn_runner run` | ~1.0–1.1 ms / frame | 20-iteration average 1.19 ms |
| Flow over socket (offline tool) | 12.17 ms RTT | includes file IO; daemon NPU time 5.59 ms |
| CPU warp/blend (256x256) | 5.24 ms | reference implementation only |
| SR x2 over socket (offline tool) | 22.11 ms RTT | includes file IO |

Latency numbers are not final product numbers: the offline tool reads/writes raw files. The next pipeline removes disk IO and moves warp/blend to GPU shaders.

---

## Requirements

- Android 10 or newer (Android 13+ recommended)
- Root: **KernelSU** (tested) or Magisk with Zygisk enabled
- Architecture: arm64-v8a
- For the NPU backend:
  - Snapdragon with Hexagon HTP (tested on SM8850 / HTP v81; v79 context binaries included)
  - QNN/QAIRT runtime libraries and matching Hexagon skel libraries (not redistributed in this repository; see backend README)
- A supported game or video app for per-app configuration

---

## Installation

1. Download the module zip from [Releases](../../releases) or build from source.
2. Flash in KernelSU/Magisk manager and reboot (or re-root on temporary-root devices).
3. Install/place the NPU assets in `backends/qcom_npu/` (see [`backends/qcom_npu/README.md`](backends/qcom_npu/README.md)).
4. Open the module WebUI from KernelSU manager.
5. Select a game or video app, configure features and tiers, then launch the app.

> [!NOTE]
> This repository does **not** redistribute Qualcomm proprietary runtime binaries (`libQnnHtp.so`, `libQnnHtpV*Skel.so`, etc.) or large model binaries. Place them from your own QAIRT SDK / licensed source, or use the assets packaged in Releases where permitted.

---

## Usage

### WebUI

Open **KernelSU Manager -> Modules -> FlowScale -> WebUI**.

- **Games tab**: compact app list with enabled-feature tags; tap an app to edit its profile.
- **Settings tab**: module master switch, background service status, global baseline/backend/injection switches, polling interval.
- **Status tab**: backend availability, read-only NPU probe, recent logs.
- Per-app options include:
  - Plugin enable/disable
  - System downscale baseline on/off
  - Super resolution on/off and tier (`960p`, `1080p`, `2K`)
  - Frame generation on/off, target FPS (`60`, `90`, `120`) and multiplier (`1x`–`4x`)
  - Target mode (`performance`, `balanced`, `quality`)
  - Ray tracing mode (`off`, `screen_space`) — screen-space approximation only, not desktop-class RT
  - Video-only: fullscreen-only vs feed mode, keep UI layer
  - Apply / revert / in-app screenshot collection
  - Delete user-created plugins

### CLI

```sh
# Module status
sh /data/adb/modules/cfss_universal/tools/cfss.sh status

# Apply / revert a plugin manually
sh /data/adb/modules/cfss_universal/tools/cfss.sh apply com.miHoYo.Yuanshen
sh /data/adb/modules/cfss_universal/tools/cfss.sh revert com.miHoYo.Yuanshen

# Disable / enable the module
sh /data/adb/modules/cfss_universal/tools/cfss.sh disable
sh /data/adb/modules/cfss_universal/tools/cfss.sh enable

# Create a plugin for another app
sh /data/adb/modules/cfss_universal/tools/cfss.sh new-plugin com.example.game "Example Game" 0.80 60 game
sh /data/adb/modules/cfss_universal/tools/cfss.sh new-plugin com.example.video "Example Video" 0.80 60 video

# Capture a screenshot while the app is in foreground (for HUD/UI mask calibration)
sh /data/adb/modules/cfss_universal/tools/cfss.sh collect com.miHoYo.Yuanshen

# Backend status / NPU read-only probe
sh /data/adb/modules/cfss_universal/tools/cfss.sh backend-list
sh /data/adb/modules/cfss_universal/tools/npu_probe.sh
```

### Offline inference validation

```sh
# Requires cfss_offline built and placed in backends/qcom_npu/
sh /data/adb/modules/cfss_universal/tools/pipeline_selftest.sh
```

Outputs PPM previews to `/sdcard/Download/cfss_universal/offline_out/`.

---

## Plugin configuration

Built-in plugins live in `plugins/<package>/`; user-created plugins live in `data/plugins/<package>/`.

Example `plugin.conf`:

```sh
PACKAGE=com.miHoYo.Yuanshen
DISPLAY_NAME="原神"
PLUGIN_ENABLED=1
PLUGIN_TYPE=game             # game | video
ENGINE="Unity/Vulkan"

FEATURE_BASELINE=1
FEATURE_SUPERRES=0
FEATURE_FRAMEGEN=0

BASELINE_DOWNSCALE=0.80     # 0.30–0.90 or disable
BASELINE_FPS=60             # 30/45/60/90/120 or disable

SUPER_RES_TIER="1080p"      # 960p | 1080p | 2k
FRAME_GEN_TARGET_FPS=60     # 60 | 90 | 120
FRAME_GEN_MULTIPLIER=1      # 1 = off, 2–4

TARGET_MODE="balanced"      # performance | balanced | quality
RAY_TRACING_MODE="off"      # off | screen_space
HUD_MASKS="hud_masks.json"
ALLOW_ANTICHEAT_INJECTION=0
```

For video plugins:

```sh
PLUGIN_TYPE=video
FEATURE_BASELINE=0
VIDEO_FULLSCREEN_ONLY=0     # 0 = feed and fullscreen, 1 = fullscreen only
VIDEO_KEEP_UI=1             # preserve app UI; backend should protect via masks
```

Backend environment contract: [`docs/BACKEND_API.md`](docs/BACKEND_API.md)

---

## NPU backend

The `qcom_npu` backend targets Qualcomm Hexagon HTP via QNN:

- `qnn_runner probe` checks QNN libraries, model and HTP context creation.
- `qnn_runner run --model sr_x2.bin --input tile.raw --output out.raw --repeat 50` runs offline inference and reports pure `graphExecute` time.
- `qnn_runner start <package>` loads SR and Flow in a forked daemon and serves a Unix socket:
  - `sr <in.raw> <out.raw>` -> `ok <ms>`
  - `flow <in.raw> <out.raw>` -> `ok <ms>`
  - `stats`
  - `stop`

Runtime notes:

- FastRPC `ADSP_LIBRARY_PATH` must use semicolons (`;`), not colons.
- On some devices the Hexagon skel cannot load from `/data/adb/modules`; `backend.sh` mirrors runtime and runner to `/data/local/tmp/cfss_universal_qnn_runtime`.
- Unix socket paths must stay under 108 bytes; `backend.sh` uses a short state directory.
- Runtime assets are temporary and rebuilt automatically; nothing in `/system`, `/vendor` or `/boot` is modified.

More: [`backends/qcom_npu/README.md`](backends/qcom_npu/README.md) and [`docs/RESEARCH_NPU.md`](docs/RESEARCH_NPU.md).

---

## Build from source

The device has no compiler in this workflow; cross-compilation is done on a Linux host with Android NDK and QAIRT/QNN SDK.

```sh
# Build qnn_runner (arm64-v8a)
export ANDROID_NDK=/path/to/android-ndk-r27b
sh backends/qcom_npu/build/runner/build.sh build-arm64

# Build offline pipeline validator
sh backends/qcom_npu/pipeline/build_offline.sh build-arm64

# Export ONNX from weights (requires torch/numpy/onnx)
python3 backends/qcom_npu/build/onnx/gen_models.py

# Convert ONNX to QNN HTP context binaries (v81 / v79)
export QAIRT_SDK_ROOT=/path/to/qairt/2.50.0.260828
sh backends/qcom_npu/build/scripts/convert_all.sh both
```

Full details and current cloud-build checklist: [`docs/CLOUD_BUILD_REQUIREMENTS.md`](docs/CLOUD_BUILD_REQUIREMENTS.md).

### More tools

```sh
# One-shot health check: root / module / service / plugins / backend / NPU / FastRPC / game mode
sh /data/adb/modules/cfss_universal/tools/doctor.sh

# NPU offline benchmark (Flow + warp + SR; also available from WebUI Status tab)
sh /data/adb/modules/cfss_universal/tools/cfss.sh bench

# Build a release module zip (needs the `zip` command; run on a Linux host or Termux)
sh /data/adb/modules/cfss_universal/tools/pack_release.sh
```

The WebUI Status tab lists active NPU daemons and provides a one-tap offline benchmark.

### P2 capture probe (next cloud build)

`backends/qcom_npu/build/capture/CfssCapture.java` is a root `app_process` probe for validating hidden-API display mirroring into an `ImageReader` and dumping a PPM frame. It does not inject into games or modify system state. Build with `build_capture.sh` in the same directory, then run:

```sh
CLASSPATH=/data/local/tmp/cfss_capture.jar app_process /system/bin CfssCapture \
  --out /data/local/tmp/cfss_cap --frames 2 --wait-ms 2000
```

Hidden API signatures vary across Android 13–17; the probe uses reflection and logs each step.

---

## Roadmap

- [x] Module skeleton, plugin system, safe GameManager baseline
- [x] Miuix-style WebUI with per-app settings and plugin creation
- [x] QNN/HTP backend probing and single-frame inference
- [x] Resident `qnn_runner` daemon IPC for SR and Flow
- [x] Offline `Flow -> warp/blend -> SR` pipeline validation
- [ ] P2.1 system-level mirror capture via virtual display / `SurfaceControl`
- [ ] P2.2 non-touchable overlay presentation and clean teardown
- [ ] P2.3 GLES/Vulkan warp/blend shader + HUD/UI masking + VSync pacing
- [ ] P2.4 Game low-latency profile and video feed profile
- [ ] Real optical-flow fine-tuning on Sintel/KITTI
- [ ] Better SR training and quantization
- [ ] Per-app runtime statistics (FPS, latency, NPU ms) in WebUI

---

## Safety and compatibility

- FlowScale is designed for **temporary root** and **locked-bootloader** devices: it does not touch boot, vendor or system partitions.
- No code is injected into game clients by default. Backends that declare `REQUIRES_GAME_HOOK=1` or `ANTICHEAT_INJECTION=1` are blocked unless explicitly enabled by both global and per-app policy.
- FlowScale does **not** provide anti-cheat evasion, detection bypass, or process hiding. System-level enhancement may still violate an online game's terms of service; use at your own risk.
- Video capture may be blocked for DRM/secure layers; future implementation must fall back to the original frame instead of showing a black screen.
- "Ray tracing" is limited to optional screen-space approximation; it is not desktop RTX-class ray tracing.

---

## Project naming

FlowScale is an independent project. It is not affiliated with NVIDIA, AMD, Qualcomm, Xiaomi, or the authors of ChronoFlow SS. The internal module id remains `cfss_universal` for compatibility with existing device data.

---

## Contributing

Issues and pull requests are welcome. For new apps, start with `tools/new_plugin.sh` and `tools/collect_game.sh`. For new engines, implement the `backends/<id>/backend.sh` contract and document capabilities in `backend.conf`.

Please do not commit:

- personal tokens or credentials
- proprietary vendor runtime libraries
- device-specific private paths or user data

---

## License

Project code is licensed under the [MIT License](LICENSE). Third-party components and vendor SDKs remain under their own licenses. Models trained on DIV2K are demonstration assets; check dataset and model licenses before redistribution.

---

## Reboot and temporary root

- The "Restart service" button restarts only the FlowScale background service; it does not reboot the phone.
- The "Reboot system" action detects the root mode:
  - **Temporary root** (locked bootloader / KernelSU late-load): runs `/data/adb/ksud soft-reboot` to preserve the kernel module and root.
  - **Permanent root**: performs a normal system reboot.
- Detection uses `ro.boot.flash.locked=1`, `verifiedbootstate=green|red`, or a runtime kernelsu LKM without a persistent boot patch.
- CLI: `sh /data/adb/modules/cfss_universal/tools/cfss.sh reboot` (add `--dry-run` to print the command).

---

## System video enhancement whitelist (VPP FRC / AIS / DVE)

HyperOS/MIUI decides whether video frame generation, super resolution and visual enhancement apply to an app using the whitelist in `/data/vendor/video/videobox.json`. By default it includes Bilibili (`tv.danmaku.bili`), iQiyi, Youku, etc., but **not Douyin** (`com.ss.android.ugc.aweme`) or Douyin Lite (`com.ss.android.ugc.livelite`) — which is why the stock Video Toolbox "super frame / super picture" has no visible effect on Douyin.

FlowScale provides a reversible whitelist helper:

```sh
sh /data/adb/modules/cfss_universal/tools/cfss.sh videobox status com.ss.android.ugc.aweme
sh /data/adb/modules/cfss_universal/tools/cfss.sh videobox apply com.ss.android.ugc.aweme
sh /data/adb/modules/cfss_universal/tools/cfss.sh videobox revert
```

- Only touches runtime data `/data/vendor/video/videobox.json`; no system/vendor partition changes.
- Original file is backed up to `data/backup/videobox.json.orig` before first change; `revert` restores it.
- WebUI video plugin page shows the whitelist status and an "Add" button; the Settings tab has a global toggle.
- With `VIDEOBOX_PATCH=1`, applying a video plugin automatically adds the package to FRC/AIS/DVE lists and restarts videoservice.

---

## Thermal-adaptive DRS

Game plugins default to `ADAPTIVE_ENABLED=1`. Each poll reads `dumpsys thermalservice` and battery temperature and adjusts the GameManager downscale/FPS baseline:

- L0 (normal): plugin values (e.g. 0.80× / 60fps)
- L1 (warm): skin ≥47°C or battery ≥42°C or thermal status ≥2 → downscale −0.05
- L2 (hot): skin ≥50°C or battery ≥45°C or thermal status ≥3 → downscale −0.10 and FPS cap ≤45
- Recovery steps down one level at a time to avoid flapping; reverts on leaving the app

WebUI shows the toggle and current level on the game detail page, plus live temperatures and refresh rate on the Status tab.

See [`docs/DLSS_ROADMAP.md`](docs/DLSS_ROADMAP.md) for the full DLSS-on-mobile capability analysis and roadmap.

---

## High-refresh boost, mode presets and power monitoring

- **High refresh (120Hz)**: with `FORCE_HIGH_REFRESH=1`, the module temporarily sets `peak_refresh_rate` / `miui_refresh_rate` / `min_refresh_rate` to 120 while a plugin app is foreground and restores the originals on exit/disable/uninstall (saved to `data/state/refresh_orig.env`). Verified 90Hz -> 120Hz on the test device.
- **Mode presets**: the game detail page's "Apply preset" writes the GameManager baseline from `TARGET_MODE`: performance `0.70×/45`, balanced `0.80×/60`, quality `0.90×/60`. CLI: `webui_api.sh preset <pkg> <mode>`.
- **Thermal L2 backend pause**: at adaptive level L2 (skin ≥50°C / battery ≥45°C / thermal ≥3) NPU/GPU backends are paused and only downscale remains; they restart when temperature returns to L0/L1.
- **Power/frequency metrics**: State tab and `webui_api.sh state` expose `BATTERY_POWER_MW`, `BATTERY_CURRENT_MA`, `BATTERY_CHARGING`, `GPU_FREQ_MHZ`, `GPU_BUSY`, `REFRESH_RATE`, `THERMAL_STATUS` and temperatures.

---

## v0.0.6: thermal trend, one-tap low power, mode presets

- **Thermal history**: each poll appends `timestamp skin cpu gpu npu batt thermal_status` to `data/thermal_history.log` (kept to ~120–200 lines); the Status tab renders a sparkline of the last 10 skin temperatures.
- **One-tap low power**: the Settings tab switches non-default game plugins to the performance preset (0.70×/45, TARGET_MODE=performance) and backs up the previous configs; "Restore" brings them back.
- **Mode preset sync**: switching a game plugin's target mode also writes the matching downscale/FPS (performance 0.70×/45, balanced 0.80×/60, quality 0.90×/60).
- **CLI**: `webui_api.sh history`, `history-clear`, `low-power on|off`.

---

## Cloud round 3 assets (v0.0.6)

- **`qnn_runner`**: `perf_profile` (HTP power profile), static-frame skip (`flowdiff`, `flow ... <threshold>`), `--in-fd/--out-fd`, socket `perf <profile>`, extended `stats`; device probe reports `htp ext OK perf_profile=balanced soc_model=87`.
- **NPU profile mapping**: `backend.sh` picks the HTP profile from plugin `TARGET_MODE` / thermal level: `performance`→`balanced`, `quality`→`sustained_high_performance`, thermal L1→`balanced`, thermal L2→`power_saver`; override with `CFSS_HTP_PERF_PROFILE`.
- **`cfss_gpu`**: EGL pbuffer + GLES3 `warp_blend` / `hud_mask` / `sr_lite` runs (~1.8–2.0 ms mid, 3.7 ms sr_lite/512×512).
- **`cfss_capture.jar`**: compiled, but `DisplayManagerGlobal.getDisplay [int]` changed on Android 17 `app_process` (`NoSuchMethodException`); tracked in `for_cloud/README_第三轮产物修复说明.md`.
- **`cfss_offline` multi-frame CFTSR-lite**: `ch==1` path called the 3-channel `sample_bilinear()` and over-read `var_prev` (SIGSEGV); fixed with `sample_bilinear1()`, source in `pipeline/cfss_offline.c` and `for_cloud/cfss_offline_fixed.c`; rebuild pending on cloud.
- Backend hot-swap fix: re-applying config stops old `qnn_runner` before starting a new one.
- WebUI Status tab shows the current backend HTP profile.
