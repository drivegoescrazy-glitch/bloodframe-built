package dev.bloodframe.overlay;

import android.content.Context;
import android.content.res.AssetManager;

import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.security.MessageDigest;
import java.util.Iterator;

/**
 * Downloads the MAKO-FG V1.24 files from the pinned Hugging Face revision in assets/release.json,
 * checks every SHA-256 before installing it and keeps the original licence. The model is not part of
 * the APK: it is CC BY-NC 4.0 (MAKO FG by Eugenio Segala) and stays external, exactly like the
 * library's own scripts/fetch_mako_model.py.
 */
final class ModelFetcher {
    interface Progress {
        void onProgress(String message);

        void onDone(boolean ok, String message);
    }

    private static final String REPO_ROOT = "https://huggingface.co/";

    private ModelFetcher() {}

    /** The model directory (what bb_lsfg_init_v2 wants as model_path) or null when not installed. */
    static File modelDir(Context context) {
        return new File(new File(context.getFilesDir(), "mako-fg"), "model");
    }

    static boolean isInstalled(Context context) {
        File dir = modelDir(context);
        return new File(dir, "transport.spv").isFile()
                && new File(dir, "weights.bin").isFile()
                && new File(dir, "ops.spv").isFile()
                && new File(dir, "mixture.spv").isFile();
    }

    static void fetch(Context context, Progress progress) {
        new Thread(() -> {
            try {
                JSONObject pin = new JSONObject(readAsset(context, "release.json"));
                String base = REPO_ROOT + pin.getString("repository") + "/resolve/"
                        + pin.getString("revision") + "/";
                JSONObject files = pin.getJSONObject("files");
                File root = new File(context.getFilesDir(), "mako-fg");

                int total = files.length();
                int index = 0;
                Iterator<String> names = files.keys();
                while (names.hasNext()) {
                    String name = names.next();
                    String expected = files.getString(name);
                    index++;
                    progress.onProgress("Downloading " + name + " (" + index + "/" + total + ")");
                    byte[] data = download(base + name);
                    String actual = sha256(data);
                    if (!actual.equalsIgnoreCase(expected)) {
                        throw new IOException("MAKO-FG checksum mismatch: " + name);
                    }
                    File target = new File(root, name);
                    File parent = target.getParentFile();
                    if (parent != null && !parent.isDirectory() && !parent.mkdirs()) {
                        throw new IOException("cannot create " + parent);
                    }
                    try (FileOutputStream out = new FileOutputStream(target)) {
                        out.write(data);
                    }
                }
                try (FileOutputStream out = new FileOutputStream(new File(root, "bloodframe-model.json"))) {
                    out.write(pin.toString(2).getBytes("UTF-8"));
                }
                progress.onDone(true, "MAKO-FG V1.24 verified in " + modelDir(context));
            } catch (Exception e) {
                progress.onDone(false, "Model download failed: " + e.getMessage());
            }
        }, "model-fetch").start();
    }

    private static String readAsset(Context context, String name) throws IOException {
        AssetManager assets = context.getAssets();
        try (InputStream in = assets.open(name)) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buffer = new byte[8192];
            int count;
            while ((count = in.read(buffer)) > 0) {
                out.write(buffer, 0, count);
            }
            return out.toString("UTF-8");
        }
    }

    private static byte[] download(String url) throws IOException {
        HttpURLConnection connection = (HttpURLConnection) new URL(url).openConnection();
        connection.setConnectTimeout(20000);
        connection.setReadTimeout(60000);
        connection.setInstanceFollowRedirects(true);
        connection.setRequestProperty("User-Agent", "bloodframe-overlay/1.0");
        int code = connection.getResponseCode();
        if (code != HttpURLConnection.HTTP_OK) {
            throw new IOException("HTTP " + code + " for " + url);
        }
        try (InputStream in = connection.getInputStream()) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buffer = new byte[65536];
            int count;
            while ((count = in.read(buffer)) > 0) {
                out.write(buffer, 0, count);
            }
            return out.toByteArray();
        } finally {
            connection.disconnect();
        }
    }

    private static String sha256(byte[] data) throws Exception {
        MessageDigest digest = MessageDigest.getInstance("SHA-256");
        byte[] hash = digest.digest(data);
        StringBuilder text = new StringBuilder(hash.length * 2);
        for (byte value : hash) {
            text.append(String.format("%02x", value & 0xff));
        }
        return text.toString();
    }
}
