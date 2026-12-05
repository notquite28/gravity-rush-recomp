package com.gravityport.app;

import android.content.Context;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.Signature;
import android.content.pm.SigningInfo;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.URL;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Arrays;

import javax.net.ssl.HttpsURLConnection;

final class BootstrapUpdate {
    private static final String CACHE_DIRECTORY = "bootstrap-update";
    private static final String READY_APK = "gravity-rush-update.apk";
    private static final String PARTIAL_APK = "download-partial.apk";

    private BootstrapUpdate() {}

    static boolean discardAbandonedDownload(Path cacheDir) throws IOException {
        Path directory = cacheDir.resolve(CACHE_DIRECTORY);
        Files.deleteIfExists(directory.resolve(PARTIAL_APK));
        return Files.deleteIfExists(directory.resolve(READY_APK));
    }

    static File download(Context context, BootstrapReleaseCheck.Update update) throws IOException {
        Path directory = context.getCacheDir().toPath().resolve(CACHE_DIRECTORY);
        Files.createDirectories(directory);
        Path target = directory.resolve(READY_APK);
        // Single worker per launcher process. Remove any abandoned partial download.
        Path partial = directory.resolve(PARTIAL_APK);
        try {
            URL url = new URL(update.apkUrl());
            for (int redirects = 0; redirects <= 3; redirects++) {
                if (!trustedDownloadHost(url)) throw new IOException("Unexpected APK download host");
                HttpsURLConnection connection = (HttpsURLConnection) url.openConnection();
                try {
                    connection.setInstanceFollowRedirects(false);
                    connection.setConnectTimeout(15000);
                    connection.setReadTimeout(15000);
                    int status = connection.getResponseCode();
                    if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
                        String location = connection.getHeaderField("Location");
                        if (location == null) throw new IOException("APK redirect has no location");
                        url = new URL(url, location);
                        continue;
                    }
                    if (status != 200) throw new IOException("APK download returned HTTP " + status);
                    long length = connection.getContentLengthLong();
                    if (length >= 0 && length != update.size()) throw new IOException("APK size does not match the release");
                    try (InputStream in = connection.getInputStream(); OutputStream out = Files.newOutputStream(partial)) {
                        copyVerified(in, out, update.size(), update.sha256());
                    }
                    verifyPackage(context, partial.toFile(), update.version());
                    Files.move(partial, target, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
                    return target.toFile();
                } finally {
                    connection.disconnect();
                }
            }
            throw new IOException("Too many APK download redirects");
        } finally {
            Files.deleteIfExists(partial);
        }
    }

    static boolean trustedDownloadHost(URL url) {
        return "https".equals(url.getProtocol()) && url.getUserInfo() == null
                && (url.getPort() == -1 || url.getPort() == 443)
                && ("github.com".equalsIgnoreCase(url.getHost())
                    || "release-assets.githubusercontent.com".equalsIgnoreCase(url.getHost())
                    || "objects.githubusercontent.com".equalsIgnoreCase(url.getHost()));
    }

    static void copyVerified(InputStream in, OutputStream out, long size, String expectedHash) throws IOException {
        if (size <= 0 || size > BootstrapReleaseCheck.MAX_APK_BYTES) throw new IOException("Invalid APK size");
        MessageDigest digest;
        try {
            digest = MessageDigest.getInstance("SHA-256");
        } catch (NoSuchAlgorithmException e) {
            throw new AssertionError(e);
        }
        byte[] buffer = new byte[64 * 1024];
        long remaining = size;
        while (remaining > 0) {
            int count = in.read(buffer, 0, (int) Math.min(remaining, buffer.length));
            if (count < 0) throw new IOException("APK download ended early");
            out.write(buffer, 0, count);
            digest.update(buffer, 0, count);
            remaining -= count;
        }
        if (in.read() != -1) throw new IOException("APK download is larger than the release");
        byte[] hash = digest.digest();
        StringBuilder hex = new StringBuilder(hash.length * 2);
        for (byte b : hash) hex.append(Character.forDigit((b & 0xff) >>> 4, 16)).append(Character.forDigit(b & 15, 16));
        if (!expectedHash.contentEquals(hex)) throw new IOException("APK checksum does not match the release");
    }

    @SuppressWarnings("deprecation")
    static void verifyPackage(Context context, File apk, String version) throws IOException {
        PackageManager pm = context.getPackageManager();
        int flags = PackageManager.GET_SIGNING_CERTIFICATES;
        PackageInfo candidate = pm.getPackageArchiveInfo(apk.getAbsolutePath(), flags);
        PackageInfo installed;
        try {
            installed = pm.getPackageInfo(context.getPackageName(), flags);
        } catch (PackageManager.NameNotFoundException e) {
            throw new IOException("Cannot read the installed app version", e);
        }
        if (candidate == null || !context.getPackageName().equals(candidate.packageName)
                || !version.equals(candidate.versionName) || candidate.getLongVersionCode() <= installed.getLongVersionCode()) {
            throw new IOException("APK is not a newer version of this app");
        }
        Signature[] current = signers(installed.signingInfo);
        Signature[] next = signers(candidate.signingInfo);
        if (current.length == 0 || current.length != next.length || !Arrays.asList(current).containsAll(Arrays.asList(next))) {
            throw new IOException("APK is not signed with this app's update certificate");
        }
    }

    private static Signature[] signers(SigningInfo info) {
        Signature[] signers = info == null ? null : info.getApkContentsSigners();
        return signers == null ? new Signature[0] : signers;
    }
}
