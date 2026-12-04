package com.gravityport.app;

import android.content.Context;
import android.content.pm.PackageManager;

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.Arrays;
import java.util.Comparator;
import java.util.Map;
import java.util.concurrent.CancellationException;
import java.util.function.Consumer;
import java.util.stream.Stream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/** Builds and publishes a native guest module from the locally imported game. */
final class GameBuild {
    private volatile boolean cancelled;
    private volatile Process child;

    private static Path cache(Context c) {
        return c.getFilesDir().toPath().resolve("game-build");
    }

    private static Path installed(Context c, int fps) {
        if (fps != 30 && fps != 60) throw new IllegalArgumentException("Unsupported build rate: " + fps);
        try {
            long stamp = c.getPackageManager().getPackageInfo(c.getPackageName(), 0).lastUpdateTime;
            return cache(c).resolve(stamp + "-" + fps);
        } catch (PackageManager.NameNotFoundException e) {
            throw new IllegalStateException(e);
        }
    }

    static String[] find(Context c, int fps) {
        Path output = installed(c, fps);
        Path library = output.resolve("game.so");
        Path shaders = output.resolve("shaders");
        if (!Files.isRegularFile(library) || Files.isWritable(library) ||
                !Files.isRegularFile(shaders.resolve("manifest.json"))) return null;
        return new String[] {library.toString(), shaders.toString(), Integer.toString(fps)};
    }

    void cancel() {
        cancelled = true;
        Process p = child;
        if (p != null) p.destroy();
    }

    private void checkCancelled() {
        if (cancelled) throw new CancellationException();
    }

    // Serializes builds, including when Android recreates the launcher after rotation.
    void run(Context c, File elf, int fps, Consumer<String> progress) throws IOException, InterruptedException {
        synchronized (GameBuild.class) {
            checkCancelled();
            if (find(c, fps) != null) return;
            Files.createDirectories(cache(c));
            Path staging = Files.createTempDirectory(cache(c), "staging-");
            try {
                Path tools = Files.createDirectory(staging.resolve("tools"));
                Path work = Files.createDirectory(staging.resolve("work"));
                Path output = Files.createDirectory(staging.resolve("output"));
                progress.accept("Preparing build tools…");
                extract(c, tools);
                compile(c, elf, fps, tools, work, output, progress);
                checkCancelled();
                Path library = output.resolve("game.so");
                if (!Files.isRegularFile(library) || Files.isWritable(library) ||
                        !Files.isRegularFile(output.resolve("shaders/manifest.json"))) {
                    throw new IOException("The build did not produce a read-only game module and shader cache.");
                }
                Files.move(output, installed(c, fps), StandardCopyOption.ATOMIC_MOVE);
            } finally {
                removeStaging(staging);
            }
        }
    }

    private void extract(Context c, Path tools) throws IOException {
        try (ZipInputStream zip = new ZipInputStream(c.getAssets().open("gr-build.zip"))) {
            byte[] buffer = new byte[65536];
            for (ZipEntry entry; (entry = zip.getNextEntry()) != null; ) {
                checkCancelled();
                Path dest = tools.resolve(entry.getName()).normalize();
                if (!dest.startsWith(tools)) throw new IOException("Invalid build tool path");
                if (entry.isDirectory()) {
                    Files.createDirectories(dest);
                } else {
                    Files.createDirectories(dest.getParent());
                    try (java.io.OutputStream out = Files.newOutputStream(dest)) {
                        for (int n; (n = zip.read(buffer)) != -1; ) {
                            checkCancelled();
                            out.write(buffer, 0, n);
                        }
                    }
                }
            }
        }
    }

    private void compile(Context c, File elf, int fps, Path tools, Path work, Path output,
                         Consumer<String> progress) throws IOException, InterruptedException {
        String nativeDir = c.getApplicationInfo().nativeLibraryDir;
        File python = new File(nativeDir, "libgr_python.so");
        if (!python.canExecute()) throw new IOException("This APK is missing the installed build tools.");
        ProcessBuilder pb = new ProcessBuilder(Arrays.asList(python.getPath(), tools.resolve("build_game_on_device.py").toString(),
                "--elf", elf.getAbsolutePath(), "--fps", Integer.toString(fps), "--tools", tools.toString(),
                "--work", work.toString(), "--output", output.toString(), "--native-dir", nativeDir));
        pb.directory(work.toFile()).redirectErrorStream(true);
        Map<String, String> env = pb.environment();
        env.put("LD_LIBRARY_PATH", nativeDir);
        env.put("PYTHONHOME", tools.resolve("python").toString());
        env.put("PYTHONPATH", tools.resolve("capstone-python").toString());
        env.put("LIBCAPSTONE_PATH", nativeDir);
        env.put("TMPDIR", work.toString());
        env.put("PYTHONDONTWRITEBYTECODE", "1");
        checkCancelled();
        Process p = pb.start();
        child = p;
        if (cancelled) p.destroy();
        String latest = "Build process did not report an error message.";
        Path buildLog = cache(c).resolve("last-build.log");
        try (BufferedReader log = new BufferedReader(new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8));
             java.io.BufferedWriter diagnostics = Files.newBufferedWriter(buildLog)) {
            for (String line; (line = log.readLine()) != null; ) {
                diagnostics.write(line);
                diagnostics.newLine();
                diagnostics.flush();
                if (line.startsWith("GR_BUILD: ")) progress.accept(line.substring(10));
                else if (!line.trim().isEmpty()) latest = line;
            }
            int status = p.waitFor();
            checkCancelled();
            if (status != 0) throw new IOException("Build exited with status " + status + ": " + latest);
        } finally {
            p.destroy();
            child = null;
        }
    }

    private static void removeStaging(Path root) {
        try (Stream<Path> paths = Files.walk(root)) {
            for (Path p : (Iterable<Path>) paths.sorted(Comparator.reverseOrder())::iterator) Files.deleteIfExists(p);
        } catch (IOException e) {
            android.util.Log.w("GravityPort", "Could not remove temporary game build", e);
        }
    }
}
