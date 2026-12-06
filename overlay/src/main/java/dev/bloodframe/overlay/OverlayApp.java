package dev.bloodframe.overlay;

import android.app.Application;
import android.util.Log;

import java.io.File;
import java.io.FileWriter;
import java.io.PrintWriter;
import java.io.StringWriter;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;

/**
 * Records the last uncaught exception in the app's files directory. The overlay runs on a handheld
 * console, usually without adb attached, so the setup screen shows this file after a crash instead of
 * the crash being lost.
 */
public final class OverlayApp extends Application {
    static final String CRASH_FILE = "last-crash.txt";
    private static final String TAG = "bhoverlay";

    @Override
    public void onCreate() {
        super.onCreate();
        final Thread.UncaughtExceptionHandler previous =
                Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler((thread, error) -> {
            write(thread, error);
            if (previous != null) {
                previous.uncaughtException(thread, error);
            }
        });
    }

    private void write(Thread thread, Throwable error) {
        StringWriter stack = new StringWriter();
        PrintWriter writer = new PrintWriter(stack);
        writer.println(new SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.US).format(new Date()));
        writer.println("thread: " + thread.getName());
        error.printStackTrace(writer);
        writer.flush();
        Log.e(TAG, "uncaught exception", error);
        try (FileWriter file = new FileWriter(new File(getFilesDir(), CRASH_FILE))) {
            file.write(stack.toString());
        } catch (Throwable ignored) {
            // Nothing left to do; the process is going down anyway.
        }
    }
}
