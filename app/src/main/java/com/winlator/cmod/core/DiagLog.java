package com.winlator.cmod.core;

import android.content.Context;
import android.util.Log;
import java.io.File;
import java.io.FileOutputStream;
import java.io.PrintWriter;
import java.io.StringWriter;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;

/** fd49-r4: tiny always-on diagnostic log mirrored to app external files dir. */
public final class DiagLog {
    private static final Object LOCK = new Object();
    private static File file;

    private DiagLog() {}

    public static File init(Context context) {
        synchronized (LOCK) {
            if (file != null) return file;
            File dir = null;
            try { dir = context.getExternalFilesDir(null); } catch (Throwable ignored) {}
            if (dir == null) dir = context.getFilesDir();
            if (dir != null && !dir.exists()) dir.mkdirs();
            file = new File(dir, "wl_diag.log");
            appendRaw("=== wl_diag.log opened " + now() + " pid=" + android.os.Process.myPid()
                    + " path=" + file.getAbsolutePath() + " ===");
            return file;
        }
    }

    public static File getFile() {
        return file;
    }

    public static String getPath() {
        return file != null ? file.getAbsolutePath() : "";
    }

    public static void i(String tag, String message) {
        Log.i(tag, message);
        write("I/" + tag + ": " + message);
    }

    public static void w(String tag, String message) {
        Log.w(tag, message);
        write("W/" + tag + ": " + message);
    }

    public static void e(String tag, String message) {
        Log.e(tag, message);
        write("E/" + tag + ": " + message);
    }

    public static void e(String tag, String message, Throwable t) {
        Log.e(tag, message, t);
        write("E/" + tag + ": " + message + (t != null ? "\n" + stack(t) : ""));
    }

    public static void raw(String line) {
        write(line);
    }

    private static void write(String line) {
        synchronized (LOCK) {
            appendRaw(now() + " " + line);
        }
    }

    private static void appendRaw(String line) {
        if (file == null) return;
        try (FileOutputStream out = new FileOutputStream(file, true)) {
            out.write((line + "\n").getBytes("UTF-8"));
        } catch (Throwable ignored) {}
    }

    private static String now() {
        return new SimpleDateFormat("MM-dd HH:mm:ss.SSS", Locale.US).format(new Date());
    }

    private static String stack(Throwable t) {
        StringWriter sw = new StringWriter();
        t.printStackTrace(new PrintWriter(sw));
        return sw.toString();
    }
}
