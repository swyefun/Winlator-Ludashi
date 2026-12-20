package com.winlator.cmod.xenvironment.components;

import com.winlator.cmod.widget.NativeX11View;
import com.winlator.cmod.xconnector.UnixSocketConfig;
import com.winlator.cmod.xenvironment.EnvironmentComponent;
import java.io.File;

/** Exactly one display :0 owner; no Java XServerComponent is started for this backend. */
public final class NativeX11Component extends EnvironmentComponent {
    private final NativeX11View view;
    public NativeX11Component(NativeX11View view) { this.view = view; }
    @Override public void start() {
        File root = environment.getImageFs().getRootDir();
        File socket = new File(root, UnixSocketConfig.XSERVER_PATH.substring(1));
        // Mirror UnixSocketConfig.createSocket(): a socket left behind by a killed
        // previous run would make bind() fail with EADDRINUSE and leave Wine without
        // a display (it then hangs in x11drv init with no visible error).
        File dir = socket.getParentFile();
        if (dir != null) {
            if (socket.exists() && !socket.delete())
                com.winlator.cmod.core.DiagLog.w("LudashiX11", "Cannot remove stale X11 socket " + socket);
            if (!dir.isDirectory() && !dir.mkdirs())
                com.winlator.cmod.core.DiagLog.w("LudashiX11", "Cannot create X11 socket dir " + dir);
        }
        String socketPath = socket.getAbsolutePath();
        String shmPath = new File(root, UnixSocketConfig.SYSVSHM_SERVER_PATH.substring(1)).getAbsolutePath();
        com.winlator.cmod.core.DiagLog.i("LudashiX11", "NativeX11Component.start socket=" + socketPath + " shm=" + shmPath + " socketExistsBefore=" + socket.exists());
        view.start(socketPath, shmPath);
        com.winlator.cmod.core.DiagLog.i("LudashiX11", "NativeX11Component.start completed");
    }
    @Override public void stop() { view.close(); }
}
