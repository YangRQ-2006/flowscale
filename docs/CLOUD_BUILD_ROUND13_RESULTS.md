# 第十三轮（r13）设备实测结果

设备：Xiaomi 25098PN5AC / SM8850 / Android 17 / HyperOS 4 / 锁 BL + 临时 KernelSU root
来源：`Doubao/wxpt_qnn_htp_v81_r13.zip`（19:21）。md5：libcfss_rt.so `26ecaa10…`、cfss_rt.jar `bec06be7…`。

## ✅ 1. sr 输入按真实降采样 + 锐化

```
sr_lite uniforms: uSrc=22 uSrcSize=1 uOrig=21 uSharp=2 uRingLo=3 uRingHi=-1 uHud=4 uHudCount=20
sr_lite quality=low (5-tap bilinear + unsharp + anti-ring (fast))
sr_lite pass ready: src 976x2125 (down=0.800) -> out 1220x2656 sharp=1.00 ringLo=1.35 ringHi=2.35 hud=0
dump frame 30: sampling sum=4662955 nonzero=33032
summary: frames=229 elapsed=4.0s fps=57.0 draw_avg=5.41ms p50=4.52ms ... sr_pass_avg=2.45ms
native failures: ... tex=0 swap=0
```
- `--sr-down` 默认 0.8（= 插件 `BASELINE_DOWNSCALE`）；`--sr-sharp` 默认 1.0

## ✅ 2. overlay 性能修复：fps 33 → 108-115

| 模式 | fps | draw p50 | sr_pass 平均 |
|---|---|---|---|
| `--overlay layer --sr lite` | **108.5** | 6.13 ms | 3.48 ms |
| 同上（再次） | 115.2 | 4.45 ms | 2.79 ms |
| `--overlay none --sr lite` | 57.0 | 4.52 ms | 2.45 ms |

- 改动：overlay 直绘（不再 FBO→window blit）+ `eglSwapInterval(0)`
- overlay + sr 的截图确认画面正常

## 备注
- 使用 r13 时 `--overlay layer` 的 fps 已恢复并超过 60fps 预算
