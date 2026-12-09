package com.gravityport.app;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.IOException;
import java.io.InputStream;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Arrays;
import java.util.concurrent.CancellationException;
import java.util.concurrent.TimeUnit;
import java.util.function.BooleanSupplier;
import java.util.function.Consumer;
import java.util.regex.Pattern;

import javax.net.ssl.HttpsURLConnection;

final class VitaKeyDownload {
    private static final String API_HOST = "api.github.com";
    private static final String RAW_HOST = "raw.githubusercontent.com";
    private static final String VITA = "Vita3K/Vita3K";
    private static final String TOOLS = "Vita3K/psvpfstools";
    private static final String PFS = "Vita3K/psvpfsparser";
    private static final String ZRIF = "imWatchful/libzRIF";
    private static final String TOOLS_PATH = "external/psvpfstools";

    private static final String PINNED_VITA = "10a3630c231f6600730736aacdbc1cafa505dcc0";
    private static final String PINNED_PFS = "05d43a06a6189302d31091c65e4fc8707476eef3";
    private static final String PINNED_ZRIF = "7d1e69bee7d2f08ea5754eff4463c041aacd49af";
    private static final String SAVE_SOURCE_HASH =
            "a7f2fb4b782b167a93a79420817135c42866b51666f2db09238265bd215b49d5";
    private static final String SAVE_KEYS_HASH =
            "385bcbb17f5f434255ef7de2d36fa91b55a2816ab1281d3eb379752fd0d0808e";
    private static final Pattern COMMIT_SHA = Pattern.compile("[0-9a-f]{40}");
    private static final int MAX_METADATA_BYTES = 64 * 1024;
    private static final int MAX_SOURCE_BYTES = 256 * 1024;
    private static final long REQUEST_TIMEOUT_NANOS = TimeUnit.SECONDS.toNanos(15);

    private VitaKeyDownload() {}

    @FunctionalInterface
    interface Fetcher {
        // The downloader takes ownership of the returned bytes and wipes them after use.
        byte[] fetch(URL url, int maxBytes, BooleanSupplier cancelled) throws IOException;
    }

    static byte[] download(BooleanSupplier cancelled, Consumer<String> progress) throws IOException {
        return download(cancelled, progress, VitaKeyDownload::fetch);
    }

    static byte[] download(BooleanSupplier cancelled, Consumer<String> progress, Fetcher fetcher)
            throws IOException {
        checkCancelled(cancelled);
        progress.accept("Downloading the latest Vita3K sources…");
        try {
            return latest(cancelled, fetcher);
        } catch (IOException latestFailed) {
            checkCancelled(cancelled);
        }

        progress.accept("Latest Vita3K sources unavailable. Trying the tested fallback…");
        try {
            return parseSources(PINNED_VITA, PINNED_PFS, PINNED_ZRIF, true, cancelled, fetcher);
        } catch (IOException fallbackFailed) {
            checkCancelled(cancelled);
            throw new IOException("Couldn't use the Vita3K sources. Import a .grkeys file manually instead.");
        }
    }

    static byte[] downloadSaveKeys(BooleanSupplier cancelled) throws IOException {
        String localKeys = source(PFS, PINNED_PFS, "LocalKeys.cpp", SAVE_SOURCE_HASH,
                cancelled, VitaKeyDownload::fetch);
        byte[] keys = VitaKeySource.parseSave(localKeys);
        boolean valid = false;
        try {
            checkCancelled(cancelled);
            if (!validSaveKeys(keys)) throw new IOException("Unexpected Vita savedata support material.");
            valid = true;
            return keys;
        } finally {
            if (!valid) Arrays.fill(keys, (byte) 0);
        }
    }

    static boolean validSaveKeys(byte[] keys) {
        return keys.length == VitaKeySource.SAVE_SIZE && matchesHash(keys, SAVE_KEYS_HASH);
    }

    private static byte[] latest(BooleanSupplier cancelled, Fetcher fetcher) throws IOException {
        try {
            JSONObject ref = metadata(VITA + "/git/ref/heads/master", cancelled, fetcher)
                    .getJSONObject("object");
            if (!"commit".equals(ref.getString("type"))) {
                throw new IOException("Expected a Vita3K commit");
            }
            String vita = commitSha(ref);

            JSONObject tools = metadata(VITA + "/contents/" + TOOLS_PATH + "?ref=" + vita,
                    cancelled, fetcher);
            // GitHub may describe a submodule as a file. Do not use its advertised URL.
            String type = tools.getString("type");
            if (!("file".equals(type) || "submodule".equals(type))
                    || !TOOLS_PATH.equals(tools.getString("path"))
                    || !(tools.get("submodule_git_url") instanceof String)) {
                throw new IOException("Expected the Vita3K psvpfstools submodule");
            }

            JSONObject tree = metadata(TOOLS + "/git/trees/" + commitSha(tools), cancelled, fetcher);
            if (tree.getBoolean("truncated")) {
                throw new IOException("Incomplete psvpfstools tree");
            }
            JSONArray entries = tree.getJSONArray("tree");
            return parseSources(vita, gitlink(entries, "psvpfsparser"), gitlink(entries, "libzrif"),
                    false, cancelled, fetcher);
        } catch (JSONException invalidMetadata) {
            throw new IOException("Unexpected Vita3K repository layout");
        }
    }

    private static JSONObject metadata(String path, BooleanSupplier cancelled, Fetcher fetcher)
            throws IOException, JSONException {
        return new JSONObject(readText(new URL("https://" + API_HOST + "/repos/" + path),
                MAX_METADATA_BYTES, null, cancelled, fetcher));
    }

    private static String commitSha(JSONObject entry) throws IOException, JSONException {
        Object sha = entry.get("sha");
        if (!(sha instanceof String) || !COMMIT_SHA.matcher((String) sha).matches()) {
            throw new IOException("Expected a full Git commit SHA");
        }
        return (String) sha;
    }

    private static String gitlink(JSONArray entries, String path) throws IOException, JSONException {
        for (int i = 0; i < entries.length(); i++) {
            JSONObject entry = entries.getJSONObject(i);
            if (path.equals(entry.getString("path"))) {
                if ("160000".equals(entry.getString("mode")) && "commit".equals(entry.getString("type"))) {
                    return commitSha(entry);
                }
                break;
            }
        }
        throw new IOException("Expected a psvpfstools submodule");
    }

    private static byte[] parseSources(String vita, String pfs, String zrif, boolean pinned,
            BooleanSupplier cancelled, Fetcher fetcher) throws IOException {
        String pkg = source(VITA, vita, "vita3k/packages/include/packages/pkg.h",
                pinned ? "e132d813a2214404834479c16dcc018d01738d8ed20bd123fae5d14a2d2cacc2" : null,
                cancelled, fetcher);
        String pfsKeys = source(PFS, pfs, "PfsKeys.cpp",
                pinned ? "eacb942a0f9d5592dcd964b41d771f715b7b51dcff0cce1af960a79d76040710" : null,
                cancelled, fetcher);
        String f00d = source(PFS, pfs, "F00DNativeKeyEncryptor.cpp",
                pinned ? "022bee470e0824b1602c9882cb5088c89b37eb4c460dcf1d9dac1a5ada5a3c1f" : null,
                cancelled, fetcher);
        String dict = source(ZRIF, zrif, "src/keyflate.c",
                pinned ? "a64ed159faf9a0eec9f488078b2c88b9714949b0be65c3fbba0cef56afb9530c" : null,
                cancelled, fetcher);
        String sce = source(VITA, vita, "vita3k/packages/src/sce_utils.cpp",
                pinned ? "681f84d478827bcc97313ab4d2998540127e3599e26c45415e2e17c39d79bada" : null,
                cancelled, fetcher);
        checkCancelled(cancelled);
        byte[] keys = VitaKeySource.parse(pkg, pfsKeys, f00d, dict, sce);
        try {
            checkCancelled(cancelled);
            return keys;
        } catch (CancellationException e) {
            Arrays.fill(keys, (byte) 0);
            throw e;
        }
    }

    private static String source(String repo, String revision, String path, String expectedHash,
            BooleanSupplier cancelled, Fetcher fetcher) throws IOException {
        return readText(new URL("https://" + RAW_HOST + '/' + repo + '/' + revision + '/' + path),
                MAX_SOURCE_BYTES, expectedHash, cancelled, fetcher);
    }

    private static String readText(URL url, int maxBytes, String expectedHash,
            BooleanSupplier cancelled, Fetcher fetcher) throws IOException {
        checkCancelled(cancelled);
        byte[] bytes = fetcher.fetch(url, maxBytes, cancelled);
        try {
            checkCancelled(cancelled);
            if (bytes.length > maxBytes) {
                throw new IOException("GitHub response too large");
            }
            if (expectedHash != null) {
                verifyHash(bytes, expectedHash);
            }
            return new String(bytes, StandardCharsets.UTF_8);
        } finally {
            Arrays.fill(bytes, (byte) 0);
        }
    }

    private static void verifyHash(byte[] bytes, String expected) throws IOException {
        if (!matchesHash(bytes, expected)) throw new IOException("Fallback source checksum mismatch");
    }

    private static boolean matchesHash(byte[] bytes, String expected) {
        byte[] hash;
        try {
            hash = MessageDigest.getInstance("SHA-256").digest(bytes);
        } catch (NoSuchAlgorithmException e) {
            throw new AssertionError(e);
        }
        for (int i = 0; i < hash.length; i++) {
            int b = hash[i] & 0xff;
            if (Character.forDigit(b >>> 4, 16) != expected.charAt(i * 2)
                    || Character.forDigit(b & 0xf, 16) != expected.charAt(i * 2 + 1)) {
                return false;
            }
        }
        return true;
    }

    private static byte[] fetch(URL url, int maxBytes, BooleanSupplier cancelled) throws IOException {
        checkCancelled(cancelled);
        String host = url.getHost();
        if (!"https".equals(url.getProtocol()) || !(API_HOST.equals(host) || RAW_HOST.equals(host))) {
            throw new IOException("Unexpected download host");
        }
        long start = System.nanoTime();
        HttpsURLConnection connection = (HttpsURLConnection) url.openConnection();
        try {
            connection.setRequestMethod("GET");
            connection.setInstanceFollowRedirects(false);
            connection.setConnectTimeout(6_000);
            connection.setReadTimeout(5_000);
            connection.setUseCaches(false);
            connection.setRequestProperty("Cache-Control", "no-cache, no-store");
            connection.setRequestProperty("Accept-Encoding", "identity");
            connection.setRequestProperty("User-Agent", "GravityPort");
            if (API_HOST.equals(host)) {
                connection.setRequestProperty("Accept", "application/vnd.github+json");
            }
            checkCancelled(cancelled);
            if (connection.getResponseCode() != HttpsURLConnection.HTTP_OK) {
                try (InputStream error = connection.getErrorStream()) {
                    throw new IOException("GitHub request failed");
                }
            }
            checkReading(cancelled, start);
            return readResponse(connection, maxBytes, cancelled, start);
        } finally {
            connection.disconnect();
        }
    }

    private static byte[] readResponse(HttpsURLConnection connection, int maxBytes,
            BooleanSupplier cancelled, long start) throws IOException {
        long length = connection.getContentLengthLong();
        if (length > maxBytes) {
            throw new IOException("GitHub response too large");
        }
        byte[] bytes = new byte[length >= 0 ? (int) length : 4096];
        int size = 0;
        try {
            try (InputStream input = connection.getInputStream()) {
                while (true) {
                    checkReading(cancelled, start);
                    if (size == bytes.length) {
                        int next = input.read();
                        if (next < 0) {
                            break;
                        }
                        if (size == maxBytes || length >= 0) {
                            throw new IOException("GitHub response too large");
                        }
                        byte[] larger = Arrays.copyOf(bytes, Math.min(maxBytes, bytes.length * 2));
                        Arrays.fill(bytes, (byte) 0);
                        bytes = larger;
                        bytes[size++] = (byte) next;
                        continue;
                    }
                    int count = input.read(bytes, size, bytes.length - size);
                    if (count < 0) {
                        break;
                    }
                    size += count;
                }
            }
            checkReading(cancelled, start);
            if (length >= 0 && size != length) {
                throw new IOException("Incomplete GitHub response");
            }
            if (size != bytes.length) {
                return Arrays.copyOf(bytes, size);
            }
            byte[] result = bytes;
            bytes = null;
            return result;
        } finally {
            if (bytes != null) {
                Arrays.fill(bytes, (byte) 0);
            }
        }
    }

    private static void checkReading(BooleanSupplier cancelled, long start) throws IOException {
        checkCancelled(cancelled);
        if (System.nanoTime() - start >= REQUEST_TIMEOUT_NANOS) {
            throw new IOException("GitHub request timed out");
        }
    }

    private static void checkCancelled(BooleanSupplier cancelled) {
        if (Thread.currentThread().isInterrupted() || cancelled.getAsBoolean()) {
            throw new CancellationException();
        }
    }
}
