/*
 * FlowScale P2.1 capture probe (app_process Java tool, no game injection).
 *
 * Goal: capture the current default display from a root app_process and dump
 * frames as PPM. Android 13-17 hidden APIs churn a lot, so this probe tries
 * several strategies in order and logs every step (each wrapped in Throwable):
 *
 *   1. screencap  : /system/bin/screencap -p tmp.png + pure-Java PNG decode -> PPM
 *                   (works on every AOSP ROM as root; THE default on Android 17)
 *   2. screenshot  : android.view.SurfaceControl.screenshot(*) variants (hidden,
 *                   signature matched dynamically by reflection) -> Bitmap -> PPM
 *                   -- A17 verified: SurfaceControl loads (482 methods) but 0
 *                   screenshot methods exist; only run when asked explicitly with
 *                   --method screenshot, never in auto (saves ~200 ms/frame of
 *                   NoSuchMethodException churn on A17).
 *   3. screencapture : android.window.ScreenCapture.captureDisplay hidden path
 *                   -- also 0 tokens on A17, explicit --method screencapture only.
 *   4. mirror     : legacy SurfaceControl.createDisplay(name, secure) + Transaction
 *                   hidden path, explicit --method mirror only.
 *   5. vdisplay   : VirtualDisplay feasibility probe (public
 *                   DisplayManager.createVirtualDisplay + VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR=16).
 *                   Sub-probe A: ImageReader surface  -> frames + black check.
 *                   Sub-probe B: SurfaceTexture surface -> onFrameAvailable count.
 *                   --method vdisplay (also runs automatically after screencap
 *                   when --debug is given).
 *
 * Display size query is also multi-strategy (no single hidden API dependency):
 *   DisplayManagerGlobal.getDisplayInfo(id) fields -> DisplayManager public API
 *   (system context, getDisplays/getMode/getRealSize) -> /sys fb virtual_size.
 *
 * Build with Android SDK build-tools 35 (javac + d8), see build_capture.sh.
 * Run on device:
 *   CLASSPATH=/data/adb/modules/cfss_universal/backends/qcom_npu/cfss_capture.jar \
 *     app_process /system/bin CfssCapture --out /data/local/tmp/cfss_cap \
 *     --frames 2 --wait-ms 2000 [--method auto|screencap|screenshot|screencapture|mirror|vdisplay] [--debug]
 *   --debug prints every reflection attempt (method table, token lookups, cause
 *   chains), which is how the A17 "0 candidates / no token" cases get diagnosed.
 */
import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.PixelFormat;
import android.graphics.Point;
import android.graphics.Rect;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.graphics.SurfaceTexture;
import android.util.DisplayMetrics;
import android.media.Image;
import android.media.ImageReader;
import android.os.Build;
import android.os.SystemClock;
import android.os.Looper;
import android.os.Handler;
import android.os.HandlerThread;
import android.view.Display;
import android.view.Surface;
import android.view.SurfaceControl;

import java.io.BufferedReader;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStreamReader;
import java.lang.reflect.Constructor;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.List;
import java.util.zip.Inflater;

public class CfssCapture {
    private static boolean DEBUG = false;

    private static void log(String s) { System.err.println("[CfssCapture] " + s); }

    /** debug-only logging: --debug turns on the full reflection diagnostics */
    private static void dbg(String s) { if (DEBUG) System.err.println("[CfssCapture:dbg] " + s); }

    /** log an exception with its cause chain (reflection wraps the real reason) */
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

    /** PowerManager.isInteractive(): VirtualDisplay mirrors give 0 frames while the screen is off (Doze). */
    private static boolean g_interactive = true;
    private static boolean checkInteractive(Object ctx, String tag) {
        try {
            if (ctx instanceof Context) {
                Object pm = ((Context) ctx).getSystemService(Context.POWER_SERVICE);
                if (pm != null) {
                    Method m = pm.getClass().getMethod("isInteractive");
                    Object r = m.invoke(pm);
                    g_interactive = Boolean.TRUE.equals(r);
                    log(tag + ": PowerManager.isInteractive = " + g_interactive
                            + (g_interactive ? "" : "  (screen OFF / Doze -> VirtualDisplay yields 0 frames; wake the screen before probing)"));
                    return g_interactive;
                }
                log(tag + ": getSystemService(POWER_SERVICE) -> null");
            }
        } catch (Throwable t) {
            log(tag + ": isInteractive check failed: " + chain(t));
        }
        return true;   /* unknown -> proceed and let the frame counter decide */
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

    /* ---------------------------------------------------------- display size */
    private static int[] displaySizeViaGlobal() {
        try {
            Class<?> dmgClass = Class.forName("android.hardware.display.DisplayManagerGlobal");
            Object dmg = callStatic(dmgClass, "getInstance", new Class<?>[0]);
            Object info = call(dmg, "getDisplayInfo", new Class<?>[]{int.class}, 0);
            int w = info.getClass().getField("logicalWidth").getInt(info);
            int h = info.getClass().getField("logicalHeight").getInt(info);
            if (w > 0 && h > 0) return new int[]{w, h};
        } catch (Throwable t) {
            log("DisplayManagerGlobal.getDisplayInfo failed: " + t);
        }
        return null;
    }

    /* ---- system context, three routes, every failure logged with its cause chain ----
     * Under app_process there is no ActivityThread yet, and ActivityThread.systemMain()
     * *assumes* the main looper is already prepared (ActivityThread.main() normally does
     * Looper.prepareMainLooper() first).  So the order is: prepareMainLooper() -> systemMain()
     * -> getSystemContext()/getSystemUiContext(), and as a last resort the package-private
     * ContextImpl.createSystemContext(ActivityThread). */
    private static Object g_sysCtx = null;
    private static boolean g_sysCtxTried = false;
    private static boolean g_looperReady = false;
    /** true when THIS process prepared the main looper (so nobody is draining it yet) */
    private static boolean g_looperPreparedByUs = false;

    private static void ensureMainLooper() {
        if (g_looperReady) return;
        g_looperReady = true;
        try {
            Looper.prepareMainLooper();
            g_looperPreparedByUs = true;
            log("Looper.prepareMainLooper() ok");
        } catch (Throwable t) {
            /* already prepared is fine and expected if something beat us to it */
            log("Looper.prepareMainLooper(): " + chain(t));
        }
    }

    private static Object contextFromThread(Object thr) {
        for (String n : new String[]{"getSystemContext", "getSystemUiContext"}) {
            try {
                Object c = call(thr, n, new Class<?>[0]);
                if (c != null) { log("systemContext: ActivityThread." + n + "() ok (" + c.getClass().getName() + ")"); return c; }
                dbg("ActivityThread." + n + "() -> null");
            } catch (Throwable t) {
                dbg("ActivityThread." + n + "(): " + chain(t));
            }
        }
        /* ContextImpl.createSystemContext(ActivityThread) bypasses the ActivityThread getters */
        try {
            Class<?> ci = Class.forName("android.app.ContextImpl");
            Object c = callStatic(ci, "createSystemContext", new Class<?>[]{Class.forName("android.app.ActivityThread")}, thr);
            if (c != null) { log("systemContext: ContextImpl.createSystemContext(ActivityThread) ok"); return c; }
        } catch (Throwable t) {
            log("systemContext: ContextImpl.createSystemContext failed: " + chain(t));
        }
        return null;
    }

    private static Object systemContext() {
        if (g_sysCtxTried) return g_sysCtx;
        g_sysCtxTried = true;
        try {
            Class<?> at = Class.forName("android.app.ActivityThread");
            Object thr = null;
            /* 1) a thread that is already attached (rare under app_process, normal in-app) */
            try {
                thr = callStatic(at, "currentActivityThread", new Class<?>[0]);
                if (thr != null) log("systemContext: ActivityThread.currentActivityThread() ok");
            } catch (Throwable t) {
                dbg("ActivityThread.currentActivityThread(): " + chain(t));
            }
            if (thr == null) {
                /* 2) prepare the main looper FIRST, then systemMain() */
                ensureMainLooper();
                try {
                    thr = callStatic(at, "systemMain", new Class<?>[0]);
                    log("systemContext: ActivityThread.systemMain() " + (thr == null ? "-> null" : "ok"));
                } catch (Throwable t) {
                    log("systemContext: ActivityThread.systemMain() failed: " + chain(t));
                }
            }
            if (thr != null) {
                Object c = contextFromThread(thr);
                if (c != null) { g_sysCtx = c; return c; }
            } else {
                log("systemContext: no ActivityThread instance, cannot reach a system context");
            }
        } catch (Throwable t) {
            log("systemContext failed: " + chain(t));
        }
        return null;
    }

    /* ---- createVirtualDisplay: public DisplayManager first, then DisplayManagerGlobal ---- */
    private static Object buildVirtualDisplayConfig(String name, int w, int h, int dpi, Surface surf) throws Exception {
        Class<?> b = Class.forName("android.hardware.display.VirtualDisplayConfig$Builder");
        Constructor<?> ctor = b.getDeclaredConstructor(String.class, int.class, int.class, int.class);
        ctor.setAccessible(true);
        Object o = ctor.newInstance(name, Integer.valueOf(w), Integer.valueOf(h), Integer.valueOf(dpi));
        try {
            Method setSurface = b.getDeclaredMethod("setSurface", Surface.class);
            setSurface.setAccessible(true);
            setSurface.invoke(o, surf);
        } catch (Throwable t) { dbg("VirtualDisplayConfig.setSurface: " + chain(t)); }
        try {
            Method setFlags = b.getDeclaredMethod("setFlags", int.class);
            setFlags.setAccessible(true);
            setFlags.invoke(o, Integer.valueOf(VD_AUTO_MIRROR));
        } catch (Throwable t) { dbg("VirtualDisplayConfig.setFlags: " + chain(t)); }
        Method build = b.getDeclaredMethod("build");
        build.setAccessible(true);
        return build.invoke(o);
    }

    /* Fill an arbitrary DisplayManagerGlobal.createVirtualDisplay(..) signature.
     * The int slots are positional: width, height, densityDpi, flags (the historical order). */
    private static Object[] fillVdArgs(Class<?>[] pt, Object ctx, String name, int w, int h, int dpi,
                                       Surface surf, Handler handler) throws Exception {
        Object[] a = new Object[pt.length];
        int[] iv = {w, h, dpi, VD_AUTO_MIRROR, 0, 0};
        int ik = 0;
        for (int i = 0; i < pt.length; i++) {
            Class<?> c = pt[i];
            if (c == Context.class) a[i] = ctx;
            else if (c == Surface.class) a[i] = surf;
            else if (c == Handler.class) a[i] = handler;
            else if (c == String.class) a[i] = name;
            else if (c == int.class) { if (ik >= iv.length) return null; a[i] = Integer.valueOf(iv[ik++]); }
            else if (c == long.class) a[i] = Long.valueOf(0L);
            else if (c == boolean.class) a[i] = Boolean.FALSE;
            else if (c.getName().equals("android.media.projection.MediaProjection")) a[i] = null;
            else if (c.getName().equals("android.hardware.display.VirtualDisplay$Callback")) a[i] = null;
            else if (c.getName().equals("android.hardware.display.VirtualDisplayConfig"))
                a[i] = buildVirtualDisplayConfig(name, w, h, dpi, surf);
            else if (c.getName().equals("android.os.IBinder")) a[i] = null;
            else return null;   /* unknown parameter: give up on this overload */
        }
        return a;
    }

    private static VirtualDisplay createVirtualDisplayAny(String tag, Object ctx, String name, int w, int h,
                                                          int dpi, Surface surf, Handler handler) {
        if (ctx instanceof Context) {
            try {
                DisplayManager dm = (DisplayManager) ((Context) ctx).getSystemService(Context.DISPLAY_SERVICE);
                if (dm != null) {
                    VirtualDisplay vd = dm.createVirtualDisplay(name, w, h, dpi, surf, VD_AUTO_MIRROR);
                    log(tag + ": DisplayManager.createVirtualDisplay ok");
                    return vd;
                }
                log(tag + ": getSystemService(DISPLAY_SERVICE) -> null");
            } catch (Throwable t) {
                log(tag + ": DisplayManager.createVirtualDisplay failed: " + chain(t));
            }
        } else {
            log(tag + ": no Context, skipping public DisplayManager path");
        }
        try {
            Class<?> dmg = Class.forName("android.hardware.display.DisplayManagerGlobal");
            Object g = callStatic(dmg, "getInstance", new Class<?>[0]);
            if (g == null) { log(tag + ": DisplayManagerGlobal.getInstance() -> null"); return null; }
            List<Method> cands = new ArrayList<Method>();
            for (Method m : dmg.getDeclaredMethods())
                if (m.getName().equals("createVirtualDisplay")) cands.add(m);
            Collections.sort(cands, new Comparator<Method>() {
                public int compare(Method x, Method y) { return x.getParameterTypes().length - y.getParameterTypes().length; }
            });
            log(tag + ": DisplayManagerGlobal.createVirtualDisplay overloads=" + cands.size());
            for (Method m : cands) {
                try {
                    m.setAccessible(true);
                    Object[] args = fillVdArgs(m.getParameterTypes(), ctx, name, w, h, dpi, surf, handler);
                    if (args == null) { dbg(tag + ": skip unsupported overload " + m); continue; }
                    Object r = m.invoke(g, args);
                    if (r instanceof VirtualDisplay) {
                        log(tag + ": DisplayManagerGlobal.createVirtualDisplay ok via " + m.getParameterCount() + " args");
                        return (VirtualDisplay) r;
                    }
                    log(tag + ": " + m.getParameterCount() + "-arg overload -> " + (r == null ? "null" : r.getClass().getName()));
                } catch (Throwable t) {
                    log(tag + ": DisplayManagerGlobal overload(" + m.getParameterCount() + ") failed: " + chain(t));
                }
            }
        } catch (Throwable t) {
            log(tag + ": DisplayManagerGlobal path failed: " + chain(t));
        }
        return null;
    }

    private static int[] displaySizeViaPublicApi() {
        try {
            Object ctx = systemContext();
            if (ctx == null) return null;
            Method gss = ctx.getClass().getMethod("getSystemService", String.class);
            DisplayManager dm = (DisplayManager) gss.invoke(ctx, Context.DISPLAY_SERVICE);
            if (dm == null) return null;
            Display[] ds = dm.getDisplays();
            if (ds == null || ds.length == 0) return null;
            Display d = ds[0];
            try {
                Display.Mode m = d.getMode();
                if (m != null && m.getPhysicalWidth() > 0) return new int[]{m.getPhysicalWidth(), m.getPhysicalHeight()};
            } catch (Throwable t) { log("getMode failed: " + t); }
            Point p = new Point();
            d.getRealSize(p);
            if (p.x > 0 && p.y > 0) return new int[]{p.x, p.y};
        } catch (Throwable t) {
            log("DisplayManager public API failed: " + t);
        }
        return null;
    }

    private static int[] displaySizeViaSysfs() {
        try {
            BufferedReader r = new BufferedReader(new InputStreamReader(new FileInputStream("/sys/class/graphics/fb0/virtual_size")));
            String line = r.readLine();
            r.close();
            if (line != null) {
                String[] p = line.trim().split(",");
                if (p.length == 2) {
                    int w = Integer.parseInt(p[0].trim()), h = Integer.parseInt(p[1].trim());
                    if (w > 0 && h > 0) return new int[]{w, h};
                }
            }
        } catch (Throwable t) {
            log("sysfs fb virtual_size failed: " + t);
        }
        return null;
    }

    private static int[] queryDisplaySize() {
        int[] r = displaySizeViaGlobal();
        if (r != null) { log("display size " + r[0] + "x" + r[1] + " (DisplayManagerGlobal)"); return r; }
        r = displaySizeViaPublicApi();
        if (r != null) { log("display size " + r[0] + "x" + r[1] + " (DisplayManager)"); return r; }
        r = displaySizeViaSysfs();
        if (r != null) { log("display size " + r[0] + "x" + r[1] + " (sysfs)"); return r; }
        log("display size unknown");
        return null;
    }

    /* ------------------------------------------------------- PPM output */
    private static String ppmPath(String out, int idx) {
        return out + (idx == 0 ? "" : "_" + idx) + ".ppm";
    }

    private static void writePpmRgb(String path, byte[] rgb, int w, int h) throws IOException {
        FileOutputStream fos = new FileOutputStream(path);
        fos.write(("P6\n" + w + " " + h + "\n255\n").getBytes("US-ASCII"));
        fos.write(rgb, 0, w * h * 3);
        fos.close();
    }

    private static void writePpm(ByteBuffer buf, int w, int h, int rowStride, int pixelStride, String path) throws Exception {
        FileOutputStream fos = new FileOutputStream(path);
        fos.write(("P6\n" + w + " " + h + "\n255\n").getBytes("US-ASCII"));
        byte[] row = new byte[w * 3];
        byte[] src = new byte[rowStride];
        for (int y = 0; y < h; y++) {
            buf.position(y * rowStride);
            int n = Math.min(rowStride, buf.remaining());
            buf.get(src, 0, n);
            for (int x = 0; x < w; x++) {
                int off = x * pixelStride;
                // RGBA_8888 -> RGB (strides are byte offsets on the underlying buffer)
                row[x * 3] = src[off];
                row[x * 3 + 1] = src[off + 1];
                row[x * 3 + 2] = src[off + 2];
            }
            fos.write(row);
        }
        fos.close();
    }

    private static void saveBitmapPpm(Bitmap bmp, String path) throws IOException {
        int w = bmp.getWidth(), h = bmp.getHeight();
        int[] px = new int[w * h];
        bmp.getPixels(px, 0, w, 0, 0, w, h);
        byte[] rgb = new byte[w * h * 3];
        for (int i = 0; i < px.length; i++) {
            int c = px[i];
            rgb[i * 3] = (byte) ((c >> 16) & 0xff);
            rgb[i * 3 + 1] = (byte) ((c >> 8) & 0xff);
            rgb[i * 3 + 2] = (byte) (c & 0xff);
        }
        writePpmRgb(path, rgb, w, h);
    }

    /* ------------------------------------------- strategy 1: SurfaceControl.screenshot */
    private static Object[] shotArgs(Class<?>[] pt, int w, int h) {
        Object[] a = new Object[pt.length];
        int ik = 0;
        int[] iv = {w, h, 0, 0, 0, 0};
        for (int i = 0; i < pt.length; i++) {
            Class<?> c = pt[i];
            if (c == Rect.class) a[i] = new Rect(0, 0, w, h);
            else if (c == int.class) { if (ik >= iv.length) return null; a[i] = iv[ik++]; }
            else if (c == boolean.class) a[i] = Boolean.FALSE;
            else if (c == long.class) a[i] = 0L;
            else return null;
        }
        return a;
    }

    private static Bitmap trySurfaceControlScreenshot(int w, int h) {
        try {
            Class<?> sc = Class.forName("android.view.SurfaceControl");
            Method[] ms = sc.getDeclaredMethods();
            dbg("SurfaceControl loaded, " + ms.length + " declared methods");
            List<Method> cands = new ArrayList<Method>();
            for (Method m : ms) {
                if (DEBUG && m.getName().toLowerCase().contains("screenshot"))
                    dbg("  candidate? " + m.getReturnType().getSimpleName() + " " + m.getName()
                            + java.util.Arrays.toString(m.getParameterTypes()));
                if (!m.getName().equals("screenshot")) continue;
                if (!Bitmap.class.isAssignableFrom(m.getReturnType())) continue;
                cands.add(m);
            }
            Collections.sort(cands, new Comparator<Method>() {
                public int compare(Method a, Method b) { return a.getParameterTypes().length - b.getParameterTypes().length; }
            });
            log("SurfaceControl.screenshot candidates: " + cands.size());
            for (Method m : cands) {
                try {
                    m.setAccessible(true);
                    Object[] args = shotArgs(m.getParameterTypes(), w, h);
                    if (args == null) { log("  skip " + m); continue; }
                    Object r = m.invoke(null, args);
                    if (r instanceof Bitmap) {
                        log("  ok via " + m);
                        return (Bitmap) r;
                    }
                    log("  " + m + " -> " + (r == null ? "null" : r.getClass().getName()));
                } catch (Throwable t) {
                    log("  " + m + " failed: " + chain(t));
                }
            }
            if (cands.isEmpty()) {
                /* A17 keeps the class but the hidden methods disappear from plain
                 * reflection once SurfaceControl.<clinit> is refused: say so loudly,
                 * that is the difference between "no candidates" and "class broken". */
                log("SurfaceControl.screenshot: 0 candidates (methods=" + ms.length
                        + ", class=" + sc.getName() + ")");
            }
        } catch (Throwable t) {
            log("SurfaceControl.screenshot path failed: " + chain(t));
        }
        return null;
    }

    private static int captureViaSurfaceScreenshot(String out, int frames, int w, int h) {
        int saved = 0;
        for (int i = 0; i < frames; i++) {
            Bitmap b = trySurfaceControlScreenshot(w, h);
            if (b == null) break;
            try {
                String p = ppmPath(out, saved);
                saveBitmapPpm(b, p);
                log("saved " + p + " " + b.getWidth() + "x" + b.getHeight() + " (SurfaceControl.screenshot)");
                saved++;
            } catch (Throwable t) {
                log("save bitmap failed: " + t);
                break;
            } finally {
                b.recycle();
            }
            if (i + 1 < frames) { try { Thread.sleep(120); } catch (InterruptedException ignored) {} }
        }
        return saved;
    }

    /* ------------------------- strategy 1b: android.window.ScreenCapture.captureDisplay */
    /* Android 14+ moved the canonical screenshot path to
     *   ScreenCapture.captureDisplay(DisplayCaptureArgs) -> ScreenshotHardwareBuffer.asBitmap()
     * with DisplayCaptureArgs.Builder(IBinder displayToken); token from
     * SurfaceControl.getInternalDisplayToken().  All reflective / best effort. */
    private static Bitmap tryScreenCaptureDisplay(int w, int h) {
        try {
            Class<?> sc = Class.forName("android.view.SurfaceControl");
            Object token = null;
            String[] tokNames = {"getInternalDisplayToken", "getDisplayToken", "getDefaultDisplayToken",
                    "getPhysicalDisplayToken", "getDisplayTokenByName", "getDefaultDisplayTokenInternal"};
            Class<?> ib = null;
            try { ib = Class.forName("android.os.IBinder"); } catch (Throwable ignored) {}
            for (String tn : tokNames) {
                for (Class<?>[] sig : new Class<?>[][]{{}, {int.class}}) {
                    if (sig.length == 1 && !tn.toLowerCase().contains("displaytoken")) continue;
                    try {
                        Object r = (sig.length == 0)
                                ? callStatic(sc, tn, new Class<?>[0])
                                : callStatic(sc, tn, sig, Integer.valueOf(0));
                        if (r != null) { log("ScreenCapture: display token via " + tn + "/" + sig.length); token = r; break; }
                    } catch (Throwable t) {
                        dbg("ScreenCapture token " + tn + "/" + sig.length + ": " + chain(t));
                    }
                }
                if (token != null) break;
            }
            /* A17 renames these: DisplayControl.getDisplayToken(int) / by name */
            if (token == null && ib != null) {
                try {
                    Class<?> dc = Class.forName("android.hardware.display.DisplayControl");
                    Method m = dc.getDeclaredMethod("getDisplayToken", int.class);
                    m.setAccessible(true);
                    token = m.invoke(null, Integer.valueOf(0));
                    if (token != null) log("ScreenCapture: display token via DisplayControl.getDisplayToken(0)");
                } catch (Throwable t) { dbg("DisplayControl.getDisplayToken: " + chain(t)); }
            }
            if (token == null && ib != null) {
                for (String nm : new String[]{"Internal", "local:0", "0"}) {
                    try {
                        Method m = sc.getDeclaredMethod("getDisplayTokenByName", String.class);
                        m.setAccessible(true);
                        token = m.invoke(null, nm);
                        if (token != null) { log("ScreenCapture: display token via getDisplayTokenByName(" + nm + ")"); break; }
                    } catch (Throwable t) { dbg("getDisplayTokenByName(" + nm + "): " + chain(t)); }
                }
            }
            if (token == null) { log("ScreenCapture: no display token (all lookups failed)"); return null; }
            Class<?> ibinder = Class.forName("android.os.IBinder");
            Class<?> builder = Class.forName("android.window.ScreenCapture$DisplayCaptureArgs$Builder");
            Constructor<?> ctor = builder.getDeclaredConstructor(ibinder);
            ctor.setAccessible(true);
            Object b = ctor.newInstance(token);
            try {
                Method setSize = builder.getDeclaredMethod("setSize", int.class, int.class);
                setSize.setAccessible(true);
                setSize.invoke(b, w, h);
            } catch (Throwable t) { log("ScreenCapture: setSize skip (" + t + ")"); }
            Method build = builder.getDeclaredMethod("build");
            build.setAccessible(true);
            Object argsObj = build.invoke(b);
            Class<?> argsCls = Class.forName("android.window.ScreenCapture$DisplayCaptureArgs");
            Class<?> scc = Class.forName("android.window.ScreenCapture");
            Method cap = scc.getDeclaredMethod("captureDisplay", argsCls);
            cap.setAccessible(true);
            Object buf = cap.invoke(null, argsObj);
            if (buf == null) { log("ScreenCapture.captureDisplay returned null"); return null; }
            Method asBitmap = buf.getClass().getMethod("asBitmap");
            asBitmap.setAccessible(true);
            Object bmp = asBitmap.invoke(buf);
            if (bmp instanceof Bitmap) { log("ScreenCapture.captureDisplay ok"); return (Bitmap) bmp; }
        } catch (Throwable t) {
            log("ScreenCapture path failed: " + chain(t));
        }
        return null;
    }

    private static int captureViaScreenCapture(String out, int frames, int w, int h) {
        int saved = 0;
        for (int i = 0; i < frames; i++) {
            Bitmap b = tryScreenCaptureDisplay(w, h);
            if (b == null) break;
            try {
                String p = ppmPath(out, saved);
                saveBitmapPpm(b, p);
                log("saved " + p + " " + b.getWidth() + "x" + b.getHeight() + " (ScreenCapture.captureDisplay)");
                saved++;
            } catch (Throwable t) {
                log("save bitmap failed: " + t);
                break;
            } finally {
                b.recycle();
            }
            if (i + 1 < frames) { try { Thread.sleep(120); } catch (InterruptedException ignored) {} }
        }
        return saved;
    }

    /* ------------------------------------------- strategy 2: screencap + PNG decode */
    private static int be32(byte[] d, int o) {
        return ((d[o] & 255) << 24) | ((d[o + 1] & 255) << 16) | ((d[o + 2] & 255) << 8) | (d[o + 3] & 255);
    }

    private static int paeth(int a, int b, int c) {
        int p = a + b - c;
        int pa = Math.abs(p - a), pb = Math.abs(p - b), pc = Math.abs(p - c);
        if (pa <= pb && pa <= pc) return a;
        if (pb <= pc) return b;
        return c;
    }

    /* decode 8-bit non-interlaced RGB/RGBA/gray PNG into packed RGB; returns {w,h} in dims */
    private static byte[] decodePng(byte[] d, int[] dims) throws Exception {
        if (d.length < 33 || (d[0] & 255) != 0x89 || d[1] != 0x50 || d[2] != 0x4e || d[3] != 0x47) throw new IOException("not a PNG");
        int p = 8, w = 0, h = 0, bitDepth = 0, colorType = 0, interlace = 0;
        ByteArrayOutputStream idat = new ByteArrayOutputStream();
        while (p + 8 <= d.length) {
            int len = be32(d, p);
            String type = "" + (char) (d[p + 4] & 255) + (char) (d[p + 5] & 255) + (char) (d[p + 6] & 255) + (char) (d[p + 7] & 255);
            int ds = p + 8;
            if (ds + len + 4 > d.length) break;
            if (type.equals("IHDR")) {
                w = be32(d, ds); h = be32(d, ds + 4);
                bitDepth = d[ds + 8] & 255; colorType = d[ds + 9] & 255; interlace = d[ds + 12] & 255;
            } else if (type.equals("IDAT")) {
                idat.write(d, ds, len);
            } else if (type.equals("IEND")) {
                break;
            }
            p = ds + len + 4;
        }
        if (bitDepth != 8 || interlace != 0) throw new IOException("unsupported PNG bitDepth=" + bitDepth + " interlace=" + interlace);
        int ch;
        if (colorType == 2) ch = 3;
        else if (colorType == 6) ch = 4;
        else if (colorType == 0) ch = 1;
        else if (colorType == 4) ch = 2;
        else throw new IOException("unsupported PNG colorType=" + colorType);

        int stride = w * ch;
        byte[] raw = new byte[(stride + 1) * h];
        Inflater inf = new Inflater();
        inf.setInput(idat.toByteArray());
        int off = 0;
        while (off < raw.length) {
            int n = inf.inflate(raw, off, raw.length - off);
            if (n == 0) {
                if (inf.finished() || inf.needsInput()) break;
            }
            off += n;
        }
        inf.end();
        if (off < raw.length) throw new IOException("inflate short " + off + "/" + raw.length);

        byte[] prev = new byte[stride], cur = new byte[stride];
        byte[] rgb = new byte[w * h * 3];
        for (int y = 0; y < h; y++) {
            int base = y * (stride + 1);
            int f = raw[base] & 255;
            base++;
            for (int i = 0; i < stride; i++) {
                int x = raw[base + i] & 255;
                int a = (i >= ch) ? (cur[i - ch] & 255) : 0;
                int b = prev[i] & 255;
                int c = (i >= ch) ? (prev[i - ch] & 255) : 0;
                int v;
                switch (f) {
                    case 0: v = x; break;
                    case 1: v = x + a; break;
                    case 2: v = x + b; break;
                    case 3: v = x + ((a + b) >> 1); break;
                    case 4: v = x + paeth(a, b, c); break;
                    default: throw new IOException("bad PNG filter " + f);
                }
                cur[i] = (byte) v;
            }
            int ro = y * w * 3;
            for (int x = 0; x < w; x++) {
                if (ch >= 3) {
                    rgb[ro + x * 3] = cur[x * ch];
                    rgb[ro + x * 3 + 1] = cur[x * ch + 1];
                    rgb[ro + x * 3 + 2] = cur[x * ch + 2];
                } else {
                    byte g = cur[x * ch];
                    rgb[ro + x * 3] = g; rgb[ro + x * 3 + 1] = g; rgb[ro + x * 3 + 2] = g;
                }
            }
            byte[] t = prev; prev = cur; cur = t;
        }
        dims[0] = w; dims[1] = h;
        return rgb;
    }

    private static byte[] readAll(String path) throws IOException {
        File f = new File(path);
        byte[] buf = new byte[(int) f.length()];
        FileInputStream in = new FileInputStream(f);
        int off = 0;
        while (off < buf.length) {
            int n = in.read(buf, off, buf.length - off);
            if (n < 0) break;
            off += n;
        }
        in.close();
        return buf;
    }

    private static int captureViaScreencap(String out, int frames) {
        int saved = 0;
        for (int i = 0; i < frames; i++) {
            String png = "/data/local/tmp/.cfss_cap_tmp_" + i + ".png";
            try {
                new File(png).delete();
                Process pr = Runtime.getRuntime().exec(new String[]{"/system/bin/screencap", "-p", png});
                BufferedReader er = new BufferedReader(new InputStreamReader(pr.getErrorStream()));
                StringBuilder eb = new StringBuilder();
                String ln;
                while ((ln = er.readLine()) != null) eb.append(ln).append(' ');
                er.close();
                int rc = pr.waitFor();
                File pf = new File(png);
                if (rc != 0 || !pf.exists() || pf.length() == 0) {
                    log("screencap failed rc=" + rc + " " + eb);
                    break;
                }
                int[] dims = new int[2];
                byte[] rgb = decodePng(readAll(png), dims);
                String p = ppmPath(out, saved);
                writePpmRgb(p, rgb, dims[0], dims[1]);
                log("saved " + p + " " + dims[0] + "x" + dims[1] + " (screencap)");
                saved++;
                pf.delete();
            } catch (Throwable t) {
                log("screencap path failed: " + t);
                break;
            }
            if (i + 1 < frames) { try { Thread.sleep(120); } catch (InterruptedException ignored) {} }
        }
        return saved;
    }

    /* ------------------------------------------- strategy 3: legacy mirror virtual display */
    private static int captureViaMirror(String out, int frames, int waitMs, int width, int height) {
        ImageReader reader = null;
        SurfaceControl sc = null;
        SurfaceControl.Transaction tx = null;
        HandlerThread ht = null;
        int saved = 0;
        try {
            ht = new HandlerThread("cfss-capture");
            ht.start();
            Handler handler = new Handler(ht.getLooper());
            if (handler == null) log("handler null");
            reader = ImageReader.newInstance(width, height, PixelFormat.RGBA_8888, 2);
            Surface readerSurface = reader.getSurface();

            sc = (SurfaceControl) callStatic(SurfaceControl.class, "createDisplay",
                    new Class<?>[]{String.class, boolean.class}, "cfss-capture", false);
            log("SurfaceControl.createDisplay ok: " + sc);
            tx = new SurfaceControl.Transaction();
            Method setDisp = SurfaceControl.Transaction.class.getMethod("setDisplaySurface", SurfaceControl.class, Surface.class);
            setDisp.invoke(tx, sc, readerSurface);
            Rect src = new Rect(0, 0, width, height);
            Rect dst = new Rect(0, 0, width, height);
            Method setProj = SurfaceControl.Transaction.class.getMethod("setDisplayProjection",
                    SurfaceControl.class, int.class, Rect.class, Rect.class);
            setProj.invoke(tx, sc, 0, src, dst);
            Method apply = SurfaceControl.Transaction.class.getMethod("apply");
            apply.invoke(tx);
            log("virtual display mirror configured");

            long deadline = System.currentTimeMillis() + Math.max(waitMs, 3000);
            while (saved < frames && System.currentTimeMillis() < deadline) {
                Image img = reader.acquireLatestImage();
                if (img == null) { Thread.sleep(100); continue; }
                try {
                    Image.Plane p = img.getPlanes()[0];
                    ByteBuffer buf = p.getBuffer();
                    int rowStride = p.getRowStride();
                    int pixelStride = p.getPixelStride();
                    int w = img.getWidth(), h = img.getHeight();
                    String ppm = ppmPath(out, saved);
                    writePpm(buf, w, h, rowStride, pixelStride, ppm);
                    log("saved " + ppm + " " + w + "x" + h + " rowStride=" + rowStride + " pixelStride=" + pixelStride);
                    saved++;
                } finally {
                    img.close();
                }
            }
        } catch (Throwable t) {
            log("mirror path failed: " + t);
        } finally {
            try { if (tx != null) tx.close(); } catch (Throwable ignored) {}
            try { if (reader != null) reader.close(); } catch (Throwable ignored) {}
            if (sc != null) {
                try {
                    Method destroy = SurfaceControl.class.getMethod("destroyDisplay", SurfaceControl.class);
                    destroy.invoke(null, sc);
                } catch (Throwable t) { log("destroyDisplay failed: " + t); }
            }
            if (ht != null) ht.quitSafely();
        }
        return saved;
    }

    /* ------------------- strategy 4: VirtualDisplay + Surface mirror feasibility probe */
    /* Public API: DisplayManager.createVirtualDisplay(name, w, h, dpi, surface,
     * VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR = 16).  With AUTO_MIRROR the virtual display
     * mirrors the default display into the Surface we hand over.  Two surfaces
     * are probed separately because they answer different questions:
     *   A) ImageReader  -> can we actually grab pixels (and are they non-black)?
     *   B) SurfaceTexture -> does a GPU-consumer surface get frames at all
     *      (onFrameAvailable callback count, no GL needed)? */
    private static final int VD_AUTO_MIRROR = 16;   /* VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR */

    private static void reportFramePixels(String tag, Image img) {
        try {
            Image.Plane p = img.getPlanes()[0];
            /* writePpm() leaves the buffer positioned near the end, so a plain
             * buf.remaining() is ~0 -> samples=0 -> meanLuma=-1 (looked "BLACK").
             * Always sample through a fresh duplicate with position 0. */
            ByteBuffer buf = p.getBuffer().duplicate();
            buf.clear();
            int n = buf.capacity();
            long sum = 0; int mx = 0; int samples = 0;
            for (int i = 0; i + 2 < n && samples < 4000; i += Math.max(3, n / 4000)) {
                int b = buf.get(i) & 255, g = buf.get(i + 1) & 255, r = buf.get(i + 2) & 255;
                int v = (r * 299 + g * 587 + b * 114) / 1000;
                sum += v; if (v > mx) mx = v; samples++;
            }
            log(tag + " " + img.getWidth() + "x" + img.getHeight() + " rowStride=" + p.getRowStride()
                    + " pixelStride=" + p.getPixelStride() + " meanLuma=" + (samples > 0 ? sum / samples : -1)
                    + " maxLuma=" + mx + (mx > 4 ? " (non-black)" : " (BLACK)"));
        } catch (Throwable t) { log(tag + " pixel read failed: " + t); }
    }

    /* Wrapper: the system context / ActivityThread.systemMain() handshake must run on the
     * main thread, and once we have prepared the main looper somebody has to drain it or the
     * display callbacks (onDisplayAdded / display state) silently never arrive.  So: prepare +
     * systemMain on the main thread, run the polling on a worker thread, and let the main
     * thread sit in Looper.loop() until a posted quitSafely() fires. */
    private static int probeVirtualDisplay(final String out, final int waitMs, final int width, final int height) {
        Object ctx0 = systemContext();         /* must happen on the main thread, caches ctx */
        if (!checkInteractive(ctx0, "vdisplay")) {
            log("vdisplay: skipped -- screen is off (this is NOT a mirror failure)");
            return -1;
        }
        if (!g_looperPreparedByUs) {
            log("vdisplay: main looper was not prepared by us, running probe inline");
            return probeVirtualDisplayBody(out, waitMs, width, height);
        }
        final int[] rc = {0};
        Thread worker = new Thread(new Runnable() {
            public void run() { rc[0] = probeVirtualDisplayBody(out, waitMs, width, height); }
        }, "cfss-vd-probe");
        worker.setDaemon(true);
        worker.start();
        long drainMs = (long) Math.max(waitMs, 1500) + 5000L;
        log("vdisplay: draining the main looper for " + drainMs + " ms (display callbacks need it)");
        new Handler(Looper.getMainLooper()).postDelayed(new Runnable() {
            public void run() {
                try { Looper.myLooper().quitSafely(); }
                catch (Throwable t) { log("main looper quitSafely: " + chain(t)); }
            }
        }, drainMs);
        try { Looper.loop(); }
        catch (Throwable t) { log("main looper drain ended: " + chain(t)); }
        try { worker.join(3000); } catch (InterruptedException ignored) {}
        return rc[0];
    }

    private static int probeVirtualDisplayBody(String out, int waitMs, int width, int height) {
        int saved = 0;
        ImageReader reader = null;
        VirtualDisplay vd = null;
        HandlerThread ht = null;
        try {
            Object ctxObj = systemContext();
            if (ctxObj == null) log("vdisplay: no system context -- falling back to DisplayManagerGlobal only");
            else log("vdisplay: context = " + ctxObj.getClass().getName());
            int dpi = 320;
            if (ctxObj instanceof Context) {
                try {
                    DisplayMetrics m = ((Context) ctxObj).getResources().getDisplayMetrics();
                    if (m != null && m.densityDpi > 0) dpi = m.densityDpi;
                } catch (Throwable t) { log("vdisplay: dpi default (" + t + ")"); }
            }
            long deadline = SystemClock.uptimeMillis() + Math.max(waitMs, 1500);

            /* ---- A: ImageReader surface ---- */
            log("vdisplay A (ImageReader): createVirtualDisplay " + width + "x" + height + " dpi=" + dpi + " flags=AUTO_MIRROR(" + VD_AUTO_MIRROR + ")");
            ht = new HandlerThread("cfss-vd");
            ht.start();
            Handler handler = new Handler(ht.getLooper());
            reader = ImageReader.newInstance(width, height, PixelFormat.RGBA_8888, 3);
            vd = createVirtualDisplayAny("vdisplay A", ctxObj, "cfss-vd-probe", width, height, dpi, reader.getSurface(), handler);
            if (vd != null) log("vdisplay A: VirtualDisplay id=" + vd.getDisplay().getDisplayId());
            if (vd != null) {
                int frames = 0; long firstMs = -1; long t0 = SystemClock.uptimeMillis();
                while (SystemClock.uptimeMillis() < deadline && frames < 6) {
                    Image img = reader.acquireLatestImage();
                    if (img == null) { Thread.sleep(20); continue; }
                    try {
                        if (firstMs < 0) firstMs = SystemClock.uptimeMillis() - t0;
                        Integer got = null;
                        frames++;
                        if (frames == 1) {
                            try {
                                android.hardware.HardwareBuffer hb = img.getHardwareBuffer();
                                log("vdisplay A: Image.getHardwareBuffer() = " + hb
                                        + (hb != null ? " " + hb.getWidth() + "x" + hb.getHeight() + " fmt=" + hb.getFormat()
                                        + " layers=" + hb.getLayers() + " usage=0x" + Long.toHexString(hb.getUsage()) : "")
                                        + "  (import path: AHardwareBuffer -> EGLImage -> glEGLImageTargetTexture2DOES)");
                                if (hb != null) hb.close();
                            } catch (Throwable t) { log("vdisplay A: getHardwareBuffer failed: " + chain(t)); }
                            String p = ppmPath(out, 0);
                            Image.Plane pl = img.getPlanes()[0];
                            int rs = pl.getRowStride(), ps = pl.getPixelStride();
                            writePpm(pl.getBuffer(), img.getWidth(), img.getHeight(), rs, ps, p);
                            reportFramePixels("vdisplay A frame " + frames + " -> " + p + ":", img);
                            saved++;
                        }
                    } finally { img.close(); }
                    Thread.sleep(40);
                }
                log("vdisplay A: frames=" + frames + " firstFrameAfterMs=" + firstMs);
                try { vd.release(); } catch (Throwable t) { log("vdisplay A release: " + t); }
                vd = null;
            }
            try { if (reader != null) { reader.close(); reader = null; } } catch (Throwable ignored) {}

            /* ---- B: SurfaceTexture surface ---- */
            log("vdisplay B (SurfaceTexture): createVirtualDisplay " + width + "x" + height + " flags=AUTO_MIRROR");
            final int[] cbCount = {0};
            final long[] cbFirstMs = {-1};
            final long tb = SystemClock.uptimeMillis();
            SurfaceTexture st = null;
            try { st = new SurfaceTexture(0); log("vdisplay B: SurfaceTexture(0) (texName=0, single-buffer trick) created"); }
            catch (Throwable t) { log("vdisplay B: new SurfaceTexture(0) failed: " + chain(t)); }
            if (st == null) { st = new SurfaceTexture(false); log("vdisplay B: fallback new SurfaceTexture(false)"); }
            try { st.setDefaultBufferSize(width, height); log("vdisplay B: setDefaultBufferSize(" + width + "," + height + ") ok"); }
            catch (Throwable t) { log("vdisplay B: setDefaultBufferSize failed: " + chain(t)); }
            final SurfaceTexture stF = st;
            st.setOnFrameAvailableListener(new SurfaceTexture.OnFrameAvailableListener() {
                public void onFrameAvailable(SurfaceTexture surfaceTexture) {
                    cbCount[0]++;
                    if (cbFirstMs[0] < 0) cbFirstMs[0] = SystemClock.uptimeMillis() - tb;
                    try { stF.updateTexImage(); } catch (Throwable ignored) {}
                }
            }, handler);
            Surface stSurf = new Surface(st);
            vd = createVirtualDisplayAny("vdisplay B", ctxObj, "cfss-vd-st-probe", width, height, dpi, stSurf, handler);
            if (vd != null) log("vdisplay B: VirtualDisplay id=" + vd.getDisplay().getDisplayId());
            long endB = SystemClock.uptimeMillis() + Math.min(Math.max(waitMs, 1500), 4000);
            while (SystemClock.uptimeMillis() < endB && cbCount[0] < 6) Thread.sleep(30);
            log("vdisplay B: onFrameAvailable count=" + cbCount[0] + " firstCallbackAfterMs=" + cbFirstMs[0]
                    + (cbCount[0] > 0 ? " (SurfaceTexture receives frames)" : " (no frames on SurfaceTexture -- dropping route B; use Image.getHardwareBuffer() -> EGLImage)"));
            try { if (vd != null) { vd.release(); vd = null; } } catch (Throwable t) { log("vdisplay B release: " + t); }
            try { stSurf.release(); } catch (Throwable ignored) {}
            try { st.release(); } catch (Throwable ignored) {}
        } catch (Throwable t) {
            log("vdisplay probe failed: " + chain(t));
        } finally {
            try { if (vd != null) vd.release(); } catch (Throwable ignored) {}
            try { if (reader != null) reader.close(); } catch (Throwable ignored) {}
            if (ht != null) ht.quitSafely();
        }
        return saved;
    }

    public static void main(String[] args) throws Exception {
        String out = "/data/local/tmp/cfss_cap";
        int frames = 1;
        int waitMs = 2000;
        String method = "auto";
        for (int i = 0; i < args.length; i++) {
            if (args[i].equals("--out") && i + 1 < args.length) out = args[++i];
            else if (args[i].equals("--frames") && i + 1 < args.length) frames = Integer.parseInt(args[++i]);
            else if (args[i].equals("--wait-ms") && i + 1 < args.length) waitMs = Integer.parseInt(args[++i]);
            else if (args[i].equals("--method") && i + 1 < args.length) method = args[++i];
            else if (args[i].equals("--debug")) DEBUG = true;
        }
        log("starting, out=" + out + " frames=" + frames + " method=" + method + " debug=" + DEBUG
                + " sdk=" + Build.VERSION.SDK_INT + " release=" + Build.VERSION.RELEASE);

        int[] sz = queryDisplaySize();
        int w = (sz != null) ? sz[0] : 720;
        int h = (sz != null) ? sz[1] : 1280;

        int saved = 0;
        if (method.equals("auto")) {
            /* A17: both hidden screenshot paths are dead (0 candidates / no display
             * token), so auto no longer even tries them -- straight to screencap. */
            log("auto: screencap only (hidden screenshot / screencapture / mirror disabled; use --method screenshot|screencapture|mirror to force)");
            saved = captureViaScreencap(out, frames);
            if (saved == 0) log("screencap strategy yielded nothing");
            if (DEBUG) {
                log("auto --debug: running VirtualDisplay mirror probe");
                probeVirtualDisplay(out, waitMs, w, h);
            }
        }
        if (method.equals("screencap")) {
            saved = captureViaScreencap(out, frames);
            if (saved == 0) log("screencap strategy yielded nothing");
        }
        if (method.equals("screenshot")) {
            saved = captureViaSurfaceScreenshot(out, frames, w, h);
            if (saved == 0) log("screenshot strategy yielded nothing");
        }
        if (method.equals("screencapture")) {
            saved = captureViaScreenCapture(out, frames, w, h);
            if (saved == 0) log("screencapture strategy yielded nothing");
        }
        if (method.equals("mirror")) {
            saved = captureViaMirror(out, frames, waitMs, w, h);
            if (saved == 0) log("mirror strategy yielded nothing");
        }
        if (method.equals("vdisplay")) {
            saved = probeVirtualDisplay(out, waitMs, w, h);
            if (saved < 0) { log("vdisplay skipped (screen off); exit 3"); System.exit(3); }
        }

        if (saved == 0) {
            log("no frames captured");
            System.exit(2);
        }
        log("done, saved=" + saved);
    }
}
