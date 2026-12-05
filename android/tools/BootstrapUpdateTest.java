package com.gravityport.app;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;

/** Run from Android instrumentation, alongside the launcher classes. */
public final class BootstrapUpdateTest {
    private static final String ROOT = "https://github.com/notquite28/gravity-rush-recomp/releases/download/";
    private static final String APK = "gravity-rush-bootstrap-arm64.apk";
    private static final String HASH = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";

    private BootstrapUpdateTest() {}

    public static void main(String[] args) throws Exception {
        run();
    }

    public static void run() throws Exception {
        JSONArray releases = new JSONArray()
                .put(release("1.2.9", false, false))
                .put(release("1.10.0", false, false))
                .put(release("2.0.0", true, false))
                .put(release("3.0.0", false, true));
        JSONObject missingHash = release("4.0.0", false, false);
        asset(missingHash).remove("digest");
        JSONObject wrongUrl = release("5.0.0", false, false);
        asset(wrongUrl).put("browser_download_url", "https://example.com/" + APK);
        JSONObject huge = release("6.0.0", false, false);
        asset(huge).put("size", BootstrapReleaseCheck.MAX_APK_BYTES + 1);
        JSONObject notUploaded = release("7.0.0", false, false);
        asset(notUploaded).put("state", "new");
        releases.put(missingHash).put(wrongUrl).put(huge).put(notUploaded);
        BootstrapReleaseCheck.Update result = select(releases, "1.0.0");
        if (result == null || !result.version().equals("1.10.0") || !result.sha256().equals(HASH)
                || result.size() != 3 || !result.apkUrl().equals(ROOT + "bootstrap-v1.10.0/" + APK)) {
            throw new AssertionError("Did not select the highest installable update");
        }
        if (select(releases, "1.10.0") != null) throw new AssertionError("Offered an ineligible update");

        byte[] valid = "abc".getBytes(StandardCharsets.US_ASCII);
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        BootstrapUpdate.copyVerified(new ByteArrayInputStream(valid), out, 3, HASH);
        if (!Arrays.equals(valid, out.toByteArray())) throw new AssertionError("Changed downloaded bytes");
        reject("ab", 3, HASH, "ended early");
        reject("abcd", 3, HASH, "larger");
        reject("abb", 3, HASH, "checksum");
        reject("abc", BootstrapReleaseCheck.MAX_APK_BYTES + 1, HASH, "size");

        if (!BootstrapUpdate.trustedDownloadHost(new URL("https://release-assets.githubusercontent.com/file"))) {
            throw new AssertionError("Rejected the GitHub CDN");
        }
        for (String url : new String[] {"http://github.com/file", "https://github.com.evil.test/file",
                "https://github.com:444/file", "https://github.com@evil.test/file"}) {
            if (BootstrapUpdate.trustedDownloadHost(new URL(url))) throw new AssertionError("Allowed " + url);
        }

        discardAbandonedDownload();
    }

    private static void discardAbandonedDownload() throws IOException {
        Path cache = Files.createTempDirectory("bootstrap-update-test");
        Path directory = cache.resolve("bootstrap-update");
        Path partial = directory.resolve("download-partial.apk");
        Path apk = directory.resolve("gravity-rush-update.apk");
        Path unrelated = cache.resolve("keep");
        try {
            if (BootstrapUpdate.discardAbandonedDownload(cache)) throw new AssertionError("Reported a missing APK");
            Files.createDirectory(directory);
            Files.createFile(unrelated);
            Files.createFile(partial);
            Files.createFile(apk);
            if (!BootstrapUpdate.discardAbandonedDownload(cache) || Files.exists(apk) || Files.exists(partial)) {
                throw new AssertionError("Did not discard the previous process's download");
            }
            Files.createFile(partial);
            if (BootstrapUpdate.discardAbandonedDownload(cache) || Files.exists(partial)) {
                throw new AssertionError("Left a partial download or reported it as ready");
            }
            if (!Files.isRegularFile(unrelated)) throw new AssertionError("Removed unrelated cache data");
        } finally {
            Files.deleteIfExists(partial);
            Files.deleteIfExists(apk);
            Files.deleteIfExists(unrelated);
            Files.deleteIfExists(directory);
            Files.deleteIfExists(cache);
        }
    }

    private static BootstrapReleaseCheck.Update select(JSONArray releases, String installed) throws Exception {
        return BootstrapReleaseCheck.fromResponse(new ByteArrayInputStream(releases.toString()
                .getBytes(StandardCharsets.UTF_8)), installed);
    }

    private static JSONObject release(String version, boolean draft, boolean prerelease) throws Exception {
        String tag = "bootstrap-v" + version;
        JSONObject asset = new JSONObject().put("name", APK).put("state", "uploaded")
                .put("size", 3).put("digest", "sha256:" + HASH)
                .put("browser_download_url", ROOT + tag + "/" + APK);
        return new JSONObject().put("tag_name", tag).put("draft", draft).put("prerelease", prerelease)
                .put("assets", new JSONArray().put(asset));
    }

    private static JSONObject asset(JSONObject release) throws Exception {
        return release.getJSONArray("assets").getJSONObject(0);
    }

    private static void reject(String bytes, long size, String hash, String message) throws Exception {
        try {
            BootstrapUpdate.copyVerified(new ByteArrayInputStream(bytes.getBytes(StandardCharsets.US_ASCII)),
                    new ByteArrayOutputStream(), size, hash);
        } catch (IOException e) {
            if (e.getMessage().contains(message)) return;
            throw e;
        }
        throw new AssertionError("Accepted malformed APK body: " + message);
    }
}
