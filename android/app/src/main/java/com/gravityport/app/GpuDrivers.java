package com.gravityport.app;

import android.content.Context;
import android.os.Build;
import android.os.Process;

import org.json.JSONException;
import org.json.JSONObject;
import org.json.JSONTokener;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FilterInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InterruptedIOException;
import java.io.OutputStream;
import java.net.MalformedURLException;
import java.net.URL;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.SimpleFileVisitor;
import java.nio.file.FileVisitResult;
import java.nio.file.StandardCopyOption;
import java.nio.file.attribute.BasicFileAttributes;
import java.security.DigestOutputStream;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;
import java.util.Enumeration;
import java.util.List;
import java.util.regex.Pattern;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

import javax.net.ssl.HttpsURLConnection;

final class GpuDrivers {
    private static final String TURNIP_URL = "https://github.com/StevenMXZ/Adreno-Tools-Drivers/releases/download/v39/Turnip_v27.0.0-R2.zip";
    private static final String TURNIP_SHA256 = "8d30be022582d0c03b1918c019540491d00439e14e9e5e1359fe0bb19004f781";
    private static final String META = "meta.json";
    private static final int MAX_META = 64 * 1024;
    private static final int MAX_DRIVER = 64 * 1024 * 1024;
    private static final Pattern ID = Pattern.compile("[0-9a-f]{64}");
    private static final Pattern LIBRARY = Pattern.compile("[A-Za-z0-9._-]+\\.so");

    private GpuDrivers() {}

    static final class Driver {
        final String id, name, driverVersion, libraryName;
        final int minApi;

        private Driver(String id, String name, String driverVersion, int minApi, String libraryName) {
            this.id = id;
            this.name = name;
            this.driverVersion = driverVersion;
            this.minApi = minApi;
            this.libraryName = libraryName;
        }

        String label() {
            return name.endsWith(driverVersion) ? name : name + " " + driverVersion;
        }
    }

    static boolean supportsCustomDrivers(Context context) {
        if (!Process.is64Bit() || !Arrays.asList(Build.SUPPORTED_64_BIT_ABIS).contains("arm64-v8a")) {
            return false;
        }
        File dir = new File(context.getApplicationInfo().nativeLibraryDir);
        return new File(dir, "libhook_impl.so").isFile() && new File(dir, "libmain_hook.so").isFile();
    }

    private static File root(Context context) {
        return new File(context.getFilesDir(), "gpu-drivers");
    }

    static File directory(Context context, String id) {
        return new File(root(context), id);
    }

    static List<Driver> list(Context context) {
        List<Driver> drivers = new ArrayList<>();
        String[] ids = root(context).list();
        if (ids != null) {
            for (String id : ids) {
                Driver driver = find(context, id);
                if (driver != null) {
                    drivers.add(driver);
                }
            }
        }
        drivers.sort(Comparator.comparing(Driver::label, String.CASE_INSENSITIVE_ORDER).thenComparing(d -> d.id));
        return drivers;
    }

    static Driver find(Context context, String id) {
        if (id == null || !ID.matcher(id).matches()) {
            return null;
        }
        Path dir = directory(context, id).toPath();
        Path meta = dir.resolve(META);
        if (!Files.isDirectory(dir, LinkOption.NOFOLLOW_LINKS) || !Files.isRegularFile(meta, LinkOption.NOFOLLOW_LINKS)) {
            return null;
        }
        try (InputStream in = Files.newInputStream(meta)) {
            Driver driver = readMetadata(id, metadataBytes(in));
            Path library = dir.resolve(driver.libraryName);
            if (!Files.isRegularFile(library, LinkOption.NOFOLLOW_LINKS) || Files.size(library) > MAX_DRIVER) {
                return null;
            }
            validateLibrary(library);
            return driver;
        } catch (IOException e) {
            return null;
        }
    }

    static Driver install(Context context, InputStream zip) throws IOException {
        return stage(context, zip, null);
    }

    static Driver fetchTurnipR2(Context context) throws IOException {
        Driver existing = find(context, TURNIP_SHA256);
        if (existing != null) {
            return existing;
        }
        URL url = new URL(TURNIP_URL);
        for (int redirects = 0; ; redirects++) {
            checkCancelled();
            HttpsURLConnection connection;
            try {
                connection = (HttpsURLConnection) url.openConnection();
            } catch (IOException e) {
                throw fetchError("open the connection", e);
            }
            try {
                connection.setConnectTimeout(15_000);
                connection.setReadTimeout(30_000);
                connection.setInstanceFollowRedirects(false);
                int status;
                try {
                    status = connection.getResponseCode();
                } catch (IOException e) {
                    throw fetchError("contact GitHub", e);
                }
                if (status == 200) {
                    InputStream body;
                    try {
                        body = connection.getInputStream();
                    } catch (IOException e) {
                        throw fetchError("open the download", e);
                    }
                    try (InputStream safeBody = new FilterInputStream(body) {
                        @Override
                        public int read(byte[] b, int off, int len) throws IOException {
                            try {
                                return in.read(b, off, len);
                            } catch (IOException e) {
                                throw fetchError("read the download", e);
                            }
                        }
                    }) {
                        return stage(context, safeBody, TURNIP_SHA256);
                    }
                }
                if (status != 301 && status != 302 && status != 303 && status != 307 && status != 308) {
                    throw new IOException("GitHub returned HTTP " + status + ".");
                }
                if (redirects == 5) {
                    throw new IOException("GitHub sent too many redirects.");
                }
                String location = connection.getHeaderField("Location");
                if (location == null || location.isEmpty()) {
                    throw new IOException("GitHub redirect has no destination.");
                }
                try {
                    url = new URL(url, location);
                } catch (MalformedURLException e) {
                    throw new IOException("GitHub sent an invalid redirect.");
                }
                String host = url.getHost();
                if (!"https".equals(url.getProtocol()) || url.getUserInfo() != null
                        || (url.getPort() != -1 && url.getPort() != 443)
                        || (!"github.com".equalsIgnoreCase(host) && !"release-assets.githubusercontent.com".equalsIgnoreCase(host)
                        && !"objects.githubusercontent.com".equalsIgnoreCase(host))) {
                    throw new IOException("GitHub redirected outside the approved HTTPS asset hosts.");
                }
            } finally {
                connection.disconnect();
            }
        }
    }

    private static IOException fetchError(String step, IOException error) {
        // Network exception messages can contain a signed release-asset URL.
        return new IOException("Could not " + step + " (" + error.getClass().getSimpleName() + ").");
    }

    private static Driver stage(Context context, InputStream input, String expectedDigest) throws IOException {
        Path root = Files.createDirectories(root(context).toPath());
        Path archive = Files.createTempFile(root, "archive-", ".tmp");
        Path staging = null;
        try {
            MessageDigest hash = sha256();
            try (OutputStream out = new DigestOutputStream(Files.newOutputStream(archive), hash)) {
                copyBounded(input, out, MAX_DRIVER, "Driver ZIP exceeds 64 MiB.");
            }
            String id = hex(hash.digest());
            if (expectedDigest != null && !expectedDigest.equals(id)) {
                throw new IOException("Turnip v27 R2 ZIP does not match the pinned SHA-256.");
            }
            Driver existing = find(context, id);
            if (existing != null) {
                return existing;
            }
            Driver driver;
            try (ZipFile zip = new ZipFile(archive.toFile())) {
                byte[] metadata;
                try (InputStream in = zip.getInputStream(requiredEntry(zip, META))) {
                    metadata = metadataBytes(in);
                }
                driver = readMetadata(id, metadata);
                ZipEntry entry = requiredEntry(zip, driver.libraryName);
                staging = Files.createTempDirectory(root, "install-");
                Path library = staging.resolve(driver.libraryName);
                try (InputStream in = zip.getInputStream(entry); OutputStream out = Files.newOutputStream(library)) {
                    copyBounded(in, out, MAX_DRIVER, "Driver library exceeds 64 MiB.");
                }
                validateLibrary(library);
                Files.write(staging.resolve(META), metadata);
            }
            return publish(context, staging, driver);
        } finally {
            try {
                Files.deleteIfExists(archive);
            } finally {
                if (staging != null) {
                    deleteTree(staging);
                }
            }
        }
    }

    private static synchronized Driver publish(Context context, Path staging, Driver driver) throws IOException {
        checkCancelled();
        Driver existing = find(context, driver.id);
        if (existing != null) {
            return existing;
        }
        checkCancelled();
        Path destination = directory(context, driver.id).toPath();
        deleteTree(destination); // Replace a broken installation, never a valid one.
        Files.move(staging, destination, StandardCopyOption.ATOMIC_MOVE);
        return driver;
    }

    private static ZipEntry requiredEntry(ZipFile zip, String name) throws IOException {
        ZipEntry result = null;
        for (Enumeration<? extends ZipEntry> entries = zip.entries(); entries.hasMoreElements();) {
            ZipEntry entry = entries.nextElement();
            if (name.equals(entry.getName())) {
                if (result != null) {
                    throw new IOException("ZIP contains duplicate " + name + " entries.");
                }
                result = entry;
            }
        }
        if (result == null) {
            throw new IOException("ZIP is missing root entry " + name + ".");
        }
        return result;
    }

    private static byte[] metadataBytes(InputStream in) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        copyBounded(in, out, MAX_META, "meta.json exceeds 64 KiB.");
        return out.toByteArray();
    }

    private static Driver readMetadata(String id, byte[] bytes) throws IOException {
        final String text;
        try {
            text = StandardCharsets.UTF_8.newDecoder().decode(ByteBuffer.wrap(bytes)).toString();
        } catch (CharacterCodingException e) {
            throw new IOException("meta.json is not valid UTF-8.");
        }
        try {
            JSONTokener parser = new JSONTokener(text);
            Object value = parser.nextValue();
            if (!(value instanceof JSONObject) || parser.nextClean() != 0) {
                throw new IOException("meta.json must contain one JSON object.");
            }
            JSONObject meta = (JSONObject) value;
            if (integer(meta, "schemaVersion") != 1) {
                throw new IOException("Unsupported driver metadata schemaVersion (expected 1).");
            }
            String name = string(meta, "name");
            String version = string(meta, "driverVersion");
            long api = integer(meta, "minApi");
            if (api <= 0 || api > Build.VERSION.SDK_INT) {
                throw new IOException("Driver minApi " + api + " is not supported on Android API " + Build.VERSION.SDK_INT + ".");
            }
            String library = string(meta, "libraryName");
            if (!LIBRARY.matcher(library).matches()) {
                throw new IOException("libraryName must be a root .so filename.");
            }
            return new Driver(id, name, version, (int) api, library);
        } catch (JSONException e) {
            throw new IOException("meta.json contains malformed JSON.");
        }
    }

    private static long integer(JSONObject meta, String key) throws IOException {
        Object value = meta.opt(key);
        if (!(value instanceof Integer) && !(value instanceof Long)) {
            throw new IOException("meta.json requires an integer " + key + ".");
        }
        return ((Number) value).longValue();
    }

    private static String string(JSONObject meta, String key) throws IOException {
        Object value = meta.opt(key);
        if (!(value instanceof String) || ((String) value).trim().isEmpty()) {
            throw new IOException("meta.json requires a nonempty " + key + ".");
        }
        return (String) value;
    }

    private static void validateLibrary(Path file) throws IOException {
        ByteBuffer header = ByteBuffer.allocate(64).order(ByteOrder.LITTLE_ENDIAN);
        try (InputStream in = Files.newInputStream(file)) {
            while (header.hasRemaining()) {
                int n = in.read(header.array(), header.position(), header.remaining());
                if (n < 0) {
                    break;
                }
                header.position(header.position() + n);
            }
        }
        if (header.hasRemaining() || header.getInt(0) != 0x464c457f
                || header.get(4) != 2 || header.get(5) != 1 || header.get(6) != 1
                || header.getShort(16) != 3 || header.getShort(18) != 183 || header.getInt(20) != 1) {
            throw new IOException("Driver library is not a little-endian ELF64 AArch64 shared object.");
        }
    }

    private static void copyBounded(InputStream in, OutputStream out, int limit, String exceeded) throws IOException {
        byte[] buffer = new byte[8192];
        int total = 0;
        while (true) {
            checkCancelled();
            int n = in.read(buffer);
            if (n < 0) {
                return;
            }
            total += n;
            if (total > limit) {
                throw new IOException(exceeded);
            }
            out.write(buffer, 0, n);
        }
    }

    private static void checkCancelled() throws InterruptedIOException {
        if (Thread.currentThread().isInterrupted()) {
            throw new InterruptedIOException("Driver install cancelled.");
        }
    }

    private static void deleteTree(Path root) throws IOException {
        if (!Files.exists(root, LinkOption.NOFOLLOW_LINKS)) {
            return;
        }
        Files.walkFileTree(root, new SimpleFileVisitor<Path>() {
            @Override
            public FileVisitResult visitFile(Path file, BasicFileAttributes attributes) throws IOException {
                Files.delete(file);
                return FileVisitResult.CONTINUE;
            }

            @Override
            public FileVisitResult postVisitDirectory(Path dir, IOException error) throws IOException {
                if (error != null) {
                    throw error;
                }
                Files.delete(dir);
                return FileVisitResult.CONTINUE;
            }
        });
    }

    private static MessageDigest sha256() {
        try {
            return MessageDigest.getInstance("SHA-256");
        } catch (NoSuchAlgorithmException e) {
            throw new AssertionError(e);
        }
    }

    private static String hex(byte[] bytes) {
        String digits = "0123456789abcdef";
        char[] text = new char[bytes.length * 2];
        for (int i = 0; i < bytes.length; i++) {
            text[2 * i] = digits.charAt((bytes[i] & 0xff) >>> 4);
            text[2 * i + 1] = digits.charAt(bytes[i] & 0xf);
        }
        return new String(text);
    }
}
