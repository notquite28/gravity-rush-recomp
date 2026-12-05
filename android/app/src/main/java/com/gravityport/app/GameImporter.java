package com.gravityport.app;

import java.io.IOException;
import java.util.concurrent.CancellationException;

/** JNI bridge to libgrimport.so (PKG -> game data importer, see cpp/import/gr_import.c). */
public final class GameImporter {
    public static final int PH_PREPARE = 0, PH_EXTRACT = 1, PH_DECRYPT = 2, PH_FINISH = 3;
    private static final int OK = 0, ERR_CANCELLED = 10;

    public interface Listener {
        /** return true to cancel the import */
        boolean onProgress(int phase, long done, long total, String item);
    }

    private static final Object IMPORT_LOCK = new Object();
    private static boolean loaded;

    private GameImporter() {
    }

    public static synchronized boolean load() {
        if (!loaded) {
            try {
                System.loadLibrary("grimport");
                loaded = true;
            } catch (UnsatisfiedLinkError e) {
                android.util.Log.e("GravityPort", "libgrimport missing: " + e);
            }
        }
        return loaded;
    }

    public static boolean isComplete(String filesDir) {
        return load() && nativeIsComplete(filesDir);
    }

    public static void deleteGame(String filesDir) {
        if (load()) {
            synchronized (IMPORT_LOCK) {
                nativeDelete(filesDir);
            }
        }
    }

    /** Blocking. Keep the native result and its message together without taking the class lock. */
    static void run(int pkgFd, long pkgSize, String zrif, byte[] rif, byte[] keys,
                    String filesDir, Listener listener) throws IOException {
        if (!load()) throw new IOException("The importer library is missing from this build.");
        synchronized (IMPORT_LOCK) {
            int rc = BuildConfig.GR_BOOTSTRAP
                    ? nativeImportWithKeys(pkgFd, pkgSize, zrif, rif, keys, filesDir, listener)
                    : nativeImport(pkgFd, pkgSize, zrif, rif, filesDir, listener);
            if (rc == ERR_CANCELLED) throw new CancellationException();
            if (rc != OK) throw new IOException(nativeMessage());
        }
    }

    private static native int nativeImport(int fd, long size, String zrif, byte[] rif, String dest, Listener l);

    private static native int nativeImportWithKeys(int fd, long size, String zrif, byte[] rif,
                                                   byte[] keys, String dest, Listener l);

    private static native String nativeMessage();

    private static native boolean nativeIsComplete(String dest);

    private static native int nativeDelete(String dest);
}
