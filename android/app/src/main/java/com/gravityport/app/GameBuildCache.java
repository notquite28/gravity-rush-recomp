package com.gravityport.app;

import android.content.Context;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.DataInputStream;
import java.io.EOFException;
import java.io.IOException;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;

/** Files and identities for independently reusable guest code and translated shaders. */
final class GameBuildCache {
    private static final LinkOption NO_LINKS = LinkOption.NOFOLLOW_LINKS;
    final Path root;
    final Path game;
    final Path shaders;
    private final boolean legacyCompatible;

    static GameBuildCache open(Context context) throws IOException {
        try (BufferedReader in = new BufferedReader(new InputStreamReader(
                context.getAssets().open("game-build-keys.json"), StandardCharsets.US_ASCII))) {
            String line = in.readLine();
            if (line == null) throw new IOException("Missing game build-cache keys in the APK.");
            return new GameBuildCache(context.getFilesDir().toPath().resolve("game-build"), new JSONObject(line));
        } catch (JSONException e) {
            throw new IOException("Invalid game build-cache keys in the APK.", e);
        }
    }

    GameBuildCache(Path root, JSONObject keys) throws IOException, JSONException {
        if (keys.getInt("schema") != 1) throw new IOException("Unsupported game build-cache schema.");
        this.root = root;
        game = root.resolve("game-" + key(keys, "game") + ".so");
        shaders = root.resolve("shaders-" + key(keys, "shaders"));
        legacyCompatible = keys.optBoolean("legacyCompatible", false);
    }

    private static String key(JSONObject keys, String name) throws JSONException, IOException {
        String key = keys.getString(name);
        if (!key.matches("[0-9a-f]{64}")) throw new IOException("Invalid game build-cache key: " + name);
        return key;
    }

    boolean needsGame() { return !validGame(game); }
    boolean needsShaders() { return !validShaders(shaders); }

    static boolean validGame(Path path) {
        // The native loader separately checks ELF compatibility, symbols and guest ABI.
        try {
            return Files.isRegularFile(path, NO_LINKS) && !Files.isWritable(path) && Files.size(path) >= 64;
        } catch (IOException e) {
            return false;
        }
    }

    static boolean validShaders(Path path) {
        return Files.isDirectory(path, NO_LINKS) && Files.isRegularFile(path.resolve("manifest.json"), NO_LINKS);
    }

    Path legacyCandidate() throws IOException {
        if (!legacyCompatible || !Files.isDirectory(root)) return null;
        Path candidate = null;
        try (var dirs = Files.newDirectoryStream(root, "*-dual")) {
            for (Path dir : dirs) {
                if (!dir.getFileName().toString().matches("[0-9]+-dual") || !Files.isDirectory(dir, NO_LINKS)
                        || !validGame(dir.resolve("game.so")) || !validShaders(dir.resolve("shaders"))) continue;
                if (candidate != null) return null; // Can't establish which build the user is confirming.
                candidate = dir;
            }
        }
        return candidate;
    }

    Path validatedLegacyCandidate() throws IOException {
        Path legacy = legacyCandidate();
        return legacy != null && completeLegacy(legacy) ? legacy : null;
    }

    private static boolean completeLegacy(Path legacy) throws IOException {
        try (DataInputStream in = new DataInputStream(Files.newInputStream(legacy.resolve("game.so")))) {
            byte[] header = new byte[20];
            in.readFully(header);
            // ELF64 little endian, shared object, AArch64.
            if (header[0] != 0x7f || header[1] != 'E' || header[2] != 'L' || header[3] != 'F'
                    || header[4] != 2 || header[5] != 1 || header[16] != 3 || header[17] != 0
                    || (header[18] & 255) != 183 || header[19] != 0) return false;
        } catch (EOFException e) {
            return false;
        }
        Path shaders = legacy.resolve("shaders");
        Path manifest = shaders.resolve("manifest.json");
        if (Files.size(manifest) > 1024 * 1024) return false;
        try {
            JSONObject json = new JSONObject(new String(Files.readAllBytes(manifest), StandardCharsets.UTF_8));
            var entries = json.getJSONArray("shaders");
            int count = json.getInt("count");
            if (json.getInt("format_version") != 1 || count <= 0 || json.getInt("translated") != count
                    || entries.length() != count) return false;
            var hashes = new java.util.HashSet<String>();
            for (int i = 0; i < count; i++) {
                JSONObject entry = entries.getJSONObject(i);
                String hash = entry.getString("hash");
                Path spirv = shaders.resolve(hash + ".spv");
                if (!entry.getBoolean("ok") || !hash.matches("[0-9a-f]{16}") || !hashes.add(hash)
                        || !Files.isRegularFile(spirv, NO_LINKS) || Files.size(spirv) != entry.getLong("spirv_size")
                        || !Files.isRegularFile(shaders.resolve(hash + ".json"), NO_LINKS)) return false;
            }
            return true;
        } catch (JSONException e) {
            return false;
        }
    }

    static void publish(Path source, Path dest) throws IOException {
        DecryptedDump.remove(dest);
        Files.move(source, dest, StandardCopyOption.ATOMIC_MOVE);
    }
}
