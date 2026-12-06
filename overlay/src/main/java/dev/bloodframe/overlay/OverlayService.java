package dev.bloodframe.overlay;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.graphics.PixelFormat;
import android.graphics.Region;
import android.graphics.SurfaceTexture;
import android.hardware.HardwareBuffer;
import android.hardware.display.VirtualDisplay;
import android.media.Image;
import android.media.ImageReader;
import android.media.projection.MediaProjection;
import android.media.projection.MediaProjectionManager;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.IBinder;
import android.os.Looper;
import android.os.SystemClock;
import android.view.Gravity;
import android.view.Surface;
import android.view.SurfaceControl;
import android.view.TextureView;
import android.view.View;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.Toast;

import java.lang.reflect.Field;
import java.lang.reflect.Method;

/**
 * Owns the capture and the overlay. The captured app renders normally; each captured buffer is handed
 * to libbhoverlay.so (MAKO-FG), and the generated frames are drawn into a fullscreen overlay window
 * that does not take touches, so input still reaches the app below.
 *
 * The overlay is a TextureView (a child SurfaceView would not inherit the window's exclusion flag) and
 * is excluded from the capture itself with the hidden SurfaceFlinger flag eSkipScreenshot:
 *   - PRIVATE_FLAG_EXCLUDE_FROM_SCREEN_CAPTURE (0x00080000) on the window params, API 31+;
 *   - SurfaceControl.Transaction#setSkipScreenshot(true) on the window's root SurfaceControl, API 29+.
 * That is what lets whole-screen MediaProjection work on Android 10-13: the capture sees the app
 * underneath instead of this overlay. Android 14+ additionally offers single-app capture, which
 * excludes the overlay by construction.
 */
public final class OverlayService extends Service {
    static final String EXTRA_RESULT_CODE = "result_code";
    static final String EXTRA_DATA = "data";
    static final String EXTRA_GENERATION = "generation";
    static final String EXTRA_FLOW = "flow";
    static final String EXTRA_PERFORMANCE = "performance";
    static final String EXTRA_FP16 = "fp16";
    static final String ACTION_STOP = "dev.bloodframe.overlay.action.STOP";

    static volatile String lastStatus = "not running";
    /** True once the overlay is known to be excluded from the capture (private flag or skip-screenshot). */
    static volatile boolean captureExclusionOk = false;

    private static final String CHANNEL = "framegen";
    private static final int NOTIFICATION_ID = 1;
    /** WindowManager.LayoutParams private flag 1 << 1, set by AOSP's own OverlayDisplayWindow. */
    private static final int PRIVATE_FLAG_FORCE_HARDWARE_ACCELERATED = 0x00000002;
    private static final int PRIVATE_FLAG_EXCLUDE_FROM_SCREEN_CAPTURE = 0x00080000;

    private MediaProjection projection;
    private VirtualDisplay virtualDisplay;
    private ImageReader reader;
    private WindowManager windowManager;
    private FrameLayout overlayRoot;
    private TextureView overlayTexture;
    private Surface overlaySurface;
    private HandlerThread captureThread;
    private Handler captureHandler;
    private int width;
    private int height;
    private boolean running;
    private volatile boolean destroyed;
    private volatile long lastFrameMs;

    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    /** Hides the overlay when the captured app stops producing frames, so it cannot freeze on screen. */
    private final Runnable watchdog = new Runnable() {
        @Override
        public void run() {
            if (!running) {
                return;
            }
            boolean fresh = SystemClock.elapsedRealtime() - lastFrameMs < 1500;
            if (overlayRoot != null) {
                overlayRoot.setVisibility(fresh ? View.VISIBLE : View.INVISIBLE);
            }
            try {
                String nativeError = Native.lastError();
                if (nativeError != null && !nativeError.isEmpty()) {
                    lastStatus = "native error: " + nativeError;
                }
            } catch (Throwable ignored) {
                // The engine is gone; onDestroy is already running.
            }
            mainHandler.postDelayed(this, 400);
        }
    };
    /** Pulls the latest SurfaceTexture frame into the TextureView on devices where updates stall. */
    private final Runnable redraw = new Runnable() {
        @Override
        public void run() {
            if (!running) {
                return;
            }
            if (overlayTexture != null) {
                overlayTexture.invalidate();
            }
            mainHandler.postDelayed(this, 8);
        }
    };

    @Override
    public void onCreate() {
        super.onCreate();
        NotificationManager manager = getSystemService(NotificationManager.class);
        NotificationChannel channel = new NotificationChannel(CHANNEL, "Frame generation",
                NotificationManager.IMPORTANCE_LOW);
        manager.createNotificationChannel(channel);
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        if (intent != null && ACTION_STOP.equals(intent.getAction())) {
            stopSelf();
            return START_NOT_STICKY;
        }
        Notification notification = new Notification.Builder(this, CHANNEL)
                .setContentTitle("Bloodframe Overlay")
                .setContentText("Generating frames with MAKO-FG — tap Stop to end")
                .setSmallIcon(android.R.drawable.ic_media_play)
                .setOngoing(true)
                .setContentIntent(PendingIntent.getActivity(this, 2,
                        new Intent(this, MainActivity.class).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK),
                        PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE))
                .addAction(android.R.drawable.ic_media_pause, "Stop",
                        PendingIntent.getService(this, 1,
                                new Intent(this, OverlayService.class).setAction(ACTION_STOP),
                                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE))
                .build();
        startForeground(NOTIFICATION_ID, notification,
                ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION);

        if (intent == null || intent.getParcelableExtra(EXTRA_DATA) == null) {
            stopSelf();
            return START_NOT_STICKY;
        }
        if (running) {
            return START_NOT_STICKY;
        }
        try {
            start(intent);
        } catch (Throwable t) {
            lastStatus = "failed: " + describe(t);
            Toast.makeText(this, lastStatus, Toast.LENGTH_LONG).show();
            stopSelf();
        }
        return START_NOT_STICKY;
    }

    /** The message a throwable should show; a JNI UnsatisfiedLinkError has none. */
    private static String describe(Throwable t) {
        String message = t.getMessage();
        return message == null || message.isEmpty() ? t.toString() : message;
    }

    /** Reports a runtime failure and stops, so a broken overlay does not stay on screen. */
    private void fail(String message) {
        lastStatus = "failed: " + message;
        Toast.makeText(this, lastStatus, Toast.LENGTH_LONG).show();
        mainHandler.post(this::stopSelf);
    }

    private void start(Intent intent) {
        destroyed = false;
        MediaProjectionManager manager =
                (MediaProjectionManager) getSystemService(MEDIA_PROJECTION_SERVICE);
        int resultCode = intent.getIntExtra(EXTRA_RESULT_CODE, 0);
        Intent data = intent.getParcelableExtra(EXTRA_DATA);
        int generation = Math.max(1, Math.min(3, intent.getIntExtra(EXTRA_GENERATION, 1)));
        float flow = intent.getFloatExtra(EXTRA_FLOW, 0.5f);
        int performance = intent.getIntExtra(EXTRA_PERFORMANCE, 1);
        int fp16 = intent.getIntExtra(EXTRA_FP16, 0);

        windowManager = (WindowManager) getSystemService(WINDOW_SERVICE);
        android.util.DisplayMetrics metrics = new android.util.DisplayMetrics();
        windowManager.getDefaultDisplay().getRealMetrics(metrics);
        width = metrics.widthPixels & ~1;   // the library takes even dimensions best
        height = metrics.heightPixels & ~1;
        int dpi = metrics.densityDpi;

        String modelPath = ModelFetcher.modelDir(this).getAbsolutePath();
        if (!Native.init(modelPath, width, height, generation, flow, performance, fp16)) {
            String detail = Native.lastError();
            throw new IllegalStateException("MAKO-FG init failed"
                    + (detail == null || detail.isEmpty() ? " (see logcat, tag bhoverlay)" : ": " + detail));
        }

        captureThread = new HandlerThread("capture");
        captureThread.start();
        captureHandler = new Handler(captureThread.getLooper());

        projection = manager.getMediaProjection(resultCode, data);
        projection.registerCallback(new MediaProjection.Callback() {
            @Override
            public void onStop() {
                stopSelf();
            }
        }, captureHandler);

        reader = ImageReader.newInstance(width, height, PixelFormat.RGBA_8888, 3,
                HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE);
        reader.setOnImageAvailableListener(r -> {
            Image image = null;
            try {
                image = r.acquireLatestImage();
            } catch (IllegalStateException ignored) {
                return;
            }
            if (image == null) {
                return;
            }
            lastFrameMs = SystemClock.elapsedRealtime();
            try {
                HardwareBuffer buffer = image.getHardwareBuffer();
                if (buffer != null) {
                    Native.onCapture(buffer, image.getTimestamp());
                }
            } catch (Throwable t) {
                // A failed JNI call must not take the whole process (and the game) down with it.
                fail("capture: " + describe(t));
            } finally {
                image.close();
            }
        }, captureHandler);

        // flags=0: mirror the physical display. AUTO_MIRROR creates a secondary logical display and on
        // some GPUs feeds the overlay back into the capture, which is exactly what we avoid here.
        captureExclusionOk = false;
        virtualDisplay = projection.createVirtualDisplay("bloodframe-capture", width, height, dpi,
                0, reader.getSurface(), null, captureHandler);

        createOverlay();
        lastFrameMs = SystemClock.elapsedRealtime();
        mainHandler.postDelayed(watchdog, 500);
        mainHandler.postDelayed(redraw, 8);
        running = true;
        lastStatus = "running: " + width + "x" + height + ", " + (generation + 1) + "x";
    }

    /**
     * Fullscreen transparent overlay. The TextureView draws into the window's own hardware layer, so
     * excluding the window from capture also excludes every generated frame drawn here.
     */
    private void createOverlay() {
        overlayRoot = new FrameLayout(this);
        overlayTexture = new TextureView(this);
        overlayTexture.setOpaque(false);
        overlayRoot.addView(overlayTexture, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));

        WindowManager.LayoutParams params = new WindowManager.LayoutParams(
                WindowManager.LayoutParams.MATCH_PARENT,
                WindowManager.LayoutParams.MATCH_PARENT,
                WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL
                        | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN
                        | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS
                        | WindowManager.LayoutParams.FLAG_HARDWARE_ACCELERATED
                        | WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON,
                PixelFormat.TRANSLUCENT);
        params.gravity = Gravity.TOP | Gravity.START;
        params.layoutInDisplayCutoutMode =
                WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
        params.preferredDisplayModeId = bestMode(windowManager.getDefaultDisplay());

        boolean flagApplied = applyPrivateFlags(params);

        overlayTexture.setSurfaceTextureListener(new TextureView.SurfaceTextureListener() {
            @Override
            public void onSurfaceTextureAvailable(SurfaceTexture surfaceTexture, int w, int h) {
                if (destroyed) {
                    return;
                }
                try {
                    if (overlaySurface != null) {
                        Native.clearSurface();
                        overlaySurface.release();
                    }
                    overlaySurface = new Surface(surfaceTexture);
                    Native.setSurface(overlaySurface, width, height);
                    applySkipScreenshot(overlayRoot);
                    ensurePassThrough();
                } catch (Throwable t) {
                    fail("overlay surface: " + describe(t));
                }
            }

            @Override
            public void onSurfaceTextureSizeChanged(SurfaceTexture surfaceTexture, int w, int h) {
                if (destroyed || overlaySurface == null) {
                    return;
                }
                // A size change (120 Hz mode switch, rotation, second display) re-creates the buffer
                // queue; the engine must rebuild its EGLSurface instead of drawing into the old one.
                try {
                    Native.setSurface(overlaySurface, w, h);
                } catch (Throwable t) {
                    fail("overlay resize: " + describe(t));
                }
            }

            @Override
            public boolean onSurfaceTextureDestroyed(SurfaceTexture surfaceTexture) {
                if (!destroyed) {
                    try {
                        Native.clearSurface();
                    } catch (Throwable ignored) {
                        // the engine is already gone
                    }
                }
                if (overlaySurface != null) {
                    overlaySurface.release();
                    overlaySurface = null;
                }
                return true;
            }

            @Override
            public void onSurfaceTextureUpdated(SurfaceTexture surfaceTexture) {
            }
        });

        overlayRoot.addOnAttachStateChangeListener(new View.OnAttachStateChangeListener() {
            @Override
            public void onViewAttachedToWindow(View v) {
                applySkipScreenshot(overlayRoot);
                ensurePassThrough();
            }

            @Override
            public void onViewDetachedFromWindow(View v) {
            }
        });

        windowManager.addView(overlayRoot, params);

        for (int delay : new int[]{100, 600, 1500}) {
            mainHandler.postDelayed(this::ensurePassThrough, delay);
        }

        // The window's SurfaceControl only exists after relayout, so retry the exclusion call.
        for (int delay : new int[]{50, 200, 600, 1200}) {
            mainHandler.postDelayed(() -> applySkipScreenshot(overlayRoot), delay);
        }
        if (flagApplied) {
            captureExclusionOk = true;
        }
        if (Build.VERSION.SDK_INT < 34) {
            // Without exclusion the capture sees this overlay and feeds it back into itself forever.
            mainHandler.postDelayed(() -> {
                if (running && !captureExclusionOk) {
                    lastStatus = "this device blocks excluding the overlay from whole-screen capture, "
                            + "so frame generation would feed back into itself";
                    Toast.makeText(this, lastStatus, Toast.LENGTH_LONG).show();
                    stopSelf();
                }
            }, 2500);
        }
    }

    /**
     * Private window flags set before the window is added:
     *   - PRIVATE_FLAG_FORCE_HARDWARE_ACCELERATED (1 << 1): a window added by a service is not
     *     hardware accelerated by default. A TextureView without a hardware layer draws nothing
     *     (surfaceTexture logs a warning and shows black), which is what made generation appear to
     *     fail on the AYN Thor. AOSP's own OverlayDisplayWindow sets the same flag for this reason.
     *   - PRIVATE_FLAG_EXCLUDE_FROM_SCREEN_CAPTURE (0x00080000, API 31+): keeps the window out of a
     *     whole-screen VirtualDisplay.
     * Returns whether the capture-exclusion flag was applied.
     */
    private boolean applyPrivateFlags(WindowManager.LayoutParams params) {
        boolean excluded = false;
        try {
            Field field = WindowManager.LayoutParams.class.getDeclaredField("privateFlags");
            field.setAccessible(true);
            int value = field.getInt(params) | PRIVATE_FLAG_FORCE_HARDWARE_ACCELERATED;
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                value |= PRIVATE_FLAG_EXCLUDE_FROM_SCREEN_CAPTURE;
                excluded = true;
            }
            field.setInt(params, value);
        } catch (Throwable ignored) {
            // The exclusion also comes from setSkipScreenshot; acceleration is lost only here.
        }
        return excluded;
    }

    /**
     * Hidden SurfaceControl.Transaction#setSkipScreenshot on the window's root SurfaceControl. The
     * layer keeps rendering on the physical display but is skipped when SurfaceFlinger composes a
     * VirtualDisplay (MediaProjection).
     */
    private boolean applySkipScreenshot(View view) {
        try {
            Object viewRootImpl = invokeHidden(view, "getViewRootImpl");
            if (viewRootImpl == null) {
                return false;
            }
            SurfaceControl surfaceControl = null;
            try {
                Object value = invokeHidden(viewRootImpl, "getSurfaceControl");
                if (value instanceof SurfaceControl) {
                    surfaceControl = (SurfaceControl) value;
                }
            } catch (Throwable ignored) {
                // fall through to the field search
            }
            if (surfaceControl == null) {
                Class<?> type = viewRootImpl.getClass();
                while (type != null && surfaceControl == null) {
                    for (Field field : type.getDeclaredFields()) {
                        if (SurfaceControl.class.isAssignableFrom(field.getType())) {
                            field.setAccessible(true);
                            Object value = field.get(viewRootImpl);
                            if (value instanceof SurfaceControl) {
                                surfaceControl = (SurfaceControl) value;
                                break;
                            }
                        }
                    }
                    type = type.getSuperclass();
                }
            }
            if (surfaceControl == null) {
                return false;
            }
            SurfaceControl.Transaction transaction = new SurfaceControl.Transaction();
            Method method = SurfaceControl.Transaction.class.getDeclaredMethod(
                    "setSkipScreenshot", SurfaceControl.class, boolean.class);
            method.setAccessible(true);
            method.invoke(transaction, surfaceControl, true);
            transaction.apply();
            captureExclusionOk = true;
            return true;
        } catch (Throwable ignored) {
            return false;
        }
    }

    /**
     * Publishes an empty touchable region on the overlay's root surface, so input falls through to the
     * app underneath without FLAG_NOT_TOUCHABLE (which triggers Android 12+'s untrusted-overlay clamp).
     */
    private boolean installEmptyTouchableRegion(View view) {
        try {
            Object root = invokeHidden(view, "getRootSurfaceControl");
            if (root == null) {
                return false;
            }
            Method method = findMethod(root.getClass(), "setTouchableRegion", Region.class);
            if (method == null) {
                return false;
            }
            method.setAccessible(true);
            method.invoke(root, new Region());
            return true;
        } catch (Throwable ignored) {
            return false;
        }
    }

    /** Falls back to FLAG_NOT_TOUCHABLE only if the empty touchable region cannot be installed. */
    private void ensurePassThrough() {
        if (overlayRoot == null || installEmptyTouchableRegion(overlayRoot)) {
            return;
        }
        try {
            WindowManager.LayoutParams params =
                    (WindowManager.LayoutParams) overlayRoot.getLayoutParams();
            if ((params.flags & WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE) == 0) {
                params.flags |= WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE;
                windowManager.updateViewLayout(overlayRoot, params);
            }
        } catch (Throwable ignored) {
            // The window is already gone.
        }
    }

    private static Method findMethod(Class<?> type, String name, Class<?>... args) {
        Class<?> current = type;
        while (current != null) {
            try {
                Method method = current.getDeclaredMethod(name, args);
                method.setAccessible(true);
                return method;
            } catch (NoSuchMethodException ignored) {
                current = current.getSuperclass();
            }
        }
        return null;
    }

    private static Object invokeHidden(Object target, String name) throws Exception {
        Class<?> type = target.getClass();
        while (type != null) {
            try {
                Method method = type.getDeclaredMethod(name);
                method.setAccessible(true);
                return method.invoke(target);
            } catch (NoSuchMethodException ignored) {
                type = type.getSuperclass();
            }
        }
        return null;
    }

    /**
     * The fastest display mode at the current resolution, so there are vsyncs to put generated frames
     * into without changing the size the capture and the library were set up for.
     */
    private int bestMode(android.view.Display display) {
        android.view.Display.Mode current = display.getMode();
        android.view.Display.Mode best = current;
        for (android.view.Display.Mode mode : display.getSupportedModes()) {
            if (mode.getPhysicalWidth() == current.getPhysicalWidth()
                    && mode.getPhysicalHeight() == current.getPhysicalHeight()
                    && mode.getRefreshRate() > best.getRefreshRate()) {
                best = mode;
            }
        }
        return best.getModeId();
    }

    @Override
    public void onDestroy() {
        running = false;
        destroyed = true;
        mainHandler.removeCallbacks(watchdog);
        mainHandler.removeCallbacks(redraw);
        // Stop feeding the engine before anything is torn down: the render thread must not be inside
        // eglSwapBuffers on a surface whose window is released, and the library must not still be
        // producing frames when shutdown() runs.
        if (reader != null) {
            reader.setOnImageAvailableListener(null, null);
            reader.close();
            reader = null;
        }
        if (virtualDisplay != null) {
            virtualDisplay.release();
            virtualDisplay = null;
        }
        if (projection != null) {
            projection.stop();
            projection = null;
        }
        if (overlayRoot != null) {
            try {
                if (windowManager != null) {
                    windowManager.removeView(overlayRoot);
                }
            } catch (Throwable ignored) {
                // already detached
            }
            overlayRoot = null;
            overlayTexture = null;
        }
        if (overlaySurface != null) {
            overlaySurface.release();
            overlaySurface = null;
        }
        try {
            Native.clearSurface();
            Native.shutdown();
        } catch (Throwable t) {
            lastStatus = "stop error: " + describe(t);
        }
        if (captureThread != null) {
            captureThread.quitSafely();
            captureThread = null;
        }
        if (!lastStatus.startsWith("failed") && !lastStatus.startsWith("stop error")) {
            lastStatus = "stopped";
        }
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
