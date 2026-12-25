# 第十五轮（r15）设备实测结果

来源：`Doubao/wxpt_qnn_htp_v81_r15.zip`（12-24 18:15）。产物：cfss_rt.jar md5 `07755467…`、libcfss_rt.so `4793c817…`。

## 1. ⚠️ 触控修复（InputWindowInfo）**没有生效**——`InputApplicationHandle` 无参构造不存在

```
[cfss_rt] overlay InputWindowInfo: java.lang.NoSuchMethodException: android.view.InputApplicationHandle.<init> []
[cfss_rt] overlay inputInfo NOT applied -> touches may still be blocked by the overlay
```
r15 的 `setOverlayInputInfo()` 里 `iahC.getDeclaredConstructor()`（无参）抛 `NoSuchMethodException`。

**dexdump 实证（/system/framework/framework.jar，类 `Landroid/view/InputApplicationHandle;`）**：
只有一个构造 **`<init>(Landroid/os/IBinder;Ljava/lang/String;J)V`**（带参）——**没有无参构造**。
（我之前给 r15 的提示里写了"无参构造存在"是错的，抱歉；r15 按此实现所以失败。）

设备侧已把 `CfssRt.java` 的 `setOverlayInputInfo` 改成：先试无参 → 不行试 `(IBinder, String, long)`（`null, "cfss-rt-ia", 2000L`）
→ 再不行标 `iah=null`；`iwhCtor.newInstance(iah, 0)` 也包了 try/catch（null 时再试）。
**需要云端重编 cfss_rt.jar**（设备无 javac）。

### 其它步骤看起来是对的（未执行到）
- `setField(name / inputConfig=12 / touchableRegion=Region() / frame / displayId=0)`
- `Transaction.setInputWindowInfo(sc, iwh)` 通过反射找到（方法存在，签名 `(SurfaceControl, InputWindowHandle)`）

## 2. ⚠️ CFTSR（tsr）打开后性能很低 —— 且不是 r15 的回归

实测（本次，设备 load 17、GPU 160MHz、电池 2A 放电；NPU 也整体变慢 ~6-8x）：
```
--sr off --sr-tsr on : fps 19.5  draw p50 49.07ms  tsr_pass_avg=42.41ms flow_avg=31.86ms
--sr lite --sr-tsr off: fps 60.0  draw p50 8.17ms   sr_pass_avg=4.84ms
--overlay layer --sr off (tsr on 默认): fps 22.4  tsr_pass_avg=37.95ms flow_avg=29.32ms
```
- `flow_mem` 直接测：`ok 24.0 io 1.3 total 25.3`（**之前 r9 时 5.2–5.9ms**）
- `sr` 直接测：`ok 7.17 ms`（之前 0.87–1.1ms）
→ **整个 NPU 现在慢 6–8 倍**（同一 qnn_runner 二进制 7093e494 / 同 flow.bin d3b4dd2b），疑似当前设备负载/温度/调度状态，不是 r15 回归。
需要等设备空闲再复测（或者在 r16 里加"flow_mem 每次耗时"的日志后观察）。
即使按 r9 的 5.2ms flow：CFTSR 的 tsr_pass(38ms) 仍很大——tsr pass 里含 `tsr_grab_lowres`（glBlitFramebuffer + glReadPixels 256×128）
+ `tsr_run_flow`（socket 往返 + glTexSubImage2D）+ 一个 5-tap warp+fuse pass + copy。需要拆分耗时看哪段占大头。

## 3. ✅ 其它正常
- `--sr lite --sr-tsr off`：fps 60，sr_pass 4.84ms，tex=0，swap=0（overlay 直绘正常）
- `npu flow init rc=0`，`tsr pass ready: tau=0.030 alphaMax=0.50 detail=0.50 flow=256x128 npu=connected`
- tSR uniforms 全部有效（uSR=25 uPrev=27 uPrevVar=28 uFlow=26 uSize=1 uFlowSize=2 uTau=3 aMax=4 detail=5 useFlow=6 first=7 hud=8 hudN=24）

## 4. 设备状态
- 模块仍是停用（data/disable），避免触控问题；配置 `CFSS_RT_OVERLAY=none`（离屏，无回显，不拦触摸）。
- qnn_runner（com.cfss.bench）在跑，用于测试。
