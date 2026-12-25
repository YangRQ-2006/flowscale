/*
 * CfssRt.java -- FlowScale minimal real-time loop (round 8, app_process / root).
 *
 *   VirtualDisplay(mirror, AUTO_MIRROR=16) -> ImageReader (RGBA_8888)
 *     -> Image.getHardwareBuffer() -> native (EGLImage import OR CPU lock import)
 *     -> RGBA8 FBO -> present to an overlay SurfaceControl layer:
 *          present=swap : blit FBO -> window EGL surface -> eglSwapBuffers
 *          present=lock : glReadPixels -> ANativeWindow_lock/unlockAndPost
 *     (auto: egl+swap first, switch to cpu import / lock present on first failure)
 *
 * Usage (see the `cfss_rt` wrapper script):
 *   cfss_rt --seconds 10 [--frames N] [--overlay layer|none] [--vflip 0|1]
 *           [--import auto|egl|cpu] [--present auto|swap|lock]
 *           [--sr off|lite] [--sr-sharp 0.35 --sr-ring-lo 1.35 --sr-ring-hi 2.35]
 *           [--hud-masks <hud_masks.json> | --hud "x0,y0,x1,y1;..."]
 *           [--out /data/local/tmp/rt_out --dump-frame 30]
 *           [--stats-every 60] [--stats-file /data/local/tmp/rt_stats.txt]
 *           [--w 1220 --h 2656] [--lib /.../libcfss_rt.so]
 *
 * Exit codes: 0 ok, 2 init/capture failure, 3 skipped because the screen is off (Doze).
 * main() never calls quitSafely() (API 34+ forbids it on the main thread): a finisher
 * thread joins the capture worker, prints the summary, cleans up and calls System.exit().
 */
import android.content.Context;
import android.graphics.PixelFormat;
import android.graphics.Rect;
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

import java.io.FileWriter;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.Arrays;

public class CfssRt {
    private static void log(String s) { System.err.println("[cfss_rt] " + s); }

    private static void statsLine(String s) {
        log(s);
        if (sStatsFile != null) {
            try { FileWriter fw = new FileWriter(sStatsFile, true); fw.write(s + "\n"); fw.close(); }
            catch (Throwable t) { log("stats-file write: " + chain(t)); sStatsFile = null; }
        }
    }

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

    /* ------------------------------------------------ main looper / system context */
    private static boolean g_looperMine = false;

    private static void ensureMainLooper() {
        if (g_looperMine) return;                 /* idempotent: never call prepareMainLooper twice */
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

    /* r20: overlay layer votes for the display refresh rate (ARR / DisplayModeDirector APP_REQUEST).
     * Douyin restricts itself to 60 Hz (Surface.setFrameRate(60)); SF merges every visible layer's vote.
     * --overlay-fps <hz> (default 120, 0 = do not vote). Surface.FRAME_RATE_COMPATIBILITY_DEFAULT = 0,
     * FRAME_RATE_CHANGE_ONLY_IF_SEAMLESS = 0 / FRAME_RATE_CHANGE_ALWAYS = 1. */
    private static int sOverlayFps = 120;
    /* r21: --overlay-fps-compat 0|1 : Surface.FRAME_RATE_COMPATIBILITY_DEFAULT=0 / FIXED_SOURCE=1.
     * r20 device test: compat=Default (0) with 120 was accepted by SF (our layer showed
     * requestedFrameRate {120 Hz Default}) but the display policy still clamped
     * appRequestRanges.render=[0,60] because Douyin's video layer requests 60 with ExactOrMultiple.
     * r21 tries FIXED_SOURCE first (different priority in the policy merge) and can be switched back. */
    private static int sOverlayFpsCompat = 1;
    private static boolean sOverlayFpsDone = false;

    private static int tryTxnFrameRate(Class<?> sc, Object txn, Object sctl, float fps, int compat, int strategy) {
        try {
            Method m = txn.getClass().getDeclaredMethod("setFrameRate", sc, float.class, int.class, int.class);
            m.setAccessible(true);
            m.invoke(txn, sctl, Float.valueOf(fps), Integer.valueOf(compat), Integer.valueOf(strategy));
            log("overlay setFrameRate " + (int) fps + " ok (Transaction compat=" + compat + " strategy=" + strategy + ")");
            sOverlayFpsDone = true;
            return 1;
        } catch (Throwable t) {
            log("overlay setFrameRate(Transaction compat=" + compat + " strategy=" + strategy + "): " + chain(t));
            return 0;
        }
    }

    private static void applyOverlayFrameRate(Class<?> sc, Object surf, Object txn, Object sctl) {
        if (sOverlayFps <= 0) { log("overlay frame rate vote disabled (--overlay-fps 0)"); return; }
        float fps = (float) sOverlayFps;
        int c0 = (sOverlayFpsCompat != 0) ? 1 : 0;   /* requested compat first */
        int c1 = 1 - c0;                              /* then the other one (r20 used 0 = Default) */
        /* 1st choice: Transaction.setFrameRate(SurfaceControl, float, int compatibility, int strategy)
         * strategy 0 = FRAME_RATE_CHANGE_ONLY_IF_SEAMLESS, 1 = FRAME_RATE_CHANGE_ALWAYS.
         * order: (c0,0) -> (c0,1) -> (c1,0) -> (c1,1) */
        if (tryTxnFrameRate(sc, txn, sctl, fps, c0, 0) != 0) return;
        if (tryTxnFrameRate(sc, txn, sctl, fps, c0, 1) != 0) return;
        if (tryTxnFrameRate(sc, txn, sctl, fps, c1, 0) != 0) return;
        if (tryTxnFrameRate(sc, txn, sctl, fps, c1, 1) != 0) return;
        /* 2nd choice: public Surface.setFrameRate(float, int, int) (API 30+) on our own Surface */
        try {
            if (surf instanceof Surface) {
                Method sm = Surface.class.getMethod("setFrameRate", float.class, int.class, int.class);
                sm.invoke(surf, Float.valueOf(fps), Integer.valueOf(sOverlayFpsCompat), Integer.valueOf(1));
                log("overlay setFrameRate " + (int) fps + " ok (Surface.setFrameRate compat=" + sOverlayFpsCompat + " strategy=1)");
                sOverlayFpsDone = true;
                return;
            }
        } catch (Throwable t) { log("overlay setFrameRate(Surface 3-arg): " + chain(t)); }
        try {   /* last resort: the 2-arg overload (API 24+) */
            if (surf instanceof Surface) {
                Method sm = Surface.class.getMethod("setFrameRate", float.class, int.class);
                sm.invoke(surf, Float.valueOf(fps), Integer.valueOf(sOverlayFpsCompat));
                log("overlay setFrameRate " + (int) fps + " ok (Surface.setFrameRate 2-arg compat=" + sOverlayFpsCompat + ")");
                sOverlayFpsDone = true;
                return;
            }
        } catch (Throwable t) { log("overlay setFrameRate(Surface 2-arg): " + chain(t)); }
        log("overlay setFrameRate " + (int) fps + " NOT applied (no usable API) -> display stays on the app's vote");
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
            /* round 9: SF showed bounds {0,0,2656,1220} (transposed) with Transaction.setBufferSize/setGeometry;
             * rely only on Builder.setBufferSize(w,h) + Transaction.setPosition(0,0) now. */
            /* round 15 (user report: overlay blocks all touch). The overlay sits at layer 0x40000000
             * (top). With no InputWindowInfo it was created with inputConfig=NO_INPUT_CHANNEL and an
             * empty touchableRegion, which still swallows touches aimed at the app below
             * (dumpsys input: name=[BBQ] cfss-rt-overlay..., inputConfig=NO_INPUT_CHANNEL).
             * A normal non-blocking floating window shows NOT_FOCUSABLE|NOT_TOUCHABLE|TRUSTED_OVERLAY.
             * Builder has no setInputConfig/setTouchableRegion on A17, so go through
             * Transaction.setInputWindowInfo(SurfaceControl, InputWindowHandle). */
            if (!setOverlayInputInfo(sc, txn, sctl, name, w, h))
                log("overlay inputInfo NOT applied -> touches may still be blocked by the overlay");
            /* r20: 120Hz vote has to be part of the same transaction that creates/shows the layer */
            applyOverlayFrameRate(sc, surf, txn, sctl);
            txn.getClass().getDeclaredMethod("apply").invoke(txn);
            log("overlay Transaction show/setLayer(0x40000000)/setPosition/apply ok");
        } catch (Throwable t) { log("overlay Transaction: " + chain(t)); }
        return new Object[]{sctl, surf, txn};
    }

    /* android.os.InputConfig: NO_INPUT_CHANNEL=1, NOT_VISIBLE=2, NOT_FOCUSABLE=4, NOT_TOUCHABLE=8 */
    private static final int INPUT_NOT_FOCUSABLE = 4;
    private static final int INPUT_NOT_TOUCHABLE = 8;
    /* r17: InputConfig.TRUSTED_OVERLAY = 16 -- SF only forwards inputConfig to InputDispatcher for trusted overlays */
    private static final int INPUT_TRUSTED_OVERLAY = 16;
    /* r17: --overlay-trusted auto|input|trusted|both (default both) */
    private static String sOverlayTrusted = "both";

    private static boolean setField(Class<?> c, Object obj, String name, Object v) {
        try {
            Field f = c.getDeclaredField(name); f.setAccessible(true); f.set(obj, v); return true;
        } catch (Throwable t) { log("  setInputWindowInfo." + name + ": " + chain(t)); return false; }
    }

    private static boolean setIntField(Class<?> c, Object obj, String name, int v) {
        try {
            Field f = c.getDeclaredField(name); f.setAccessible(true); f.setInt(obj, v); return true;
        } catch (Throwable t) { log("  setInputWindowInfo." + name + ": " + chain(t)); return false; }
    }

    /** Make the overlay transparent to input: NOT_TOUCHABLE|NOT_FOCUSABLE + empty touchable region. */
    private static boolean setOverlayInputInfo(Class<?> sc, Object txn, Object sctl, String name, int w, int h) {
        try {
            Class<?> iwhC = Class.forName("android.view.InputWindowHandle");
            Class<?> iahC = Class.forName("android.view.InputApplicationHandle");
            /* round 16 (device r15 log): NoSuchMethodException: InputApplicationHandle.<init> []
             * -- on A17 InputApplicationHandle has ONLY (IBinder, String, long) (dexdump);
             * the no-arg ctor does not exist.  Try no-arg first anyway (other builds), then the
             * 3-arg one with a null token. */
            Object iah = null;
            try {
                Constructor<?> c = iahC.getDeclaredConstructor();
                c.setAccessible(true);
                iah = c.newInstance();
                log("overlay InputApplicationHandle: no-arg ctor ok");
            } catch (Throwable t0) {
                try {
                    Constructor<?> c = iahC.getDeclaredConstructor(android.os.IBinder.class, String.class, long.class);
                    c.setAccessible(true);
                    iah = c.newInstance(null, "cfss-rt-ia", Long.valueOf(2000L));
                    log("overlay InputApplicationHandle: (IBinder,String,long) ctor ok");
                } catch (Throwable t1) {
                    log("overlay InputApplicationHandle: no ctor worked: " + chain(t0) + " / " + chain(t1));
                    iah = null;
                }
            }
            Constructor<?> iwhCtor = iwhC.getDeclaredConstructor(iahC, int.class);
            iwhCtor.setAccessible(true);
            Object iwh;
            try { iwh = iwhCtor.newInstance(iah, Integer.valueOf(0)); }
            catch (Throwable tn) {
                log("overlay InputWindowHandle(iah,null) failed, retry with null handle: " + chain(tn));
                iwh = iwhCtor.newInstance(null, Integer.valueOf(0));
            }

            boolean okName = setField(iwhC, iwh, "name", name);
            boolean okCfg = setIntField(iwhC, iwh, "inputConfig",
                    INPUT_NOT_TOUCHABLE | INPUT_NOT_FOCUSABLE | INPUT_TRUSTED_OVERLAY);   /* = 28 */
            setField(iwhC, iwh, "touchableRegion", new android.graphics.Region());
            setField(iwhC, iwh, "frame", new Rect(0, 0, w, h));
            setIntField(iwhC, iwh, "displayId", 0);
            if (!okName || !okCfg) log("overlay InputWindowInfo: name/inputConfig not both applied");

            /* r17 fallback B: also fill the Java WindowManager.LayoutParams semantics + owner/token */
            try { setIntField(iwhC, iwh, "layoutParamsType", 2038); } catch (Throwable tt) { log("  iwh.layoutParamsType: " + chain(tt)); }
            try { setIntField(iwhC, iwh, "layoutParamsFlags", 16 | 8); } catch (Throwable tt) { log("  iwh.layoutParamsFlags: " + chain(tt)); }
            try {
                int pid = android.os.Process.myPid(), uid = android.os.Process.myUid();
                setIntField(iwhC, iwh, "ownerPid", pid);
                setIntField(iwhC, iwh, "ownerUid", uid);
                setField(iwhC, iwh, "packageName", "android");
                setField(iwhC, iwh, "token", new android.os.Binder());
                log("overlay iwh fallback fields set (layoutParamsType=2038 flags=24 pid=" + pid + " uid=" + uid + " token=Binder)");
            } catch (Throwable tt) { log("overlay iwh fallback fields: " + chain(tt)); }

            boolean doInput = !sOverlayTrusted.equals("trusted");
            boolean doTrusted = !sOverlayTrusted.equals("input");
            if (doInput) {
                Method m = txn.getClass().getDeclaredMethod("setInputWindowInfo", sc, iwhC);
                m.setAccessible(true);
                m.invoke(txn, sctl, iwh);
                log("overlay InputWindowInfo set (NOT_TOUCHABLE|NOT_FOCUSABLE|TRUSTED_OVERLAY, empty touchableRegion)"
                        + " name=" + name + " frame=" + w + "x" + h);
            }
            if (doTrusted) {
                try {   /* r17: SF-side trusted overlay (A17 Transaction has two overloads) */
                    Method tm = txn.getClass().getDeclaredMethod("setTrustedOverlay", sc, boolean.class);
                    tm.setAccessible(true);
                    tm.invoke(txn, sctl, Boolean.TRUE);
                    log("overlay setTrustedOverlay(true) ok");
                } catch (Throwable tt) {
                    log("overlay setTrustedOverlay(bool): " + chain(tt));
                    try {
                        Method tm2 = txn.getClass().getDeclaredMethod("setTrustedOverlay", sc, int.class);
                        tm2.setAccessible(true);
                        tm2.invoke(txn, sctl, Integer.valueOf(2));   /* TrustedOverlay::TRUSTED */
                        log("overlay setTrustedOverlay(int 2) ok");
                    } catch (Throwable tt2) { log("overlay setTrustedOverlay(int): " + chain(tt2)); }
                }
            }
            return true;
        } catch (Throwable t) {
            log("overlay InputWindowInfo: " + chain(t));
            return false;
        }
    }

    private static void teardownOverlay(Object[] ov) {        if (ov == null) return;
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

    /* r20: re-assert the vote after the layer is live (some ROMs drop pre-apply frame-rate votes) */
    private static void reassertOverlayFrameRate(Object[] ov) {
        if (ov == null || sOverlayFps <= 0) return;
        try {
            Class<?> sc = Class.forName("android.view.SurfaceControl");
            Object txn = Class.forName("android.view.SurfaceControl$Transaction").getDeclaredConstructor().newInstance();
            applyOverlayFrameRate(sc, ov[1], txn, ov[0]);
            txn.getClass().getDeclaredMethod("apply").invoke(txn);
        } catch (Throwable t) { log("reassertOverlayFrameRate: " + chain(t)); }
    }

    /* ------------------------------------------------ HUD masks (same convention as cfss_gpu) */
    private static void addHud(float[] rects, int[] n, float x0, float y0, float x1, float y1, int W, int H) {
        if (n[0] >= 16) return;
        if (Math.abs(x0) > 1.5f || Math.abs(x1) > 1.5f) { x0 /= W; x1 /= W; }
        if (Math.abs(y0) > 1.5f || Math.abs(y1) > 1.5f) { y0 /= H; y1 /= H; }
        float lo_x = Math.max(0f, Math.min(1f, Math.min(x0, x1))), hi_x = Math.max(0f, Math.min(1f, Math.max(x0, x1)));
        float lo_y = Math.max(0f, Math.min(1f, Math.min(y0, y1))), hi_y = Math.max(0f, Math.min(1f, Math.max(y0, y1)));
        int i = n[0] * 4;
        rects[i] = lo_x; rects[i + 1] = lo_y; rects[i + 2] = hi_x; rects[i + 3] = hi_y;
        n[0]++;
    }

    private static String readText(String path) {
        try {
            java.io.ByteArrayOutputStream bo = new java.io.ByteArrayOutputStream();
            java.io.FileInputStream in = new java.io.FileInputStream(path);
            byte[] b = new byte[8192]; int r;
            while ((r = in.read(b)) > 0) bo.write(b, 0, r);
            in.close();
            return new String(bo.toByteArray(), "UTF-8");
        } catch (Throwable t) { log("readText " + path + ": " + chain(t)); return null; }
    }

    /* Supported schemas:
     *   1) module hud_masks.json : {"regions":[{"name":..,"x1":0.0,"y1":0.0,"x2":1.0,"y2":0.14,"enabled":true}, ...]}
     *      (x1,y1 = top-left, x2,y2 = bottom-right, normalised, y=0 top; "enabled":false -> skipped)
     *   2) {"masks":[[x0,y0,x1,y1],...]}  or  [{"x0":..,"y0":..,"x1":..,"y1":..},...]  ; >1.5 => pixels */
    private static int loadHudJson(String path, float[] rects, int[] n, int W, int H) {
        String buf = readText(path);
        if (buf == null) return 0;
        int start = n[0], found = 0;
        int p = 0;
        /* --- schema 1: regions objects with x1/y1/x2/y2 --- */
        while ((p = buf.indexOf("\"x1\"", p)) >= 0 && n[0] < 16) {
            int ob = buf.lastIndexOf('{', p), cb = buf.indexOf('}', p);
            if (ob < 0 || cb < 0) { p += 4; continue; }
            String obj = buf.substring(ob, cb + 1);
            float x1 = numAfter(buf, p, "\"x1\"", 64), y1 = numAfter(buf, p, "\"y1\"", 160);
            float x2 = numAfter(buf, p, "\"x2\"", 256), y2 = numAfter(buf, p, "\"y2\"", 352);
            boolean enabled = true;
            int pe = obj.indexOf("\"enabled\"");
            if (pe >= 0) {
                int pc = obj.indexOf(':', pe);
                if (pc >= 0 && obj.substring(pc + 1).trim().startsWith("false")) enabled = false;
            }
            if (!Float.isNaN(x1) && !Float.isNaN(y1) && !Float.isNaN(x2) && !Float.isNaN(y2)) {
                if (enabled) { addHud(rects, n, x1, y1, x2, y2, W, H); found++; }
                else log("hud region skipped (enabled=false) at " + p);
            }
            p = cb;
        }
        /* --- schema 2a: objects with x0/y0/x1/y1 --- */
        p = 0;
        while (found == 0 && (p = buf.indexOf("\"x0\"", p)) >= 0 && n[0] < 16) {
            float x0 = numAfter(buf, p, "\"x0\"", 64), y0 = numAfter(buf, p, "\"y0\"", 256);
            float xx1 = numAfter(buf, p, "\"x1\"", 512), yy1 = numAfter(buf, p, "\"y1\"", 768);
            if (!Float.isNaN(x0) && !Float.isNaN(y0) && !Float.isNaN(xx1) && !Float.isNaN(yy1)) { addHud(rects, n, x0, y0, xx1, yy1, W, H); found++; }
            p += 4;
        }
        /* --- schema 2b: raw arrays [x0,y0,x1,y1] --- */
        if (found == 0) {
            p = 0;
            while ((p = buf.indexOf('[', p)) >= 0 && n[0] < 16) {
                int q = buf.indexOf(']', p);
                if (q < 0) break;
                String[] parts = buf.substring(p + 1, q).trim().split(",");
                if (parts.length == 4) {
                    try {
                        addHud(rects, n, Float.parseFloat(parts[0].trim()), Float.parseFloat(parts[1].trim()),
                                Float.parseFloat(parts[2].trim()), Float.parseFloat(parts[3].trim()), W, H);
                        found++; p = q + 1; continue;
                    } catch (Throwable ignored) {}
                }
                p++;
            }
        }
        log("hud masks from " + path + ": " + (n[0] - start) + " rect(s)");
        return n[0] - start;
    }

    private static float numAfter(String buf, int p, String key, int maxscan) {
        int k = buf.indexOf(key, p);
        if (k < 0 || k - p > maxscan) return Float.NaN;
        int c = buf.indexOf(':', k + key.length());
        if (c < 0) return Float.NaN;
        int i = c + 1;
        while (i < buf.length() && (buf.charAt(i) == ' ' || buf.charAt(i) == '\t' || buf.charAt(i) == '\n')) i++;
        int j = i;
        while (j < buf.length() && "-+0123456789.eE".indexOf(buf.charAt(j)) >= 0) j++;
        try { return Float.parseFloat(buf.substring(i, j)); } catch (Throwable t) { return Float.NaN; }
    }

    private static void parseHudInline(String s, float[] rects, int[] n, int W, int H) {
        for (String tok : s.split(";")) {
            String[] p = tok.split(",");
            if (p.length != 4) continue;
            try {
                addHud(rects, n, Float.parseFloat(p[0].trim()), Float.parseFloat(p[1].trim()),
                        Float.parseFloat(p[2].trim()), Float.parseFloat(p[3].trim()), W, H);
            } catch (Throwable ignored) {}
        }
        log("hud inline: " + n[0] + " rect(s)");
    }

    private static String findNpuSock() {
        try {
            String env = System.getenv("CFSS_NPU_SOCK");
            if (env != null && new java.io.File(env).exists()) return env;
            String[] bases = { "/data/local/tmp/cfss_qnn_state", "/data/local/tmp/cfss", "/data/local/tmp" };
            for (String b : bases) {
                java.io.File d = new java.io.File(b);
                if (!d.isDirectory()) continue;
                java.io.File[] subs = d.listFiles();
                if (subs == null) continue;
                for (java.io.File sub : subs) {
                    if (sub.isFile() && sub.getName().startsWith("qnn_runner_") && sub.getName().endsWith(".sock")) return sub.getAbsolutePath();
                    if (sub.isDirectory()) {
                        java.io.File[] fs = sub.listFiles();
                        if (fs == null) continue;
                        for (java.io.File f : fs) if (f.getName().startsWith("qnn_runner_") && f.getName().endsWith(".sock")) return f.getAbsolutePath();
                    }
                }
            }
        } catch (Throwable t) { log("findNpuSock: " + chain(t)); }
        return null;
    }

    /* ------------------------------------------------ JNI */
    private static native int nativeInit(Object overlaySurface, int w, int h, int mode, int flip,
                                         String dumpPath, int dumpFrame, int importMode, int presentMode,
                                         int srMode, int srQuality, float srSharp, float srRingLo, float srRingHi,
                                         float srDown, int swapInterval,
                                         int tsrMode, float tsrTau, float tsrAmax, float tsrDetail,
                                         float[] hudRects, int hudN, int aaMode, float aaEdge,
                                         int fgMode, float fgMaxFlow);
    private static native int nativeNpuInit(String sockPath, String shmDir);
    private static native int nativeAttach();
    private static native double nativeGetTsrMs();
    private static native double nativeGetFlowMs();
    private static native int nativeGetTsrBreakdown(double[] out);   /* r16: [grab, flow_ipc, flow_up, tsr_gpu, copy] ms */
    private static native int nativeSetTsrMode(int mode);            /* r16: runtime on/off (auto-off guard) */
    private static native int nativeGetFlowStats(int[] out);
    private static native long nativeFrame(Object hardwareBuffer, long ptsNs, int idx);
    private static native int nativeGetFailCounts(int[] out);
    private static native double nativeGetSrMs();
    private static native long nativeGetSrCalls();
    private static native double nativeGetAaMs();   /* r17: SMAA pass avg ms */
    private static native double nativeGetFgMs();   /* r18: frame generation avg ms */
    private static native long nativeGetFgCalls();  /* r18: frame generation call count */
    private static native long nativeGetFgPresent(); /* r19: mid frames actually presented */
    private static native int nativeSetFgMode(int mode);  /* r19: runtime on/off (auto-off guard) */
    private static native void nativeClose();

    /* ------------------------------------------------ run state shared with the finisher thread */
    private static final long[] sLat = new long[200000];
    private static final long[] sAge = new long[200000];
    private static int sNFrames = 0;
    private static long sTStart = 0;
    private static String sStatsFile = null;
    private static ImageReader sReader = null;
    private static VirtualDisplay sVd = null;
    private static Object[] sOverlay = null;
    private static final Object sLock = new Object();

    private static double pct(long[] a, int n, double p) {
        if (n <= 0) return 0;
        long[] c = Arrays.copyOf(a, Math.min(n, a.length));
        Arrays.sort(c);
        int i = (int) Math.min(c.length - 1, Math.max(0, Math.round(p * (c.length - 1))));
        return c[i];
    }

    private static double avg(long[] a, int n) {
        if (n <= 0) return 0;
        double s = 0; int m = Math.min(n, a.length);
        for (int i = 0; i < m; i++) s += a[i];
        return s / m;
    }

    private static void printStats(String tag) {
        int n; synchronized (sLock) { n = sNFrames; }
        double el = (SystemClock.uptimeMillis() - sTStart) / 1000.0;
        if (el <= 0) el = 1e-3;
        double srMs = 0; long srCalls = 0; double tsrMs = 0, flowMs = 0;
        try { srMs = nativeGetSrMs(); srCalls = nativeGetSrCalls(); tsrMs = nativeGetTsrMs(); flowMs = nativeGetFlowMs(); } catch (Throwable ignored) {}
        statsLine(String.format("%s: frames=%d elapsed=%.1fs fps=%.1f draw_avg=%.2fms p50=%.2fms p95=%.2fms p99=%.2fms age_p50=%.2fms age_p95=%.2fms sr_pass_avg=%.2fms sr_calls=%d",
                tag, n, el, n / el, avg(sLat, n) / 1000.0, pct(sLat, n, 0.5) / 1000.0, pct(sLat, n, 0.95) / 1000.0,
                pct(sLat, n, 0.99) / 1000.0, pct(sAge, n, 0.5) / 1000.0, pct(sAge, n, 0.95) / 1000.0, srMs, srCalls)
                + String.format(" aa_pass_avg=%.2fms", aaMs())
                + String.format(" tsr_pass_avg=%.2fms flow_avg=%.2fms", tsrMs, flowMs)
                + String.format(" fg_pass_avg=%.2fms fg_calls=%d fg_present=%d", fgMs(), fgCalls(), fgPresent())
                + tsrBreakdown());
    }

    private static double aaMs() {
        try { return nativeGetAaMs(); } catch (Throwable t) { return 0.0; }
    }

    private static double fgMs() {
        try { return nativeGetFgMs(); } catch (Throwable t) { return 0.0; }
    }

    private static long fgCalls() {
        try { return nativeGetFgCalls(); } catch (Throwable t) { return 0L; }
    }

    private static long fgPresent() {
        try { return nativeGetFgPresent(); } catch (Throwable t) { return 0L; }
    }

    /* round 16: CFTSR timing split -- grab(blit+readPixels) / flow socket rt / glTexSubImage2D / warp+fuse / copy */
    private static String tsrBreakdown() {
        try {
            double[] tb = new double[5];
            nativeGetTsrBreakdown(tb);
            return String.format(" tsr_grab_avg=%.2fms flow_ipc_avg=%.2fms flow_up_avg=%.2fms tsr_gpu_avg=%.2fms copy_avg=%.2fms",
                    tb[0], tb[1], tb[2], tb[3], tb[4]);
        } catch (Throwable t) { return ""; }
    }

    private static void finishAndExit(int waitMs) {
        int n; synchronized (sLock) { n = sNFrames; }
        printStats("summary");
        int[] fc = new int[9];
        try { nativeGetFailCounts(fc); } catch (Throwable t) { log("nativeGetFailCounts: " + chain(t)); }
        statsLine("native failures: hb=" + fc[0] + " clientbuf=" + fc[1] + " eglImage=" + fc[2] + " tex=" + fc[3]
                + " swap=" + fc[4] + " lock=" + fc[5] + " lockpost=" + fc[6]
                + " importSwitched=" + fc[7] + " swapSwitched=" + fc[8]);
        try { nativeClose(); } catch (Throwable t) { log("nativeClose: " + chain(t)); }
        try { if (sVd != null) sVd.release(); } catch (Throwable t) { log("vd.release: " + chain(t)); }
        try { if (sReader != null) sReader.close(); } catch (Throwable t) { log("reader.close: " + chain(t)); }
        teardownOverlay(sOverlay);
        log("done, frames=" + n + " -> exit " + (n > 0 ? 0 : 2));
        System.exit(n > 0 ? 0 : 2);
    }

    public static void main(String[] args) throws Exception {
        String lib = System.getenv("CFSS_RT_LIB");
        String outDir = "/data/local/tmp/rt_out";
        String overlay = "layer";
        String impArg = "auto", presArg = "auto";
        double seconds = 10.0;
        int maxFrames = 0, w = 0, h = 0, vflip = 1, dumpFrame = -1, statsEvery = 60;  /* round 10: vflip default 1 */
        String srArg = "off", srQual = "low", hudJson = null, hudInline = null;
        float srSharp = 1.0f, srLo = 1.35f, srHi = 2.35f, srDown = -1f;
        int swapInterval = 0;  /* round 13: don't block on vsync (was default 1 on window surfaces) */
        String tsrArg = "off", npuSock = null, shmDir = "/data/local/tmp/cfss_shm";  /* round 16: default off (fps 60 -> 19 with it on) */
        String aaArg = "off", aaQual = "low";   /* round 17: SMAA 1x post AA (off|smaa), low=1-pass, high=2-pass */
        float aaEdge = 0.10f;
        String fgArg = "off";                   /* round 18: frame generation (mid-frame synthesis) */
        float fgMaxFlow = 64.0f;
        double fgOffIfSlow = 30.0;              /* round 19: auto-off fg when measured fps < this for 2 s (0 = never) */
        float tsrTau = 0.030f, tsrAmax = 0.5f, tsrDetail = 0.5f;
        double tsrMinFps = 45.0;   /* round 16: auto-off CFTSR when measured fps < this (0 = never) */
        for (int i = 0; i < args.length; i++) {
            if (args[i].equals("--lib") && i + 1 < args.length) lib = args[++i];
            else if (args[i].equals("--out") && i + 1 < args.length) outDir = args[++i];
            else if (args[i].equals("--seconds") && i + 1 < args.length) seconds = Double.parseDouble(args[++i]);
            else if (args[i].equals("--frames") && i + 1 < args.length) maxFrames = Integer.parseInt(args[++i]);
            else if (args[i].equals("--overlay") && i + 1 < args.length) overlay = args[++i];
            else if (args[i].equals("--vflip") && i + 1 < args.length) vflip = Integer.parseInt(args[++i]);
            else if (args[i].equals("--dump-frame") && i + 1 < args.length) dumpFrame = Integer.parseInt(args[++i]);
            else if (args[i].equals("--stats-every") && i + 1 < args.length) statsEvery = Integer.parseInt(args[++i]);
            else if (args[i].equals("--stats-file") && i + 1 < args.length) sStatsFile = args[++i];
            else if (args[i].equals("--import") && i + 1 < args.length) impArg = args[++i];
            else if (args[i].equals("--present") && i + 1 < args.length) presArg = args[++i];
            else if (args[i].equals("--w") && i + 1 < args.length) w = Integer.parseInt(args[++i]);
            else if (args[i].equals("--h") && i + 1 < args.length) h = Integer.parseInt(args[++i]);
            else if (args[i].equals("--sr") && i + 1 < args.length) srArg = args[++i];
            else if (args[i].equals("--sr-quality") && i + 1 < args.length) srQual = args[++i];
            else if (args[i].equals("--sr-down") && i + 1 < args.length) srDown = Float.parseFloat(args[++i]);
            else if (args[i].equals("--swap-interval") && i + 1 < args.length) swapInterval = Integer.parseInt(args[++i]);
            else if (args[i].equals("--sr-tsr") && i + 1 < args.length) tsrArg = args[++i];
            else if (args[i].equals("--npu-sock") && i + 1 < args.length) npuSock = args[++i];
            else if (args[i].equals("--shm-dir") && i + 1 < args.length) shmDir = args[++i];
            else if (args[i].equals("--tsr-tau") && i + 1 < args.length) tsrTau = Float.parseFloat(args[++i]);
            else if (args[i].equals("--tsr-alpha-max") && i + 1 < args.length) tsrAmax = Float.parseFloat(args[++i]);
            else if (args[i].equals("--tsr-detail") && i + 1 < args.length) tsrDetail = Float.parseFloat(args[++i]);
            else if (args[i].equals("--tsr-min-fps") && i + 1 < args.length) tsrMinFps = Double.parseDouble(args[++i]);
            else if (args[i].equals("--sr-sharp") && i + 1 < args.length) srSharp = Float.parseFloat(args[++i]);
            else if (args[i].equals("--sr-ring-lo") && i + 1 < args.length) srLo = Float.parseFloat(args[++i]);
            else if (args[i].equals("--sr-ring-hi") && i + 1 < args.length) srHi = Float.parseFloat(args[++i]);
            else if (args[i].equals("--overlay-trusted") && i + 1 < args.length) sOverlayTrusted = args[++i];
            else if (args[i].equals("--overlay-fps") && i + 1 < args.length) sOverlayFps = Integer.parseInt(args[++i]);
            else if (args[i].equals("--overlay-fps-compat") && i + 1 < args.length) sOverlayFpsCompat = Integer.parseInt(args[++i]);
            else if (args[i].equals("--aa") && i + 1 < args.length) aaArg = args[++i];
            else if (args[i].equals("--aa-quality") && i + 1 < args.length) aaQual = args[++i];
            else if (args[i].equals("--aa-edge") && i + 1 < args.length) aaEdge = Float.parseFloat(args[++i]);
            else if (args[i].equals("--fg") && i + 1 < args.length) fgArg = args[++i];
            else if (args[i].equals("--fg-maxflow") && i + 1 < args.length) fgMaxFlow = Float.parseFloat(args[++i]);
            else if (args[i].equals("--fg-off-if-slow") && i + 1 < args.length) fgOffIfSlow = Double.parseDouble(args[++i]);
            else if (args[i].equals("--hud-masks") && i + 1 < args.length) hudJson = args[++i];
            else if (args[i].equals("--hud") && i + 1 < args.length) hudInline = args[++i];
        }
        if (srDown <= 0f) {
            /* default: follow the game plugin baseline downscale (env CFSS_BASELINE_DOWNSCALE, else 0.80) */
            float d = 0.80f;
            try { String e = System.getenv("CFSS_BASELINE_DOWNSCALE"); if (e != null && e.trim().length() > 0) d = Float.parseFloat(e.trim()); } catch (Throwable ignored) {}
            srDown = d;
        }
        if (sStatsFile == null) {
            /* default: <module>/data/log/cfss_rt_stats.txt when the module log dir exists */
            try {
                java.io.File libDir = new java.io.File(lib).getAbsoluteFile().getParentFile();
                java.io.File logDir = new java.io.File(new java.io.File(libDir.getParentFile().getParentFile(), "data"), "log");
                if (logDir.isDirectory()) sStatsFile = new java.io.File(logDir, "cfss_rt_stats.txt").getAbsolutePath();
            } catch (Throwable ignored) {}
        }
        if (lib == null) { log("--lib <path to libcfss_rt.so> is required"); System.exit(2); }
        int impMode = impArg.equals("egl") ? 1 : (impArg.equals("cpu") ? 2 : 0);
        int presMode = presArg.equals("swap") ? 1 : (presArg.equals("lock") ? 2 : 0);
        System.load(lib);
        log("loaded " + lib + " sdk=" + android.os.Build.VERSION.SDK_INT + " release=" + android.os.Build.VERSION.RELEASE);
        log("vflip default = 1 (round 10; ExternalOES v direction on this device)");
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
        int srMode = srArg.equals("lite") ? 1 : 0;
        int tsrMode = (tsrArg.equals("on") || tsrArg.equals("1")) ? 1 : 0;
        if (npuSock == null) npuSock = findNpuSock();
        int srQuality = srQual.equals("high") ? 1 : 0;
        float[] hudRects = new float[64]; int[] hudN = new int[]{0};
        if (hudJson != null) loadHudJson(hudJson, hudRects, hudN, w, h);
        if (hudInline != null) parseHudInline(hudInline, hudRects, hudN, w, h);
        int aaMode = aaArg.equals("smaa") ? (aaQual.equals("high") ? 2 : 1) : 0;
        int fgMode = (fgArg.equals("on") || fgArg.equals("1")) ? 1 : 0;
        log(String.format("aa=%s/%s edge=%.2f overlay_trusted=%s overlay_fps=%d compat=%d", aaArg, aaQual, aaEdge, sOverlayTrusted, sOverlayFps, sOverlayFpsCompat));
        log(String.format("fg=%s maxflow=%.1f off_if_slow=%.0f", fgArg, fgMaxFlow, fgOffIfSlow));
        log("target " + w + "x" + h + " dpi=" + dpi + " overlay=" + overlay + " vflip=" + vflip
                + " import=" + impArg + " present=" + presArg + " sr=" + srArg + "/" + srQual
                + String.format(" sr_down=%.3f sr_sharp=%.2f swap_interval=%d", srDown, srSharp, swapInterval)
                + String.format(" tsr=%s tau=%.3f aMax=%.2f detail=%.2f tsr_min_fps=%.0f npu_sock=%s", tsrArg, tsrTau, tsrAmax, tsrDetail, tsrMinFps, npuSock) + " hud=" + hudN[0]
                + " seconds=" + seconds + " maxFrames=" + maxFrames + " statsFile=" + (sStatsFile == null ? "(none)" : sStatsFile));

        sReader = ImageReader.newInstance(w, h, PixelFormat.RGBA_8888, 3);
        try {
            if (ctx instanceof Context) {
                DisplayManager dm = (DisplayManager) ((Context) ctx).getSystemService(Context.DISPLAY_SERVICE);
                sVd = dm.createVirtualDisplay("cfss-rt-vd", w, h, dpi, sReader.getSurface(), 16 /* AUTO_MIRROR */);
            }
            if (sVd == null) { log("DisplayManager.createVirtualDisplay -> null"); System.exit(2); }
            log("VirtualDisplay id=" + sVd.getDisplay().getDisplayId() + " (AUTO_MIRROR)");
        } catch (Throwable t) { log("createVirtualDisplay failed: " + chain(t)); System.exit(2); }

        Surface ovSurf = null;
        if (overlay.equals("layer")) {
            try { sOverlay = buildOverlay("cfss-rt-overlay", w, h); } catch (Throwable t) { log("buildOverlay failed: " + chain(t)); }
            if (sOverlay != null) ovSurf = (Surface) sOverlay[1];
            if (ovSurf == null) log("overlay unavailable -> running offscreen (no visible output)");
        }
        String dumpPath = (dumpFrame >= 0) ? (outDir + "/rt_dump.ppm") : null;
        if (tsrMode != 0 || fgMode != 0) {
            try {
                int nr = nativeNpuInit(npuSock == null ? "" : npuSock, shmDir);
                log("npu flow init rc=" + nr + " sock=" + npuSock + " shmDir=" + shmDir);
                if (nr != 0) log(fgMode != 0
                        ? "npu flow unavailable -> fg degrades safely (no mid frame presented)"
                        : "npu flow unavailable -> TSR runs with zero flow (no temporal warp)");
            } catch (Throwable t) { log("nativeNpuInit: " + chain(t)); }
        }
        int rc = nativeInit(ovSurf, w, h, 0, vflip, dumpPath, dumpFrame, impMode, presMode,
                srMode, srQuality, srSharp, srLo, srHi, srDown, swapInterval,
                tsrMode, tsrTau, tsrAmax, tsrDetail, hudRects, hudN[0], aaMode, aaEdge, fgMode, fgMaxFlow);
        if (rc != 0) { log("nativeInit failed rc=" + rc); System.exit(2); }
        reassertOverlayFrameRate(sOverlay);   /* r20: vote again once the layer is live */

        final ImageReader fReader = sReader;
        final int fMaxFrames = maxFrames, fStatsEvery = statsEvery;
        final double fSeconds = seconds;
        final boolean fTsrGuard = (tsrMode != 0) && tsrMinFps > 0;
        final double fTsrMinFps = tsrMinFps;
        final boolean fFgGuard = (fgMode != 0) && fgOffIfSlow > 0;
        final double fFgMinFps = fgOffIfSlow;
        sTStart = SystemClock.uptimeMillis();
        Thread worker = new Thread(new Runnable() {
            public void run() {
                /* EGL context is thread-local: bind it on THIS worker thread before any frame */
                int ar = -99;
                try { ar = nativeAttach(); } catch (Throwable t) { log("nativeAttach: " + chain(t)); }
                log("worker thread: nativeAttach rc=" + ar + " (0=attached now, 1=already had context)");
                if (ar < 0) { log("worker: no EGL context on worker thread -> cannot render"); return; }
                long deadline = sTStart + (long) (fSeconds * 1000.0);
                /* round 16: CFTSR auto-off guard -- if fps stays below fTsrMinFps for 2 s, switch TSR off */
                boolean tsrLive = fTsrGuard;
                boolean fgLive = fFgGuard;
                long gWinMs = SystemClock.uptimeMillis(); int gWinFrames = 0; int gLowStreak = 0;
                long fWinMs = gWinMs; int fWinFrames = 0; int fLowStreak = 0;
                while (SystemClock.uptimeMillis() < deadline) {
                    int done; synchronized (sLock) { done = sNFrames; }
                    if (fMaxFrames > 0 && done >= fMaxFrames) break;
                    Image img = null;
                    try { img = fReader.acquireLatestImage(); } catch (Throwable t) { log("acquireLatestImage: " + chain(t)); break; }
                    if (img == null) { try { Thread.sleep(2); } catch (InterruptedException ignored) {} continue; }
                    int idx = done;
                    try {
                        HardwareBuffer hb = img.getHardwareBuffer();
                        long ts = img.getTimestamp();
                        long r = (hb != null) ? nativeFrame(hb, ts, idx) : -9;
                        if (hb != null) hb.close();
                        if (r >= 0) {
                            if (idx < sLat.length) {
                                sLat[idx] = r;
                                sAge[idx] = (SystemClock.uptimeMillis() * 1000L) - (ts / 1000L);
                            }
                            synchronized (sLock) { sNFrames = idx + 1; }
                        } else if (idx < 3) {
                            log("frame " + idx + ": nativeFrame rc=" + r);
                        }
                    } catch (Throwable t) { log("frame " + idx + " failed: " + chain(t)); break; }
                    finally { img.close(); }
                    if (tsrLive) {
                        long nowMs = SystemClock.uptimeMillis();
                        int nf; synchronized (sLock) { nf = sNFrames; }
                        if (nowMs - gWinMs >= 1000) {
                            double fps = (nf - gWinFrames) * 1000.0 / (nowMs - gWinMs);
                            gWinMs = nowMs; gWinFrames = nf;
                            if (fps < fTsrMinFps) gLowStreak++; else gLowStreak = 0;
                            if (gLowStreak >= 2) {
                                int old = -1;
                                try { old = nativeSetTsrMode(0); } catch (Throwable t) { log("nativeSetTsrMode: " + chain(t)); }
                                tsrLive = false;
                                log(String.format("tsr auto-off: fps %.1f < %.0f for 2 s -> CFTSR disabled (was mode=%d)", fps, fTsrMinFps, old));
                                statsLine(String.format("tsr auto-off @frame=%d: fps=%.1f < %.0f", nf, fps, fTsrMinFps));
                            }
                        }
                    }
                    if (fgLive) {
                        long nowMs = SystemClock.uptimeMillis();
                        int nf; synchronized (sLock) { nf = sNFrames; }
                        if (nowMs - fWinMs >= 1000) {
                            double fps = (nf - fWinFrames) * 1000.0 / (nowMs - fWinMs);
                            fWinMs = nowMs; fWinFrames = nf;
                            if (fps < fFgMinFps) fLowStreak++; else fLowStreak = 0;
                            if (fLowStreak >= 2) {
                                int old = -1;
                                try { old = nativeSetFgMode(0); } catch (Throwable t) { log("nativeSetFgMode: " + chain(t)); }
                                fgLive = false;
                                log(String.format("fg auto-off: fps %.1f < %.0f for 2 s -> frame generation disabled (was mode=%d)", fps, fFgMinFps, old));
                                statsLine(String.format("fg auto-off @frame=%d: fps=%.1f < %.0f", nf, fps, fFgMinFps));
                            }
                        }
                    }
                    if (fStatsEvery > 0) {
                        int now; synchronized (sLock) { now = sNFrames; }
                        if (now > 0 && now % fStatsEvery == 0 && now == idx + 1) printStats("stats @" + now);
                    }
                }
            }
        }, "cfss-rt-loop");
        worker.setDaemon(true);
        worker.start();

        /* Finisher: join the worker, print summary + failure counters, clean up, exit.
         * (main() stays in Looper.loop() to keep draining the main looper for display
         *  callbacks; it never returns, and we do NOT try quitSafely on API 34+.) */
        final int waitMs = (int) Math.max(120000.0, seconds * 1000.0 + 15000.0);
        Thread finisher = new Thread(new Runnable() {
            public void run() {
                try { worker.join(); } catch (InterruptedException ignored) {}
                finishAndExit(waitMs);
            }
        }, "cfss-rt-finisher");
        finisher.setDaemon(false);
        finisher.start();
        log("entering main Looper.loop() (finisher thread will print the summary and System.exit)");
        Looper.loop();
    }
}
