# 找到 HyperOS 强制 120 的开关：`Settings.System ext_force_refresh_rate_list`

## 机制（A17 / HyperOS 4，services.jar 反查）
- `com.android.server.wm.ForceRefreshRatePackageList`（services.jar classes4.dex）
  - `SettingsObserver.getForcePackages()` 读 `Settings.System.getString(cr, "ext_force_refresh_rate_list")`（见 d4 第 1ab5ec 行）。
  - 格式 `pkg,fps;pkg,fps`（split(";") 再 split(",")，fps 用 Float.parseFloat）。
  - 结果进 `mForcedPackageList`，由 `RefreshRatePolicyStub` 用于场景刷新率，`dumpsys display` 显示为
    `RefreshRatePlicy mRefreshRatePackages: {<pkg>=<fps>}` 和 `mSceneMaxRefreshRate`。
  - 只在 settings **值变化**（ContentObserver）时重读。
- `dumpsys display` 里这部分：
  ```
  RefreshRatePlicy
    mRefreshRatePackages: {com.ss.android.ugc.aweme=120.0}
  mSceneMaxRefreshRate: 120.0
  mDesiredDisplayModeSpecs= … appRequest=physical: (0.0 Infinity) render: (0.0 120.0)
  ```

## 实测：能把抖音拉到 120 ✓（多次）
```
settings put system ext_force_refresh_rate_list "com.ss.android.ugc.aweme,120"
→ dumpsys display: mRefreshRatePackages: {com.ss.android.ugc.aweme=120.0}  mSceneMaxRefreshRate=120.0
→ dumpsys SurfaceFlinger: appRequestRanges={physical=[120,120], render=[0,120]}  activeMode id=3 120Hz
→ --latency 120 Hz；mFrameRateOverrides=[{uid=10334,120.00001}]
```
此时 cfss_rt（sr lite + fg on）也同时在跑：fg_calls≈fg_present≈frames、flow 3.7ms、fg_pass 11.75ms、fps ~47。

## 但会被「场景刷新率」盖回 60
- 约 9 秒后：`mRefreshRatePackages: {com.ss.android.ugc.aweme=60.0}`（不是 setting 的值！） → appRequestRanges 回 60 → 60Hz。
- 交替写 setting（`"pkg,120"` ↔ `"pkg,120 "`，触发 ContentObserver 重读）能短时（几次 1s 周期）拉回 120，
  但被 60 覆盖后，再写 setting 就不再生效（`mRefreshRatePackages` 停在 60）。
- 说明 `RefreshRatePolicyStub.addSceneRefreshRateForPackage("<pkg>", 60)` 由**别的进程**周期性写入（很可能是
  HyperOS 的「视频场景」刷新率策略 / 游戏模式 / powerkeeper），与我们 setting 的 `ForceRefreshRatePackageList` 共存时后者被它盖。

## 代码（设备侧 core.sh 已加，作为尝试）
- `cfss_refresh_apply`：目标 ≥120 时写 `ext_force_refresh_rate_list="<pkg>,<hz>"`（首次备份原值到
  `data/state/force_refresh_list.orig`，restore 时还原：原值为 null → `settings delete`）。
- keeper：1s 周期交替写 `"<pkg>,120"` / `"<pkg>,120 "`（触发变化通知）；`cfss_refresh_restore` 时 kill。
- 现状：能短时到 120，长期会被「场景刷新率 60」盖回 → 尚未解决。

## 下一步要查的
- 找到写 `addSceneRefreshRateForPackage(aweme, 60)` 的调用者（MIUI 场景刷新率 / 视频场景 / 游戏工具箱），
  在 HyperOS 设置里把它改为 120/关闭，或在其后再写一次 `ext_force_refresh_rate_list` 让 ForceRefreshRate 覆盖它。
- 可能的候选：`com.miui.powerkeeper`（PowerKeeper 场景）、`com.miui.securitycenter` 游戏加速、视频工具箱（视频场景）。
