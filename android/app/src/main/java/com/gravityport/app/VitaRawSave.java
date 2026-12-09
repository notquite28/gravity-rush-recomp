package com.gravityport.app;

import android.content.Context;
import android.util.AtomicFile;

import java.io.DataInputStream;
import java.io.EOFException;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.IOException;
import java.util.Arrays;
import java.util.concurrent.CancellationException;
import java.util.function.BooleanSupplier;

final class VitaRawSave {
    private static final String CACHE_NAME = "vita-raw-save-keys";

    private VitaRawSave() {}

    static void decode(File source, File output, int plaintextSlots, Context context,
                       BooleanSupplier cancelled) throws IOException {
        checkCancelled(cancelled);
        if (!GameImporter.load()) throw new IOException("The importer library is missing from this build.");
        byte[] keys = loadKeys(context, cancelled);
        try {
            checkCancelled(cancelled);
            String error;
            try {
                error = nativeDecodeMixed(source.getAbsolutePath(), output.getAbsolutePath(), keys, plaintextSlots);
            } catch (UnsatisfiedLinkError e) {
                throw new IOException("This build of the importer does not support raw Vita saves.", e);
            }
            checkCancelled(cancelled);
            if (error != null) throw new IOException(error);
        } finally {
            Arrays.fill(keys, (byte) 0);
        }
    }

    private static synchronized byte[] loadKeys(Context context, BooleanSupplier cancelled) throws IOException {
        checkCancelled(cancelled);
        AtomicFile cache = new AtomicFile(new File(context.getNoBackupFilesDir(), CACHE_NAME));
        byte[] keys = readCachedKeys(cache);
        if (keys != null) return keys;

        try {
            keys = VitaKeyDownload.downloadSaveKeys(cancelled);
        } catch (IOException e) {
            checkCancelled(cancelled);
            throw new IOException("Could not download Vita savedata support. The first raw Vita save import requires access to GitHub.", e);
        }
        boolean complete = false;
        FileOutputStream out = null;
        try {
            checkCancelled(cancelled);
            out = cache.startWrite();
            out.write(keys);
            checkCancelled(cancelled);
            cache.finishWrite(out);
            complete = true;
            return keys;
        } finally {
            if (!complete) {
                Arrays.fill(keys, (byte) 0);
                if (out != null) cache.failWrite(out);
            }
        }
    }

    private static byte[] readCachedKeys(AtomicFile cache) throws IOException {
        byte[] keys = new byte[VitaKeySource.SAVE_SIZE];
        boolean valid = false;
        try {
            try (DataInputStream in = new DataInputStream(cache.openRead())) {
                in.readFully(keys);
                if (in.read() != -1) return null;
            } catch (FileNotFoundException | EOFException e) {
                return null;
            }
            valid = VitaKeyDownload.validSaveKeys(keys);
            return valid ? keys : null;
        } finally {
            if (!valid) Arrays.fill(keys, (byte) 0);
        }
    }

    private static void checkCancelled(BooleanSupplier cancelled) {
        if (Thread.currentThread().isInterrupted() || cancelled.getAsBoolean()) {
            throw new CancellationException();
        }
    }

    private static native String nativeDecodeMixed(String source, String output, byte[] keys, int plaintextSlots);
}
