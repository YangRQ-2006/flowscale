/*
 * FlowScale P2.1 capture probe (app_process Java tool, no game injection).
 *
 * Goal: verify that a root app_process can mirror the default display through
 * SurfaceControl/DisplayManager into an ImageReader and dump one frame as PPM.
 *
 * This is a research probe for Android 13-17 hidden APIs. API signatures vary
 * across ROMs; reflection is used and every step prints a clear error. It does
 * not modify system state and exits after saving the requested frame(s).
 *
 * Build with Android SDK build-tools (javac + d8):
 *   sh build_capture.sh build-arm64
 * Run on device:
 *   CLASSPATH=/data/local/tmp/cfss_capture.jar app_process /system/bin CfssCapture \
 *       --out /data/local/tmp/cfss_cap --frames 2 --wait-ms 2000
 */
import android.graphics.PixelFormat;
import android.hardware.display.DisplayManagerGlobal;
import android.media.Image;
import android.media.ImageReader;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.view.DisplayInfo;
import android.view.Surface;
import android.view.SurfaceControl;
import java.io.FileOutputStream;
import java.lang.reflect.Constructor;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;

public class CfssCapture {
    private static void log(String s) { System.err.println("[CfssCapture] " + s); }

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

    public static void main(String[] args) throws Exception {
        String out = "/data/local/tmp/cfss_cap";
        int frames = 1;
        int waitMs = 2000;
        for (int i = 0; i < args.length; i++) {
            if (args[i].equals("--out") && i + 1 < args.length) out = args[++i];
            else if (args[i].equals("--frames") && i + 1 < args.length) frames = Integer.parseInt(args[++i]);
            else if (args[i].equals("--wait-ms") && i + 1 < args.length) waitMs = Integer.parseInt(args[++i]);
        }
        log("starting, out=" + out + " frames=" + frames);

        // Prepare a background looper for ImageReader callbacks.
        HandlerThread ht = new HandlerThread("cfss-capture");
        ht.start();
        Handler handler = new Handler(ht.getLooper());

        // Query default display size via DisplayManagerGlobal (hidden API).
        Class<?> dmgClass = Class.forName("android.hardware.display.DisplayManagerGlobal");
        Object dmg = callStatic(dmgClass, "getInstance", new Class<?>[0]);
        Object display = call(dmg, "getDisplay", new Class<?>[]{int.class}, 0);
        int width = 720, height = 1280;
        try {
            Object info = call(dmg, "getDisplayInfo", new Class<?>[]{int.class}, 0);
            // DisplayInfo fields are public
            width = info.getClass().getField("logicalWidth").getInt(info);
            height = info.getClass().getField("logicalHeight").getInt(info);
        } catch (Throwable t) {
            log("displayInfo reflect failed, fallback size " + width + "x" + height + ": " + t);
        }
        log("display size " + width + "x" + height);

        // ImageReader receives frames from the mirrored display.
        ImageReader reader = ImageReader.newInstance(width, height, PixelFormat.RGBA_8888, 2);
        Surface readerSurface = reader.getSurface();

        // Create a virtual display via SurfaceControl (hidden APIs, try multiple names).
        SurfaceControl sc = null;
        SurfaceControl.Transaction tx = null;
        int displayId = -1;
        try {
            // Newer Android: SurfaceControl.createDisplay(name, secure) static
            sc = (SurfaceControl) callStatic(SurfaceControl.class, "createDisplay",
                    new Class<?>[]{String.class, boolean.class}, "cfss-capture", false);
            log("SurfaceControl.createDisplay ok: " + sc);
            tx = new SurfaceControl.Transaction();
            // setDisplaySurface(SurfaceControl displayToken, Surface surface)
            Method setDisp = SurfaceControl.Transaction.class.getMethod("setDisplaySurface", SurfaceControl.class, Surface.class);
            setDisp.invoke(tx, sc, readerSurface);
            // setDisplayProjection(token, rotation, layerStackRect, displayRect)
            android.graphics.Rect src = new android.graphics.Rect(0, 0, width, height);
            android.graphics.Rect dst = new android.graphics.Rect(0, 0, width, height);
            Method setProj = SurfaceControl.Transaction.class.getMethod("setDisplayProjection",
                    SurfaceControl.class, int.class, android.graphics.Rect.class, android.graphics.Rect.class);
            setProj.invoke(tx, sc, 0, src, dst);
            Method apply = SurfaceControl.Transaction.class.getMethod("apply");
            apply.invoke(tx);
            log("virtual display mirror configured");
        } catch (Throwable t) {
            log("SurfaceControl mirror path failed: " + t);
            t.printStackTrace();
        }

        int saved = 0;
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
                String ppm = out + (saved == 0 ? "" : "_" + saved) + ".ppm";
                writePpm(ppm, buf, w, h, rowStride, pixelStride);
                log("saved " + ppm + " " + w + "x" + h + " rowStride=" + rowStride + " pixelStride=" + pixelStride);
                saved++;
            } finally {
                img.close();
            }
        }

        try {
            if (tx != null) tx.close();
        } catch (Throwable ignored) {}
        reader.close();
        if (sc != null) {
            try {
                // destroyDisplay via reflection
                Method destroy = SurfaceControl.class.getMethod("destroyDisplay", SurfaceControl.class);
                destroy.invoke(null, sc);
            } catch (Throwable t) { log("destroyDisplay failed: " + t); }
        }
        ht.quitSafely();
        if (saved == 0) {
            log("no frames captured");
            System.exit(2);
        }
        log("done, saved=" + saved);
    }

    private static void writePpm(String path, ByteBuffer buf, int w, int h, int rowStride, int pixelStride)
            throws Exception {
        FileOutputStream fos = new FileOutputStream(path);
        fos.write(("P6\n" + w + " " + h + "\n255\n").getBytes());
        byte[] row = new byte[w * 3];
        byte[] src = new byte[rowStride];
        for (int y = 0; y < h; y++) {
            buf.position(y * rowStride);
            int n = Math.min(rowStride, buf.remaining());
            buf.get(src, 0, n);
            for (int x = 0; x < w; x++) {
                int off = x * pixelStride;
                // RGBA_8888 -> RGB
                row[x * 3] = src[off];
                row[x * 3 + 1] = src[off + 1];
                row[x * 3 + 2] = src[off + 2];
            }
            fos.write(row);
        }
        fos.close();
    }
}
