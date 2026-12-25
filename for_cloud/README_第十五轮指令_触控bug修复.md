# 第十五轮指令：修「overlay 导致抖音无法触控」+ 其他待办

## 1. 【必修·用户报告】cfss_rt `--overlay layer` 让下面应用无法触控

### 现象
抖音前台、服务自动 `rt_ctl.sh start` 起 cfss_rt（overlay layer）后，屏幕完全无法触控。

### 根因（dumpsys input 实证）
`cfss_rt` 用 SurfaceControl 建的 `cfss-rt-overlay` 层（z=1073741824 最顶层）**没有设 InputWindowInfo**：
```
name=[BBQ] cfss-rt-overlay#52033#52034, displayId=0,
inputConfig=NO_INPUT_CHANNEL,        ← 缺少 NOT_TOUCHABLE
touchableRegion=<empty>
```
对比正常不拦触摸的悬浮窗（com.omarea.vtools）：`inputConfig=NOT_FOCUSABLE | NOT_TOUCHABLE | TRUSTED_OVERLAY`。
→ 缺 NOT_TOUCHABLE + 在顶层 ⇒ 触摸被吞掉。

### 修法（设备侧已把补丁写进 `build/rt/CfssRt.java` 的 buildOverlay，需云端重编 cfss_rt.jar）
在 `Transaction.setPosition(...)` 之后、`apply()` 之前：
```java
Class<?> iwhC = Class.forName("android.view.InputWindowHandle");
Class<?> iahC = Class.forName("android.view.InputApplicationHandle");
Object iah = iahC.getDeclaredConstructor().newInstance();
Object iwh = iwhC.getDeclaredConstructor(iahC, int.class).newInstance(iah, 0);
Field f = iwhC.getDeclaredField("name");           f.setAccessible(true); f.set(iwh, name);
f = iwhC.getDeclaredField("inputConfig");          f.setAccessible(true); f.setInt(iwh, 8 | 4);  // NOT_TOUCHABLE|NOT_FOCUSABLE
f = iwhC.getDeclaredField("touchableRegion");      f.setAccessible(true); f.set(iwh, new android.graphics.Region());
f = iwhC.getDeclaredField("frame");                f.setAccessible(true); f.set(iwh, new Rect(0,0,w,h));
f = iwhC.getDeclaredField("displayId");            f.setAccessible(true); f.setInt(iwh, 0);
Method m = txn.getClass().getDeclaredMethod("setInputWindowInfo", sc, iwhC);
m.setAccessible(true); m.invoke(txn, sctl, iwh);
```
常量值来自 framework dexdump（`android.os.InputConfig`）：NOT_TOUCHABLE=8, NOT_FOCUSABLE=4, NOT_VISIBLE=2, NO_INPUT_CHANNEL=1。
**注意**：`SurfaceControl$Builder` 在 A17 没有 setInputConfig/setTouchableRegion，必须走 `Transaction.setInputWindowInfo`。
（设备侧补丁已写在 `backends/qcom_npu/build/rt/CfssRt.java`，代码见该文件 line ~178。）

### 验收
- 启动 `--overlay layer` 后 `dumpsys input` 里 cfss 层：`inputConfig=... NOT_TOUCHABLE ...`
- 抖音前台时能滑动/点击（之前完全不行）
- 日志出现 `overlay InputWindowInfo set (NOT_TOUCHABLE|NOT_FOCUSABLE, empty touchableRegion)`

## 2. 设备侧已做的防呆（不用云端）
- `rt_ctl.sh` 新增 `CFSS_RT_OVERLAY`（默认 layer；配置 `data/config.conf` 里现设为 `none`，即离屏不显示、不拦触摸）
- `core.sh` 的 `cfss_rt_apply` 把 `CFSS_RT_OVERLAY` 传给 rt_ctl
- **模块当前是停用状态**（`data/disable`），修好触控 bug 后再启用

## 3. 顺便（之前遗留）
- r14 的 CFTSR 时域超分还没在设备上实测（当时屏幕 Doze 无法 run）——修好触控后一起测
- HUD 区 `enabled` 的 region 用静态处理，可细化
