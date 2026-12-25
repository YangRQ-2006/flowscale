# 第十六轮指令（r16）：修 `InputApplicationHandle` 构造 + CFTSR 耗时拆分

## 1. 【必修】r15 的 InputWindowInfo 没生效：`InputApplicationHandle` 无参构造不存在

实测（r15 设备）：
```
overlay InputWindowInfo: java.lang.NoSuchMethodException: android.view.InputApplicationHandle.<init> []
overlay inputInfo NOT applied -> touches may still be blocked by the overlay
```
dexdump 实证（/system/framework/framework.jar → `Landroid/view/InputApplicationHandle;`）：

| 构造 | 是否存在 |
|---|---|
| `()V` 无参 | **不存在** |
| `(Landroid/os/IBinder;Ljava/lang/String;J)V` | **唯一存在的构造** |

（这是我上一轮在指令里写错了"无参构造存在"——抱歉。）

**修法**（设备侧已改 `CfssRt.java` 的 `setOverlayInputInfo`，请云端重编 cfss_rt.jar）：
```java
// 先试无参 → 抛了就试带参
Object iah = null;
try { Constructor c=iahC.getDeclaredConstructor(); c.setAccessible(true); iah=c.newInstance(); }
catch (Throwable t0) {
    try { Constructor c=iahC.getDeclaredConstructor(IBinder.class, String.class, long.class);
          c.setAccessible(true); iah = c.newInstance(null, "cfss-rt-ia", Long.valueOf(2000L)); }
    catch (Throwable t1) { iah = null; }
}
Object iwh;
try { iwh = iwhCtor.newInstance(iah, Integer.valueOf(0)); }
catch (Throwable tn) { iwh = iwhCtor.newInstance(null, Integer.valueOf(0)); }
```

其它字段赋值不变：`name`、`inputConfig = NOT_TOUCHABLE(8)|NOT_FOCUSABLE(4)`、`touchableRegion = new Region()`、
`frame = Rect(0,0,w,h)`、`displayId = 0`；然后 `Transaction.setInputWindowInfo(sc, iwh)`。
**验收**：日志 `overlay InputWindowInfo set (...)`；`dumpsys input` 里 cfss 层 `inputConfig` 含 `NOT_TOUCHABLE`；
抖音前台能滑动/点击。

## 2. CFTSR 太慢（需拆分测量；不是 r15 引入）

本次测（设备当时 load 17、GPU 160MHz、2A 放电，NPU 也整体比 r9 时慢 6–8x）：
```
--sr off --sr-tsr on : fps 19.5  tsr_pass_avg=42.41ms flow_avg=31.86ms
--sr lite --sr-tsr off : fps 60.0 sr_pass_avg=4.84ms
flow_mem 单独: ok 24.0 io 1.3 total 25.3（r9 时 5.2–5.9ms）
sr 单独: 7.17ms（r9 时 0.87–1.1ms）
```
→ 整个 NPU 慢：疑似设备状态问题。**请在 r16 加细项计时**：
- `grab_ms`（tsr_grab_lowres: blit+readPixels）
- `flow_ipc_ms`（socket 往返）
- `flow_up_ms`（glTexSubImage2D）
- `tsr_gpu_ms`（warp+fuse pass）
- `copy_ms`（tsrTex → out）
这样等设备空闲复测时能看出哪段占大头。
另外：`--sr-tsr` 默认 on 时 fps 从 60 掉到 19–22（即使 NPU 正常也会因 38ms 的 tsr pass 掉帧）——
建议 `--sr-tsr` 默认 **off**，或加一个"低于 45fps 自动关 tsr"的保护。

## 3. 设备侧状态
- 模块停用（`data/disable`）；`CFSS_RT_OVERLAY=none`（配置）防触控问题。
- r15 的 cfss_rt 已部署（cfss_rt.jar 07755467…），qnn_runner 7093e494（不变）。
