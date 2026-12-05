package com.gravityport.app;

import android.content.Context;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;
import org.json.JSONTokener;

import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.DataInputStream;
import java.io.FilterOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.CodingErrorAction;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.nio.file.attribute.PosixFilePermission;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.Collections;
import java.util.EnumSet;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.CancellationException;
import java.util.function.BooleanSupplier;
import java.util.function.Consumer;
import java.util.zip.CRC32;
import java.util.zip.CheckedInputStream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;
import java.util.zip.ZipOutputStream;

/** Portable keyed game code and shaders. Both operations leave caller-owned streams open. */
final class GameBuildTransfer {
    private static final LinkOption NO_LINKS = LinkOption.NOFOLLOW_LINKS;
    private static final String METADATA = "transfer.json";
    private static final long MIB = 1024L * 1024;
    private static final long MAX_GAME = 1024 * MIB;
    private static final long MAX_SPIRV = 16 * MIB;
    private static final int MAX_JSON = (int) MIB;
    private static final int MAX_METADATA = 4 * (int) MIB;
    private static final int MAX_FILES = 8194;
    private static final long MAX_TOTAL = 2048 * MIB;
    private static final long MAX_ZIP = MAX_TOTAL + 16 * MIB;
    private static final String INCOMPATIBLE = "This cache belongs to a different app/build version. "
            + "Install matching app versions on both devices, or rebuild the game on this device.";

    private GameBuildTransfer() {}

    static void exportBuild(Context c, OutputStream out, BooleanSupplier cancelled, Consumer<String> progress)
            throws IOException {
        synchronized (GameBuild.class) {
            checkCancelled(cancelled);
            JSONObject keys = localKeys(c);
            GameBuildCache cache = GameBuildCache.open(c);
            requireDirectory(cache.root);
            if (cache.needsGame() || cache.needsShaders()) {
                throw new IOException("Build the game on this device before exporting its cache.");
            }
            progress.accept("Checking the game library and shaders");
            validateLibrary(cache.game);
            List<String> shaders = validateShaders(cache.shaders, cancelled);
            List<String> names = new ArrayList<>();
            names.add("game.so");
            for (String name : shaders) names.add("shaders/" + name);
            Map<String, Receipt> receipts = new LinkedHashMap<>();
            long total = 0;
            byte[] buffer = new byte[64 * 1024];
            // Closing the ZIP releases its compressor but never closes the document stream.
            try (ZipOutputStream zip = new ZipOutputStream(new BufferedOutputStream(new FilterOutputStream(out) {
                @Override public void close() throws IOException { flush(); }
            }))) {
                for (String name : names) {
                    checkCancelled(cancelled);
                    progress.accept(name.equals("game.so") ? "Exporting the game library" : "Exporting " + name);
                    Path source = name.equals("game.so") ? cache.game : cache.shaders.resolve(name.substring(8));
                    requireFile(source);
                    long expected = Files.size(source);
                    if (expected <= 0 || expected > limit(name) || total + expected > MAX_TOTAL) {
                        throw new IOException("The build cache exceeds the portable cache size limits.");
                    }
                    zip.putNextEntry(new ZipEntry(name));
                    MessageDigest digest = digest("SHA-256");
                    long size = 0;
                    try (InputStream in = Files.newInputStream(source, NO_LINKS)) {
                        for (int n; (n = in.read(buffer)) != -1;) {
                            checkCancelled(cancelled);
                            size += n;
                            if (size > expected) throw new IOException("The build cache changed during export.");
                            zip.write(buffer, 0, n);
                            digest.update(buffer, 0, n);
                        }
                    }
                    if (size != expected) throw new IOException("The build cache changed during export.");
                    zip.closeEntry();
                    total += size;
                    receipts.put(name, new Receipt(size, hex(digest.digest())));
                }
                checkCancelled(cancelled);
                JSONObject metadata = new JSONObject();
                JSONArray files = new JSONArray();
                try {
                    metadata.put("format_version", 1);
                    metadata.put("keys", keys);
                    for (Map.Entry<String, Receipt> file : receipts.entrySet()) {
                        files.put(new JSONObject().put("path", file.getKey()).put("size", file.getValue().size)
                                .put("sha256", file.getValue().sha256));
                    }
                    metadata.put("files", files);
                } catch (JSONException e) {
                    throw new IOException("Could not describe the build cache.", e);
                }
                byte[] bytes = metadata.toString().getBytes(StandardCharsets.UTF_8);
                if (bytes.length > MAX_METADATA) throw new IOException("The cache file inventory is too large.");
                zip.putNextEntry(new ZipEntry(METADATA));
                zip.write(bytes);
                zip.closeEntry();
                checkCancelled(cancelled);
            }
        }
    }

    static void importBuild(Context c, InputStream in, BooleanSupplier cancelled, Consumer<String> progress)
            throws IOException {
        synchronized (GameBuild.class) {
            checkCancelled(cancelled);
            JSONObject keys = localKeys(c);
            GameBuildCache cache = GameBuildCache.open(c);
            if (Files.exists(cache.root, NO_LINKS)) requireDirectory(cache.root);
            else Files.createDirectory(cache.root);
            Path scratch = Files.createTempDirectory(cache.root, "transfer-import-");
            try {
                Path archive = scratch.resolve("archive.zip");
                progress.accept("Reading the portable build cache");
                spool(in, archive, cancelled);
                int expectedEntries = checkDirectory(archive);
                Path output = Files.createDirectory(scratch.resolve("output"));
                Files.createDirectory(output.resolve("shaders"));
                try (ZipFile zip = new ZipFile(archive.toFile())) {
                    Map<String, ZipEntry> entries = new HashMap<>();
                    var enumeration = zip.entries();
                    while (enumeration.hasMoreElements()) {
                        checkCancelled(cancelled);
                        ZipEntry entry = enumeration.nextElement();
                        String name = entry.getName();
                        if (entry.isDirectory() || !(name.equals(METADATA) || allowed(name))) {
                            throw new IOException("Unexpected cache ZIP path: " + name);
                        }
                        if (entries.put(name, entry) != null) throw new IOException("Duplicate cache ZIP path: " + name);
                        if (entries.size() > MAX_FILES + 1 || entry.getSize() < 0 || entry.getSize() > limit(name)) {
                            throw new IOException("The cache ZIP exceeds its file count or size limits.");
                        }
                    }
                    if (entries.size() != expectedEntries || !entries.containsKey(METADATA)) {
                        throw new IOException("The cache ZIP is incomplete or has no transfer metadata.");
                    }
                    Map<String, Receipt> receipts;
                    CRC32 metadataCrc = new CRC32();
                    try (InputStream metadata = new CheckedInputStream(zip.getInputStream(entries.get(METADATA)), metadataCrc)) {
                        receipts = readReceipts(parseJson(readBounded(metadata, MAX_METADATA)), keys);
                    }
                    if (metadataCrc.getValue() != entries.get(METADATA).getCrc()) {
                        throw new IOException("Corrupt portable cache metadata.");
                    }
                    if (receipts.size() + 1 != entries.size() || !entries.keySet().containsAll(receipts.keySet())) {
                        throw new IOException("The cache ZIP does not match its file inventory.");
                    }
                    byte[] buffer = new byte[64 * 1024];
                    long total = 0;
                    for (Map.Entry<String, Receipt> file : receipts.entrySet()) {
                        checkCancelled(cancelled);
                        String name = file.getKey();
                        Receipt receipt = file.getValue();
                        if (entries.get(name).getSize() != receipt.size) {
                            throw new IOException("Incorrect cache file size: " + name);
                        }
                        progress.accept(name.equals("game.so") ? "Importing the game library" : "Importing " + name);
                        MessageDigest digest = digest("SHA-256");
                        CRC32 crc = new CRC32();
                        long size = 0;
                        Path target = output.resolve(name);
                        try (InputStream source = zip.getInputStream(entries.get(name));
                             OutputStream dest = Files.newOutputStream(target, StandardOpenOption.CREATE_NEW,
                                     StandardOpenOption.WRITE, NO_LINKS)) {
                            for (int n; (n = source.read(buffer)) != -1;) {
                                checkCancelled(cancelled);
                                size += n;
                                total += n;
                                if (size > receipt.size || total > MAX_TOTAL) {
                                    throw new IOException("The cache ZIP exceeds its declared size.");
                                }
                                digest.update(buffer, 0, n);
                                crc.update(buffer, 0, n);
                                dest.write(buffer, 0, n);
                            }
                        }
                        if (size != receipt.size || crc.getValue() != entries.get(name).getCrc()
                                || !receipt.sha256.equals(hex(digest.digest()))) {
                            throw new IOException("Corrupt or truncated cache file: " + name);
                        }
                    }
                }
                progress.accept("Checking the imported game library and shaders");
                Path library = output.resolve("game.so");
                validateLibrary(library);
                validateShaders(output.resolve("shaders"), cancelled);
                Files.setPosixFilePermissions(library, EnumSet.of(PosixFilePermission.OWNER_READ,
                        PosixFilePermission.GROUP_READ, PosixFilePermission.OTHERS_READ));
                if (!GameBuildCache.validGame(library)) throw new IOException("Could not make the game library read-only.");
                boolean game = !usableLibrary(cache.game);
                boolean shaders = !usableShaders(cache.shaders, cancelled);
                progress.accept("Saving the imported build cache");
                checkCancelled(cancelled);
                // No cancellation point between publishes. Existing valid components never move.
                if (game) publish(library, cache.game);
                if (shaders) publish(output.resolve("shaders"), cache.shaders);
            } finally {
                DecryptedDump.remove(scratch);
            }
        }
    }

    private static void publish(Path source, Path dest) throws IOException {
        // The shared cleanup helper skips dangling links, which must also be replaceable here.
        if (Files.isSymbolicLink(dest)) Files.delete(dest);
        else DecryptedDump.remove(dest);
        Files.move(source, dest, StandardCopyOption.ATOMIC_MOVE);
    }

    private static boolean usableLibrary(Path path) {
        if (!GameBuildCache.validGame(path)) return false;
        try {
            validateLibrary(path);
            return true;
        } catch (IOException e) {
            return false;
        }
    }

    private static boolean usableShaders(Path path, BooleanSupplier cancelled) {
        try {
            validateShaders(path, cancelled);
            return true;
        } catch (IOException e) {
            return false;
        }
    }

    private static JSONObject localKeys(Context context) throws IOException {
        try (InputStream in = context.getAssets().open("game-build-keys.json")) {
            JSONObject json = parseJson(readBounded(in, MAX_JSON));
            try {
                if (integer(json, "schema") != 1 || integer(json, "hostAbi") <= 0
                        || !text(json, "game").matches("[0-9a-f]{64}")
                        || !text(json, "shaders").matches("[0-9a-f]{64}")) throw new IOException(INCOMPATIBLE);
                return new JSONObject().put("schema", integer(json, "schema")).put("hostAbi", integer(json, "hostAbi"))
                        .put("game", text(json, "game")).put("shaders", text(json, "shaders"));
            } catch (JSONException e) {
                throw new IOException("Invalid game build-cache keys in this app.", e);
            }
        }
    }

    private static Map<String, Receipt> readReceipts(JSONObject metadata, JSONObject local) throws IOException {
        try {
            fields(metadata, "format_version", "keys", "files");
            if (integer(metadata, "format_version") != 1) throw new IOException(INCOMPATIBLE);
            JSONObject keys = metadata.getJSONObject("keys");
            fields(keys, "schema", "hostAbi", "game", "shaders");
            if (integer(keys, "schema") != integer(local, "schema")
                    || integer(keys, "hostAbi") != integer(local, "hostAbi")
                    || !text(keys, "game").equals(text(local, "game"))
                    || !text(keys, "shaders").equals(text(local, "shaders"))) throw new IOException(INCOMPATIBLE);
            JSONArray files = metadata.getJSONArray("files");
            if (files.length() < 4 || files.length() > MAX_FILES) throw new IOException("Invalid cache file count.");
            Map<String, Receipt> receipts = new LinkedHashMap<>();
            long total = 0;
            for (int i = 0; i < files.length(); i++) {
                JSONObject file = files.getJSONObject(i);
                fields(file, "path", "size", "sha256");
                String name = text(file, "path"), sha256 = text(file, "sha256");
                long size = integer(file, "size");
                if (!allowed(name) || size <= 0 || size > limit(name) || !sha256.matches("[0-9a-f]{64}")) {
                    throw new IOException("Invalid cache file receipt.");
                }
                if (receipts.put(name, new Receipt(size, sha256)) != null) throw new IOException("Duplicate cache file receipt.");
                total += size;
                if (total > MAX_TOTAL) throw new IOException("The cache exceeds its total size limit.");
            }
            if (!receipts.containsKey("game.so") || !receipts.containsKey("shaders/manifest.json")) {
                throw new IOException("The cache is missing its game library or shader manifest.");
            }
            return receipts;
        } catch (JSONException e) {
            throw new IOException("Invalid portable cache metadata. Export the cache again from a matching app version.", e);
        }
    }

    private static boolean allowed(String name) {
        return name.equals("game.so") || name.equals("shaders/manifest.json")
                || name.matches("shaders/[0-9a-f]{16}\\.(json|spv)");
    }

    private static long limit(String name) {
        if (name.equals(METADATA)) return MAX_METADATA;
        if (name.equals("game.so")) return MAX_GAME;
        return name.endsWith(".spv") ? MAX_SPIRV : MAX_JSON;
    }

    private static void validateLibrary(Path library) throws IOException {
        requireFile(library);
        long size = Files.size(library);
        if (size < 64 || size > MAX_GAME) throw new IOException("Invalid native game-library size.");
        byte[] header = new byte[64];
        try (DataInputStream in = new DataInputStream(Files.newInputStream(library, NO_LINKS))) {
            in.readFully(header);
        }
        ByteBuffer elf = ByteBuffer.wrap(header).order(ByteOrder.LITTLE_ENDIAN);
        if (elf.getInt(0) != 0x464c457f || header[4] != 2 || header[5] != 1 || header[6] != 1
                || elf.getShort(16) != 3 || elf.getShort(18) != 183 || elf.getInt(20) != 1
                || elf.getShort(52) != 64) {
            throw new IOException("The cache does not contain an ELF64 little-endian AArch64 shared game library.");
        }
        // The matching cache keys, not these ELF fields, establish the guest/host ABI contract.
    }

    private static List<String> validateShaders(Path directory, BooleanSupplier cancelled) throws IOException {
        requireDirectory(directory);
        JSONObject manifest = readJson(directory.resolve("manifest.json"));
        try {
            long count = integer(manifest, "count");
            JSONArray shaders = manifest.getJSONArray("shaders");
            if (integer(manifest, "format_version") != 1 || count <= 0 || count > (MAX_FILES - 2) / 2
                    || integer(manifest, "translated") != count || shaders.length() != count) {
                throw new IOException("The shader cache is incomplete or uses an unsupported format. Rebuild the game.");
            }
            Set<String> inventory = new HashSet<>();
            inventory.add("manifest.json");
            for (int i = 0; i < shaders.length(); i++) {
                checkCancelled(cancelled);
                JSONObject record = shaders.getJSONObject(i);
                String hash = text(record, "hash"), stage = text(record, "stage");
                if (!hash.matches("[0-9a-f]{16}") || !(stage.equals("vertex") || stage.equals("fragment"))
                        || !Boolean.TRUE.equals(record.get("ok")) || !inventory.add(hash + ".spv")) {
                    throw new IOException("Invalid or duplicate shader in the cache manifest.");
                }
                inventory.add(hash + ".json");
                JSONObject metadata = readJson(directory.resolve(hash + ".json"));
                long size = integer(record, "spirv_size");
                if (integer(metadata, "format_version") != 1 || !text(metadata, "hash").equals(hash)
                        || !text(metadata, "stage").equals(stage) || !text(metadata, "entry").equals("main")
                        || !text(metadata, "spirv_file").equals(hash + ".spv")
                        || integer(metadata, "spirv_size") != size || integer(metadata, "gxp_size") <= 0
                        || !text(metadata, "spirv_sha1").matches("[0-9a-f]{16}")) {
                    throw new IOException("Shader metadata does not match the cache manifest.");
                }
                validateSpirv(directory.resolve(hash + ".spv"), size, stage, text(metadata, "spirv_sha1"), cancelled);
            }
            int found = 0;
            try (var files = Files.newDirectoryStream(directory)) {
                for (Path file : files) {
                    checkCancelled(cancelled);
                    requireFile(file);
                    if (!inventory.contains(file.getFileName().toString())) throw new IOException("Unexpected file in the shader cache.");
                    found++;
                }
            }
            if (found != inventory.size()) throw new IOException("The shader cache is missing files.");
            List<String> names = new ArrayList<>(inventory);
            Collections.sort(names);
            return names;
        } catch (JSONException e) {
            throw new IOException("Invalid shader manifest or metadata. Rebuild the game before exporting.", e);
        }
    }

    private static void validateSpirv(Path path, long expected, String stage, String expectedSha1,
                                      BooleanSupplier cancelled) throws IOException {
        requireFile(path);
        if (expected <= 20 || expected > MAX_SPIRV || expected % 4 != 0 || Files.size(path) != expected) {
            throw new IOException("Invalid or incomplete SPIR-V shader: " + path.getFileName());
        }
        MessageDigest sha1 = digest("SHA-1");
        try (InputStream raw = Files.newInputStream(path, NO_LINKS);
             DataInputStream in = new DataInputStream(new BufferedInputStream(new java.security.DigestInputStream(raw, sha1)))) {
            int magic = word(in), version = word(in);
            word(in); // Generator identity is not part of the shader ABI.
            int bound = word(in), reserved = word(in);
            if (magic != 0x07230203 || version < 0x00010000 || version > 0x00010300
                    || (version & 0xff) != 0 || bound <= 0 || reserved != 0) throw new IOException("Invalid SPIR-V header.");
            long remaining = expected / 4 - 5;
            boolean main = false;
            while (remaining > 0) {
                checkCancelled(cancelled);
                int instruction = word(in), words = instruction >>> 16, opcode = instruction & 0xffff;
                if (words == 0 || words > remaining) throw new IOException("Truncated SPIR-V instruction.");
                if (opcode == 15) { // OpEntryPoint: execution model, function id, null-terminated name, interfaces.
                    if (words < 4) throw new IOException("Invalid SPIR-V entry point.");
                    int model = word(in), function = word(in);
                    int consumed = 3;
                    StringBuilder name = new StringBuilder();
                    boolean terminated = false;
                    while (consumed < words && !terminated) {
                        int value = word(in);
                        consumed++;
                        for (int b = 0; b < 4; b++) {
                            int ch = value >>> (b * 8) & 255;
                            if (ch == 0) { terminated = true; break; }
                            if (name.length() >= 4) throw new IOException("Unexpected SPIR-V entry-point name.");
                            name.append((char) ch);
                        }
                    }
                    if (main || !terminated || !name.toString().equals("main") || function <= 0 || function >= bound
                            || model != (stage.equals("vertex") ? 0 : 4)) throw new IOException("SPIR-V stage or entry point mismatch.");
                    main = true;
                    for (; consumed < words; consumed++) word(in);
                } else {
                    for (int j = 1; j < words; j++) word(in);
                }
                remaining -= words;
            }
            if (!main || in.read() != -1) throw new IOException("Incomplete SPIR-V module.");
        }
        if (!hex(sha1.digest()).substring(0, 16).equals(expectedSha1)) throw new IOException("Corrupt SPIR-V shader.");
    }

    private static int word(DataInputStream in) throws IOException { return Integer.reverseBytes(in.readInt()); }

    private static void spool(InputStream in, Path archive, BooleanSupplier cancelled) throws IOException {
        byte[] buffer = new byte[64 * 1024];
        long size = 0;
        try (OutputStream out = Files.newOutputStream(archive, StandardOpenOption.CREATE_NEW, StandardOpenOption.WRITE, NO_LINKS)) {
            for (;;) {
                checkCancelled(cancelled);
                int n = in.read(buffer);
                if (n == -1) break;
                size += n;
                if (size > MAX_ZIP) throw new IOException("The portable cache ZIP is too large.");
                out.write(buffer, 0, n);
            }
        }
    }

    /** Bound central-directory allocation and reject truncated/ZIP64/multi-disk archives before ZipFile opens them. */
    private static int checkDirectory(Path archive) throws IOException {
        try (RandomAccessFile file = new RandomAccessFile(archive.toFile(), "r")) {
            int length = (int) Math.min(file.length(), 22 + 65535);
            byte[] tail = new byte[length];
            file.seek(file.length() - length);
            file.readFully(tail);
            ByteBuffer bytes = ByteBuffer.wrap(tail).order(ByteOrder.LITTLE_ENDIAN);
            for (int i = length - 22; i >= 0; i--) {
                if (bytes.getInt(i) != 0x06054b50 || i + 22 + (bytes.getShort(i + 20) & 65535) != length) continue;
                int count = bytes.getShort(i + 10) & 65535;
                long size = Integer.toUnsignedLong(bytes.getInt(i + 12));
                long offset = Integer.toUnsignedLong(bytes.getInt(i + 16));
                if (bytes.getShort(i + 4) != 0 || bytes.getShort(i + 6) != 0
                        || (bytes.getShort(i + 8) & 65535) != count || count < 5 || count > MAX_FILES + 1
                        || size > MAX_METADATA || offset + size != file.length() - length + i) {
                    throw new IOException("Unsupported or oversized cache ZIP directory.");
                }
                return count;
            }
        }
        throw new IOException("The cache ZIP is truncated or has no complete directory. Export it again.");
    }

    private static JSONObject readJson(Path path) throws IOException {
        requireFile(path);
        if (Files.size(path) > MAX_JSON) throw new IOException("Shader metadata is too large.");
        try (InputStream in = Files.newInputStream(path, NO_LINKS)) { return parseJson(readBounded(in, MAX_JSON)); }
    }

    private static byte[] readBounded(InputStream in, int limit) throws IOException {
        java.io.ByteArrayOutputStream out = new java.io.ByteArrayOutputStream();
        byte[] buffer = new byte[8192];
        for (int n; (n = in.read(buffer)) != -1;) {
            if (out.size() + n > limit) throw new IOException("Cache metadata exceeds its size limit.");
            out.write(buffer, 0, n);
        }
        return out.toByteArray();
    }

    private static JSONObject parseJson(byte[] bytes) throws IOException {
        try {
            String text = StandardCharsets.UTF_8.newDecoder().onMalformedInput(CodingErrorAction.REPORT)
                    .onUnmappableCharacter(CodingErrorAction.REPORT).decode(ByteBuffer.wrap(bytes)).toString();
            int depth = 0;
            boolean quoted = false, escaped = false;
            for (int i = 0; i < text.length(); i++) {
                char ch = text.charAt(i);
                if (quoted) {
                    if (escaped) escaped = false;
                    else if (ch == '\\') escaped = true;
                    else if (ch == '"') quoted = false;
                } else if (ch == '"') quoted = true;
                else if (ch == '{' || ch == '[') {
                    if (++depth > 64) throw new IOException("Cache JSON is nested too deeply.");
                } else if (ch == '}' || ch == ']') {
                    if (--depth < 0) throw new IOException("Invalid cache JSON nesting.");
                } else if (" \t\r\n,:0123456789.-+eEtruefalsnul".indexOf(ch) < 0) {
                    // JSONTokener also accepts comments and single-quoted strings. Do not let
                    // those extensions bypass the nesting bound before its recursive parser.
                    throw new IOException("Invalid cache JSON character.");
                }
            }
            JSONTokener tokener = new JSONTokener(text);
            Object value = tokener.nextValue();
            if (!(value instanceof JSONObject) || tokener.nextClean() != 0) throw new IOException("Invalid cache JSON.");
            return (JSONObject) value;
        } catch (JSONException | CharacterCodingException e) {
            throw new IOException("Invalid cache JSON.", e);
        }
    }

    private static long integer(JSONObject json, String key) throws JSONException {
        Object value = json.get(key);
        if (!(value instanceof Integer) && !(value instanceof Long)) throw new JSONException("Expected integer " + key);
        return ((Number) value).longValue();
    }

    private static String text(JSONObject json, String key) throws JSONException {
        Object value = json.get(key);
        if (!(value instanceof String)) throw new JSONException("Expected string " + key);
        return (String) value;
    }

    private static void fields(JSONObject json, String... names) throws IOException {
        if (json.length() != names.length) throw new IOException("Unexpected cache metadata fields.");
        for (String name : names) if (!json.has(name)) throw new IOException("Missing cache metadata field: " + name);
    }

    private static void requireFile(Path path) throws IOException {
        if (!Files.isRegularFile(path, NO_LINKS)) throw new IOException("Missing cache file or symbolic link: " + path.getFileName());
    }

    private static void requireDirectory(Path path) throws IOException {
        if (!Files.isDirectory(path, NO_LINKS)) throw new IOException("Missing cache directory or symbolic link: " + path.getFileName());
    }

    private static MessageDigest digest(String algorithm) {
        try { return MessageDigest.getInstance(algorithm); }
        catch (NoSuchAlgorithmException e) { throw new AssertionError(e); }
    }

    private static String hex(byte[] bytes) {
        StringBuilder result = new StringBuilder(bytes.length * 2);
        for (byte b : bytes) result.append(Character.forDigit(b >>> 4 & 15, 16)).append(Character.forDigit(b & 15, 16));
        return result.toString();
    }

    private static void checkCancelled(BooleanSupplier cancelled) {
        if (cancelled.getAsBoolean()) throw new CancellationException();
    }

    private static final class Receipt {
        final long size;
        final String sha256;
        Receipt(long size, String sha256) { this.size = size; this.sha256 = sha256; }
    }
}
