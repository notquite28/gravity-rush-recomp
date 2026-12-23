package com.gravityport.app;

import android.content.Context;
import android.util.AtomicFile;
import android.util.Log;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.IOException;

final class BloomOptimization {
    private BloomOptimization() {}

    private static AtomicFile settingFile(Context context) {
        // Read fresh in either process, including when the launcher is still alive.
        return new AtomicFile(new File(context.getFilesDir(), "bloom_optimization"));
    }

    static boolean read(Context context) {
        try {
            byte[] data = settingFile(context).readFully();
            return data.length == 1 && data[0] == '1';
        } catch (FileNotFoundException e) {
            return false;
        } catch (IOException e) {
            Log.w("BloomOptimization", "Could not read the saved setting", e);
            return false;
        }
    }

    static boolean write(Context context, boolean enabled) {
        AtomicFile file = settingFile(context);
        FileOutputStream output = null;
        try {
            output = file.startWrite();
            output.write(enabled ? '1' : '0');
            file.finishWrite(output);
            return true;
        } catch (IOException e) {
            if (output != null) file.failWrite(output);
            Log.w("BloomOptimization", "Could not save the setting", e);
            return false;
        }
    }
}
