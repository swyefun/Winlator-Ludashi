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

    /** fd49-r5: dump same-uid wine-like processes and X11 unix sockets for hang diagnosis. */
    public static void dumpProcSnapshot(String why) {
        try {
            StringBuilder sb = new StringBuilder("proc snapshot " + why + ":");
            File proc = new File("/proc");
            File[] entries = proc.listFiles();
            if (entries != null) {
                for (File e : entries) {
                    String name = e.getName();
                    if (name.isEmpty() || !Character.isDigit(name.charAt(0))) continue;
                    try {
                        String cmd = readTrim(new File(e, "cmdline"), 256).replace('\0', ' ').trim();
                        if (cmd.isEmpty()) continue;
                        String low = cmd.toLowerCase(Locale.US);
                        if (!(low.contains("wine") || low.contains("wfm") || low.contains("explorer")
                                || low.contains("winhandler") || low.contains("services.exe") || low.contains("conhost"))) continue;
                        String stat = readTrim(new File(e, "stat"), 256);
                        String wchan = readTrim(new File(e, "wchan"), 64);
                        sb.append("\n  pid=").append(name).append(" wchan=").append(wchan)
                          .append(" stat=").append(stat).append(" cmd=").append(cmd);
                    } catch (Throwable ignored) {}
                }
            }
            String unix = readTrim(new File("/proc/net/unix"), 65536);
            sb.append("\n  /proc/net/unix X0/wine lines:");
            for (String line : unix.split("\n")) {
                if (line.contains("X0") || line.toLowerCase(Locale.US).contains("wine") || line.contains("X11"))
                    sb.append("\n    ").append(line);
            }
            i("LudashiX11", sb.toString());
        } catch (Throwable t) {
            e("LudashiX11", "dumpProcSnapshot failed", t);
        }
    }

    private static String readTrim(File f, int max) {
        try (java.io.FileInputStream in = new java.io.FileInputStream(f)) {
            byte[] buf = new byte[max];
            int total = 0, n;
            while (total < max && (n = in.read(buf, total, max - total)) > 0) total += n;
            if (total <= 0) return "";
            return new String(buf, 0, total, "UTF-8");
        } catch (Throwable t) {
            return "";
        }
    }
}
