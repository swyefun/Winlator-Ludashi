package com.winlator.cmod.xenvironment.components;

import android.app.Service;
import android.content.Context;
import android.content.SharedPreferences;
import android.content.pm.ApplicationInfo;
import android.net.ConnectivityManager;
import android.net.LinkProperties;
import android.net.Network;
import android.os.Process;
import android.util.Log;

import androidx.preference.PreferenceManager;

import com.winlator.cmod.box64.Box64Preset;
import com.winlator.cmod.box64.Box64PresetManager;
import com.winlator.cmod.container.Container;
import com.winlator.cmod.container.Shortcut;
import com.winlator.cmod.contents.ContentProfile;
import com.winlator.cmod.contents.ContentsManager;
import com.winlator.cmod.core.Callback;
import com.winlator.cmod.core.EnvVars;
import com.winlator.cmod.core.FileUtils;
import com.winlator.cmod.core.GPUInformation;
import com.winlator.cmod.core.KeyValueSet;
import com.winlator.cmod.core.ProcessHelper;
import com.winlator.cmod.core.TarCompressorUtils;
import com.winlator.cmod.core.WineInfo;
import com.winlator.cmod.fexcore.FEXCoreManager;
import com.winlator.cmod.fexcore.FEXCorePreset;
import com.winlator.cmod.fexcore.FEXCorePresetManager;
import com.winlator.cmod.xconnector.UnixSocketConfig;
import com.winlator.cmod.xenvironment.EnvironmentComponent;
import com.winlator.cmod.xenvironment.ImageFs;

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.net.InetAddress;
import java.net.URL;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.StandardCopyOption;
import java.util.List;

public class GuestProgramLauncherComponent extends EnvironmentComponent {
    private String guestExecutable;
    private static int pid = -1;
    private String[] bindingPaths;
    private EnvVars envVars;
    private WineInfo wineInfo;
    private String box64Preset = Box64Preset.COMPATIBILITY;
    private String fexcorePreset = FEXCorePreset.INTERMEDIATE;
    private Callback<Integer> terminationCallback;
    private static final Object lock = new Object();
    private final ContentsManager contentsManager;
    private final ContentProfile wineProfile;
    private Container container;
    private final Shortcut shortcut;

    public void setWineInfo(WineInfo wineInfo) {
        this.wineInfo = wineInfo;
    }
    public WineInfo getWineInfo() {
        return this.wineInfo;
    }

    public Container getContainer() { return this.container; }
    public void setContainer(Container container) { this.container = container; }

    private ContentProfile resolveInstalledRuntimeProfile(ContentProfile.ContentType type, String version) {
        ContentProfile exact = contentsManager.getProfileByEntryName(type + "-" + version);
        if (exact != null && exact.remoteUrl == null) return exact;

        ContentProfile bestMatch = null;
        for (ContentProfile profile : contentsManager.getInstalledProfiles(type)) {
            String entryName = ContentsManager.getEntryName(profile);
            int separator = entryName.indexOf('-');
            String versionId = separator >= 0 ? entryName.substring(separator + 1) : profile.verName;
            if (version.equals(versionId) || version.equals(profile.verName)) {
                if (bestMatch == null || profile.verCode > bestMatch.verCode) bestMatch = profile;
            }
        }
        return bestMatch;
    }

    private boolean applyRuntimeContent(
            ContentProfile.ContentType type,
            String version,
            Context context,
            String bundledAsset,
            File destination) {
        ContentProfile profile = resolveInstalledRuntimeProfile(type, version);
        if (profile != null) return contentsManager.applyContent(profile);
        if (type == ContentProfile.ContentType.CONTENT_TYPE_FEXCORE && "2611".equals(version))
            destination = environment.getImageFs().getRootDir();
        return TarCompressorUtils.extract(
                TarCompressorUtils.Type.ZSTD,
                context,
                bundledAsset,
                destination);
    }

    private void extractBox64Files() {
        ImageFs imageFs = environment.getImageFs();
        Context context = environment.getContext();

        String box64Version = container.getBox64Version();

        if (shortcut != null)
            box64Version = shortcut.getExtra("box64Version", shortcut.container.getBox64Version());

        // The retired bundled Box64 archive is no longer shipped. Migrate the
        // standard Box64 path only; ARM64EC/WOWBox64 has its own installer.
        boolean retiredBundledBox64 = "0.4.2".equals(box64Version);
        if (retiredBundledBox64) box64Version = com.winlator.cmod.core.DefaultVersion.BOX64;

        Log.d("GuestProgramLauncherComponent", "box64Version: " + box64Version);

        File rootDir = imageFs.getRootDir();

        if (!box64Version.equals(container.getExtra("box64Version"))) {
            boolean applied = applyRuntimeContent(
                    ContentProfile.ContentType.CONTENT_TYPE_BOX64,
                    box64Version,
                    context,
                    "box64/box64-" + box64Version + ".tzst",
                    rootDir);
            if (applied) {
                container.putExtra("box64Version", box64Version);
                container.saveData();
            } else {
                Log.e("GuestProgramLauncherComponent", "Unable to apply Box64 version " + box64Version);
            }
        }

        if (retiredBundledBox64 && box64Version.equals(container.getExtra("box64Version"))) {
            if ("0.4.2".equals(container.getBox64Version())) container.setBox64Version(box64Version);
            if (shortcut != null && "0.4.2".equals(shortcut.getExtra("box64Version", null))) {
                shortcut.putExtra("box64Version", box64Version);
                shortcut.saveData();
            }
            container.saveData();
        }

        File box64File = new File(rootDir, "/usr/bin/box64");
        if (box64File.exists()) {
            FileUtils.chmod(box64File, 0755);
        }
    }

    private void extractEmulatorsDlls() {;
        Context context = environment.getContext();
        File rootDir = environment.getImageFs().getRootDir();
        File system32dir = new File(rootDir + "/home/xuser/.wine/drive_c/windows/system32");
        boolean containerDataChanged = false;

        String wowbox64Version = container.getBox64Version();
        String fexcoreVersion = container.getFEXCoreVersion();

        if (shortcut != null) {
            wowbox64Version = shortcut.getExtra("box64Version", shortcut.container.getBox64Version());
            fexcoreVersion = shortcut.getExtra("fexcoreVersion", shortcut.container.getFEXCoreVersion());
        }

        Log.d("GuestProgramLauncherComponent", "box64Version in use: " + wowbox64Version);
        Log.d("GuestProgramLauncherComponent", "fexcoreVersion in use: " + fexcoreVersion);

        if (!wowbox64Version.equals(container.getExtra("box64Version"))) {
            boolean applied = applyRuntimeContent(
                    ContentProfile.ContentType.CONTENT_TYPE_WOWBOX64,
                    wowbox64Version,
                    context,
                    "wowbox64/wowbox64-" + wowbox64Version + ".tzst",
                    system32dir);
            if (applied) {
                container.putExtra("box64Version", wowbox64Version);
                containerDataChanged = true;
            } else {
                Log.e("GuestProgramLauncherComponent", "Unable to apply WOWBox64 version " + wowbox64Version);
            }
        }

        ContentProfile fexcoreProfile = resolveInstalledRuntimeProfile(
                ContentProfile.ContentType.CONTENT_TYPE_FEXCORE, fexcoreVersion);
        boolean fexcoreFilesMissing = fexcoreProfile != null
                && !contentsManager.isContentApplied(fexcoreProfile);
        boolean bundledUnixlibs = fexcoreProfile == null && "2611".equals(fexcoreVersion);
        File unixlibDir = new File(rootDir, "usr/lib/wine/aarch64-unix");
        boolean bundledUnixlibsMissing = bundledUnixlibs
                && (!"2611-unixlibs".equals(container.getExtra("fexcoreBundledRevision"))
                || !new File(unixlibDir, "libarm64ecfex.so").isFile()
                || !new File(unixlibDir, "libwow64fex.so").isFile());
        if (!fexcoreVersion.equals(container.getExtra("fexcoreVersion")) || fexcoreFilesMissing || bundledUnixlibsMissing) {
            if (fexcoreFilesMissing) {
                Log.w("GuestProgramLauncherComponent",
                        "FEXCore files are missing or incomplete; reapplying " + fexcoreVersion);
            }
            boolean applied = applyRuntimeContent(
                    ContentProfile.ContentType.CONTENT_TYPE_FEXCORE,
                    fexcoreVersion,
                    context,
                    "fexcore/fexcore-" + fexcoreVersion + ".tzst",
                    system32dir);
            if (applied) {
                container.putExtra("fexcoreVersion", fexcoreVersion);
                if (bundledUnixlibs) container.putExtra("fexcoreBundledRevision", "2611-unixlibs");
                containerDataChanged = true;
            } else {
                Log.e("GuestProgramLauncherComponent", "Unable to apply FEXCore version " + fexcoreVersion);
            }
        }

        // fd49-r31: Cortex-A53 (ARMv8.0-A) has no LSE atomics, but FEXCore's
        // prebuilt libarm64ecfex.dll / libwow64fex.dll contain casal/ldaddal/
        // caspal/swpal, which raise SIGILL on this device. The r30 stubs had
        // register/retry bugs (clobbered CAS expected value and skipped the
        // high-word CASP compare); r31 re-extracts DLLs rebuilt from
        // /tmp/patch_lse2.py (validated against LSE semantics for all 305
        // sites with forced LL/SC retries) whenever the marker differs.
        boolean arm64ec = wineInfo != null && wineInfo.isArm64EC();
        boolean lseFixMissing = arm64ec
                && !"2611-lsefix2".equals(container.getExtra("fexcoreLseFixRevision"));
        if (lseFixMissing) {
            boolean applied = TarCompressorUtils.extract(
                    TarCompressorUtils.Type.ZSTD,
                    context,
                    "fexcore/fexcore-2611.tzst",
                    rootDir);
            if (applied) {
                container.putExtra("fexcoreLseFixRevision", "2611-lsefix2");
                containerDataChanged = true;
                Log.i("GuestProgramLauncherComponent", "Applied ARMv8.0 LSE-safe FEXCore DLLs (2611-lsefix2)");
            } else {
                Log.e("GuestProgramLauncherComponent", "Unable to apply ARMv8.0 LSE-safe FEXCore DLLs");
            }
        }
        if (containerDataChanged) container.saveData();
    }

    public GuestProgramLauncherComponent(ContentsManager contentsManager, ContentProfile wineProfile, Shortcut shortcut) {
        this.contentsManager = contentsManager;
        this.wineProfile = wineProfile;
        this.shortcut = shortcut;
    }

    @Override
    public void start() {
        synchronized (lock) {
            if (wineInfo.isArm64EC())
                extractEmulatorsDlls();
            else
                extractBox64Files();
            checkDependencies();
            com.winlator.cmod.core.DiagLog.i("LudashiX11", "Launching guest program: wineType=" + (wineInfo != null ? wineInfo.type : "null")
                    + " arm64ec=" + (wineInfo != null && wineInfo.isArm64EC())
                    + " guest=" + guestExecutable + " shortcut=" + (shortcut != null ? shortcut.name : "null"));
            pid = execGuestProgram();
            com.winlator.cmod.core.DiagLog.i("LudashiX11", "Guest program exec returned pid=" + pid);
        }
    }

    private String checkDependencies() {
        String curlPath = environment.getImageFs().getRootDir().getPath() + "/usr/lib/libXau.so";
        String lddCommand = "ldd " + curlPath;

        StringBuilder output = new StringBuilder("Checking Curl dependencies...\n");

        try {
            java.lang.Process process = Runtime.getRuntime().exec(lddCommand);
            BufferedReader reader = new BufferedReader(new InputStreamReader(process.getInputStream()));
            BufferedReader errorReader = new BufferedReader(new InputStreamReader(process.getErrorStream()));

            String line;
            while ((line = reader.readLine()) != null) {
                output.append(line).append("\n");
            }
            while ((line = errorReader.readLine()) != null) {
                output.append(line).append("\n");
            }

            process.waitFor();
        } catch (Exception e) {
            output.append("Error running ldd: ").append(e.getMessage());
        }

        Log.d("CurlDeps", output.toString()); 
        return output.toString();
    }

    @Override
    public void stop() {
        synchronized (lock) {
            if (pid != -1) {
                Process.killProcess(pid);
                pid = -1;
            }
        }
    }

    private static String mergePreloadValue(String baseValue, String overrideValue) {
        if (overrideValue == null || overrideValue.isEmpty()) {
            return baseValue == null ? "" : baseValue;
        }
        if (baseValue == null || baseValue.isEmpty()) {
            return overrideValue;
        }
        if (overrideValue.equals(baseValue)) {
            return baseValue;
        }
        return baseValue + ":" + overrideValue;
    }
    private static String appendFirstExistingPreload(String ldPreload, File[] candidates) {
        for (File candidate : candidates) {
            if (candidate.exists()) {
                return mergePreloadValue(ldPreload, candidate.getAbsolutePath());
            }
        }
        return ldPreload;
   }

    public Callback<Integer> getTerminationCallback() {
        return terminationCallback;
    }

    public void setTerminationCallback(Callback<Integer> terminationCallback) {
        this.terminationCallback = terminationCallback;
    }

    public String getGuestExecutable() {
        return guestExecutable;
    }

    public void setGuestExecutable(String guestExecutable) {
        this.guestExecutable = guestExecutable;
    }

    public String[] getBindingPaths() {
        return bindingPaths;
    }

    public void setBindingPaths(String[] bindingPaths) {
        this.bindingPaths = bindingPaths;
    }

    public EnvVars getEnvVars() {
        return envVars;
    }

    public void setEnvVars(EnvVars envVars) {
        this.envVars = envVars;
    }

    public String getBox64Preset() {
        return box64Preset;
    }

    public void setBox64Preset(String box64Preset) {
        this.box64Preset = box64Preset;
    }

    public void setFEXCorePreset (String fexcorePreset) { this.fexcorePreset = fexcorePreset; }

    private void patchLibX11XcbImports(File rootDir) {
        // fd49-r8: route libX11's xcb imports through libapi28compat wrappers (same-length names).
        patchBinaryAscii(new File(rootDir, "usr/lib/libX11.so.6.4.0"), 0x212671L, "xcb_parse_display", "wcb_parse_display");
        patchBinaryAscii(new File(rootDir, "usr/lib/libX11.so.6.4.0"), 0x212683L, "xcb_connect_to_display_with_auth_info", "wcb_connect_to_display_with_auth_info");
        patchBinaryAscii(new File(rootDir, "usr/lib/libX11.so.6.4.0"), 0x2126a9L, "xcb_connect", "wcb_connect");
    }

    private void patchWineX11Imports(File rootDir) {
        // fd49-r9/r10: intercept winex11.so's own X11 entry calls and libX11's getenv.
        // Patch every copy we can find (imagefs default location, opt/proton-*, contents/*).
        java.util.List<File> winex11Files = new java.util.ArrayList<>();
        for (String rel : new String[]{
                "opt/proton-11.0-7-arm64ec/lib/wine/aarch64-unix/winex11.so",
                "usr/lib/wine/aarch64-unix/winex11.so"}) {
            File wx = new File(rootDir, rel);
            if (wx.exists()) winex11Files.add(wx);
        }
        File filesDir = rootDir.getParentFile();
        if (filesDir != null) {
            collectFilesNamed(new File(filesDir, "contents"), "winex11.so", winex11Files, 0);
            collectFilesNamed(new File(filesDir, "contents"), "libX11.so.6.4.0", winex11Files, 0);
        }
        java.util.Set<String> seen = new java.util.HashSet<>();
        for (File wx : winex11Files) {
            String abs = wx.getAbsolutePath();
            if (!seen.add(abs)) continue;
            String name = wx.getName();
            com.winlator.cmod.core.DiagLog.i("LudashiX11", "patchWineX11: found " + abs);
            if (name.equals("winex11.so")) {
                // fd49-r23: offsets differ between proton builds; locate the .dynstr
                // entries dynamically, fall back to the legacy fixed offsets.
                if (!patchBinaryAsciiAuto(wx, "XOpenDisplay", "wOpenDisplay"))
                    patchBinaryAscii(wx, 0x3ddeL, "XOpenDisplay", "wOpenDisplay");
                if (!patchBinaryAsciiAuto(wx, "XInitThreads", "wInitThreads"))
                    patchBinaryAscii(wx, 0x3e94L, "XInitThreads", "wInitThreads");
            } else {
                patchBinaryAscii(wx, 0x212671L, "xcb_parse_display", "wcb_parse_display");
                patchBinaryAscii(wx, 0x212683L, "xcb_connect_to_display_with_auth_info", "wcb_connect_to_display_with_auth_info");
                patchBinaryAscii(wx, 0x2126a9L, "xcb_connect", "wcb_connect");
                patchBinaryAscii(wx, 0x210666L, "getenv", "wetenv");
            }
        }
        File defaultLibX11 = new File(rootDir, "usr/lib/libX11.so.6.4.0");
        if (defaultLibX11.exists()) {
            patchBinaryAscii(defaultLibX11, 0x212671L, "xcb_parse_display", "wcb_parse_display");
            patchBinaryAscii(defaultLibX11, 0x212683L, "xcb_connect_to_display_with_auth_info", "wcb_connect_to_display_with_auth_info");
            patchBinaryAscii(defaultLibX11, 0x2126a9L, "xcb_connect", "wcb_connect");
            patchBinaryAscii(defaultLibX11, 0x210666L, "getenv", "wetenv");
        } else {
            com.winlator.cmod.core.DiagLog.e("LudashiX11", "patchWineX11: default libX11 missing at " + defaultLibX11.getAbsolutePath());
        }
        if (winex11Files.isEmpty()) {
            com.winlator.cmod.core.DiagLog.e("LudashiX11", "patchWineX11: winex11.so not found under " + filesDir);
        }
    }

    private void collectFilesNamed(File dir, String name, java.util.List<File> out, int depth) {
        if (dir == null || depth > 7) return;
        File[] list = dir.listFiles();
        if (list == null) return;
        for (File f : list) {
            if (f.isDirectory()) collectFilesNamed(f, name, out, depth + 1);
            else if (f.getName().equals(name)) out.add(f);
        }
    }

    private void patchBinaryAscii(File f, long off, String oldStr, String newStr) {
        if (oldStr.length() != newStr.length()) {
            com.winlator.cmod.core.DiagLog.e("LudashiX11", "patchBinary: length mismatch " + oldStr + " -> " + newStr);
            return;
        }
        try {
            if (!f.exists() || !f.canWrite()) {
                com.winlator.cmod.core.DiagLog.e("LudashiX11", "patchBinary: missing/unwritable " + f.getAbsolutePath());
                return;
            }
            byte[] oldB = oldStr.getBytes("US-ASCII");
            byte[] newB = newStr.getBytes("US-ASCII");
            byte[] buf = new byte[oldB.length];
            try (java.io.RandomAccessFile raf = new java.io.RandomAccessFile(f, "rw")) {
                raf.seek(off);
                raf.readFully(buf);
                if (java.util.Arrays.equals(buf, newB)) {
                    com.winlator.cmod.core.DiagLog.i("LudashiX11", "patchBinary: already " + newStr);
                    return;
                }
                if (!java.util.Arrays.equals(buf, oldB)) {
                    com.winlator.cmod.core.DiagLog.e("LudashiX11", "patchBinary: unexpected bytes at 0x" + Long.toHexString(off)
                            + " expected=" + oldStr + " got=" + new String(buf, "US-ASCII"));
                    return;
                }
                raf.seek(off);
                raf.write(newB);
                com.winlator.cmod.core.DiagLog.i("LudashiX11", "patchBinary: " + oldStr + " -> " + newStr + " OK");
            }
        } catch (Throwable t) {
            com.winlator.cmod.core.DiagLog.e("LudashiX11", "patchBinary failed for " + oldStr, t);
        }
    }

    private boolean patchBinaryAsciiAuto(File f, String oldStr, String newStr) {
        if (oldStr.length() != newStr.length()) return false;
        try {
            if (!f.exists() || !f.canWrite()) return false;
            byte[] data = java.nio.file.Files.readAllBytes(f.toPath());
            byte[] oldB = oldStr.getBytes("US-ASCII");
            byte[] newB = newStr.getBytes("US-ASCII");
            int replaced = 0;
            int lastOff = -1;
            for (int i = 0; i + oldB.length <= data.length; i++) {
                boolean match = true;
                for (int j = 0; j < oldB.length; j++) {
                    if (data[i + j] != oldB[j]) { match = false; break; }
                }
                if (!match) continue;
                if (i > 0 && data[i - 1] != 0) continue;
                if (i + oldB.length < data.length && data[i + oldB.length] != 0) continue;
                System.arraycopy(newB, 0, data, i, newB.length);
                replaced++;
                lastOff = i;
                i += oldB.length - 1;
            }
            if (replaced > 0) {
                java.nio.file.Files.write(f.toPath(), data);
                com.winlator.cmod.core.DiagLog.i("LudashiX11", "patchBinaryAuto: " + oldStr + " -> " + newStr
                        + " OK (" + replaced + " at 0x" + Long.toHexString(lastOff) + ", " + f.getName() + ")");
                return true;
            }
            com.winlator.cmod.core.DiagLog.e("LudashiX11", "patchBinaryAuto: " + oldStr + " not found in " + f.getAbsolutePath());
        } catch (Throwable t) {
            com.winlator.cmod.core.DiagLog.e("LudashiX11", "patchBinaryAuto failed for " + oldStr, t);
        }
        return false;
    }

    private void patchLibxcbConnectSymbol(File rootDir) {
        // fd49-r7: libxcb is pulled in by winex11.so with BIND_NOW inside its own dlopen group,
        // so LD_PRELOAD cannot interpose its connect(). Rename the imported "connect" symbol in
        // .dynstr to "wconnec" (same 8 bytes), which only exists in libapi28compat.so, so libxcb's
        // socket connect goes through our logging wrapper.
        try {
            File f = new File(rootDir, "usr/lib/libxcb.so.1.1.0");
            if (!f.exists() || !f.canWrite()) {
                com.winlator.cmod.core.DiagLog.e("LudashiX11", "patchLibxcb: missing/unwritable " + f.getAbsolutePath());
                return;
            }
            byte[] oldName = "connect\0".getBytes("US-ASCII");
            byte[] newName = "wconnec\0".getBytes("US-ASCII");
            long off = 0x64c6L;
            try (java.io.RandomAccessFile raf = new java.io.RandomAccessFile(f, "rw")) {
                byte[] buf = new byte[8];
                raf.seek(off);
                raf.readFully(buf);
                String cur = new String(buf, "US-ASCII");
                if (java.util.Arrays.equals(buf, newName)) {
                    com.winlator.cmod.core.DiagLog.i("LudashiX11", "patchLibxcb: already patched");
                    return;
                }
                if (!java.util.Arrays.equals(buf, oldName)) {
                    com.winlator.cmod.core.DiagLog.e("LudashiX11", "patchLibxcb: unexpected bytes at 0x" + Long.toHexString(off) + ": " + cur);
                    return;
                }
                raf.seek(off);
                raf.write(newName);
                com.winlator.cmod.core.DiagLog.i("LudashiX11", "patchLibxcb: connect -> wconnec OK");
            }
        } catch (Throwable t) {
            com.winlator.cmod.core.DiagLog.e("LudashiX11", "patchLibxcb failed", t);
        }
    }

    private static final Object PROTON_REFRESH_LOCK = new Object();
    private static final String PROTON_A27_STAMP = "a27-api27-w3dnull1";

    private void refreshBundledProtonIfNeeded(Context context, ImageFs imageFs) {
        File protonDir = new File(imageFs.getRootDir(), "opt/proton-11.0-7-arm64ec");
        File stamp = new File(protonDir, ".fd49-proton-build");
        try {
            String wanted = PROTON_A27_STAMP;
            if (stamp.isFile()) {
                String have = new String(java.nio.file.Files.readAllBytes(stamp.toPath()), "US-ASCII").trim();
                if (wanted.equals(have)) return;
            }
            synchronized (PROTON_REFRESH_LOCK) {
                if (stamp.isFile()) {
                    String have = new String(java.nio.file.Files.readAllBytes(stamp.toPath()), "US-ASCII").trim();
                    if (wanted.equals(have)) return;
                }
                com.winlator.cmod.core.DiagLog.i("GuestLauncher", "refreshBundledProton: extracting bundled proton (" + wanted + ")");
                FileUtils.delete(protonDir);
                protonDir.mkdirs();
                boolean ok = TarCompressorUtils.extract(TarCompressorUtils.Type.ZSTD, context,
                        "proton-11.0-7-arm64ec.tar.zst", protonDir);
                com.winlator.cmod.core.DiagLog.i("GuestLauncher", "refreshBundledProton: extract=" + ok + " bin=" + new File(protonDir, "bin/wine").exists());
                if (ok) FileUtils.writeString(stamp, wanted + "\n");
            }
        } catch (Throwable t) {
            com.winlator.cmod.core.DiagLog.e("GuestLauncher", "refreshBundledProton failed", t);
        }
    }

    private int execGuestProgram() {
        Context context = environment.getContext();
        ImageFs imageFs = environment.getImageFs();
        File rootDir = imageFs.getRootDir();
        refreshBundledProtonIfNeeded(context, imageFs);

        SharedPreferences preferences = PreferenceManager.getDefaultSharedPreferences(context);
        boolean enableBox64Logs = preferences.getBoolean("enable_box64_logs", false);
        boolean openWithAndroidBrowser = preferences.getBoolean("open_with_android_browser", false);
        boolean shareAndroidClipboard = preferences.getBoolean("share_android_clipboard", false);

        if (openWithAndroidBrowser)
            this.envVars.put("WINE_OPEN_WITH_ANDROID_BROWSER", "1");
        if (shareAndroidClipboard) {
            this.envVars.put("WINE_FROM_ANDROID_CLIPBOARD", "1");
            this.envVars.put("WINE_TO_ANDROID_CLIPBOARD", "1");
        }

        EnvVars execEnvVars = new EnvVars();

        addBox64EnvVars(execEnvVars, enableBox64Logs);
        execEnvVars.putAll(FEXCorePresetManager.getEnvVars(context, fexcorePreset));

        String renderer = GPUInformation.getRenderer(null, null);

        if (renderer.contains("Mali")) 
            execEnvVars.put("BOX64_MMAP32", "0");

        if (execEnvVars.get("BOX64_MMAP32").equals("1") && !wineInfo.isArm64EC()) {
            Log.d("GuestProgramLauncherComponent", "Disabling map memory placed");
            execEnvVars.put("WRAPPER_DISABLE_PLACED", "1");
        }

        execEnvVars.put("HOME", imageFs.home_path);
        execEnvVars.put("USER", ImageFs.USER);
        execEnvVars.put("TMPDIR", rootDir.getPath() + "/usr/tmp");
        execEnvVars.put("XDG_DATA_DIRS", rootDir.getPath() + "/usr/share");
        execEnvVars.put("LD_LIBRARY_PATH", rootDir.getPath() + "/usr/lib" + ":" + "/system/lib64");
        execEnvVars.put("XDG_CONFIG_DIRS", rootDir.getPath() + "/usr/etc/xdg");
        execEnvVars.put("GST_PLUGIN_PATH", rootDir.getPath() + "/usr/lib/gstreamer-1.0");
        execEnvVars.put("FONTCONFIG_PATH", rootDir.getPath() + "/usr/etc/fonts");
        execEnvVars.put("WINE_NO_DUPLICATE_EXPLORER", "1");
        execEnvVars.put("PREFIX", rootDir.getPath() + "/usr");
        execEnvVars.put("DISPLAY", ":0");
        execEnvVars.put("WINE_DISABLE_FULLSCREEN_HACK", "1");
        execEnvVars.put("GST_PLUGIN_FEATURE_RANK", "ximagesink:3000");
        execEnvVars.put("ALSA_CONFIG_PATH", rootDir.getPath() + "/usr/share/alsa/alsa.conf" + ":" + rootDir.getPath() + "/usr/etc/alsa/conf.d/android_alsa.conf");
        execEnvVars.put("ALSA_PLUGIN_DIR", rootDir.getPath() + "/usr/lib/alsa-lib");
        execEnvVars.put("OPENSSL_CONF", rootDir.getPath() + "/usr/etc/tls/openssl.cnf");
        execEnvVars.put("SSL_CERT_FILE", rootDir.getPath() + "/usr/etc/tls/cert.pem");
        execEnvVars.put("SSL_CERT_DIR", rootDir.getPath() + "/usr/etc/tls/certs");
        execEnvVars.put("WINE_X11FORCEGLX", "1");
        execEnvVars.put("WINE_GST_NO_GL", "1");
        execEnvVars.put("SteamGameId", "0");
        execEnvVars.put("PROTON_AUDIO_CONVERT", "0");
        execEnvVars.put("PROTON_VIDEO_CONVERT", "0");
        execEnvVars.put("PROTON_DEMUX", "0");

        String winePath = imageFs.getWinePath() + "/bin";

        Log.d("GuestProgramLauncherComponent", "WinePath is " + winePath);

        execEnvVars.put("PATH", winePath + ":" +
                rootDir.getPath() + "/usr/bin");

        execEnvVars.put("ANDROID_SYSVSHM_SERVER", rootDir.getPath() + UnixSocketConfig.SYSVSHM_SERVER_PATH);

        String primaryDNS = "8.8.4.4";
        ConnectivityManager connectivityManager = (ConnectivityManager) context.getSystemService(Service.CONNECTIVITY_SERVICE);
        if (connectivityManager != null) {
            Network network = connectivityManager.getActiveNetwork();
            if (network != null) {
                LinkProperties properties = connectivityManager.getLinkProperties(network);
                if (properties != null) {
                    List<InetAddress> dnsServers = properties.getDnsServers();
                    if (!dnsServers.isEmpty()) {
                        primaryDNS = dnsServers.get(0).getHostAddress();
                    }
                }
            }
        }
        execEnvVars.put("ANDROID_RESOLV_DNS", primaryDNS);
        execEnvVars.put("WINE_NEW_NDIS", "1");

        String ld_preload = "";
        String nativeLibDir = environment.getContext().getApplicationInfo().nativeLibraryDir;

        // fd49-r10: unversioned X11/xcb hooks must be the FIRST definitions in the global group.
        File x11HooksDest = new File(imageFs.getLibDir(), "libx11hooks.so");
        File x11HooksSrc = new File(nativeLibDir, "libx11hooks.so");
        try {
            if (x11HooksSrc.exists()) {
                FileUtils.copy(x11HooksSrc, x11HooksDest);
                Log.d("GuestLauncher", "Copied libx11hooks.so to imagefs");
            } else {
                Log.e("GuestLauncher", "libx11hooks.so NOT FOUND in APK: " + x11HooksSrc.getAbsolutePath());
            }
        } catch (Exception e) {
            Log.e("GuestLauncher", "Failed to copy libx11hooks.so: " + e.getMessage());
        }
        if (x11HooksDest.exists()) {
            ld_preload = x11HooksDest.getAbsolutePath();
        }

        // Android 8.1 (API 27) compat shim: Proton's ntdll.so/msv1_0.so reference
        // API 28 symbols (posix_spawn/getrandom) missing from API 27 libc.
        File api28CompatDest = new File(imageFs.getLibDir(), "libapi28compat.so");
        File api28CompatSrc = new File(nativeLibDir, "libapi28compat.so");
        try {
            if (api28CompatSrc.exists()) {
                FileUtils.copy(api28CompatSrc, api28CompatDest);
                Log.d("GuestLauncher", "Copied libapi28compat.so to imagefs");
            } else {
                Log.e("GuestLauncher", "libapi28compat.so NOT FOUND in APK: " + api28CompatSrc.getAbsolutePath());
            }
        } catch (Exception e) {
            Log.e("GuestLauncher", "Failed to copy libapi28compat.so: " + e.getMessage());
            e.printStackTrace();
        }
        if (api28CompatDest.exists()) {
            if (!ld_preload.isEmpty()) ld_preload += ":";
            ld_preload += api28CompatDest.getAbsolutePath();
        }

        if ((new File(imageFs.getLibDir(), "libandroid-sysvshm.so")).exists()){
            if (!ld_preload.isEmpty()) ld_preload += ":";
            ld_preload += imageFs.getLibDir() + "/libandroid-sysvshm.so";
        }

        File fakeinputDest = new File(imageFs.getLibDir(), "libfakeinput.so");
        File fakeinputSrc = new File(nativeLibDir, "libfakeinput.so");

        Log.d("GuestLauncher", "nativeLibDir: " + nativeLibDir);
        Log.d("GuestLauncher", "fakeinputSrc exists: " + fakeinputSrc.exists());
        Log.d("GuestLauncher", "fakeinputDest: " + fakeinputDest.getAbsolutePath());

        try {
            if (fakeinputSrc.exists()) {
                FileUtils.copy(fakeinputSrc, fakeinputDest);
                Log.d("GuestLauncher", "Copied libfakeinput.so to imagefs");
            } else {
                Log.e("GuestLauncher", "libfakeinput.so NOT FOUND in APK: " + fakeinputSrc.getAbsolutePath());
            }
        } catch (Exception e) {
            Log.e("GuestLauncher", "Failed to copy libfakeinput.so: " + e.getMessage());
            e.printStackTrace();
        }

        Log.d("GuestLauncher", "fakeinputDest exists after copy: " + fakeinputDest.exists());
        if (fakeinputDest.exists()) {
            if (!ld_preload.isEmpty()) ld_preload += ":";
            ld_preload += fakeinputDest.getAbsolutePath();
        }

        File[] jpegCandidates = new File[] {
            new File("/system/lib64/libjpeg.so"),
            new File("/system_ext/lib64/libjpeg.so"),
        };
        
        ld_preload = appendFirstExistingPreload(ld_preload, jpegCandidates);

        File[] cryptoCandidates = new File[] {
            new File("/system/lib64/libcrypto.so"),
            new File("/system_ext/lib64/libcrypto.so"),
            new File(imageFs.getLibDir(), "libcrypto.so.3"),
        };
        
        ld_preload = appendFirstExistingPreload(ld_preload, cryptoCandidates);

        File devInputDir = new File(imageFs.getRootDir(), "dev/input");
        devInputDir.mkdirs();
        File event0 = new File(devInputDir, "event0");
        if (!event0.exists()) {
                try { event0.createNewFile(); } catch (Exception e) {}
        }

        execEnvVars.put("FAKE_EVDEV_DIR", devInputDir.getAbsolutePath());
        execEnvVars.put("FAKE_EVDEV_VIBRATION", "1");

        Log.d("GuestLauncher", "Final LD_PRELOAD: " + ld_preload);
        execEnvVars.put("LD_PRELOAD", ld_preload);

        if (this.envVars.has("MANGOHUD")) {
            this.envVars.remove("MANGOHUD");
        }

        if (this.envVars.has("MANGOHUD_CONFIG")) {
            this.envVars.remove("MANGOHUD_CONFIG");
        }
        
        if (this.envVars != null) {
            execEnvVars.putAll(this.envVars);
        }

        // Evaluate on every launch, even when the component DLL cache is unchanged.
        if (container != null) {
            com.winlator.cmod.core.VideoDecoderSettings.apply(execEnvVars,
                    shortcut != null ? shortcut.getBuiltinDecoder() : container.getBuiltinDecoder(),
                    shortcut != null ? shortcut.getSoftwareDecoding() : container.getSoftwareDecoding());
        }

        // Apply after custom environment variables so the saved compatibility option wins.
        // Older Wine builds simply ignore this; the correction lives in ARM64 ntdll.
        if (wineInfo.isArm64EC() && container != null) {
            boolean ssbs = com.winlator.cmod.core.SsbsSettings.resolve(container.isForceSsbs(),
                    shortcut != null ? shortcut.getExtra("forceSsbs") : "");
            execEnvVars.put("WINE_FORCE_SSBS", ssbs ? "1" : "0");
        }

        configureDisplayXEnvironment(execEnvVars, container, shortcut);

        String emulator = container.getEmulator();
        if (shortcut != null)
            emulator = shortcut.getExtra("emulator", container.getEmulator());

        String command = "";
        String overriddenCommand = execEnvVars.get("GUEST_PROGRAM_LAUNCHER_COMMAND");
        if (!overriddenCommand.isEmpty()) {
            String[] parts = overriddenCommand.split(";");
            for (String part : parts)
                command += part + " ";
            command = command.trim();
        }
        else {
            if (wineInfo.isArm64EC()) {
                command = winePath + "/" + guestExecutable;
                // fd49-r31: WOWBox64 0.4.4 crashes in its BTCpu setup for 32-bit
                // x86 games (lib+0x275c, read at 0xB4); always use the patched
                // ARMv8.0-safe FEXCore WOW64 backend instead.
                execEnvVars.put("HODLL", "libwow64fex.dll");
            } else
                command = imageFs.getBinDir() + "/box64 " + guestExecutable;
        }

        File box64File = new File(rootDir, "/usr/bin/box64");
        if (box64File.exists()) {
            FileUtils.chmod(box64File, 0755);
        }

        // fd49-r24: force the classic server-side sync path (no ntsync / fsync).
        // r23 showed the first create_msg_queue() on this device returning NULL and
        // crashing req_set_queue_fd; PROTON_NO_NTSYNC=1 bypasses both kernel and
        // userspace ntsync in wineserver and clients while we pinpoint the failure.
        execEnvVars.put("PROTON_NO_NTSYNC", "1");

        // fd49-r5: force Wine diagnostics on (container defaults may carry WINEDEBUG=-all,
        // which hid the winex11 / XOpenDisplay failure from fd49-r3's run).
        String previousWineDebug = execEnvVars.get("WINEDEBUG");
        // fd49-r12: honor the user's "Wine debug channels" selection from Settings instead of
        // overwriting it; just append the channels this investigation needs. Plain "+module"
        // (trace class) is dropped because it floods the finite wine-log export buffer; the
        // forced "warn+module" below still prints ntdll's unixlib load failures.
        String uiWineDebug = "-all";
        if (previousWineDebug != null) {
            String v = previousWineDebug.trim();
            if (!v.isEmpty() && !v.equals("-all")) {
                v = v.replace(",+module", "").replace("+module,", "");
                if (v.equals("+module")) v = "";
                if (!v.isEmpty()) uiWineDebug = v;
            }
        }
        execEnvVars.put("WINEDEBUG", uiWineDebug + ",err+all,warn+module,+winediag,+x11drv,+loaddll,+seh");
        // fd49-r6: let libapi28compat write Wine-process probes (DISPLAY/TMPDIR/connect/XOpenDisplay) here.
        execEnvVars.put("WL_DIAG_FILE", com.winlator.cmod.core.DiagLog.getPath());
        patchLibxcbConnectSymbol(rootDir);
        patchLibX11XcbImports(rootDir);
        patchWineX11Imports(rootDir);
        com.winlator.cmod.core.DiagLog.i("LudashiX11", "Guest command: " + command);
        com.winlator.cmod.core.DiagLog.i("LudashiX11", "Guest env: DISPLAY=" + execEnvVars.get("DISPLAY")
                + " WINEPREFIX=" + execEnvVars.get("WINEPREFIX")
                + " previousWINEDEBUG=" + previousWineDebug
                + " WINEDEBUG=" + execEnvVars.get("WINEDEBUG")
                + " TMPDIR=" + execEnvVars.get("TMPDIR")
                + " LD_LIBRARY_PATH=" + execEnvVars.get("LD_LIBRARY_PATH")
                + " WL_DIAG_FILE=" + execEnvVars.get("WL_DIAG_FILE")
                + " WINLOADER=" + execEnvVars.get("WINLOADER")
                + " PROTON_NO_NTSYNC=" + execEnvVars.get("PROTON_NO_NTSYNC")
                + " WINE_FORCE_SSBS=" + execEnvVars.get("WINE_FORCE_SSBS")
                + " VULKAN=stripped(fd49-r29)"
                + " LD_PRELOAD=" + execEnvVars.get("LD_PRELOAD"));
        try {
            File xdir = new File(rootDir, "usr/tmp/.X11-unix");
            File xsock = new File(xdir, "X0");
            File x11lib = new File(rootDir, "usr/lib/libX11.so");
            File xlibProc = new File("/proc/net/unix");
            com.winlator.cmod.core.DiagLog.i("LudashiX11", "X11 paths: rootDir=" + rootDir.getAbsolutePath()
                    + " xdir=" + xdir.getAbsolutePath() + " dirExists=" + xdir.exists()
                    + " sockExists=" + xsock.exists() + " sockLen=" + xsock.length()
                    + " libX11=" + x11lib.exists() + " /proc/net/unix=" + xlibProc.canRead());
        } catch (Throwable t) {
            com.winlator.cmod.core.DiagLog.e("LudashiX11", "X11 paths check failed", t);
        }
        int launchedPid = ProcessHelper.exec(command, execEnvVars.toStringArray(), rootDir, (status) -> {
            synchronized (lock) {
                pid = -1;
            }
            com.winlator.cmod.core.DiagLog.i("LudashiX11", "guest program exited status=" + status);
            if (terminationCallback != null)
                terminationCallback.call(status);
        });
        com.winlator.cmod.core.DiagLog.i("LudashiX11", "guest program launched pid=" + launchedPid);
        return launchedPid;
    }

    static void configureDisplayXEnvironment(EnvVars execEnvVars, Container container, Shortcut shortcut) {
        boolean useDisplayX = (shortcut != null
                ? shortcut.getUseDisplayX()
                : container != null && container.getUseDisplayX());
        boolean trueDisplayX = shortcut != null
                ? shortcut.getTrueDisplayX()
                : container != null && container.getTrueDisplayX();
        String surfaceFormat = shortcut != null
                ? shortcut.getSurfaceFormat()
                : container != null ? container.getSurfaceFormat() : "rgba8";

        execEnvVars.put("WRAPPER_SURFACE_FORMAT", surfaceFormat);
        if (useDisplayX) execEnvVars.put("DISPLAYX_SURFACE_FORMAT", surfaceFormat);
        else execEnvVars.remove("DISPLAYX_SURFACE_FORMAT");
        if (useDisplayX) {
            execEnvVars.put("DISPLAYX_PRESENT_MODE", shortcut != null
                    ? shortcut.getDisplayXPresentMode() : container.getDisplayXPresentMode());
        } else {
            execEnvVars.remove("DISPLAYX_PRESENT_MODE");
        }

        final String displayXLayer = "VK_LAYER_DISPLAYX_display_x";
        String enabledLayers = execEnvVars.get("VK_INSTANCE_LAYERS");
        if (useDisplayX && trueDisplayX) {
            execEnvVars.put("VK_INSTANCE_LAYERS", displayXLayer);
            String range = shortcut != null ? shortcut.getDisplayXDynamicRange() : container.getDisplayXDynamicRange();
            if ("hdr".equals(range)) execEnvVars.put("DXVK_HDR", "1");
        } else {
            StringBuilder filteredLayers = new StringBuilder();
            if (enabledLayers != null && !enabledLayers.isEmpty()) {
                for (String layer : enabledLayers.split(":")) {
                    if (layer.isEmpty() || layer.equals(displayXLayer)) continue;
                    if (filteredLayers.length() > 0) filteredLayers.append(':');
                    filteredLayers.append(layer);
                }
            }
            if (filteredLayers.length() > 0) {
                execEnvVars.put("VK_INSTANCE_LAYERS", filteredLayers.toString());
            } else {
                execEnvVars.remove("VK_INSTANCE_LAYERS");
            }
        }

    }

    private void addBox64EnvVars(EnvVars envVars, boolean enableLogs) {
        envVars.put("BOX64_NOBANNER", ProcessHelper.PRINT_DEBUG && enableLogs ? "0" : "1");
        envVars.put("BOX64_DYNAREC", "1");

        if (enableLogs) {
            envVars.put("BOX64_LOG", "1");
            envVars.put("BOX64_DYNAREC_MISSING", "1");
        }

        envVars.putAll(Box64PresetManager.getEnvVars("box64", environment.getContext(), box64Preset));
        envVars.put("BOX64_X11GLX", "1");
        envVars.put("BOX64_NORCFILES", "1");
    }

    public void suspendProcess() {
        synchronized (lock) {
            if (pid != -1) ProcessHelper.suspendProcess(pid);
        }
    }

    public void resumeProcess() {
        synchronized (lock) {
            if (pid != -1) ProcessHelper.resumeProcess(pid);
        }
    }
}
