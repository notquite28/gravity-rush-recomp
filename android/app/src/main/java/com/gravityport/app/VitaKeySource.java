package com.gravityport.app;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Arrays;

final class VitaKeySource {
    private static final int FIXED_SIZE = 1184;
    static final int SAVE_SIZE = 32;
    private static final int ROW_SIZE = 65;
    private static final int MAX_ROWS = 64;
    private static final int NPDRM_OFFSET = 1152;

    private VitaKeySource() {}

    static byte[] parse(String pkg, String pfs, String f00d, String dict, String sce)
            throws IOException {
        byte[] bundle = new byte[FIXED_SIZE + MAX_ROWS * ROW_SIZE];
        try {
            ByteBuffer out = ByteBuffer.wrap(bundle).order(ByteOrder.LITTLE_ENDIAN);
            out.put(new byte[] {'G', 'R', 'V', 'K', 'E', 'Y', '1', 0});
            array(pkg, "pkg_vita_2", out, 16, false);
            array(pkg, "pkg_vita_3", out, 16, false);
            array(pkg, "pkg_vita_4", out, 16, false);
            array(pfs, "hmac_key0", out, 20, false);
            array(pfs, "hmac_key1", out, 20, false);
            array(pfs, "iv0", out, 16, false);
            array(f00d, "contract_key0", out, 16, false);
            array(dict, "g_dict", out, 1024, true);
            return Arrays.copyOf(bundle, FIXED_SIZE + selfRows(sce, out) * ROW_SIZE);
        } finally {
            Arrays.fill(bundle, (byte) 0);
        }
    }

    static byte[] parseSave(String localKeys) throws IOException {
        byte[] keys = new byte[SAVE_SIZE];
        boolean complete = false;
        try {
            ByteBuffer out = ByteBuffer.wrap(keys);
            array(localKeys, "sealedkey_retail_key", out, 16, false);
            array(localKeys, "PFS_EncKey", out, 16, false);
            complete = true;
            return keys;
        } finally {
            if (!complete) Arrays.fill(keys, (byte) 0);
        }
    }

    private static void array(String source, String name, ByteBuffer out, int width, boolean prefix)
            throws IOException {
        Tokens t = new Tokens(source);
        boolean found = false;
        boolean byteType = false;
        while (!t.eof()) {
            if (byteType && t.is(name)) {
                t.next();
                if (t.is("[")) {
                    if (found || t.conditionals != 0) throw unsupported();
                    t.next();
                    int size = t.is("]") ? -1 : (int) t.integer(Integer.MAX_VALUE, true);
                    t.take("]");
                    t.take("=");
                    t.take("{");
                    int count = 0;
                    while (!t.is("}")) {
                        int value = (int) t.integer(255, true);
                        if (count < width) out.put((byte) value);
                        count++;
                        if (t.is("}")) break;
                        t.take(",");
                    }
                    t.take("}");
                    t.take(";");
                    if (count < width || (!prefix && count != width)
                            || (size != -1 && (size < count || (!prefix && size != width)))) {
                        throw unsupported();
                    }
                    found = true;
                }
            } else {
                byteType = t.is("uint8_t") || t.is("char");
                t.next();
                continue;
            }
            byteType = false;
        }
        if (!found) throw unsupported();
    }

    private static int selfRows(String source, ByteBuffer out) throws IOException {
        Tokens t = new Tokens(source);
        while (!t.eof()) {
            if (t.is("void")) {
                t.next();
                if (t.is("register_keys")) break;
            } else {
                t.next();
            }
        }
        if (t.conditionals != 0) throw unsupported();
        t.take("register_keys");
        t.take("(");
        t.take("KeyStore");
        t.take("&");
        int receiverStart = t.start;
        int receiverLength = t.end - t.start;
        t.identifier();
        t.take(",");
        t.take("int");
        t.take("type");
        t.take(")");
        t.take("{");
        t.take("switch");
        t.take("(");
        t.take("type");
        t.take(")");
        t.take("{");

        int depth = 0;
        while (true) {
            if (t.eof() || t.directive()) throw unsupported();
            if (t.is("{")) depth++;
            if (t.is("}") && depth-- == 0) throw unsupported();
            if (depth == 0 && t.is("case")) {
                t.next();
                long label = t.integer(Integer.MAX_VALUE, false);
                t.take(":");
                if (label == 1) break;
            } else {
                t.next();
            }
        }

        int rows = 0;
        int npdrm = 0;
        while (!t.is("break")) {
            if (t.end - t.start != receiverLength
                    || !source.regionMatches(receiverStart, source, t.start, receiverLength)) {
                throw unsupported();
            }
            t.next();
            t.take(".");
            t.take("register_keys");
            t.take("(");
            t.take("KeyType");
            t.take("::");
            boolean metadata = t.is("METADATA");
            boolean drm = t.is("NPDRM");
            t.identifier();
            t.take(",");
            t.take("SceType");
            t.take("::");
            boolean self = t.is("SELF");
            t.identifier();
            t.take(",");
            int revision = (int) t.integer(255, false);
            t.take(",");
            int key = t.start;
            int keyEnd = t.hexString();
            t.take(",");
            int iv = t.start;
            int ivEnd = t.hexString();
            t.take(",");
            long min = t.version();
            t.take(",");
            long max = t.version();
            if (Long.compareUnsigned(min, max) > 0) throw unsupported();
            t.take(",");
            t.take("SelfType");
            t.take("::");
            boolean app = t.is("APP");
            t.identifier();
            t.take(")");
            t.take(";");

            if (self && app && metadata) {
                if (rows == MAX_ROWS) throw unsupported();
                int offset = FIXED_SIZE + rows++ * ROW_SIZE;
                out.put(offset, (byte) revision);
                out.putLong(offset + 1, min);
                out.putLong(offset + 9, max);
                hexBytes(source, key, keyEnd, out, offset + 17, 32);
                hexBytes(source, iv, ivEnd, out, offset + 49, 16);
            } else if (self && app && drm && revision < 2) {
                hexBytes(source, key, keyEnd, out, NPDRM_OFFSET + revision * 16, 16);
                npdrm |= 1 << revision;
            }
        }
        t.take("break");
        t.take(";");
        t.take("}"); // Type 1 must be the last case of this switch.
        t.take("}");
        if (rows < 6 || npdrm != 3) throw unsupported();
        return rows;
    }

    private static void hexBytes(String source, int start, int end, ByteBuffer out, int offset,
            int width) throws IOException {
        if (end - start != 2 * width + 2) throw unsupported();
        for (int i = 0; i < width; i++) {
            int j = start + 1 + 2 * i;
            out.put(offset + i, (byte) (hex(source.charAt(j)) * 16 + hex(source.charAt(j + 1))));
        }
    }

    private static IOException unsupported() {
        return new IOException("Unsupported Vita3K key source format");
    }

    private static int hex(char c) {
        if (c >= '0' && c <= '9') return c - '0';
        char lower = (char) (c | 0x20);
        return lower >= 'a' && lower <= 'f' ? lower - 'a' + 10 : -1;
    }

    // Only indexes into the source are retained. In particular, key literals aren't copied.
    private static final class Tokens {
        private final String source;
        private int start;
        private int end;
        private int conditionals;

        Tokens(String source) throws IOException {
            this.source = source;
            // C removes these before tokenizing, including inside line comments.
            if (source.contains("\\\n") || source.contains("\\\r") || source.indexOf('\0') >= 0) {
                throw unsupported();
            }
            next();
        }

        boolean eof() {
            return start == source.length();
        }

        boolean is(String token) {
            return end - start == token.length() && source.startsWith(token, start);
        }

        boolean directive() {
            return !eof() && source.charAt(start) == '#';
        }

        void take(String token) throws IOException {
            if (!is(token)) throw unsupported();
            next();
        }

        void identifier() throws IOException {
            if (eof() || !letter(source.charAt(start))) throw unsupported();
            next();
        }

        int hexString() throws IOException {
            if (eof() || source.charAt(start) != '"') throw unsupported();
            for (int i = start + 1; i < end - 1; i++) {
                if (hex(source.charAt(i)) < 0) throw unsupported();
            }
            int stop = end;
            next();
            return stop;
        }

        long integer(int max, boolean allowHex) throws IOException {
            if (allowHex && hasHexPrefix()) {
                long value = version();
                if (Long.compareUnsigned(value, max) > 0) throw unsupported();
                return value;
            }
            if (eof() || (end - start > 1 && source.charAt(start) == '0')) throw unsupported();
            int value = 0;
            for (int i = start; i < end; i++) {
                int digit = source.charAt(i) - '0';
                if (digit < 0 || digit > 9 || value > (max - digit) / 10) throw unsupported();
                value = 10 * value + digit;
            }
            next();
            return value;
        }

        private boolean hasHexPrefix() {
            return end - start >= 2 && source.charAt(start) == '0'
                    && (source.charAt(start + 1) == 'x' || source.charAt(start + 1) == 'X');
        }

        long version() throws IOException {
            if (!hasHexPrefix() || end - start == 2) throw unsupported();
            long value = 0;
            for (int i = start + 2; i < end; i++) {
                int digit = hex(source.charAt(i));
                if (digit < 0 || (value >>> 60) != 0) throw unsupported();
                value = (value << 4) | digit;
            }
            next();
            return value;
        }

        void next() throws IOException {
            while (end < source.length()) {
                char c = source.charAt(end);
                if (Character.isWhitespace(c) || (end == 0 && c == '\ufeff')) {
                    end++;
                } else if (source.startsWith("//", end)) {
                    skipLine();
                } else if (source.startsWith("/*", end)) {
                    int close = source.indexOf("*/", end + 2);
                    if (close < 0) throw unsupported();
                    end = close + 2;
                } else {
                    break;
                }
            }
            start = end;
            if (eof()) return;
            char c = source.charAt(end++);
            if (word(c)) {
                while (end < source.length() && word(source.charAt(end))) end++;
                if (end < source.length() && source.charAt(end) == '"'
                        && (is("R") || is("u8R") || is("uR") || is("UR") || is("LR"))) {
                    throw unsupported();
                }
            } else if (c == '"' || c == '\'') {
                while (end < source.length()) {
                    char ch = source.charAt(end++);
                    if (ch == c) return;
                    if (ch == '\n' || ch == '\r') break;
                    if (ch == '\\' && end < source.length()) end++;
                }
                throw unsupported();
            } else if (c == '#') {
                int original = start;
                while (end < source.length() && (source.charAt(end) == ' ' || source.charAt(end) == '\t')) {
                    end++;
                }
                start = end;
                while (end < source.length() && word(source.charAt(end))) end++;
                if (is("if") || is("ifdef") || is("ifndef")) conditionals++;
                if (is("endif") && --conditionals < 0) throw unsupported();
                start = original;
                skipLine();
            } else if (c == ':' && end < source.length() && source.charAt(end) == ':') {
                end++;
            }
        }

        private void skipLine() {
            while (end < source.length() && source.charAt(end) != '\n' && source.charAt(end) != '\r') end++;
        }

        private static boolean letter(char c) {
            return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        }

        private static boolean word(char c) {
            return letter(c) || (c >= '0' && c <= '9');
        }
    }
}
