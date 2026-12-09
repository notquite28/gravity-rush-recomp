package com.gravityport.app;

import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;
import java.util.List;

public final class SaveTransferTest {
    private static final byte[] DATA = {
            'g', 'g', 'd', 'L', 0, 0, 0, 0, 32, 0, 0, 0, 0, 0, 0, 0,
            1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16
    };

    public static void main(String[] args) throws IOException {
        Path root = Files.createTempDirectory("gr-save-test-");
        try {
            byte[] param = new byte[0x34c];
            param[0] = 1;
            param[4] = 'A';
            byte[] aux = {1, 2, 3};
            Files.createDirectories(root.resolve("save/sce_sys"));
            SaveTransfer.importSave(List.of(
                    file("ux0/user/00/savedata/PCSA00011/data0000.bin", DATA),
                    file("ux0/user/00/savedata/PCSA00011/data0001.bin", new byte[32]),
                    file("ux0/user/00/savedata/PCSA00011/data0020.bin", aux),
                    file("ux0/user/00/savedata/PCSA00011/SlotParam_0.bin", param),
                    file("ux0/user/00/savedata/PCSA00011/sce_sys/sdslot.dat", new byte[0x40400])), root.toFile());
            same(root.resolve("save/data0000.bin"), DATA);
            same(root.resolve("save/data0020.bin"), aux);
            same(root.resolve("save/sce_sys/slot0.bin"), param);
            if (Files.exists(root.resolve("save/data0001.bin")) || Files.exists(root.resolve("save/sce_sys/sdslot.dat"))) {
                throw new AssertionError("Installed unreadable leftovers alongside the Vita3K+ slot");
            }

            rejected(root, "No readable Gravity Rush save slot", List.of(
                    file("PCSA00011/data0000.bin", new byte[32768]),
                    file("PCSA00011/sce_sys/sdslot.dat", new byte[0x40400])));
            rejected(root, "not readable Gravity Rush save data", List.of(
                    file("save/data0000.bin", new byte[32768]), file("save/sce_sys/slot0.bin", param)));
            for (int limit : new int[] {16, DATA.length - 1}) {
                rejected(root, "data0000.bin is truncated", List.of(
                        file("save/data0000.bin", Arrays.copyOf(DATA, limit)), file("save/sce_sys/slot0.bin", param)));
            }
            byte[] empty = Arrays.copyOf(DATA, 16);
            empty[8] = 16;
            rejected(root, "invalid save length", List.of(
                    file("save/data0000.bin", empty), file("save/sce_sys/slot0.bin", param)));
            rejected(root, "missing data0001.bin", List.of(
                    file("save/data0000.bin", DATA), file("save/sce_sys/slot0.bin", param), file("save/sce_sys/slot1.bin", param)));
            rejected(root, "more than one save", List.of(
                    file("A/data0000.bin", DATA), file("A/SlotParam_0.bin", param),
                    file("B/data0000.bin", DATA), file("B/SlotParam_0.bin", param)));
            same(root.resolve("save/data0020.bin"), aux);
            same(root.resolve("save/sce_sys/slot0.bin"), param);
            try (var files = Files.list(root)) {
                if (files.anyMatch(p -> !p.getFileName().toString().equals("save"))) {
                    throw new AssertionError("Rejected import moved the original or leaked staged files");
                }
            }

            byte[] table = new byte[0x40400];
            System.arraycopy(new byte[] {'S', 'D', 'S', 'L'}, 0, table, 0, 4);
            table[0x200 + 7] = 1;
            System.arraycopy(param, 0, table, 0x400 + 7 * 0x400, param.length);
            System.arraycopy(param, 0, table, 0x400 + 1 * 0x400, param.length); // deleted slot with stale block
            SaveTransfer.importSave(List.of(file("PCSA00011/data0007.bin", DATA),
                    file("PCSA00011/data0001.bin", DATA),
                    file("PCSA00011/SlotParam_0.bin", param), // deleted slot without a payload
                    file("PCSA00011/SlotParam_1.bin", param),
                    file("PCSA00011/SlotParam_7.bin", param),
                    file("PCSA00011/sce_sys/sdslot.dat", table)), root.toFile());
            same(root.resolve("save/data0007.bin"), DATA);
            Arrays.fill(table, 0x800, 0x800 + param.length, (byte) 0);
            same(root.resolve("save/sce_sys/sdslot.dat"), table);
            if (Files.exists(root.resolve("save/data0001.bin")) || Files.exists(root.resolve("save/sce_sys/slot7.bin"))) {
                throw new AssertionError("Legacy sidecar overrode the slot table");
            }
            Path backup;
            try (var files = Files.list(root)) {
                backup = files.filter(p -> p.getFileName().toString().startsWith("save_backup_")).findFirst().orElseThrow();
            }
            same(backup.resolve("sce_sys/slot0.bin"), param);
            same(backup.resolve("data0020.bin"), aux);

            param[0] = 0;
            System.arraycopy(new byte[] {'G', 'R', 'S', 'L', 'O', 'T', '2', 0}, 0, param, 0x31c, 8);
            byte[] padded = Arrays.copyOf(DATA, DATA.length + 4);
            SaveTransfer.importSave(List.of(file("save/data0000.bin", padded),
                    file("save/sce_sys/slot0.bin", param), file("save/sce_sys/sdslot.dat", Arrays.copyOf(table, 0x800))),
                    root.toFile());
            same(root.resolve("save/sce_sys/slot0.bin"), param);
            same(root.resolve("save/data0000.bin"), padded);

            SaveTransfer.importSave(List.of(file("PCSA00011/data0007.bin", DATA),
                    file("PCSA00011/SlotParam_7.bin", param),
                    file("PCSA00011/sce_sys/sdslot.dat", Arrays.copyOf(table, 0x800))), root.toFile());
            same(root.resolve("save/sce_sys/slot7.bin"), param);
            System.out.println("SaveTransfer: formats, authoritative slot flags, sidecar fallback, truncation, and save preservation passed");
        } finally {
            SaveTransfer.deleteRec(root.toFile());
        }
    }

    private static SaveTransfer.Entry file(String path, byte[] bytes) {
        return new SaveTransfer.Entry() {
            public String path() { return path; }
            public ByteArrayInputStream open() { return new ByteArrayInputStream(bytes); }
        };
    }

    private static void rejected(Path root, String reason, List<SaveTransfer.Entry> entries) throws IOException {
        try {
            SaveTransfer.importSave(entries, root.toFile());
        } catch (IOException e) {
            if (!e.getMessage().contains(reason)) throw e;
            same(root.resolve("save/data0000.bin"), DATA);
            return;
        }
        throw new AssertionError("Accepted save that should be rejected: " + reason);
    }

    private static void same(Path path, byte[] expected) throws IOException {
        if (!Arrays.equals(Files.readAllBytes(path), expected)) throw new AssertionError("Wrong contents: " + path);
    }
}
