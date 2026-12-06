package dev.bloodframe.overlay;

import android.hardware.HardwareBuffer;
import android.view.Surface;

/**
 * The JNI bridge to libbhoverlay.so, which drives libbloodframe.so (MAKO-FG) and draws the result
 * into the overlay's Surface with GLES.
 *
 * All calls except {@link #onCapture} may block for a few milliseconds; {@link #onCapture} only
 * takes a reference to the captured buffer.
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

    static native void shutdown();

    static {
        System.loadLibrary("bhoverlay");
    }
}
