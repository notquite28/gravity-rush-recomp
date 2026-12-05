package com.gravityport.app;

import android.content.Context;
import android.content.ContextWrapper;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.attribute.PosixFilePermission;
import java.security.MessageDigest;
import java.util.Arrays;
import java.util.EnumSet;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.concurrent.CancellationException;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

/** Run from an instrumentation wrapper with GameBuildTransferTest.run(getTargetContext()). */
public final class GameBuildTransferTest {
    private static final String HASH = "0123456789abcdef";
    private static final String SPV = "shaders/" + HASH + ".spv";
    private static final String JSON = "shaders/" + HASH + ".json";

    private GameBuildTransferTest() {}

    public static void run(Context context) throws Exception {
        Path root = Files.createTempDirectory(context.getCacheDir().toPath(), "build-transfer-test-");
        try {
            Context source = fixture(context, root.resolve("source"));
            seed(source, 1);
            GameBuildCache sourceCache = GameBuildCache.open(source);
            // These deliberately unrelated files must never leave the source device.
            Files.write(source.getFilesDir().toPath().resolve("save.dat"), new byte[] {1});
            Files.write(sourceCache.root.resolve("last-build.log"), new byte[] {2});
            Files.createDirectory(sourceCache.root.resolve("drivers"));
            Files.write(sourceCache.root.resolve("drivers/driver.so"), new byte[] {3});
            OpenOutput exported = new OpenOutput();
            GameBuildTransfer.exportBuild(source, exported, () -> false, message -> {});
            require(!exported.closed, "Export closed the caller's document stream");
            byte[] archive = exported.toByteArray();
            Map<String, byte[]> files = unpack(archive);
            require(files.keySet().equals(new java.util.HashSet<>(Arrays.asList(
                    "game.so", "shaders/manifest.json", SPV, JSON, "transfer.json"))), "Export leaked nonportable files");

            Context target = fixture(context, root.resolve("target"));
            OpenInput imported = new OpenInput(archive);
            GameBuildTransfer.importBuild(target, imported, () -> false, message -> {});
            require(!imported.closed, "Import closed the caller's document stream");
            GameBuildCache targetCache = GameBuildCache.open(target);
            require(!targetCache.needsGame() && !targetCache.needsShaders(), "Roundtrip cache is not ready");
            require(Arrays.equals(files.get("game.so"), Files.readAllBytes(targetCache.game)), "Native payload changed");
            require(Arrays.equals(files.get(SPV), Files.readAllBytes(targetCache.shaders.resolve(HASH + ".spv"))), "SPIR-V changed");
            require(!Files.isWritable(targetCache.game), "Imported native code is writable");
            cleanStages(targetCache);

            // A compatible, valid target may differ byte-for-byte. Never replace its ready components.
            Context existing = fixture(context, root.resolve("existing"));
            seed(existing, 9);
            GameBuildCache existingCache = GameBuildCache.open(existing);
            byte[] oldLibrary = Files.readAllBytes(existingCache.game);
            byte[] oldMetadata = Files.readAllBytes(existingCache.shaders.resolve(HASH + ".json"));
            GameBuildTransfer.importBuild(existing, new ByteArrayInputStream(archive), () -> false, message -> {});
            unchanged(existingCache, oldLibrary, oldMetadata);

            // Replace only an invalid shader component, retaining the ready native library.
            Files.write(existingCache.shaders.resolve(HASH + ".json"), "{}".getBytes(StandardCharsets.UTF_8));
            GameBuildTransfer.importBuild(existing, new ByteArrayInputStream(archive), () -> false, message -> {});
            require(Arrays.equals(oldLibrary, Files.readAllBytes(existingCache.game)), "Import replaced valid native code");
            require(Arrays.equals(files.get(JSON), Files.readAllBytes(existingCache.shaders.resolve(HASH + ".json"))),
                    "Import did not replace the invalid shader cache");
            oldMetadata = Files.readAllBytes(existingCache.shaders.resolve(HASH + ".json"));

            Context nativeOnly = fixture(context, root.resolve("native-only"));
            seed(nativeOnly, 5);
            GameBuildCache nativeCache = GameBuildCache.open(nativeOnly);
            byte[] retainedMetadata = Files.readAllBytes(nativeCache.shaders.resolve(HASH + ".json"));
            Files.setPosixFilePermissions(nativeCache.game, EnumSet.of(PosixFilePermission.OWNER_READ,
                    PosixFilePermission.OWNER_WRITE));
            GameBuildTransfer.importBuild(nativeOnly, new ByteArrayInputStream(archive), () -> false, message -> {});
            require(Arrays.equals(files.get("game.so"), Files.readAllBytes(nativeCache.game)), "Writable native code was not replaced");
            require(Arrays.equals(retainedMetadata, Files.readAllBytes(nativeCache.shaders.resolve(HASH + ".json"))),
                    "Import replaced valid shaders while repairing native code");
            Files.delete(nativeCache.game);
            GameBuildTransfer.importBuild(nativeOnly, new ByteArrayInputStream(archive), () -> false, message -> {});
            require(Arrays.equals(retainedMetadata, Files.readAllBytes(nativeCache.shaders.resolve(HASH + ".json"))),
                    "Import replaced valid shaders while filling a missing native library");
            cleanStages(nativeCache);

            // Corruption, including internally consistent but incompatible payloads, must fail before publication.
            Map<String, byte[]> bad = copy(files);
            bad.get("game.so")[127] ^= 1;
            rejects(existing, pack(bad, false));
            unchanged(existingCache, oldLibrary, oldMetadata);
            bad = copy(files);
            bad.put("game.so", Arrays.copyOf(bad.get("game.so"), 63));
            rejects(existing, pack(bad, false));
            unchanged(existingCache, oldLibrary, oldMetadata);
            bad = copy(files);
            bad.get("game.so")[18] = 62; // x86-64 native ELF, with updated corruption receipts.
            rejects(existing, pack(bad, true));
            unchanged(existingCache, oldLibrary, oldMetadata);
            bad = copy(files);
            bad.get(SPV)[0] = 0;
            rejects(existing, pack(bad, true));
            unchanged(existingCache, oldLibrary, oldMetadata);
            bad = copy(files);
            ByteBuffer.wrap(bad.get(SPV)).order(ByteOrder.LITTLE_ENDIAN).putInt(44, 4); // Fragment entry in vertex manifest.
            rejects(existing, pack(bad, true));
            bad = copy(files);
            ByteBuffer.wrap(bad.get(SPV)).order(ByteOrder.LITTLE_ENDIAN).putInt(20, 0); // Zero-width instruction.
            rejects(existing, pack(bad, true));
            bad = copy(files);
            JSONObject metadata = object(bad.get(JSON));
            metadata.put("hash", "ffffffffffffffff");
            bad.put(JSON, bytes(metadata));
            rejects(existing, pack(bad, true));
            bad = copy(files);
            bad.remove(JSON);
            rejects(existing, pack(bad, true));
            bad = copy(files);
            bad.put("shaders/fedcba9876543210.json", "{}".getBytes(StandardCharsets.UTF_8));
            rejects(existing, pack(bad, true));
            unchanged(existingCache, oldLibrary, oldMetadata);

            for (String key : Arrays.asList("schema", "hostAbi", "game", "shaders")) {
                bad = copy(files);
                JSONObject transfer = object(bad.get("transfer.json"));
                JSONObject keys = transfer.getJSONObject("keys");
                if (key.equals("schema") || key.equals("hostAbi")) keys.put(key, keys.getLong(key) + 1);
                else {
                    String zero = "0000000000000000000000000000000000000000000000000000000000000000";
                    keys.put(key, keys.getString(key).equals(zero) ? zero.replace('0', '1') : zero);
                }
                bad.put("transfer.json", bytes(transfer));
                IOException error = rejects(existing, pack(bad, false));
                require(error.getMessage().contains("version") && error.getMessage().contains("rebuild"),
                        "Key mismatch does not explain how to recover");
                unchanged(existingCache, oldLibrary, oldMetadata);
            }
            bad = copy(files);
            JSONObject transfer = object(bad.get("transfer.json"));
            transfer.put("format_version", 2);
            bad.put("transfer.json", bytes(transfer));
            rejects(existing, pack(bad, false));
            bad = copy(files);
            transfer = object(bad.get("transfer.json"));
            JSONArray receipts = transfer.getJSONArray("files");
            receipts.put(new JSONObject(receipts.getJSONObject(0).toString()));
            bad.put("transfer.json", bytes(transfer));
            rejects(existing, pack(bad, false));
            bad = copy(files);
            transfer = object(bad.get("transfer.json"));
            transfer.getJSONArray("files").getJSONObject(0).put("size", 1024L * 1024 * 1024 + 1);
            bad.put("transfer.json", bytes(transfer));
            rejects(existing, pack(bad, false));

            for (String path : Arrays.asList("../game.so", "/game.so", "shaders/../game.so", "shaders\\bad.spv",
                    "drivers/driver.so", "save.dat", "decrypted-game/eboot.bin.elf", "shaders/")) {
                bad = copy(files);
                bad.put(path, new byte[] {1});
                rejects(existing, pack(bad, false));
                unchanged(existingCache, oldLibrary, oldMetadata);
            }
            bad = copy(files);
            bad.put("gxme.so", files.get("game.so"));
            byte[] duplicate = pack(bad, false);
            replaceAscii(duplicate, "gxme.so", "game.so");
            rejects(existing, duplicate);
            for (int missing : new int[] {1, 12, 22, 64}) {
                rejects(existing, Arrays.copyOf(archive, archive.length - missing));
                unchanged(existingCache, oldLibrary, oldMetadata);
            }
            byte[] badCrc = archive.clone();
            ByteBuffer headers = ByteBuffer.wrap(badCrc).order(ByteOrder.LITTLE_ENDIAN);
            for (int i = 0; i + 46 <= badCrc.length; i++) {
                if (headers.getInt(i) == 0x02014b50) {
                    badCrc[i + 16] ^= 1;
                    break;
                }
            }
            rejects(existing, badCrc);
            unchanged(existingCache, oldLibrary, oldMetadata);
            byte[] excessCount = archive.clone();
            ByteBuffer end = ByteBuffer.wrap(excessCount).order(ByteOrder.LITTLE_ENDIAN);
            end.putShort(excessCount.length - 22 + 8, (short) 9000);
            end.putShort(excessCount.length - 22 + 10, (short) 9000);
            rejects(existing, excessCount);
            byte[] oversizedDirectory = archive.clone();
            ByteBuffer.wrap(oversizedDirectory).order(ByteOrder.LITTLE_ENDIAN)
                    .putInt(oversizedDirectory.length - 22 + 12, 4 * 1024 * 1024 + 1);
            rejects(existing, oversizedDirectory);
            bad = copy(files);
            bad.put("transfer.json", new byte[4 * 1024 * 1024 + 1]);
            rejects(existing, pack(bad, false));
            bad = copy(files);
            bad.put(JSON, new byte[1024 * 1024 + 1]);
            rejects(existing, pack(bad, true));
            bad = copy(files);
            StringBuilder nested = new StringBuilder("{\"nested\":");
            for (int i = 0; i < 5000; i++) nested.append('[');
            nested.append('0');
            for (int i = 0; i < 5000; i++) nested.append(']');
            nested.append('}');
            bad.put("transfer.json", nested.toString().getBytes(StandardCharsets.UTF_8));
            rejects(existing, pack(bad, false));
            unchanged(existingCache, oldLibrary, oldMetadata);

            // Cancellation during the document read must retain the cache and remove the partial spool.
            AtomicBoolean cancelled = new AtomicBoolean();
            ByteArrayInputStream cancelling = new ByteArrayInputStream(archive) {
                @Override public synchronized int read(byte[] bytes, int offset, int length) {
                    int n = super.read(bytes, offset, Math.min(length, 128));
                    cancelled.set(true);
                    return n;
                }
            };
            try {
                GameBuildTransfer.importBuild(existing, cancelling, cancelled::get, message -> {});
                throw new AssertionError("Cancelled import succeeded");
            } catch (CancellationException expected) {
                unchanged(existingCache, oldLibrary, oldMetadata);
            }
            // Cancellation after extraction and validation must still precede any publish.
            cancelled.set(false);
            try {
                GameBuildTransfer.importBuild(existing, new ByteArrayInputStream(archive), cancelled::get,
                        message -> { if (message.equals("Saving the imported build cache")) cancelled.set(true); });
                throw new AssertionError("Late-cancelled import succeeded");
            } catch (CancellationException expected) {
                unchanged(existingCache, oldLibrary, oldMetadata);
            }

            // Source symlinks are never dereferenced, even when their targets are valid cache bytes.
            Path original = sourceCache.shaders.resolve(HASH + ".spv");
            Path outside = root.resolve("outside.spv");
            Files.move(original, outside);
            Files.createSymbolicLink(original, outside);
            try {
                GameBuildTransfer.exportBuild(source, new ByteArrayOutputStream(), () -> false, message -> {});
                throw new AssertionError("Export followed a shader symlink");
            } catch (IOException expected) {
                require(Files.exists(outside), "Export altered the symlink target");
            }
            Files.delete(original);
            Files.move(outside, original);
            Path outsideLibrary = root.resolve("outside.so");
            Files.move(sourceCache.game, outsideLibrary);
            Files.createSymbolicLink(sourceCache.game, outsideLibrary);
            try {
                GameBuildTransfer.exportBuild(source, new ByteArrayOutputStream(), () -> false, message -> {});
                throw new AssertionError("Export followed a native-library symlink");
            } catch (IOException expected) {
                require(Files.exists(outsideLibrary), "Export altered the native-library symlink target");
            }
            // An invalid dangling target cache entry is replaceable without following its link.
            Context dangling = fixture(context, root.resolve("dangling"));
            GameBuildCache danglingCache = GameBuildCache.open(dangling);
            Files.createDirectory(danglingCache.root);
            Files.createSymbolicLink(danglingCache.game, root.resolve("does-not-exist"));
            GameBuildTransfer.importBuild(dangling, new ByteArrayInputStream(archive), () -> false, message -> {});
            require(!Files.isSymbolicLink(danglingCache.game) && !danglingCache.needsGame(), "Dangling target link was not replaced");
            cleanStages(danglingCache);
        } finally {
            DecryptedDump.remove(root);
        }
    }

    private static Context fixture(Context base, Path root) throws IOException {
        Files.createDirectory(root);
        return new ContextWrapper(base) {
            @Override public File getFilesDir() { return root.toFile(); }
        };
    }

    private static void seed(Context context, int marker) throws Exception {
        GameBuildCache cache = GameBuildCache.open(context);
        Files.createDirectory(cache.root);
        byte[] library = new byte[128];
        ByteBuffer elf = ByteBuffer.wrap(library).order(ByteOrder.LITTLE_ENDIAN);
        elf.putInt(0, 0x464c457f);
        library[4] = 2;
        library[5] = 1;
        library[6] = 1;
        elf.putShort(16, (short) 3);
        elf.putShort(18, (short) 183);
        elf.putInt(20, 1);
        elf.putShort(52, (short) 64);
        library[127] = (byte) marker;
        Files.write(cache.game, library);
        Files.setPosixFilePermissions(cache.game, EnumSet.of(PosixFilePermission.OWNER_READ,
                PosixFilePermission.GROUP_READ, PosixFilePermission.OTHERS_READ));
        Files.createDirectory(cache.shaders);
        int[] words = {0x07230203, 0x00010300, 0, 5, 0,
                2 << 16 | 17, 1, // OpCapability Shader
                3 << 16 | 14, 0, 1, // OpMemoryModel Logical GLSL450
                5 << 16 | 15, 0, 1, 0x6e69616d, 0, // OpEntryPoint Vertex %1 "main"
                2 << 16 | 19, 2, // %2 = OpTypeVoid
                3 << 16 | 33, 3, 2, // %3 = OpTypeFunction %2
                5 << 16 | 54, 2, 1, 0, 3, // %1 = OpFunction %2 None %3
                2 << 16 | 248, 4, 1 << 16 | 253, 1 << 16 | 56}; // OpLabel, OpReturn, OpFunctionEnd
        ByteBuffer spirv = ByteBuffer.allocate(words.length * 4).order(ByteOrder.LITTLE_ENDIAN);
        for (int word : words) spirv.putInt(word);
        byte[] binary = spirv.array();
        Files.write(cache.shaders.resolve(HASH + ".spv"), binary);
        JSONObject metadata = new JSONObject().put("format_version", 1).put("hash", HASH).put("stage", "vertex")
                .put("entry", "main").put("gxp_size", 128).put("spirv_file", HASH + ".spv")
                .put("spirv_size", binary.length).put("spirv_sha1", hex(MessageDigest.getInstance("SHA-1").digest(binary)).substring(0, 16))
                .put("notes", "fixture " + marker);
        Files.write(cache.shaders.resolve(HASH + ".json"), bytes(metadata));
        JSONObject record = new JSONObject().put("hash", HASH).put("stage", "vertex").put("ok", true)
                .put("spirv_size", binary.length);
        JSONObject manifest = new JSONObject().put("format_version", 1).put("count", 1).put("translated", 1)
                .put("shaders", new JSONArray().put(record));
        Files.write(cache.shaders.resolve("manifest.json"), bytes(manifest));
    }

    private static Map<String, byte[]> unpack(byte[] archive) throws IOException {
        Map<String, byte[]> result = new LinkedHashMap<>();
        try (ZipInputStream zip = new ZipInputStream(new ByteArrayInputStream(archive))) {
            byte[] buffer = new byte[8192];
            for (ZipEntry entry; (entry = zip.getNextEntry()) != null;) {
                ByteArrayOutputStream bytes = new ByteArrayOutputStream();
                for (int n; (n = zip.read(buffer)) != -1;) bytes.write(buffer, 0, n);
                result.put(entry.getName(), bytes.toByteArray());
            }
        }
        return result;
    }

    private static byte[] pack(Map<String, byte[]> files, boolean updateReceipts) throws Exception {
        if (updateReceipts) {
            JSONObject transfer = object(files.get("transfer.json"));
            JSONArray receipts = new JSONArray();
            for (Map.Entry<String, byte[]> file : files.entrySet()) {
                if (file.getKey().equals("transfer.json")) continue;
                receipts.put(new JSONObject().put("path", file.getKey()).put("size", file.getValue().length)
                        .put("sha256", hex(MessageDigest.getInstance("SHA-256").digest(file.getValue()))));
            }
            transfer.put("files", receipts);
            files.put("transfer.json", bytes(transfer));
        }
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        try (ZipOutputStream zip = new ZipOutputStream(bytes)) {
            for (Map.Entry<String, byte[]> file : files.entrySet()) {
                zip.putNextEntry(new ZipEntry(file.getKey()));
                zip.write(file.getValue());
                zip.closeEntry();
            }
        }
        return bytes.toByteArray();
    }

    private static Map<String, byte[]> copy(Map<String, byte[]> files) {
        Map<String, byte[]> result = new LinkedHashMap<>();
        for (Map.Entry<String, byte[]> file : files.entrySet()) result.put(file.getKey(), file.getValue().clone());
        return result;
    }

    private static JSONObject object(byte[] bytes) throws Exception { return new JSONObject(new String(bytes, StandardCharsets.UTF_8)); }
    private static byte[] bytes(JSONObject json) { return json.toString().getBytes(StandardCharsets.UTF_8); }

    private static IOException rejects(Context context, byte[] archive) throws IOException {
        try {
            GameBuildTransfer.importBuild(context, new ByteArrayInputStream(archive), () -> false, message -> {});
        } catch (IOException expected) {
            cleanStages(GameBuildCache.open(context));
            return expected;
        }
        throw new AssertionError("Invalid cache archive was accepted");
    }

    private static void unchanged(GameBuildCache cache, byte[] library, byte[] metadata) throws IOException {
        require(Arrays.equals(library, Files.readAllBytes(cache.game)), "Failed import changed the existing native library");
        require(Arrays.equals(metadata, Files.readAllBytes(cache.shaders.resolve(HASH + ".json"))), "Failed import changed existing shaders");
        cleanStages(cache);
    }

    private static void cleanStages(GameBuildCache cache) throws IOException {
        try (var paths = Files.newDirectoryStream(cache.root, "transfer-import-*")) {
            require(!paths.iterator().hasNext(), "Import left scratch files behind");
        }
    }

    private static void replaceAscii(byte[] bytes, String from, String to) {
        byte[] old = from.getBytes(StandardCharsets.US_ASCII), replacement = to.getBytes(StandardCharsets.US_ASCII);
        for (int i = 0; i <= bytes.length - old.length; i++) {
            boolean match = true;
            for (int j = 0; j < old.length; j++) if (bytes[i + j] != old[j]) { match = false; break; }
            if (match) {
                System.arraycopy(replacement, 0, bytes, i, old.length);
                i += old.length - 1;
            }
        }
    }

    private static String hex(byte[] bytes) {
        StringBuilder text = new StringBuilder(bytes.length * 2);
        for (byte b : bytes) text.append(Character.forDigit(b >>> 4 & 15, 16)).append(Character.forDigit(b & 15, 16));
        return text.toString();
    }

    private static void require(boolean condition, String message) {
        if (!condition) throw new AssertionError(message);
    }

    private static final class OpenOutput extends ByteArrayOutputStream {
        boolean closed;
        @Override public void close() throws IOException { closed = true; super.close(); }
    }

    private static final class OpenInput extends ByteArrayInputStream {
        boolean closed;
        OpenInput(byte[] bytes) { super(bytes); }
        @Override public void close() throws IOException { closed = true; super.close(); }
    }
}
