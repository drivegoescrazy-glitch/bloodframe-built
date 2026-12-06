package dev.bloodframe.overlay;

import android.Manifest;
import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.graphics.Color;
import android.media.projection.MediaProjectionConfig;
import android.media.projection.MediaProjectionManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.view.Gravity;
import android.view.View;
import android.widget.AdapterView;
import android.widget.ArrayAdapter;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.Spinner;
import android.widget.TextView;
import android.widget.Toast;

import java.util.ArrayList;
import java.util.List;

/**
 * Setup screen: draw-over-apps permission, the external MAKO-FG model, the target app, and the media
 * projection consent. The actual work happens in {@link OverlayService}.
 */
public final class MainActivity extends Activity {
    private static final int REQ_CAPTURE = 1001;
    private static final int REQ_OVERLAY = 1002;

    private TextView status;
    private Spinner appSpinner;
    private final List<String> appLabels = new ArrayList<>();
    private final List<String> appPackages = new ArrayList<>();
    private String targetPackage;
    private int generationCount = 1; // 1 => 2x, 2 => 3x, 3 => 4x

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(true);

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
                + "Select the app you want below; Start opens it and begins generation. Android's "
                + "capture dialog must confirm the target, so choose the same app there. The overlay "
                + "never takes touches: scrolling, taps and gestures still reach the app underneath.\n\n"
                + "Frame generation requires Android 14+ (single-app capture). This APK installs on "
                + "Android 10+ so older devices no longer fail with “There was a problem parsing the "
                + "package”; on those it opens and explains that it cannot run.");
        about.setTextSize(14);
        about.setPadding(0, pad / 2, 0, pad);
        root.addView(about);

        status = new TextView(this);
        status.setTextSize(14);
        status.setPadding(0, 0, 0, pad);
        root.addView(status);

        root.addView(button("1. Allow drawing over other apps", v -> requestOverlay()));
        root.addView(button("2. Download MAKO-FG model (external, CC BY-NC 4.0)", v -> downloadModel()));

        TextView appLabel = new TextView(this);
        appLabel.setText("3. Target app (opened when generation starts)");
        appLabel.setPadding(0, pad, 0, 0);
        root.addView(appLabel);

        appSpinner = new Spinner(this);
        loadLaunchableApps();
        ArrayAdapter<String> appAdapter = new ArrayAdapter<>(this,
                android.R.layout.simple_spinner_item, appLabels);
        appAdapter.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);
        appSpinner.setAdapter(appAdapter);
        appSpinner.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
            @Override
            public void onItemSelected(AdapterView<?> parent, View view, int position, long id) {
                if (position >= 0 && position < appPackages.size()) {
                    targetPackage = appPackages.get(position);
                }
            }

            @Override
            public void onNothingSelected(AdapterView<?> parent) {
            }
        });
        root.addView(appSpinner);

        TextView captureNote = new TextView(this);
        captureNote.setText("Android asks which app to capture in its own dialog; pick the app "
                + "selected above. The overlay ignores touch, so you can scroll and tap in the app "
                + "while frames are generated.");
        captureNote.setTextSize(12);
        captureNote.setPadding(0, pad / 2, 0, 0);
        root.addView(captureNote);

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

        root.addView(button("4. Start frame generation", v -> startCapture()));
        root.addView(button("Stop", v -> stopService(new Intent(this, OverlayService.class))));

        scroll.addView(root);
        setContentView(scroll);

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

    /** Every app with a launcher entry, so the user can pick the frame-generation target here. */
    private void loadLaunchableApps() {
        PackageManager manager = getPackageManager();
        Intent launcher = new Intent(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER);
        List<ResolveInfo> resolved = manager.queryIntentActivities(launcher, 0);
        List<String[]> apps = new ArrayList<>();
        for (ResolveInfo info : resolved) {
            String pkg = info.activityInfo.packageName;
            if (pkg.equals(getPackageName())) {
                continue;
            }
            boolean seen = false;
            for (String[] existing : apps) {
                if (existing[0].equals(pkg)) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                apps.add(new String[]{pkg, info.loadLabel(manager).toString()});
            }
        }
        apps.sort((a, b) -> a[1].compareToIgnoreCase(b[1]));
        appLabels.clear();
        appPackages.clear();
        for (String[] app : apps) {
            appPackages.add(app[0]);
            appLabels.add(app[1]);
        }
        if (appLabels.isEmpty()) {
            appLabels.add("(no launchable apps found)");
            appPackages.add("");
        }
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
            status.setText("Frame generation needs Android 14+ (single-app capture)");
            new AlertDialog.Builder(this)
                    .setTitle("Android 14+ required")
                    .setMessage("Single-app capture was added in Android 14. Android "
                            + Build.VERSION.RELEASE + " can only capture the whole display, which would "
                            + "record this overlay and feed it back into itself, so frame generation "
                            + "cannot run here. The APK installs and the rest of the app works, but the "
                            + "overlay needs Android 14 or newer (or root/system privileges).")
                    .setPositiveButton("OK", null)
                    .show();
            return;
        }
        if (targetPackage == null || targetPackage.isEmpty()) {
            Toast.makeText(this, "Select a target app first", Toast.LENGTH_LONG).show();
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

    /** Brings the chosen app to the front once capture has started, so frames begin immediately. */
    private void launchTarget() {
        if (targetPackage == null || targetPackage.isEmpty()) {
            return;
        }
        Intent launch = getPackageManager().getLaunchIntentForPackage(targetPackage);
        if (launch == null) {
            return;
        }
        launch.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        new Handler(Looper.getMainLooper()).postDelayed(() -> {
            try {
                startActivity(launch);
            } catch (Exception ignored) {
                // The app vanished between selection and start.
            }
        }, 600);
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
            launchTarget();
            Toast.makeText(this, "Frame generation started — opening the selected app",
                    Toast.LENGTH_LONG).show();
        } else if (requestCode == REQ_CAPTURE) {
            Toast.makeText(this, "Screen capture was not allowed", Toast.LENGTH_LONG).show();
        }
    }
}
