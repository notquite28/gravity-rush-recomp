package com.gravityport.app;

import java.io.BufferedInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Comparator;
import java.util.HashSet;
import java.util.Set;
import java.util.concurrent.CancellationException;
import java.util.function.BooleanSupplier;
import java.util.function.Consumer;
import java.util.stream.Stream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/** Imports the supported decrypted app data without a license or any decryption keys. */
final class DecryptedDump {
    static final String DIRECTORY = "decrypted-game";
    static final String PACKAGE_STAGE_PREFIX = "pkg-import-";
    static final String ELF = "eboot.bin.elf";
    private static final String ARCHIVE = "Gravite.psarc";
    private static final String ARCHIVE_SHA256 = "0aa2d2cfa44853a10553b2bf47bd3e43f1685de480adf3fa4eb8299d9bda0bcf";
    private static final long ARCHIVE_SIZE = 1478434880L;
    private static final String ARGS = "args.txt";
    private static final String ARGS_SHA256 = "339bfd40348ea38ec0c0d3450b6f37dbd260b2251c28024162485ea2677d1fa2";
    private static final long ARGS_SIZE = 12;

    static boolean isInstalled(Path root) {
        Path dir = root.resolve(DIRECTORY);
        return Files.isRegularFile(dir.resolve(ELF)) && Files.isRegularFile(dir.resolve(ARCHIVE)) &&
                Files.isRegularFile(dir.resolve(ARGS));
    }

    static synchronized void install(InputStream input, Path root, String elfSha256,
                                     BooleanSupplier cancelled, Consumer<String> progress) throws IOException {
        Path dest = root.resolve(DIRECTORY);
        if (isInstalled(root)) throw new IOException("Delete the current dump before importing another one.");
        Path staging = Files.createTempDirectory(root, "dump-import-");
        try (ZipInputStream zip = new ZipInputStream(new BufferedInputStream(input))) {
            byte[] buffer = new byte[64 * 1024];
            Set<String> seen = new HashSet<>();
            for (ZipEntry entry; (entry = zip.getNextEntry()) != null; ) {
                checkCancelled(cancelled);
                String name = entry.getName();
                if (!seen.add(name)) throw new IOException("Duplicate ZIP entry: " + name);
                if (entry.isDirectory() && name.equals("sysdata/")) {
                    if (zip.read() != -1) throw new IOException("The sysdata directory entry must be empty.");
                    continue;
                }
                if (entry.isDirectory() || !(name.equals(ELF) || name.equals(ARCHIVE) || name.equals(ARGS) ||
                        name.matches("sysdata/(icon|icon_autosave|icon_empty|screenshot_overlay)\\.png"))) {
                    throw new IOException("Unexpected ZIP entry. Put eboot.bin.elf, Gravite.psarc, and args.txt at the ZIP root.");
                }
                long limit = name.equals(ARCHIVE) ? ARCHIVE_SIZE : name.equals(ARGS) ? ARGS_SIZE : 8L * 1024 * 1024;
                if (entry.getSize() > limit) throw new IOException(name + " is too large.");
                Path target = staging.resolve(name);
                Files.createDirectories(target.getParent());
                MessageDigest digest = sha256();
                long size = 0;
                int lastPercent = -1;
                try (OutputStream out = Files.newOutputStream(target, StandardOpenOption.CREATE_NEW)) {
                    for (int n; (n = zip.read(buffer)) != -1; ) {
                        checkCancelled(cancelled);
                        size += n;
                        if (size > limit) throw new IOException(name + " is too large.");
                        digest.update(buffer, 0, n);
                        out.write(buffer, 0, n);
                        if (name.equals(ARCHIVE)) {
                            int percent = (int) (size * 100 / ARCHIVE_SIZE);
                            if (percent != lastPercent) {
                                lastPercent = percent;
                                progress.accept("Copying Gravite.psarc… " + percent + "%");
                            }
                        }
                    }
                }
                String expected = name.equals(ELF) ? elfSha256 : name.equals(ARCHIVE) ? ARCHIVE_SHA256 :
                        name.equals(ARGS) ? ARGS_SHA256 : null;
                if (expected != null && !expected.equals(hex(digest.digest()))) {
                    throw new IOException(name + " does not match the supported decrypted PCSA00011 01.01 dump.");
                }
            }
            if (!seen.contains(ELF) || !seen.contains(ARCHIVE) || !seen.contains(ARGS)) {
                throw new IOException("The ZIP must contain eboot.bin.elf, Gravite.psarc, and the original args.txt at its root.");
            }
            checkCancelled(cancelled);
            // An older bootstrap may have installed the dump without its startup arguments.
            remove(dest);
            Files.move(staging, dest, StandardCopyOption.ATOMIC_MOVE);
        } finally {
            remove(staging);
        }
    }

    // Called by the package worker while it owns the process-wide package import slot.
    static void reclaimPackageStages(Path root) throws IOException {
        try (java.nio.file.DirectoryStream<Path> stages = Files.newDirectoryStream(root, PACKAGE_STAGE_PREFIX + "*")) {
            for (Path stage : stages) {
                if (Files.isDirectory(stage, java.nio.file.LinkOption.NOFOLLOW_LINKS)) remove(stage);
            }
        }
    }

    static synchronized void publishPackage(Path root, Path staging, BooleanSupplier cancelled,
                                            Consumer<String> progress) throws IOException {
        Path app = staging.resolve("ux0/app/PCSA00011");
        Path dest = root.resolve(DIRECTORY);
        if (isInstalled(root)) throw new IOException("Delete the current dump before importing another one.");
        progress.accept("Verifying the extracted game…");
        verifyFile(app.resolve(ARCHIVE), ARCHIVE_SIZE, ARCHIVE_SHA256, cancelled);
        verifyFile(app.resolve(ARGS), ARGS_SIZE, ARGS_SHA256, cancelled);
        Files.move(staging.resolve(ELF), app.resolve(ELF));
        checkCancelled(cancelled);
        remove(dest);
        Files.move(app, dest, StandardCopyOption.ATOMIC_MOVE);
    }

    private static void verifyFile(Path path, long size, String hash, BooleanSupplier cancelled) throws IOException {
        if (Files.isRegularFile(path) && Files.size(path) == size) {
            MessageDigest digest = sha256();
            try (InputStream in = Files.newInputStream(path)) {
                byte[] buf = new byte[64 * 1024];
                for (int n; (n = in.read(buf)) != -1;) {
                    checkCancelled(cancelled);
                    digest.update(buf, 0, n);
                }
            }
            if (hash.equals(hex(digest.digest()))) return;
        }
        throw new IOException(path.getFileName() + " does not match the supported decrypted PCSA00011 01.01 dump.");
    }

    private static void checkCancelled(BooleanSupplier cancelled) {
        if (cancelled.getAsBoolean()) throw new CancellationException();
    }

    private static MessageDigest sha256() {
        try {
            return MessageDigest.getInstance("SHA-256");
        } catch (NoSuchAlgorithmException e) {
            throw new AssertionError(e);
        }
    }

    private static String hex(byte[] bytes) {
        StringBuilder out = new StringBuilder(bytes.length * 2);
        for (byte b : bytes) out.append(Character.forDigit(b >>> 4 & 15, 16)).append(Character.forDigit(b & 15, 16));
        return out.toString();
    }

    static void remove(Path root) throws IOException {
        if (!Files.exists(root)) return;
        try (Stream<Path> paths = Files.walk(root)) {
            for (Path path : (Iterable<Path>) paths.sorted(Comparator.reverseOrder())::iterator) Files.delete(path);
        }
    }
}
