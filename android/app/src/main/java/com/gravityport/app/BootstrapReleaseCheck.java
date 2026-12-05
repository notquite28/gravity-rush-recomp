package com.gravityport.app;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;
import org.json.JSONTokener;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.math.BigInteger;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

import javax.net.ssl.HttpsURLConnection;

final class BootstrapReleaseCheck {
    private static final String REPO = "notquite28/gravity-rush-recomp";
    private static final String TAG_PREFIX = "bootstrap-v";
    private static final String APK_NAME = "gravity-rush-bootstrap-arm64.apk";
    private static final Pattern VERSION = Pattern.compile("([0-9]+)\\.([0-9]+)\\.([0-9]+)");
    private static final Pattern NEXT_PAGE = Pattern.compile("(?:^|,)\\s*<[^>]+>;\\s*rel=\"next\"");
    private static final int MAX_RESPONSE_BYTES = 1024 * 1024;
    private static final int TIMEOUT_MS = 3000;

    private BootstrapReleaseCheck() {}

    record Update(String version, String url) {}

    static Update check(String installedVersion) {
        try {
            Update best = null;
            for (int page = 1; ; page++) {
                URL url = new URL("https://api.github.com/repos/" + REPO + "/releases?per_page=10&page=" + page);
                HttpsURLConnection connection = (HttpsURLConnection) url.openConnection();
                try {
                    connection.setConnectTimeout(TIMEOUT_MS);
                    connection.setReadTimeout(TIMEOUT_MS);
                    connection.setInstanceFollowRedirects(false);
                    connection.setRequestProperty("Accept", "application/vnd.github+json");
                    connection.setRequestProperty("X-GitHub-Api-Version", "2026-03-10");
                    connection.setRequestProperty("User-Agent", "Gravity-Rush-Bootstrap");
                    if (connection.getResponseCode() != HttpsURLConnection.HTTP_OK) return null;
                    try (InputStream in = connection.getInputStream()) {
                        Update candidate = fromResponse(in, best == null ? installedVersion : best.version());
                        if (candidate != null) best = candidate;
                    }
                    String link = connection.getHeaderField("Link");
                    if (link == null || !NEXT_PAGE.matcher(link).find()) return best;
                } finally {
                    connection.disconnect();
                }
            }
        } catch (IOException | JSONException | SecurityException ignored) {
            return null;
        }
    }

    static Update fromResponse(InputStream in, String installedVersion) throws IOException, JSONException {
        ByteArrayOutputStream body = new ByteArrayOutputStream();
        byte[] chunk = new byte[4096];
        int count;
        while ((count = in.read(chunk, 0, Math.min(chunk.length, MAX_RESPONSE_BYTES - body.size() + 1))) != -1) {
            if (count > MAX_RESPONSE_BYTES - body.size()) throw new IOException("Release response too large");
            body.write(chunk, 0, count);
        }
        JSONTokener json = new JSONTokener(body.toString(StandardCharsets.UTF_8.name()));
        if (!(json.nextValue() instanceof JSONArray releases) || json.nextClean() != 0) {
            throw new JSONException("Expected a release list");
        }
        Update best = null;
        for (int i = 0; i < releases.length(); i++) {
            JSONObject release = releases.optJSONObject(i);
            if (release == null) continue;
            Update candidate = eligibleUpdate(release, best == null ? installedVersion : best.version());
            if (candidate != null) best = candidate;
        }
        return best;
    }

    private static Update eligibleUpdate(JSONObject release, String installedVersion) {
        if (!Boolean.FALSE.equals(release.opt("draft")) || !Boolean.FALSE.equals(release.opt("prerelease"))) {
            return null;
        }
        String tag = release.optString("tag_name");
        if (!tag.startsWith(TAG_PREFIX)) return null;
        String version = tag.substring(TAG_PREFIX.length());
        if (!isNewer(version, installedVersion)) return null;

        JSONArray assets = release.optJSONArray("assets");
        if (assets == null) return null;
        for (int i = 0; i < assets.length(); i++) {
            JSONObject asset = assets.optJSONObject(i);
            if (asset != null && APK_NAME.equals(asset.opt("name")) && "uploaded".equals(asset.opt("state"))) {
                return new Update(version, "https://github.com/" + REPO + "/releases/tag/" + tag);
            }
        }
        return null;
    }

    private static boolean isNewer(String latest, String installed) {
        Matcher l = VERSION.matcher(latest);
        Matcher i = VERSION.matcher(installed);
        if (!l.matches() || !i.matches()) return false;
        for (int part = 1; part <= l.groupCount(); part++) {
            int order = new BigInteger(l.group(part)).compareTo(new BigInteger(i.group(part)));
            if (order != 0) return order > 0;
        }
        return false;
    }
}
