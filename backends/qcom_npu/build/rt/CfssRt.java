/*
 * CfssRt.java -- FlowScale minimal real-time loop (round 7, app_process / root).
 *
 *   VirtualDisplay(mirror, AUTO_MIRROR=16) -> ImageReader (RGBA_8888)
 *     -> Image.getHardwareBuffer() -> native (EGLImage -> GL_TEXTURE_EXTERNAL_OES -> blit)
 *     -> overlay SurfaceControl layer (EGL window surface, eglSwapBuffers)
 *
 * Stage 0 is a pure blit: it validates the HardwareBuffer -> EGLImage -> GL texture ->
 * overlay path and measures frame latency / fps.  (warp_blend / sr_lite come next.)
 *
 * Usage (see the `cfss_rt` wrapper script):
 *   cfss_rt --seconds 10 [--frames N] [--overlay layer|none] [--vflip 0|1]
 *           [--out /data/local/tmp/rt --dump-frame 30] [--stats-every 60] [--w 1220 --h 2656]
 *           [--lib /.../libcfss_rt.so]
 *
 * Exit codes: 0 ok, 2 init/capture failure, 3 skipped because the screen is off (Doze).
 * NOTE: VirtualDisplay mirrors produce frames only while the screen is awake.
 */
import android.content.Context;
import android.graphics.PixelFormat;
import android.hardware.HardwareBuffer;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.media.Image;
import android.media.ImageReader;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.DisplayMetrics;
import android.view.Surface;

import java.lang.reflect.Constructor;
import java.lang.reflect.Method;
import java.util.Arrays;

public class CfssRt {
    private static void log(String s) { System.err.println("[cfss_rt] " + s); }

    private static String chain(Throwable t) {
        StringBuilder sb = new StringBuilder();
        for (Throwable c = t; c != null; c = c.getCause()) {
            if (sb.length() > 0) sb.append(" <- ");
            sb.append(c.getClass().getName());
            if (c.getMessage() != null) sb.append(": ").append(c.getMessage());
            if (c.getCause() == c) break;
        }
        return sb.toString();
    }

    private static Object callStatic(Class<?> c, String name, Class<?>[] types, Object... args) throws Exception {
        Method m = c.getDeclaredMethod(name, types);
        m.setAccessible(true);
        return m.invoke(null, args);
    }

    private static Object call(Object obj, String name, Class<?>[] types, Object... args) throws Exception {
        Method m = obj.getClass().getDeclaredMethod(name, types);
        m.setAccessible(true);
        return m.invoke(obj, args);
    }

    /* ------------------------------------------------ system context (as in CfssCapture r6b) */
    private static boolean g_looperMine = false;
    private static void ensureMainLooper() {
        try { Looper.prepareMainLooper(); g_looperMine = true; log("Looper.prepareMainLooper() ok"); }
        catch (Throwable t) { log("prepareMainLooper: " + chain(t)); }
    }

    private static Object systemContext() {
        try {
            Class<?> at = Class.forName("android.app.ActivityThread");
            Object thr = null;
            try { thr = callStatic(at, "currentActivityThread", new Class<?>[0]); } catch (Throwable t) { log("currentActivityThread: " + chain(t)); }
            if (thr == null) {
                ensureMainLooper();
                try { thr = callStatic(at, "systemMain", new Class<?>[0]); log("systemMain " + (thr == null ? "-> null" : "ok")); }
                catch (Throwable t) { log("systemMain failed: " + chain(t)); }
            }
            if (thr == null) return null;
            for (String n : new String[]{"getSystemContext", "getSystemUiContext"}) {
                try {
                    Object c = call(thr, n, new Class<?>[0]);
                    if (c != null) { log("context via ActivityThread." + n + "() (" + c.getClass().getName() + ")"); return c; }
                } catch (Throwable t) { log("ActivityThread." + n + ": " + chain(t)); }
            }
            try {
                Object c = callStatic(Class.forName("android.app.ContextImpl"), "createSystemContext",
                        new Class<?>[]{Class.forName("android.app.ActivityThread")}, thr);
                if (c != null) { log("context via ContextImpl.createSystemContext"); return c; }
            } catch (Throwable t) { log("ContextImpl.createSystemContext: " + chain(t)); }
        } catch (Throwable t) { log("systemContext failed: " + chain(t)); }
        return null;
    }

    private static boolean isInteractive(Object ctx) {
        try {
            if (ctx instanceof Context) {
                Object pm = ((Context) ctx).getSystemService(Context.POWER_SERVICE);
                if (pm != null) {
                    Object r = pm.getClass().getMethod("isInteractive").invoke(pm);
                    boolean b = Boolean.TRUE.equals(r);
                    log("PowerManager.isInteractive = " + b);
                    return b;
                }
            }
        } catch (Throwable t) { log("isInteractive failed: " + chain(t)); }
        return true;  /* unknown -> try anyway */
    }

    private static int[] displaySize() {
        try {
            Object dmg = callStatic(Class.forName("android.hardware.display.DisplayManagerGlobal"), "getInstance", new Class<?>[0]);
            Object info = call(dmg, "getDisplayInfo", new Class<?>[]{int.class}, 0);
            int w = info.getClass().getField("logicalWidth").getInt(info);
            int h = info.getClass().getField("logicalHeight").getInt(info);
            if (w > 0 && h > 0) return new int[]{w, h};
        } catch (Throwable t) { log("DisplayManagerGlobal.getDisplayInfo: " + chain(t)); }
        return null;
    }

    /* ------------------------------------------------ overlay layer via SurfaceControl (hidden, reflective) */
    private static Object[] buildOverlay(String name, int w, int h) throws Exception {
        Class<?> sc = Class.forName("android.view.SurfaceControl");
        Object builder = null;
        Throwable firstErr = null;
        try {
            Constructor<?> c = Class.forName("android.view.SurfaceControl$Builder").getDeclaredConstructor(String.class);
            c.setAccessible(true);
            builder = c.newInstance(name);
        } catch (Throwable t) { firstErr = t; }
        if (builder == null) {
            try {
                Constructor<?> c = Class.forName("android.view.SurfaceControl$Builder").getDeclaredConstructor();
                c.setAccessible(true);
                builder = c.newInstance();
                try { call(builder, "setName", new Class<?>[]{String.class}, name); } catch (Throwable t) { log("Builder.setName: " + chain(t)); }
            } catch (Throwable t) { log("SurfaceControl.Builder: " + chain(firstErr) + " / " + chain(t)); return null; }
        }
        Class<?> b = builder.getClass();
        try { call(builder, "setBufferSize", new Class<?>[]{int.class, int.class}, w, h); } catch (Throwable t) { log("Builder.setBufferSize: " + chain(t)); }
        try { call(builder, "setFormat", new Class<?>[]{int.class}, PixelFormat.TRANSLUCENT); } catch (Throwable t) { log("Builder.setFormat: " + chain(t)); }
        try { call(builder, "setOpaque", new Class<?>[]{boolean.class}, Boolean.FALSE); } catch (Throwable t) { log("Builder.setOpaque: " + chain(t)); }
        Object sctl = call(builder, "build", new Class<?>[0]);
        log("overlay SurfaceControl built: " + sctl);

        Surface surf = null;
        try {
            Constructor<?> c = Surface.class.getDeclaredConstructor(sc);
            c.setAccessible(true);
            surf = (Surface) c.newInstance(sctl);
            log("overlay Surface(SurfaceControl) ok isValid=" + surf.isValid());
        } catch (Throwable t) { log("new Surface(SurfaceControl): " + chain(t)); }

        Object txn = Class.forName("android.view.SurfaceControl$Transaction").getDeclaredConstructor().newInstance();
        try {
            txn.getClass().getDeclaredMethod("show", sc).invoke(txn, sctl);
            txn.getClass().getDeclaredMethod("setLayer", sc, int.class).invoke(txn, sctl, Integer.valueOf(0x40000000));
            txn.getClass().getDeclaredMethod("setPosition", sc, float.class, float.class).invoke(txn, sctl, 0f, 0f);
            txn.getClass().getDeclaredMethod("apply").invoke(txn);
            log("overlay Transaction show/setLayer(0x40000000)/setPosition/apply ok");
        } catch (Throwable t) { log("overlay Transaction: " + chain(t)); }
        return new Object[]{sctl, surf, txn};
    }

    private static void teardownOverlay(Object[] ov) {
        if (ov == null) return;
        try {
            Object sc = ov[0];
            Object txn = Class.forName("android.view.SurfaceControl$Transaction").getDeclaredConstructor().newInstance();
            txn.getClass().getDeclaredMethod("hide", sc.getClass()).invoke(txn, sc);
            txn.getClass().getDeclaredMethod("remove", sc.getClass()).invoke(txn, sc);
            txn.getClass().getDeclaredMethod("apply").invoke(txn);
            Method rel = sc.getClass().getDeclaredMethod("release");
            rel.setAccessible(true);
            rel.invoke(sc);
            log("overlay removed + released");
        } catch (Throwable t) { log("teardownOverlay: " + chain(t)); }
        try { Surface s = (Surface) ov[1]; if (s != null) s.release(); } catch (Throwable t) { log("overlay surface release: " + chain(t)); }
    }

    /* ------------------------------------------------ JNI */
    private static native int nativeInit(Object overlaySurface, int w, int h, int mode, int flip, String dumpPath, int dumpFrame);
    private static native long nativeFrame(Object hardwareBuffer, long ptsNs, int idx);
    private static native int nativeGetFailCounts(int[] out);
    private static native void nativeClose();

    private static double pct(long[] a, int n, double p) {
        if (n <= 0) return 0;
        long[] c = Arrays.copyOf(a, n);
        Arrays.sort(c);
        int i = (int) Math.min(n - 1, Math.max(0, Math.round(p * (n - 1))));
        return c[i];
    }

    public static void main(String[] args) throws Exception {
        String lib = System.getenv("CFSS_RT_LIB");
        String outDir = "/data/local/tmp/rt_out";
        String overlay = "layer";
        double seconds = 10.0;
        int maxFrames = 0, w = 0, h = 0, vflip = 0, dumpFrame = -1, statsEvery = 60, mode = 0;
        for (int i = 0; i < args.length; i++) {
            if (args[i].equals("--lib") && i + 1 < args.length) lib = args[++i];
            else if (args[i].equals("--out") && i + 1 < args.length) outDir = args[++i];
            else if (args[i].equals("--seconds") && i + 1 < args.length) seconds = Double.parseDouble(args[++i]);
            else if (args[i].equals("--frames") && i + 1 < args.length) maxFrames = Integer.parseInt(args[++i]);
            else if (args[i].equals("--overlay") && i + 1 < args.length) overlay = args[++i];
            else if (args[i].equals("--vflip") && i + 1 < args.length) vflip = Integer.parseInt(args[++i]);
            else if (args[i].equals("--dump-frame") && i + 1 < args.length) dumpFrame = Integer.parseInt(args[++i]);
            else if (args[i].equals("--stats-every") && i + 1 < args.length) statsEvery = Integer.parseInt(args[++i]);
            else if (args[i].equals("--w") && i + 1 < args.length) w = Integer.parseInt(args[++i]);
            else if (args[i].equals("--h") && i + 1 < args.length) h = Integer.parseInt(args[++i]);
        }
        if (lib == null) { log("--lib <path to libcfss_rt.so> is required"); System.exit(2); }
        System.load(lib);
        log("loaded " + lib + " sdk=" + android.os.Build.VERSION.SDK_INT + " release=" + android.os.Build.VERSION.RELEASE);
        ensureMainLooper();
        Object ctx = systemContext();
        if (!isInteractive(ctx)) {
            log("screen is OFF (Doze): VirtualDisplay yields no frames -- wake the screen and rerun; exit 3");
            System.exit(3);
        }
        int[] sz = (w > 0 && h > 0) ? new int[]{w, h} : displaySize();
        if (sz == null) { log("display size unknown"); System.exit(2); }
        w = sz[0]; h = sz[1];
        int dpi = 320;
        if (ctx instanceof Context) {
            try {
                DisplayMetrics m = ((Context) ctx).getResources().getDisplayMetrics();
                if (m != null && m.densityDpi > 0) dpi = m.densityDpi;
            } catch (Throwable t) { log("dpi default: " + chain(t)); }
        }
        log("target " + w + "x" + h + " dpi=" + dpi + " overlay=" + overlay + " vflip=" + vflip + " seconds=" + seconds + " maxFrames=" + maxFrames);

        ImageReader reader = ImageReader.newInstance(w, h, PixelFormat.RGBA_8888, 3);
        VirtualDisplay vd = null;
        try {
            if (ctx instanceof Context) {
                DisplayManager dm = (DisplayManager) ((Context) ctx).getSystemService(Context.DISPLAY_SERVICE);
                vd = dm.createVirtualDisplay("cfss-rt-vd", w, h, dpi, reader.getSurface(), 16 /* AUTO_MIRROR */);
            }
            if (vd == null) { log("DisplayManager.createVirtualDisplay -> null"); System.exit(2); }
            log("VirtualDisplay id=" + vd.getDisplay().getDisplayId() + " (AUTO_MIRROR)");
        } catch (Throwable t) { log("createVirtualDisplay failed: " + chain(t)); System.exit(2); }

        Object[] ov = null;
        Surface ovSurf = null;
        if (overlay.equals("layer")) {
            try { ov = buildOverlay("cfss-rt-overlay", w, h); } catch (Throwable t) { log("buildOverlay failed: " + chain(t)); }
            if (ov != null) ovSurf = (Surface) ov[1];
            if (ovSurf == null) log("overlay unavailable -> running offscreen (no visible output)");
        }
        String dumpPath = (dumpFrame >= 0) ? (outDir + "/rt_dump.ppm") : null;
        int rc = nativeInit(ovSurf, w, h, mode, vflip, dumpPath, dumpFrame);
        if (rc != 0) { log("nativeInit failed rc=" + rc); System.exit(2); }

        final ImageReader fReader = reader;
        final int fMaxFrames = maxFrames, fStatsEvery = statsEvery;
        final double fSeconds = seconds;
        final long[] lat = new long[200000];
        final long[] age = new long[200000];
        final int[] nFrames = {0};
        final long[] tStart = {SystemClock.uptimeMillis()};
        Thread worker = new Thread(new Runnable() {
            public void run() {
                long deadline = tStart[0] + (long) (fSeconds * 1000.0);
                while (SystemClock.uptimeMillis() < deadline) {
                    if (fMaxFrames > 0 && nFrames[0] >= fMaxFrames) break;
                    Image img = null;
                    try { img = fReader.acquireLatestImage(); } catch (Throwable t) { log("acquireLatestImage: " + chain(t)); break; }
                    if (img == null) { try { Thread.sleep(2); } catch (InterruptedException ignored) {} continue; }
                    int idx = nFrames[0];
                    try {
                        HardwareBuffer hb = img.getHardwareBuffer();
                        long ts = img.getTimestamp();
                        long r = (hb != null) ? nativeFrame(hb, ts, idx) : -9;
                        if (hb != null) hb.close();
                        if (r >= 0) {
                            if (idx < lat.length) { lat[idx] = r; age[idx] = (SystemClock.uptimeMillis() * 1000L) - (ts / 1000L); }
                            nFrames[0] = idx + 1;
                        } else if (idx < 3) {
                            log("frame " + idx + ": nativeFrame rc=" + r);
                        }
                    } catch (Throwable t) { log("frame " + idx + " failed: " + chain(t)); break; }
                    finally { img.close(); }
                    if (fStatsEvery > 0 && nFrames[0] > 0 && nFrames[0] % fStatsEvery == 0) {
                        double el = (SystemClock.uptimeMillis() - tStart[0]) / 1000.0;
                        log(String.format("stats @%d frames: fps=%.1f draw p50=%.2fms p95=%.2fms  age p50=%.2fms",
                                nFrames[0], nFrames[0] / el, pct(lat, Math.min(nFrames[0], lat.length), 0.5) / 1000.0,
                                pct(lat, Math.min(nFrames[0], lat.length), 0.95) / 1000.0,
                                pct(age, Math.min(nFrames[0], age.length), 0.5) / 1000.0));
                    }
                }
            }
        }, "cfss-rt-loop");
        worker.setDaemon(true);
        worker.start();
        long waitMs = (long) (seconds * 1000.0) + 1500;
        if (maxFrames > 0) waitMs = Math.min(waitMs, 60000);
        if (g_looperMine && Looper.getMainLooper() != null) {
            /* drain the main looper (display callbacks need it) until a posted quitSafely */
            new Handler(Looper.getMainLooper()).postDelayed(new Runnable() {
                public void run() { try { Looper.myLooper().quitSafely(); } catch (Throwable t) { log("quitSafely: " + chain(t)); } }
            }, waitMs);
            try { Looper.loop(); } catch (Throwable t) { log("looper: " + chain(t)); }
        }
        try { worker.join(g_looperMine ? 3000 : waitMs); } catch (InterruptedException ignored) {}

        int n = nFrames[0];
        double el = (SystemClock.uptimeMillis() - tStart[0]) / 1000.0;
        int[] fc = new int[5];
        nativeGetFailCounts(fc);
        log(String.format("summary: frames=%d elapsed=%.1fs fps=%.1f draw_avg=%.2fms p50=%.2fms p95=%.2fms p99=%.2fms  age_p50=%.2fms age_p95=%.2fms",
                n, el, n / el, avg(lat, n) / 1000.0, pct(lat, n, 0.5) / 1000.0, pct(lat, n, 0.95) / 1000.0, pct(lat, n, 0.99) / 1000.0,
                pct(age, n, 0.5) / 1000.0, pct(age, n, 0.95) / 1000.0));
        log("native failures: hb=" + fc[0] + " clientbuf=" + fc[1] + " eglImage=" + fc[2] + " texImage=" + fc[3] + " glErr=" + fc[4]);
        nativeClose();
        try { vd.release(); } catch (Throwable t) { log("vd.release: " + chain(t)); }
        try { reader.close(); } catch (Throwable t) { log("reader.close: " + chain(t)); }
        teardownOverlay(ov);
        log("done, frames=" + n);
        System.exit(n > 0 ? 0 : 2);
    }

    private static double avg(long[] a, int n) {
        if (n <= 0) return 0;
        double s = 0; int m = Math.min(n, a.length);
        for (int i = 0; i < m; i++) s += a[i];
        return s / m;
    }
}
