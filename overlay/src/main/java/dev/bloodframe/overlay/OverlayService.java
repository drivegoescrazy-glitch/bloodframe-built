package dev.bloodframe.overlay;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.graphics.PixelFormat;
import android.hardware.HardwareBuffer;
import android.hardware.display.DisplayManager;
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
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.WindowManager;
import android.widget.Toast;

/**
 * Owns the capture and the overlay. The captured app renders normally; each captured buffer is handed
 * to libbhoverlay.so (MAKO-FG), and the generated frames are drawn into a fullscreen overlay window
 * that ignores touches, so input still reaches the app below.
 *
 * Android 14 single-app capture is used so this overlay is not part of what is captured.
 */
public final class OverlayService extends Service implements SurfaceHolder.Callback {
    static final String EXTRA_RESULT_CODE = "result_code";
    static final String EXTRA_DATA = "data";
    static final String EXTRA_GENERATION = "generation";
    static final String EXTRA_FLOW = "flow";
    static final String EXTRA_PERFORMANCE = "performance";
    static final String EXTRA_FP16 = "fp16";
    static final String ACTION_STOP = "dev.bloodframe.overlay.action.STOP";

    static volatile String lastStatus = "not running";

    private static final String CHANNEL = "framegen";
    private static final int NOTIFICATION_ID = 1;

    private MediaProjection projection;
    private VirtualDisplay virtualDisplay;
    private ImageReader reader;
    private WindowManager windowManager;
    private SurfaceView overlayView;
    private HandlerThread captureThread;
    private Handler captureHandler;
    private int width;
    private int height;
    private boolean running;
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
            if (overlayView != null) {
                overlayView.setVisibility(fresh ? android.view.View.VISIBLE : android.view.View.INVISIBLE);
            }
            mainHandler.postDelayed(this, 400);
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
        } catch (Exception e) {
            lastStatus = "failed: " + e;
            Toast.makeText(this, lastStatus, Toast.LENGTH_LONG).show();
            stopSelf();
        }
        return START_NOT_STICKY;
    }

    private void start(Intent intent) {
        if (Build.VERSION.SDK_INT < 34) {
            lastStatus = "frame generation needs Android 14+ (single-app capture)";
            stopSelf();
            return;
        }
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
            throw new IllegalStateException("bb_lsfg_init_v2 failed; see logcat (bhoverlay)");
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
            } finally {
                image.close();
            }
        }, captureHandler);

        virtualDisplay = projection.createVirtualDisplay("bloodframe-capture", width, height, dpi,
                DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR, reader.getSurface(), null,
                captureHandler);

        overlayView = new SurfaceView(this);
        overlayView.getHolder().addCallback(this);
        WindowManager.LayoutParams params = new WindowManager.LayoutParams(
                WindowManager.LayoutParams.MATCH_PARENT,
                WindowManager.LayoutParams.MATCH_PARENT,
                WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE
                        | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN
                        | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS,
                PixelFormat.OPAQUE);
        params.gravity = Gravity.TOP | Gravity.START;
        params.layoutInDisplayCutoutMode =
                WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
        params.preferredDisplayModeId = bestMode(windowManager.getDefaultDisplay());
        windowManager.addView(overlayView, params);
        lastFrameMs = SystemClock.elapsedRealtime();
        mainHandler.postDelayed(watchdog, 500);
        running = true;
        lastStatus = "running: " + width + "x" + height + ", " + (generation + 1) + "x";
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
    public void surfaceCreated(SurfaceHolder holder) {
        Native.setSurface(holder.getSurface(), width, height);
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int w, int h) {
        Native.setSurface(holder.getSurface(), w, h);
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        Native.clearSurface();
    }

    @Override
    public void onDestroy() {
        running = false;
        mainHandler.removeCallbacks(watchdog);
        Native.clearSurface();
        Native.shutdown();
        if (overlayView != null) {
            try {
                windowManager.removeView(overlayView);
            } catch (Exception ignored) {
                // already detached
            }
            overlayView = null;
        }
        if (reader != null) {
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
        if (captureThread != null) {
            captureThread.quitSafely();
            captureThread = null;
        }
        lastStatus = "stopped";
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
