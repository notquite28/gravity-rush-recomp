package com.gravityport.app;

import android.content.ContentResolver;
import android.database.Cursor;
import android.net.Uri;
import android.provider.DocumentsContract;

import java.io.DataInputStream;
import java.io.EOFException;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.Enumeration;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.CancellationException;
import java.util.function.BooleanSupplier;
import java.util.regex.Pattern;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;
import java.util.zip.ZipOutputStream;

/**
 * Stages saves from the port, Vita3K, and retail Vita backups. The selected
 * checkpoint becomes the active save after backing up the previous save.
 */
final class SaveTransfer {
    private static final Pattern DATA = Pattern.compile("data00[01]\\d\\.bin");
    private static final Pattern SLOTBIN = Pattern.compile("slot\\d+\\.bin");
    private static final Pattern SIDECAR = Pattern.compile("slotparam_\\d+\\.bin");
    private static final int SLOT_COUNT = 20; // game load list; data0020.bin is auxiliary
    private static final int SLOT_SIZE = 0x34c;
    private static final int SLOT_TABLE_PREFIX = 0x400 * (SLOT_COUNT + 1);
    private static final int SAVE_HEADER_SIZE = 16;
    private static final long SLOT_MARKER = 0x4752534c4f543200L; // "GRSLOT2\0"
    private static final Pattern ICV = Pattern.compile("[0-9a-f]{1,8}\\.icv");
    private static final String SEALED_KEY = "sce_sys/sealedkey";
    private static final String FILES_DB = "sce_pfs/files.db";
    private static final String ICV_DIR = "sce_pfs/icv.db/";
    private static final String UNREADABLE = "Choose a Gravity Rush savedata folder or ZIP, not a compiled build.";

    private SaveTransfer() {
    }

    interface Entry {
        String path();

        InputStream open() throws IOException;
    }

    @FunctionalInterface
    interface RawDecoder {
        // Only authenticated plaintext files may be written to output.
        void decode(File source, File output, int plaintextSlots, BooleanSupplier cancelled) throws IOException;
    }

    static final class Checkpoint {
        final boolean recovered;
        final String label;
        private final File payload;
        private final byte[] metadata;

        private Checkpoint(int id, File payload, byte[] metadata) {
            this.payload = payload;
            this.metadata = metadata;
            recovered = metadata == null;
            if (recovered) {
                label = "Recovered slot " + id + " (no slot info)";
            } else {
                String title = slotText(metadata, 4, 64);
                String subtitle = slotText(metadata, 0x44, 128);
                label = (title.isEmpty() ? "Slot " + id : title + " (slot " + id + ")")
                        + (subtitle.isEmpty() ? "" : "\n" + subtitle);
            }
        }
    }

    static final class PreparedSave implements AutoCloseable {
        final List<Checkpoint> checkpoints;
        final boolean skippedUnreadable;
        private final String rawFailure;
        private final File staging, auxiliary, filesDir;

        private PreparedSave(File staging, File filesDir, File auxiliary,
                             List<Checkpoint> checkpoints, boolean skippedUnreadable, String rawFailure) {
            this.staging = staging;
            this.filesDir = filesDir;
            this.auxiliary = auxiliary;
            this.checkpoints = Collections.unmodifiableList(checkpoints);
            this.skippedUnreadable = skippedUnreadable;
            this.rawFailure = rawFailure;
        }

        String install(int index, BooleanSupplier cancelled) throws IOException {
            Checkpoint checkpoint = checkpoints.get(index);
            checkCancelled(cancelled);
            File publish = new File(staging, "publish");
            File sys = new File(publish, "sce_sys");
            Files.createDirectories(sys.toPath());
            byte[] metadata = checkpoint.metadata;
            if (metadata == null) {
                metadata = new byte[SLOT_SIZE];
                byte[] title = "Recovered save".getBytes(StandardCharsets.UTF_8);
                System.arraycopy(title, 0, metadata, 4, title.length);
            }
            // Continue asks for the port's autosave slot.
            ByteBuffer.wrap(metadata).putInt(0, 0).putLong(0x31c, SLOT_MARKER);
            Files.write(new File(sys, "slot0.bin").toPath(), metadata);
            Files.move(checkpoint.payload.toPath(), new File(publish, "data0000.bin").toPath());
            if (auxiliary != null && auxiliary.length() > 0) {
                Files.move(auxiliary.toPath(), new File(publish, "data0020.bin").toPath());
            }
            checkCancelled(cancelled);
            String backup = publishSave(publish, filesDir);
            return "Use Continue to load:\n" + checkpoint.label
                    + (rawFailure != null ? "\n\nRaw Vita checkpoints could not be read: " + rawFailure
                            : skippedUnreadable ? "\n\nUnreadable checkpoints were skipped." : "")
                    + (backup == null ? "" : "\n\nPrevious save kept in " + backup + ".");
        }

        @Override
        public void close() {
            deleteRec(staging);
        }
    }

    // ------------------------------------------------------------------ sources
    static List<Entry> listTree(final ContentResolver cr, final Uri tree) {
        List<Entry> out = new ArrayList<>();
        walk(cr, tree, DocumentsContract.getTreeDocumentId(tree), "", 0, out);
        return out;
    }

    private static void walk(final ContentResolver cr, final Uri tree, String docId, String prefix, int depth, List<Entry> out) {
        if (depth > 8 || out.size() > 5000) {
            return;
        }
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, docId);
        List<String[]> rows = new ArrayList<>();
        try (Cursor c = cr.query(children, new String[] {DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                DocumentsContract.Document.COLUMN_DISPLAY_NAME, DocumentsContract.Document.COLUMN_MIME_TYPE}, null, null, null)) {
            while (c != null && c.moveToNext()) {
                rows.add(new String[] {c.getString(0), c.getString(1), c.getString(2)});
            }
        } catch (Exception e) {
            return;
        }
        for (String[] r : rows) {
            if (DocumentsContract.Document.MIME_TYPE_DIR.equals(r[2])) {
                walk(cr, tree, r[0], prefix + r[1] + "/", depth + 1, out);
            } else {
                final Uri doc = DocumentsContract.buildDocumentUriUsingTree(tree, r[0]);
                final String p = prefix + r[1];
                out.add(new Entry() {
                    public String path() {
                        return p;
                    }

                    public InputStream open() throws IOException {
                        return cr.openInputStream(doc);
                    }
                });
            }
        }
    }

    static List<Entry> listZip(final ZipFile zf) {
        List<Entry> out = new ArrayList<>();
        for (Enumeration<? extends ZipEntry> en = zf.entries(); en.hasMoreElements(); ) {
            final ZipEntry ze = en.nextElement();
            if (ze.isDirectory()) {
                continue;
            }
            out.add(new Entry() {
                public String path() {
                    return ze.getName().replace('\\', '/');
                }

                public InputStream open() throws IOException {
                    return zf.getInputStream(ze);
                }
            });
        }
        return out;
    }

    // ------------------------------------------------------------------ import
    private static String dirName(String p) {
        int i = p.lastIndexOf('/');
        return i < 0 ? "" : p.substring(0, i + 1);   // keeps the trailing slash, "" = root
    }

    private static String baseName(String p) {
        return p.substring(p.lastIndexOf('/') + 1);
    }

    private static Map<String, Entry> selectSave(List<Entry> all) throws IOException {
        Map<String, Map<String, Entry>> roots = new HashMap<>();
        for (Entry e : all) {
            String path = e.path().replace('\\', '/');
            String name = baseName(path).toLowerCase(Locale.ROOT);
            String root = dirName(path);
            String lowerRoot = root.toLowerCase(Locale.ROOT);
            if (endsInDirectory(lowerRoot, "sce_sys/")) {
                if (!name.equals("sdslot.dat") && !name.equals("sealedkey") && !SLOTBIN.matcher(name).matches()) continue;
                root = root.substring(0, root.length() - "sce_sys/".length());
                name = "sce_sys/" + name;
            } else if (endsInDirectory(lowerRoot, ICV_DIR) && ICV.matcher(name).matches()) {
                root = root.substring(0, root.length() - ICV_DIR.length());
                name = ICV_DIR + name;
            } else if (endsInDirectory(lowerRoot, "sce_pfs/") && name.equals("files.db")) {
                root = root.substring(0, root.length() - "sce_pfs/".length());
                name = FILES_DB;
            } else if (!DATA.matcher(name).matches() && !name.equals("data0020.bin") && !SIDECAR.matcher(name).matches()) {
                continue;
            }
            Map<String, Entry> entries = roots.computeIfAbsent(root, key -> new HashMap<>());
            if (entries.putIfAbsent(name, e) != null) {
                throw new IOException("Duplicate save file: " + name);
            }
        }
        Map<String, Entry> selected = null;
        for (Map<String, Entry> entries : roots.values()) {
            if (entries.keySet().stream().noneMatch(name -> DATA.matcher(name).matches())) continue;
            if (selected != null) {
                throw new IOException("This selection contains more than one save. Pick one savedata folder or a ZIP containing only that save.");
            }
            selected = entries;
        }
        if (selected == null) throw new IOException("No Gravity Rush save data found. " + UNREADABLE);
        return selected;
    }

    private static boolean endsInDirectory(String root, String directory) {
        return root.equals(directory) || root.endsWith("/" + directory);
    }

    private static void checkCancelled(BooleanSupplier cancelled) {
        if (cancelled.getAsBoolean()) throw new CancellationException();
    }

    private static void stageFiles(Map<String, Entry> entries, File input, BooleanSupplier cancelled) throws IOException {
        byte[] buf = new byte[65536];
        long total = 0;
        for (Map.Entry<String, Entry> item : entries.entrySet()) {
            checkCancelled(cancelled);
            File dst = new File(input, item.getKey()); // selectSave only yields canonical names
            Files.createDirectories(dst.getParentFile().toPath());
            try (InputStream in = item.getValue().open(); OutputStream out = new FileOutputStream(dst)) {
                if (in == null) throw new IOException("Cannot open " + dst.getName() + ".");
                for (int n; (n = in.read(buf)) != -1; ) {
                    checkCancelled(cancelled);
                    total += n;
                    if (total > 64L * 1024 * 1024) throw new IOException("The savedata is too large to import.");
                    out.write(buf, 0, n);
                }
            }
        }
    }

    private static String slotText(byte[] metadata, int start, int size) {
        int end = start;
        while (end < start + size && metadata[end] != 0) end++;
        return new String(metadata, start, end - start, StandardCharsets.UTF_8).replaceAll("\\p{Cntrl}", " ").trim();
    }

    private static ByteBuffer readSlotTable(InputStream in) throws IOException {
        if (in == null) return null;
        byte[] prefix = new byte[SLOT_TABLE_PREFIX];
        int size = 0;
        while (size < prefix.length) {
            int n = in.read(prefix, size, prefix.length - size);
            if (n == -1) break;
            size += n;
        }
        ByteBuffer table = ByteBuffer.wrap(prefix, 0, size);
        return size >= 0x400 && table.getInt(0) == 0x5344534c ? table : null; // "SDSL"
    }

    private static byte[] readSlot(byte[] metadata, boolean portFile) throws IOException {
        ByteBuffer fields = ByteBuffer.wrap(metadata);
        if ((metadata[4] == 0 && fields.getShort(0x30c) == 0)
                || (portFile && fields.getLong(0x31c) == SLOT_MARKER && fields.getInt(0) != 0)) {
            throw new IOException("invalid slot info");
        }
        return metadata;
    }

    private static byte[] slotMetadata(Map<String, Entry> entries, ByteBuffer table, int id) throws IOException {
        Entry entry = entries.get("sce_sys/slot" + id + ".bin");
        int offset = 0x400 + id * 0x400;
        if (entry == null) {
            if (table != null && table.limit() >= offset + SLOT_SIZE) {
                if (table.get(0x200 + id) == 0) return null;
                byte[] metadata = new byte[SLOT_SIZE];
                System.arraycopy(table.array(), offset, metadata, 0, SLOT_SIZE);
                return readSlot(metadata, false);
            }
            entry = entries.get("slotparam_" + id + ".bin");
            if (entry == null) return null;
        }
        byte[] metadata = new byte[SLOT_SIZE];
        try (InputStream source = entry.open()) {
            if (source == null) throw new IOException("invalid slot info");
            DataInputStream params = new DataInputStream(source);
            try {
                params.readFully(metadata);
            } catch (EOFException shortFile) {
                throw new IOException("invalid slot info", shortFile);
            }
            if (params.read() != -1) throw new IOException("invalid slot info");
        }
        return readSlot(metadata, true);
    }

    private static void validatePayload(File data) throws IOException {
        if (!data.isFile()) throw new IOException("missing " + data.getName());
        try (RandomAccessFile payload = new RandomAccessFile(data, "r")) {
            long size = payload.length();
            if (size < SAVE_HEADER_SIZE || payload.readInt() != 0x6767644c) { // "ggdL"
                throw new IOException(data.getName() + " is not readable Gravity Rush save data");
            }
            payload.seek(8);
            long declaredSize = Integer.toUnsignedLong(Integer.reverseBytes(payload.readInt()));
            if (declaredSize <= SAVE_HEADER_SIZE) throw new IOException(data.getName() + " has an invalid save length");
            if (declaredSize > size) throw new IOException(data.getName() + " is truncated");
        }
    }

    private static String payloadName(int id) {
        return String.format(Locale.ROOT, "data%04d.bin", id);
    }

    private static final class Scan {
        final Checkpoint[] checkpoints = new Checkpoint[SLOT_COUNT];
        final String[] failures = new String[SLOT_COUNT];
        int slots;

        void validate(File payload, byte[] metadata, int id) throws IOException {
            validatePayload(payload);
            checkpoints[id] = new Checkpoint(id, payload, metadata);
            failures[id] = null;
            slots |= 1 << id;
        }

        void fail(int id, IOException invalid) {
            failures[id] = "Slot " + id + ": " + invalid.getMessage() + ".";
        }
    }

    private static void scanDecoded(File dir, byte[][] plaintextMetadata, Scan scan,
                                    BooleanSupplier cancelled) throws IOException {
        File tableFile = new File(dir, "sce_sys/sdslot.dat");
        try (InputStream in = tableFile.isFile() ? new FileInputStream(tableFile) : null) {
            ByteBuffer table = readSlotTable(in);
            for (int id = 0; id < SLOT_COUNT; id++) {
                checkCancelled(cancelled);
                if (scan.checkpoints[id] != null) continue;
                File payload = new File(dir, payloadName(id));
                try {
                    byte[] metadata = table == null ? plaintextMetadata[id]
                            : slotMetadata(Collections.emptyMap(), table, id);
                    if (metadata != null || payload.isFile()) scan.validate(payload, metadata, id);
                } catch (IOException invalid) {
                    scan.fail(id, invalid);
                }
            }
        }
    }

    private static Map<String, Entry> rawFiles(Map<String, Entry> entries) {
        if (!entries.containsKey(SEALED_KEY) || !entries.containsKey(FILES_DB)
                || entries.keySet().stream().noneMatch(name -> name.startsWith(ICV_DIR))) return null;
        Map<String, Entry> raw = new HashMap<>(entries);
        raw.keySet().removeIf(name -> SIDECAR.matcher(name).matches()
                || (name.startsWith("sce_sys/") && name.endsWith(".bin")));
        return raw;
    }

    private static byte[][] readPlaintextMetadata(Map<String, Entry> entries, InputStream in, Scan scan,
                                                   BooleanSupplier cancelled) throws IOException {
        ByteBuffer table = readSlotTable(in);
        byte[][] metadata = new byte[SLOT_COUNT][];
        for (int id = 0; id < SLOT_COUNT; id++) {
            checkCancelled(cancelled);
            try {
                metadata[id] = slotMetadata(entries, table, id);
            } catch (IOException invalid) {
                scan.fail(id, invalid);
            }
        }
        return metadata;
    }

    private static void stagePlaintext(Map<String, Entry> entries, byte[][] metadata, File input,
                                       BooleanSupplier cancelled) throws IOException {
        Map<String, Entry> payloads = new HashMap<>();
        for (int id = 0; id < SLOT_COUNT; id++) {
            if (metadata[id] == null) continue;
            String name = payloadName(id);
            Entry payload = entries.get(name);
            if (payload != null) payloads.put(name, payload);
        }
        if (payloads.isEmpty()) return;
        Entry auxiliary = entries.get("data0020.bin");
        if (auxiliary != null) payloads.put("data0020.bin", auxiliary);
        stageFiles(payloads, input, cancelled);
    }

    static PreparedSave prepareImport(List<Entry> all, File filesDir, RawDecoder decoder,
                                      BooleanSupplier cancelled) throws IOException {
        Map<String, Entry> entries = selectSave(all);
        File stage = Files.createTempDirectory(filesDir.toPath(), "save_import_").toFile();
        boolean ready = false;
        try {
            File input = new File(stage, "input");
            Map<String, Entry> raw = rawFiles(entries);
            String tableName = "sce_sys/sdslot.dat";
            Entry tableEntry = entries.get(tableName);
            Scan scan = new Scan();
            byte[][] metadata;
            checkCancelled(cancelled);
            if (raw != null) stageFiles(raw, input, cancelled);
            File tableFile = new File(input, tableName);
            try (InputStream in = tableEntry == null ? null
                    : raw == null ? tableEntry.open() : new FileInputStream(tableFile)) {
                metadata = readPlaintextMetadata(entries, in, scan, cancelled);
            }
            if (raw == null) stagePlaintext(entries, metadata, input, cancelled);
            for (int id = 0; id < SLOT_COUNT; id++) {
                checkCancelled(cancelled);
                if (metadata[id] == null) continue;
                try {
                    scan.validate(new File(input, payloadName(id)), metadata[id], id);
                } catch (IOException invalid) {
                    scan.fail(id, invalid);
                }
            }
            File auxiliary = raw == null ? new File(input, "data0020.bin") : null;
            String rawFailure = null;
            if (raw != null) {
                checkCancelled(cancelled);
                File decrypted = new File(stage, "decrypted");
                Files.createDirectory(decrypted.toPath());
                try {
                    decoder.decode(input, decrypted, scan.slots, cancelled);
                    scanDecoded(decrypted, metadata, scan, cancelled);
                    auxiliary = new File(decrypted, "data0020.bin");
                } catch (IOException invalid) {
                    if (scan.slots == 0) throw invalid;
                    rawFailure = invalid.getMessage() == null ? "Unknown decoding error." : invalid.getMessage();
                }
            }
            checkCancelled(cancelled);
            String failure = null;
            List<Checkpoint> checkpoints = new ArrayList<>();
            for (int id = 0; id < SLOT_COUNT; id++) {
                if (scan.checkpoints[id] != null) checkpoints.add(scan.checkpoints[id]);
                if (failure == null) failure = scan.failures[id];
            }
            if (checkpoints.isEmpty()) {
                throw new IOException((failure == null ? "No readable Gravity Rush save slot found." : failure)
                        + " " + UNREADABLE);
            }
            checkpoints.sort(Comparator.comparing(c -> c.recovered));
            PreparedSave result = new PreparedSave(stage, filesDir, auxiliary, checkpoints,
                    failure != null || rawFailure != null, rawFailure);
            ready = true;
            return result;
        } finally {
            if (!ready) deleteRec(stage);
        }
    }

    private static synchronized String publishSave(File stage, File filesDir) throws IOException {
        File save = new File(filesDir, "save");
        File backup = null;
        if (save.isDirectory() && hasFiles(save)) {
            String ts = new java.text.SimpleDateFormat("yyyyMMdd_HHmmss_SSS", Locale.US).format(new java.util.Date());
            backup = new File(filesDir, "save_backup_" + ts);
            if (backup.exists() || !save.renameTo(backup)) throw new IOException("Could not back up the current save.");
        } else {
            deleteRec(save);
            if (save.exists()) throw new IOException("Could not prepare the save folder.");
        }
        if (!stage.renameTo(save)) {
            if (backup != null && !backup.renameTo(save)) {
                throw new IOException("Could not install the imported save. Your previous save is in " + backup.getName() + ".");
            }
            throw new IOException("Could not install the imported save.");
        }
        if (backup != null) pruneBackups(filesDir, 5);
        return backup == null ? null : backup.getName();
    }

    private static boolean hasFiles(File d) {
        File[] l = d.listFiles();
        if (l == null) {
            return false;
        }
        for (File f : l) {
            if (f.isFile() || hasFiles(f)) {
                return true;
            }
        }
        return false;
    }

    private static void pruneBackups(File filesDir, int keep) {
        File[] l = filesDir.listFiles((d, name) -> name.startsWith("save_backup_"));
        if (l == null || l.length <= keep) {
            return;
        }
        java.util.Arrays.sort(l);
        for (int i = 0; i < l.length - keep; i++) {
            deleteRec(l[i]);
        }
    }

    static void deleteRec(File f) {
        File[] l = f.listFiles();
        if (l != null) {
            for (File c : l) {
                deleteRec(c);
            }
        }
        f.delete();
    }

    /** Copies a picked ZIP to the cache. Caller deletes it after reading. */
    static File copyToCache(ContentResolver cr, Uri u, File cacheDir, BooleanSupplier cancelled) throws IOException {
        File tmp = File.createTempFile("save_import_", ".zip", cacheDir);
        try (InputStream in = cr.openInputStream(u); OutputStream o = new FileOutputStream(tmp)) {
            if (in == null) throw new IOException("Cannot open the file.");
            byte[] buf = new byte[65536];
            long total = 0;
            for (int n; (n = in.read(buf)) != -1; ) {
                checkCancelled(cancelled);
                total += n;
                if (total > 256L * 1024 * 1024) throw new IOException("The ZIP is too large to be a save.");
                o.write(buf, 0, n);
            }
        } catch (IOException | RuntimeException e) {
            tmp.delete();
            throw e;
        }
        return tmp;
    }

    // ------------------------------------------------------------------ export
    /** Zips <files>/save (save/data0000.bin, save/sce_sys/...) to the picked document. Returns a message. */
    static String exportSave(ContentResolver cr, File filesDir, Uri out) throws IOException {
        File save = new File(filesDir, "save");
        List<File> files = new ArrayList<>();
        collect(save, files);
        if (files.isEmpty()) {
            throw new IOException("There is no save to export yet.");
        }
        Collections.sort(files);
        int n = 0;
        try (OutputStream os = cr.openOutputStream(out, "wt"); ZipOutputStream z = new ZipOutputStream(os)) {
            if (os == null) {
                throw new IOException("Cannot write the chosen file.");
            }
            for (File f : files) {
                if (f.length() == 0) {
                    continue;
                }
                String name = "save/" + save.toURI().relativize(f.toURI()).getPath();
                z.putNextEntry(new ZipEntry(name));
                try (InputStream in = new FileInputStream(f)) {
                    byte[] buf = new byte[65536];
                    int k;
                    while ((k = in.read(buf)) > 0) {
                        z.write(buf, 0, k);
                    }
                }
                z.closeEntry();
                n++;
            }
        }
        return "Exported " + n + " files.";
    }

    private static void collect(File d, List<File> out) {
        File[] l = d.listFiles();
        if (l == null) {
            return;
        }
        for (File f : l) {
            if (f.isDirectory()) {
                collect(f, out);
            } else {
                out.add(f);
            }
        }
    }
}
