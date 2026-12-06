package dev.bloodframe.overlay;

import android.Manifest;
import android.app.Activity;
import android.content.Intent;
import android.graphics.Color;
import android.media.projection.MediaProjectionConfig;
import android.media.projection.MediaProjectionManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.provider.Settings;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.TextView;
import android.widget.Toast;

/**
 * Setup screen: draw-over-apps permission, the external MAKO-FG model, and the media projection
 * consent. The actual work happens in {@link OverlayService}.
 */
public final class MainActivity extends Activity {
    private static final int REQ_CAPTURE = 1001;
    private static final int REQ_OVERLAY = 1002;

    private TextView status;
    private int generationCount = 1; // 1 => 2x, 2 => 3x, 3 => 4x

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        int pad = (int) (16 * getResources().getDisplayMetrics().density);
        root.setPadding(pad, pad, pad, pad);

        TextView title = new TextView(this);
        title.setText("Bloodframe Overlay");
        title.setTextSize(22);
        title.setGravity(Gravity.START);
        root.addView(title);

        TextView about = new TextView(this);
        about.setText("Generates frames for another app through MediaProjection and a fullscreen "
                + "non-touchable overlay, using the MAKO-FG backend of libbloodframe.so. It does not "
                + "inject into or modify the captured app.\n\n"
                + "Frame generation requires Android 14+ (single-app capture). This APK installs on "
                + "Android 10+ so older devices no longer fail with “There was a problem parsing the "
                + "package”; on those it opens and explains that it cannot run. On Android 14+, in the "
                + "capture dialog choose “A single app” and pick the game (whole-screen capture would "
                + "record this overlay itself). Touch input still reaches the game underneath.");
        about.setTextSize(14);
        about.setPadding(0, pad / 2, 0, pad);
        root.addView(about);

        status = new TextView(this);
        status.setTextSize(14);
        status.setPadding(0, 0, 0, pad);
        root.addView(status);

        root.addView(button("1. Allow drawing over other apps", v -> requestOverlay()));
        root.addView(button("2. Download MAKO-FG model (external, CC BY-NC 4.0)", v -> downloadModel()));

        TextView multLabel = new TextView(this);
        multLabel.setText("Generated frames per real frame");
        multLabel.setPadding(0, pad, 0, 0);
        root.addView(multLabel);

        RadioGroup group = new RadioGroup(this);
        group.setOrientation(RadioGroup.HORIZONTAL);
        String[] labels = {"2x", "3x", "4x"};
        for (int i = 0; i < labels.length; i++) {
            RadioButton button = new RadioButton(this);
            button.setText(labels[i]);
            button.setId(View.generateViewId());
            button.setTag(i);
            group.addView(button);
            if (i == 0) {
                button.setChecked(true);
            }
        }
        group.setOnCheckedChangeListener((g, checkedId) -> {
            View checked = g.findViewById(checkedId);
            if (checked != null) {
                generationCount = (Integer) checked.getTag();
            }
        });
        root.addView(group);

        root.addView(button("3. Start frame generation", v -> startCapture()));
        root.addView(button("Stop", v -> stopService(new Intent(this, OverlayService.class))));

        setContentView(root);

        if (Build.VERSION.SDK_INT >= 33) {
            requestPermissions(new String[]{Manifest.permission.POST_NOTIFICATIONS}, 1);
        }
        updateStatus();
    }

    @Override
    protected void onResume() {
        super.onResume();
        updateStatus();
    }

    private Button button(String text, View.OnClickListener listener) {
        Button button = new Button(this);
        button.setText(text);
        button.setAllCaps(false);
        button.setOnClickListener(listener);
        return button;
    }

    private void updateStatus() {
        boolean overlay = Settings.canDrawOverlays(this);
        boolean model = ModelFetcher.isInstalled(this);
        status.setText("Overlay permission: " + (overlay ? "granted" : "missing")
                + "\nModel: " + (model ? "installed" : "not downloaded")
                + "\n" + (Build.VERSION.SDK_INT >= 34 ? OverlayService.lastStatus
                        : "Frame generation needs Android 14+ (this device is Android "
                                + Build.VERSION.RELEASE + ")"));
        status.setTextColor(overlay && model ? Color.parseColor("#2E7D32") : Color.parseColor("#B26A00"));
    }

    private void requestOverlay() {
        if (Settings.canDrawOverlays(this)) {
            updateStatus();
            return;
        }
        startActivityForResult(new Intent(Settings.ACTION_MANAGE_OVERLAY_PERMISSION,
                Uri.parse("package:" + getPackageName())), REQ_OVERLAY);
    }

    private void downloadModel() {
        status.setText("Fetching the pinned MAKO-FG V1.24 release…");
        ModelFetcher.fetch(this, new ModelFetcher.Progress() {
            @Override
            public void onProgress(String message) {
                runOnUiThread(() -> status.setText(message));
            }

            @Override
            public void onDone(boolean ok, String message) {
                runOnUiThread(() -> {
                    status.setText(message);
                    Toast.makeText(MainActivity.this, message, Toast.LENGTH_LONG).show();
                    updateStatus();
                });
            }
        });
    }

    private void startCapture() {
        if (Build.VERSION.SDK_INT < 34) {
            String message = "Frame generation needs Android 14+ (single-app capture); this device is Android "
                    + Build.VERSION.RELEASE;
            status.setText(message);
            Toast.makeText(this, message, Toast.LENGTH_LONG).show();
            return;
        }
        if (!Settings.canDrawOverlays(this)) {
            Toast.makeText(this, "Grant “display over other apps” first", Toast.LENGTH_LONG).show();
            requestOverlay();
            return;
        }
        if (!ModelFetcher.isInstalled(this)) {
            Toast.makeText(this, "Download the MAKO-FG model first", Toast.LENGTH_LONG).show();
            return;
        }
        MediaProjectionManager manager =
                (MediaProjectionManager) getSystemService(MEDIA_PROJECTION_SERVICE);
        // API 34: let the user pick single-app capture, so the overlay is not recorded into itself.
        startActivityForResult(
                manager.createScreenCaptureIntent(MediaProjectionConfig.createConfigForUserChoice()),
                REQ_CAPTURE);
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQ_OVERLAY) {
            updateStatus();
            return;
        }
        if (requestCode == REQ_CAPTURE && resultCode == RESULT_OK && data != null) {
            Intent service = new Intent(this, OverlayService.class)
                    .putExtra(OverlayService.EXTRA_RESULT_CODE, resultCode)
                    .putExtra(OverlayService.EXTRA_DATA, data)
                    .putExtra(OverlayService.EXTRA_GENERATION, generationCount)
                    .putExtra(OverlayService.EXTRA_FLOW, 0.5f)
                    .putExtra(OverlayService.EXTRA_PERFORMANCE, 1)
                    .putExtra(OverlayService.EXTRA_FP16, 0);
            startForegroundService(service);
            Toast.makeText(this, "Frame generation started — switch to the captured app",
                    Toast.LENGTH_LONG).show();
        } else if (requestCode == REQ_CAPTURE) {
            Toast.makeText(this, "Screen capture was not allowed", Toast.LENGTH_LONG).show();
        }
    }
}
