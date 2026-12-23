# Bug：cfss_rt overlay 层导致抖音无法触控（2026-12-23 21:xx 用户反馈）

## 现象
cfss_rt 以 `--overlay layer` 运行时（服务自动随抖音前台拉起 → `rt_ctl.sh start`），屏幕上的抖音完全无法触控。

## 根因（dumpsys input 实证）
`cfss_rt` 用 `SurfaceControl` 创建覆盖层 `cfss-rt-overlay`，`z=1073741824`（最上层），但没有为它设置
**InputWindowInfo**。于是 input dispatcher 里该层的窗口条目是：

```
0: name=[BBQ] cfss-rt-overlay#52033#52034, id=52034, displayId=0,
   inputConfig=NO_INPUT_CHANNEL,        ← 只有这一个 flag，没有 NOT_TOUCHABLE
   touchableRegion=<empty>, ownerUid=0
```
对比正常不拦触摸的悬浮窗（如 `com.omarea.vtools`）：
```
inputConfig=NOT_FOCUSABLE | NOT_TOUCHABLE | TRUSTED_OVERLAY
```
→ 我们的层**缺少 NOT_TOUCHABLE**，而且它在最顶层；SurfaceFlinger 对没有显式 touchableRegion 的 layer 会按 frame
（全屏 1220×2656）当作可触摸区域 → InputDispatcher 把它当成触摸目标（但该层没有 input channel / 不能接收）
→ 触摸被吞掉，下方抖音收不到 → **无法触控**。

## 修法（已改设备侧 `CfssRt.java` buildOverlay，待云端重编 cfss_rt.jar）

在 `buildOverlay()` 里、`Transaction.setPosition` 之后与 `apply` 之前，用反射给层设置 InputWindowInfo：

```java
Class<?> iwhC = Class.forName("android.view.InputWindowHandle");
Class<?> iahC = Class.forName("android.view.InputApplicationHandle");
Object iah = iahC.getDeclaredConstructor().newInstance();
Object iwh = iwhC.getDeclaredConstructor(iahC, int.class).newInstance(iah, 0);
setField(iwh, "name", name);
setField(iwh, "inputConfig", 8 | 4);            // NOT_TOUCHABLE(8) | NOT_FOCUSABLE(4)  (android.os.InputConfig)
setField(iwh, "touchableRegion", new Region());  // 空
setField(iwh, "frame", new Rect(0, 0, w, h));
setField(iwh, "displayId", 0);
Method m = txn.getClass().getDeclaredMethod("setInputWindowInfo", sc, iwhC);
m.setAccessible(true); m.invoke(txn, sctl, iwh);
```
（字段/方法是 hidden API，用 `setAccessible(true)`；`android.os.InputConfig` 常量从 framework dexdump 确认：
NOT_TOUCHABLE=8、NOT_FOCUSABLE=4、NOT_VISIBLE=2、NO_INPUT_CHANNEL=1。）

设备侧已把这段写进 `backends/qcom_npu/build/rt/CfssRt.java`（在 `buildOverlay` 的 Transaction 里），
**需要云端编译 `cfss_rt.jar`**（设备无 javac/d8）。编译成功日志会出现：
`overlay InputWindowInfo set (NOT_TOUCHABLE|NOT_FOCUSABLE, empty touchableRegion)`。

## 验收
1. 启动 cfss_rt `--overlay layer`，`dumpsys input` 里 cfss 层应显示
   `inputConfig=...NOT_TOUCHABLE...`（且 `touchableRegion=<empty>`）。
2. 抖音前台时能正常滑动/点击（触摸落到抖音窗口）。
3. 不应再出现 cfss 层是触摸目标。

## 备用/回退
- 若不想动 InputWindowInfo：也可以用 WindowManager 的 `TYPE_APPLICATION_OVERLAY` 视图（`FLAG_NOT_TOUCHABLE | FLAG_NOT_FOCUSABLE`）代替 SurfaceControl 层；
  或用 `--overlay none` 只离线 dump（无回显，不影响触控）。
- **当前设备已把模块停用**（`data/disable` 存在、service.sh 停了、cfss_rt/qnn_runner 都停了），
  在修好之前不要让 cfss_rt 以 overlay layer 模式随服务自动启动。
  → 建议 r15 先修好再重新启用；或用 `OVERLAY_DISABLED` 开关先关掉 overlay。
