package com.gravityport.app;

import java.io.IOException;
import java.util.Arrays;

public final class VitaRawSaveKeysTest {
    private VitaRawSaveKeysTest() {}

    public static void main(String[] args) throws IOException {
        String retail = declaration("sealedkey_retail_key", 32, 16);
        String pfs = declaration("PFS_EncKey", 128, 16);
        String other = declaration("sealedkey_debug_key", 192, 16);
        byte[] expected = new byte[32];
        for (int i = 0; i < 16; i++) {
            expected[i] = (byte)(32 + i);
            expected[16 + i] = (byte)(128 + i);
        }
        byte[] parsed = VitaKeySource.parseSave("/* " + retail + " */\n" + pfs + other + retail);
        if (!Arrays.equals(expected, parsed)) throw new AssertionError("Wrong save material or key order");

        reject(pfs + other);
        reject(retail + retail + pfs);
        reject(retail + declaration("PFS_EncKey", 128, 15));
        reject(retail + declaration("PFS_EncKey", 128, 17));
    }

    private static String declaration(String name, int first, int length) {
        StringBuilder source = new StringBuilder("std::uint8_t ").append(name).append("[0x10] = {");
        for (int i = 0; i < length; i++) source.append("0x").append(Integer.toHexString(first + i)).append(',');
        return source.append("};\n").toString();
    }

    private static void reject(String source) {
        try {
            VitaKeySource.parseSave(source);
        } catch (IOException expected) {
            return;
        }
        throw new AssertionError("Accepted missing, duplicate or incorrectly sized save material");
    }
}
