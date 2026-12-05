package com.gravityport.app;

import android.content.Context;

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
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

    static final class Progress {
        private static final String PREFIX = "GR_BUILD:\t";
        static final int STEPS = 8;
        final int step, done, total;
        final String detail;

        Progress(int step, int done, int total, String detail) {
            this.step = step;
            this.done = done;
            this.total = total;
            this.detail = detail;
        }

        static Progress parse(String line) {
            if (!line.startsWith(PREFIX)) return null;
            String[] parts = line.substring(PREFIX.length()).split("\t", 4);
            if (parts.length != 4 || parts[3].isEmpty()) return null;
            try {
                int step = Integer.parseInt(parts[0]);
                int done = Integer.parseInt(parts[1]);
                int total = Integer.parseInt(parts[2]);
                if (step >= 2 && step < STEPS && done >= 0 && done <= total) {
                    return new Progress(step, done, total, parts[3]);
                }
            } catch (NumberFormatException ignored) {
                // Diagnostics include raw tool output; it is not part of the progress protocol.
            }
            return null;
        }
    }

    static String[] find(Context c, int fps) {
        try {
            GameBuildCache cache = GameBuildCache.open(c);
            if (!cache.needsGame() && !cache.needsShaders()) {
                return new String[] {cache.game.toString(), cache.shaders.toString(), Integer.toString(fps)};
            }
        } catch (IOException e) {
            android.util.Log.w("GravityPort", "Could not read game build-cache keys", e);
        }
        return null;
    }

    static boolean canReuseLegacy(Context c) {
        try {
            return GameBuildCache.open(c).legacyCandidate() != null;
        } catch (IOException e) {
            android.util.Log.w("GravityPort", "Could not check for a previous game build", e);
            return false;
        }
    }

    synchronized void cancel() {
        cancelled = true;
        Process p = child;
        if (p != null) p.destroy();
    }

    boolean isCancelled() {
        return cancelled;
    }

    private void checkCancelled() {
        if (cancelled) throw new CancellationException();
    }

    private synchronized void publish(Path source, GameBuildCache cache, boolean game, boolean shaders)
            throws IOException {
        checkCancelled();
        if (game) GameBuildCache.publish(source.resolve("game.so"), cache.game);
        if (shaders) GameBuildCache.publish(source.resolve("shaders"), cache.shaders);
    }

    // Serializes builds, including when Android recreates the launcher after rotation.
    void run(Context c, File elf, boolean reuseLegacy, Consumer<Progress> progress)
            throws IOException, InterruptedException {
        synchronized (GameBuild.class) {
            checkCancelled();
            GameBuildCache cache = GameBuildCache.open(c);
            if (reuseLegacy && (cache.needsGame() || cache.needsShaders())) {
                progress.accept(new Progress(1, 0, 0, "Checking the previous game build"));
                try {
                    Path legacy = cache.validatedLegacyCandidate();
                    if (legacy != null) {
                        publish(legacy, cache, cache.needsGame(), cache.needsShaders());
                        android.util.Log.i("GravityPort", "Reused previous game build");
                    }
                } catch (IOException e) {
                    android.util.Log.w("GravityPort", "Could not reuse the previous game build", e);
                }
            }
            checkCancelled();
            boolean game = cache.needsGame(), shaders = cache.needsShaders();
            if (!game && !shaders) return;
            String parts = game && shaders ? "both" : game ? "game" : "shaders";
            progress.accept(new Progress(1, 0, 0, game && shaders ? "Preparing game code and shaders"
                    : game ? "Updating the game library; reusing shaders" : "Updating shaders; reusing the game library"));
            Files.createDirectories(cache.root);
            Path staging = Files.createTempDirectory(cache.root, "staging-");
            try {
                Path tools = Files.createDirectory(staging.resolve("tools"));
                Path work = Files.createDirectory(staging.resolve("work"));
                Path output = Files.createDirectory(staging.resolve("output"));
                extract(c, tools);
                compile(c, elf, tools, work, output, parts, cache.root.resolve("last-build.log"), progress);
                checkCancelled();
                progress.accept(new Progress(Progress.STEPS, 0, 0, "Saving the updated game files"));
                Path library = output.resolve("game.so"), translated = output.resolve("shaders");
                if ((game && !GameBuildCache.validGame(library)) || (shaders && !GameBuildCache.validShaders(translated))) {
                    throw new IOException("The build did not produce the requested game files.");
                }
                publish(output, cache, game, shaders);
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

    private void compile(Context c, File elf, Path tools, Path work, Path output,
                         String parts, Path buildLog, Consumer<Progress> progress) throws IOException, InterruptedException {
        String nativeDir = c.getApplicationInfo().nativeLibraryDir;
        File python = new File(nativeDir, "libgr_python.so");
        if (!python.canExecute()) throw new IOException("This APK is missing the installed build tools.");
        ProcessBuilder pb = new ProcessBuilder(Arrays.asList(python.getPath(), tools.resolve("build_game_on_device.py").toString(),
                "--elf", elf.getAbsolutePath(), "--tools", tools.toString(),
                "--work", work.toString(), "--output", output.toString(), "--native-dir", nativeDir, "--parts", parts));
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
        try (BufferedReader log = new BufferedReader(new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8));
             java.io.BufferedWriter diagnostics = Files.newBufferedWriter(buildLog)) {
            for (String line; (line = log.readLine()) != null; ) {
                diagnostics.write(line);
                diagnostics.newLine();
                diagnostics.flush();
                Progress update = Progress.parse(line);
                if (update != null) progress.accept(update);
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
