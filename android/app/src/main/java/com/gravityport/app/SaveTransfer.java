package com.gravityport.app;

import android.content.ContentResolver;
import android.database.Cursor;
import android.net.Uri;
import android.provider.DocumentsContract;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Enumeration;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.regex.Pattern;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;
import java.util.zip.ZipOutputStream;

/**
 * Import accepts decrypted Vita/Vita3K savedata and port exports. Vita3K+ slot
 * sidecars are installed as sce_sys/slot<N>.bin. Only files needed by the game
 * are staged, and the current save is backed up after validation.
 */
final class SaveTransfer {
    private static final Pattern DATA = Pattern.compile("data00[01]\\d\\.bin");
    private static final Pattern SLOTBIN = Pattern.compile("slot\\d+\\.bin");
    private static final Pattern SIDECAR = Pattern.compile("slotparam_\\d+\\.bin");
    private static final int SLOT_COUNT = 20; // game load list; data0020.bin is auxiliary
    private static final int SLOT_SIZE = 0x34c;
    private static final String UNREADABLE = "Choose a decrypted Vita3K/Vita3K+ save or a Gravity Rush Recomp export, not a raw Vita backup.";

    private SaveTransfer() {
    }

    interface Entry {
        String path();

        InputStream open() throws IOException;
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
            if (root.toLowerCase(Locale.ROOT).endsWith("/sce_sys/") || root.equalsIgnoreCase("sce_sys/")) {
                if (!name.equals("sdslot.dat") && !SLOTBIN.matcher(name).matches()) continue;
                root = root.substring(0, root.length() - "sce_sys/".length());
                name = "sce_sys/" + name;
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

    private static long copySaveFile(Entry entry, File dst, byte[] buf) throws IOException {
        try (InputStream in = entry.open(); OutputStream out = new FileOutputStream(dst)) {
            if (in == null) throw new IOException("Cannot open " + dst.getName() + ".");
            long size = 0;
            for (int n; (n = in.read(buf)) != -1; ) {
                size += n;
                if (size > 64L * 1024 * 1024) throw new IOException("File too large: " + dst.getName());
                out.write(buf, 0, n);
            }
            return size;
        }
    }

    private static final int SAVE_HEADER_SIZE = 16;
    private static final byte[] EMPTY_TABLE_SLOT = new byte[SLOT_SIZE];

    private static boolean tableSlotIsUsed(RandomAccessFile table, int id, long base) throws IOException {
        table.seek(0x200L + id);
        boolean used = table.readUnsignedByte() != 0;
        if (!hasSlotIdentity(table, base)) {
            if (used) throw new IOException("Slot " + id + " has invalid save info. " + UNREADABLE);
        } else if (!used) {
            // The port runtime checks the slot contents, not the table's used flag.
            table.seek(base);
            table.write(EMPTY_TABLE_SLOT);
        }
        return used;
    }

    private static boolean hasSlotIdentity(RandomAccessFile slot, long base) throws IOException {
        // Match the runtime's Vita3K table check: a used slot has a title or year.
        slot.seek(base + 4);
        if (slot.readUnsignedByte() != 0) return true;
        slot.seek(base + 0x30c);
        return slot.readUnsignedShort() != 0;
    }

    private static boolean validSlotFile(File file) throws IOException {
        try (RandomAccessFile slot = new RandomAccessFile(file, "r")) {
            if (slot.length() != SLOT_SIZE || !hasSlotIdentity(slot, 0)) return false;
            slot.seek(0);
            if (slot.readInt() == 0) return true;
            slot.seek(0x31c);
            // The runtime normalizes legacy and Vita3K+ status values, but not a marked port slot.
            return slot.readLong() != 0x4752534c4f543200L; // "GRSLOT2\0"
        }
    }

    private static String stageSave(Map<String, Entry> entries, File stage) throws IOException {
        byte[] buf = new byte[65536];
        File sys = new File(stage, "sce_sys");
        if (!sys.mkdir()) throw new IOException("Could not prepare the imported save.");
        File tableFile = new File(sys, "sdslot.dat");
        Entry tableEntry = entries.get("sce_sys/sdslot.dat");
        int count = 0, slots = 0;
        long bytes = 0;
        boolean readableTable = false;
        if (tableEntry != null) {
            long size = copySaveFile(tableEntry, tableFile, buf);
            try (RandomAccessFile table = new RandomAccessFile(tableFile, "r")) {
                readableTable = size >= 0x400 && table.readInt() == 0x5344534c; // "SDSL"
            }
            if (readableTable) {
                count++;
                bytes += size;
            } else {
                Files.delete(tableFile.toPath());
            }
        }
        try (RandomAccessFile table = readableTable ? new RandomAccessFile(tableFile, "rw") : null) {
            long tableSize = table == null ? 0 : table.length();
            for (int id = 0; id < SLOT_COUNT; id++) {
                String slotName = "slot" + id + ".bin";
                Entry entry = entries.get("sce_sys/" + slotName);
                long tableOffset = 0x400L + id * 0x400L;
                boolean tableCoversSlot = tableSize >= tableOffset + SLOT_SIZE;
                if (entry == null && !tableCoversSlot) entry = entries.get("slotparam_" + id + ".bin");
                if (entry != null) {
                    File slot = new File(sys, slotName);
                    bytes += copySaveFile(entry, slot, buf);
                    if (!validSlotFile(slot)) throw new IOException("Slot " + id + " has invalid save info. " + UNREADABLE);
                    count++;
                } else if (!tableCoversSlot || !tableSlotIsUsed(table, id, tableOffset)) {
                    continue;
                }

                String dataName = String.format(Locale.ROOT, "data%04d.bin", id);
                Entry dataEntry = entries.get(dataName);
                if (dataEntry == null) throw new IOException("Slot " + id + " is missing " + dataName + ".");
                File data = new File(stage, dataName);
                long size = copySaveFile(dataEntry, data, buf);
                try (RandomAccessFile payload = new RandomAccessFile(data, "r")) {
                    if (size < SAVE_HEADER_SIZE || payload.readInt() != 0x6767644c) { // "ggdL"
                        throw new IOException(dataName + " is not readable Gravity Rush save data. " + UNREADABLE);
                    }
                    // The little-endian length at +8 includes the header. Allow trailing bytes.
                    payload.seek(8);
                    long declaredSize = Integer.toUnsignedLong(Integer.reverseBytes(payload.readInt()));
                    if (declaredSize <= SAVE_HEADER_SIZE) throw new IOException(dataName + " has an invalid save length.");
                    if (declaredSize > size) throw new IOException(dataName + " is truncated.");
                }
                count++;
                slots++;
                bytes += size;
            }
        }
        if (slots == 0) throw new IOException("No readable Gravity Rush save slot found. " + UNREADABLE);

        Entry auxiliary = entries.get("data0020.bin");
        if (auxiliary != null) {
            File dst = new File(stage, "data0020.bin");
            long size = copySaveFile(auxiliary, dst, buf);
            if (size == 0) {
                Files.delete(dst.toPath());
            } else {
                count++;
                bytes += size;
            }
        }
        return "Imported " + count + " files (" + (bytes / 1024) + " KiB)";
    }

    /** Returns a user-visible result message; throws IOException on failure. */
    static synchronized String importSave(List<Entry> all, File filesDir) throws IOException {
        Map<String, Entry> entries = selectSave(all);
        File stage = Files.createTempDirectory(filesDir.toPath(), "save_import_").toFile();
        try {
            String result = stageSave(entries, stage);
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
            return result + "; " + (backup == null ? "no previous save" : "previous save kept in " + backup.getName())
                    + ". Use Continue in the game.";
        } finally {
            deleteRec(stage);
        }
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
    static File copyToCache(ContentResolver cr, Uri u, File cacheDir) throws IOException {
        File tmp = File.createTempFile("save_import_", ".zip", cacheDir);
        try (InputStream in = cr.openInputStream(u); OutputStream o = new FileOutputStream(tmp)) {
            if (in == null) throw new IOException("Cannot open the file.");
            byte[] buf = new byte[65536];
            long total = 0;
            for (int n; (n = in.read(buf)) != -1; ) {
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
