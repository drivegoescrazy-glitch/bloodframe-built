package dev.bloodframe.overlay;

import android.hardware.HardwareBuffer;
import android.view.Surface;

import java.lang.reflect.Method;

/**
 * The JNI bridge to libbhoverlay.so, which drives libbloodframe.so (MAKO-FG) and draws the result
 * into the overlay's Surface with GLES.
 *
 * All calls except {@link #onCapture} may block for a few milliseconds; {@link #onCapture} only
 * takes a reference to the captured buffer.
 *
 * The three hidden-API calls are the exception to the "do not block" rule: each one starts a short
 * native thread, and the runtime has to attach it to the VM first.
 */
final class Native {
    private Native() {}

    static native boolean init(String modelPath, int width, int height,
                               int generationCount, float flowScale, int performance, int fp16);

    static native void setSurface(Surface surface, int width, int height);

    static native void clearSurface();

    static native void onCapture(HardwareBuffer buffer, long timestampNs);

    static native String diagnostics();

    /** Why the last native call failed, or "" — a JNI call cannot throw across the boundary. */
    static native String lastError();

    /**
     * Widens ART's hidden-API exemptions ({@code VMRuntime#setHiddenApiExemptions({"L"})}) from a
     * thread with no Java frames; false when the platform refuses.
     */
    static native boolean exemptHiddenApis();

    /** Hidden {@code ViewRootImpl#getSurfaceControl()} fetched past the non-SDK blocklist, or null. */
    static native Method windowSurfaceControlMethod();

    /** Hidden {@code SurfaceControl.Transaction#setSkipScreenshot(SurfaceControl, boolean)}, or null. */
    static native Method setSkipScreenshotMethod();

    /** Why the hidden-API lookups failed, or "". */
    static native String hiddenApiDiagnostics();

    static native void shutdown();

    static {
        System.loadLibrary("bhoverlay");
    }
}
