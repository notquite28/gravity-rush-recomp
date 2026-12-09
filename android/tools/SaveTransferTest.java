package com.gravityport.app;

import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.CancellationException;

public final class SaveTransferTest {
    private static final byte[] DATA = {
            'g', 'g', 'd', 'L', 0, 0, 0, 0, 32, 0, 0, 0, 0, 0, 0, 0,
            1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16
    };
    private static final byte[] AUX = {1, 2, 3};
    private static final SaveTransfer.RawDecoder NO_RAW = (source, output, plaintextSlots, cancelled) -> {
        throw new AssertionError("Tried to decrypt a plaintext save");
    };

    public static void main(String[] args) throws IOException {
        Path root = Files.createTempDirectory("gr-save-test-");
        try {
            Files.createDirectories(root.resolve("save/sce_sys"));
            byte[] legacy = params('A');
            legacy[0] = 1;
            try (var staged = prepare(root, List.of(
                    file("ux0/user/00/savedata/PCSA00011/data0000.bin", DATA),
                    file("ux0/user/00/savedata/PCSA00011/data0001.bin", new byte[32]),
                    file("ux0/user/00/savedata/PCSA00011/data0020.bin", AUX),
                    file("ux0/user/00/savedata/PCSA00011/SlotParam_0.bin", legacy),
                    file("ux0/user/00/savedata/PCSA00011/sce_sys/sdslot.dat", new byte[0x40400])))) {
                labels(staged, "A (slot 0)");
                staged.install(0, () -> false);
            }
            same(root.resolve("save/data0000.bin"), DATA);
            same(root.resolve("save/data0020.bin"), AUX);
            byte[] originalSlot = Files.readAllBytes(root.resolve("save/sce_sys/slot0.bin"));
            if (originalSlot[0] != 0 || originalSlot[4] != 'A') throw new AssertionError("Lost legacy slot metadata");

            rejected(root, "No readable Gravity Rush save slot", List.of(
                    file("PCSA00011/data0000.bin", new byte[32768]),
                    file("PCSA00011/sce_sys/sdslot.dat", new byte[0x40400])));
            rejected(root, "not readable Gravity Rush save data", List.of(
                    file("save/data0000.bin", new byte[32768]), file("save/sce_sys/slot0.bin", legacy)));
            for (int limit : new int[] {16, DATA.length - 1}) {
                rejected(root, "data0000.bin is truncated", List.of(
                        file("save/data0000.bin", Arrays.copyOf(DATA, limit)), file("save/sce_sys/slot0.bin", legacy)));
            }
            byte[] empty = Arrays.copyOf(DATA, 16);
            empty[8] = 16;
            rejected(root, "invalid save length", List.of(
                    file("save/data0000.bin", empty), file("save/sce_sys/slot0.bin", legacy)));
            rejected(root, "more than one save", List.of(
                    file("A/data0000.bin", DATA), file("A/SlotParam_0.bin", legacy),
                    file("B/data0000.bin", DATA), file("B/SlotParam_0.bin", legacy)));

            byte[] padded = Arrays.copyOf(DATA, DATA.length + 4);
            padded[16] = 99;
            byte[] table = new byte[0x40400];
            System.arraycopy(new byte[] {'S', 'D', 'S', 'L'}, 0, table, 0, 4);
            table[0x200 + 7] = 1;
            table[0x200 + 8] = 1; // Missing payload; the two valid checkpoints remain selectable.
            System.arraycopy(params('T'), 0, table, 0x400 + 7 * 0x400, 0x34c);
            System.arraycopy(params('B'), 0, table, 0x400 + 8 * 0x400, 0x34c);
            System.arraycopy(legacy, 0, table, 0x400 + 0x400, 0x34c); // Deleted slot with a stale block.
            List<SaveTransfer.Entry> multiple = List.of(file("PCSA00011/data0000.bin", DATA),
                    file("PCSA00011/sce_sys/slot0.bin", params('P')),
                    file("PCSA00011/data0007.bin", padded), unusedPayload("PCSA00011/data0001.bin"),
                    file("PCSA00011/SlotParam_1.bin", legacy), file("PCSA00011/SlotParam_7.bin", legacy),
                    file("PCSA00011/sce_sys/sdslot.dat", table));
            try (var staged = prepare(root, multiple)) {
                labels(staged, "P (slot 0)", "T (slot 7)");
                if (!staged.skippedUnreadable) throw new AssertionError("Missing payload was not reported");
                same(root.resolve("save/data0000.bin"), DATA);
                try {
                    staged.install(1, () -> true);
                    throw new AssertionError("Cancelled checkpoint was installed");
                } catch (CancellationException expected) {
                    same(root.resolve("save/sce_sys/slot0.bin"), originalSlot);
                }
            }
            try (var files = Files.list(root)) {
                if (files.anyMatch(p -> !p.getFileName().toString().equals("save"))) {
                    throw new AssertionError("Rejected or cancelled import moved the original or leaked staged files");
                }
            }
            try (var staged = prepare(root, multiple)) {
                staged.install(1, () -> false);
            }
            same(root.resolve("save/data0000.bin"), padded);
            if (Files.readAllBytes(root.resolve("save/sce_sys/slot0.bin"))[4] != 'T'
                    || Files.exists(root.resolve("save/data0007.bin"))
                    || Files.exists(root.resolve("save/sce_sys/sdslot.dat"))) {
                throw new AssertionError("Selected table checkpoint was not installed alone as slot 0");
            }
            Path backup;
            try (var files = Files.list(root)) {
                backup = files.filter(p -> p.getFileName().toString().startsWith("save_backup_")).findFirst().orElseThrow();
            }
            same(backup.resolve("sce_sys/slot0.bin"), originalSlot);
            same(backup.resolve("data0020.bin"), AUX);

            try (var staged = prepare(root, List.of(file("PCSA00011/data0007.bin", DATA),
                    file("PCSA00011/SlotParam_7.bin", legacy),
                    file("PCSA00011/sce_sys/sdslot.dat", Arrays.copyOf(table, 0x800))))) {
                labels(staged, "A (slot 7)");
                staged.install(0, () -> false);
            }
            same(root.resolve("save/data0000.bin"), DATA);
            List<SaveTransfer.Entry> mixed = List.of(
                    file("data0000.bin", DATA), file("sce_sys/slot0.bin", params('P')),
                    file("data0007.bin", new byte[32]), file("SlotParam_7.bin", params('S')),
                    file("sce_sys/sealedkey", new byte[1]), file("sce_pfs/files.db", new byte[1]),
                    file("sce_pfs/icv.db/1.icv", new byte[1]));
            try (var staged = SaveTransfer.prepareImport(mixed, root.toFile(), (source, output, plaintextSlots, cancelled) -> {
                if (plaintextSlots != 1) throw new AssertionError("Wrong plaintext slot mask");
                same(source.toPath().resolve("data0007.bin"), new byte[32]);
                Files.createDirectory(output.toPath().resolve("sce_sys"));
                byte[] decodedTable = table.clone();
                decodedTable[0x200 + 8] = 0;
                Files.write(output.toPath().resolve("sce_sys/sdslot.dat"), decodedTable);
                Files.write(output.toPath().resolve("data0007.bin"), padded);
                Files.write(output.toPath().resolve("data0020.bin"), AUX);
            }, () -> false)) {
                labels(staged, "P (slot 0)", "T (slot 7)");
                if (staged.skippedUnreadable) throw new AssertionError("Recovered slot was reported as skipped");
                staged.install(1, () -> false);
            }
            same(root.resolve("save/data0000.bin"), padded);
            same(root.resolve("save/data0020.bin"), AUX);
            try (var staged = SaveTransfer.prepareImport(mixed, root.toFile(), (source, output, plaintextSlots, cancelled) -> {
                Files.write(output.toPath().resolve("data0007.bin"), padded);
            }, () -> false)) {
                labels(staged, "P (slot 0)", "S (slot 7)");
            }
            try (var staged = SaveTransfer.prepareImport(mixed, root.toFile(), (source, output, plaintextSlots, cancelled) -> {
                throw new IOException("Could not authenticate this fixture.");
            }, () -> false)) {
                labels(staged, "P (slot 0)");
                if (!staged.install(0, () -> false).contains("Could not authenticate this fixture.")) {
                    throw new AssertionError("Raw decode failure was hidden");
                }
            }
            same(root.resolve("save/data0000.bin"), DATA);
            Path oversized = root.resolve("oversized.bin");
            try (var channel = Files.newByteChannel(oversized, StandardOpenOption.CREATE_NEW, StandardOpenOption.WRITE)) {
                channel.position(64L * 1024 * 1024);
                channel.write(ByteBuffer.wrap(new byte[1]));
            }
            SaveTransfer.Entry largePayload = new SaveTransfer.Entry() {
                public String path() { return "data0000.bin"; }
                public InputStream open() throws IOException { return Files.newInputStream(oversized); }
            };
            rejected(root, "savedata is too large", List.of(largePayload, file("sce_sys/slot0.bin", params('P'))));
            System.out.println("SaveTransfer: plaintext and mixed checkpoints, eligibility, cancellation, truncation, and backup passed");
        } finally {
            SaveTransfer.deleteRec(root.toFile());
        }
    }

    private static byte[] params(char title) {
        byte[] result = new byte[0x34c];
        result[4] = (byte) title;
        return result;
    }

    private static SaveTransfer.Entry file(String path, byte[] bytes) {
        return new SaveTransfer.Entry() {
            public String path() { return path; }
            public ByteArrayInputStream open() { return new ByteArrayInputStream(bytes); }
        };
    }

    private static SaveTransfer.Entry unusedPayload(String path) {
        return new SaveTransfer.Entry() {
            public String path() { return path; }
            public ByteArrayInputStream open() {
                throw new AssertionError("Opened a deleted slot's payload");
            }
        };
    }

    private static SaveTransfer.PreparedSave prepare(Path root, List<SaveTransfer.Entry> input) throws IOException {
        return SaveTransfer.prepareImport(input, root.toFile(), NO_RAW, () -> false);
    }

    private static void labels(SaveTransfer.PreparedSave staged, String... labels) {
        if (!Arrays.equals(staged.checkpoints.stream().map(c -> c.label).toArray(String[]::new), labels)) {
            throw new AssertionError("Wrong checkpoint choices");
        }
    }

    private static void rejected(Path root, String reason, List<SaveTransfer.Entry> entries) throws IOException {
        try (var staged = prepare(root, entries)) {
            throw new AssertionError("Accepted save that should be rejected: " + reason);
        } catch (IOException e) {
            if (!e.getMessage().contains(reason)) throw e;
            same(root.resolve("save/data0000.bin"), DATA);
        }
    }

    private static void same(Path path, byte[] expected) throws IOException {
        if (!Arrays.equals(Files.readAllBytes(path), expected)) throw new AssertionError("Wrong contents: " + path);
    }
}
