#!/usr/bin/env python3
"""Run with python3 android/tools/gr_save_test.py (requires cc and cryptography)."""

import ctypes
import hashlib
import hmac
import os
from pathlib import Path
import struct
import subprocess
import tempfile

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes


PAGE = 0x400
SECTOR = 0x8000
# Synthetic test material. No Vita keys or saves are needed.
KEYS = bytes(range(32))
MASTER = bytes(range(32, 48))


def sha1(data):
    return hashlib.sha1(data).digest()


def mac(key, data):
    return hmac.digest(key, data, "sha1")


def derive(first, second):
    return sha1(sha1(MASTER) + sha1(struct.pack("<II", first, second)))


def sealed_key():
    iv = bytes(range(48, 64))
    cipher = Cipher(algorithms.AES(KEYS[16:]), modes.CBC(iv)).encryptor()
    header = b"pfsSKKey" + struct.pack("<Q", 2) + iv + cipher.update(MASTER) + cipher.finalize()
    return header + hmac.digest(KEYS[:16], header, "sha256")


def merkle(leaves, key):
    # Sector i is introduced at the i-th right branch (or the root for i=0).
    # Any subsequent expansion carries it to that node's leftmost descendant.
    first_leaf = len(leaves) - 1
    nodes = [None] * (len(leaves) * 2 - 1)
    for i, signature in enumerate(leaves):
        node = 2 * i
        while node < first_leaf:
            node = 2 * node + 1
        nodes[node] = signature
    for i in reversed(range(first_leaf)):
        nodes[i] = mac(key, nodes[2 * i + 1] + nodes[2 * i + 2])
    return nodes


def secure_file(plain, salt):
    key = derive(10, salt)
    xts_key = derive(salt, 1)[:16] + derive(salt, 2)[:16]
    ct = bytearray()
    leaves = []
    for offset in range(0, len(plain), SECTOR):
        sector = plain[offset:offset + SECTOR].ljust(SECTOR, b"\0")
        enc = Cipher(algorithms.AES(xts_key), modes.XTS(offset.to_bytes(16, "little"))).encryptor()
        block = enc.update(sector) + enc.finalize()
        ct += block
        leaves.append(mac(key, block))

    pages = []
    count = len(leaves)
    level = 0
    while True:
        roots = []
        for start in range(0, len(leaves), 23):
            signatures = merkle(leaves[start:start + 23], key)
            hdr = struct.pack("<I12xIIII", level, 916, 20, len(signatures), 0)
            page = bytearray((hdr + b"".join(signatures)).ljust(PAGE, b"\0"))
            if level == 0:
                n = (len(signatures) + 1) // 2
                page[PAGE - 92:PAGE - 92 + 4 * n] = b"\xff" * (4 * n)
            pages.append(page)
            roots.append(signatures[0])
        if len(roots) == 1:
            break
        leaves = roots
        level += 1
    root_page = 2 if level else 0
    header = struct.pack("<8sIIIIIIQI20s", b"SCEICVDB", 2, SECTOR, PAGE, root_page,
                         0xffffffff, 0xffffffff, len(pages) * PAGE, count, roots[0])
    # Parent pages need not come after all leaf pages on disk.
    if level:
        pages.insert(root_page, pages.pop())
    return ct, header.ljust(PAGE, b"\0") + b"".join(pages)


def files_db(version, entries):
    key = derive(10, 0)

    def page(parent, entries, children=()):
        p = bytearray(PAGE)
        struct.pack_into("<III", p, 0, parent, bool(children), len(entries))
        for i, (path, parent_id, salt, attr, size) in enumerate(entries):
            struct.pack_into("<I68s", p, 16 + i * 72, parent_id, path.encode())
            struct.pack_into("<IHHII", p, 664 + i * 16, salt, attr, 0, size, 0)
        hashes = list(children) or [sha1(entry[0].encode()) for entry in entries]
        for i, sig in enumerate(hashes):
            p[824 + i * 20:844 + i * 20] = sig
        if version == 5:
            return p, mac(key, p[4:])
        chain = bytes(20)
        for sig in hashes:
            chain = mac(key, chain + sig)
        return p, chain

    if version == 3:
        root, root_mac = page(0xffffffff, entries)
        pages = root
    else:
        lower1, sig1 = page(0, entries[1:3])
        lower2, sig2 = page(0, entries[3:])
        root, root_mac = page(0xffffffff, entries[:1], (sig1, sig2))
        pages = root + lower1 + lower2
    h = bytearray(PAGE)
    struct.pack_into("<8sIHHIIIIQQQ20s", h, 0, b"SCENGPFS", version, 2, 0, PAGE,
                     10, 0, 0, 0xffffffffffffffff, len(pages), 0, root_mac)
    h[0x4c:0x60] = mac(key, h[:0x160])
    return h + pages


def payload(size, token):
    return struct.pack("<4sIII", b"ggdL", 0, size, 0) + bytes([token]) * (size - 16)


def exercise(decode, tmp):
    src = tmp / "raw"
    (src / "sce_sys").mkdir(parents=True)
    (src / "sce_sys/sealedkey").write_bytes(sealed_key())
    (src / "sce_pfs/icv.db").mkdir(parents=True)
    slots = bytearray(PAGE * 257)
    struct.pack_into("<4sII", slots, 0, b"SDSL", 0, 256)
    slots[0x200] = 1
    slots[PAGE + 4:PAGE + 13] = b"Test slot"
    indexed = payload(241, 0xbb)
    # A partial final sector and more than 23 sectors exercise page-root hashes.
    orphan = payload(SECTOR * 23 + 47, 0xc3)
    expected = {"data0000.bin": indexed, "data0001.bin": orphan,
                "data0020.bin": payload(42, 0xdf), "sce_sys/sdslot.dat": slots}
    entries = [("SCE_SYS", 0, 0x17, 0x8006, 0)]
    for salt, (name, data) in enumerate(expected.items(), start=8):
        ct, icv = secure_file(data, salt)
        (src / name).write_bytes(ct)
        (src / f"sce_pfs/icv.db/{salt:08x}.icv").write_bytes(icv)
        if name != "data0001.bin":
            entries.append((Path(name).name.upper(), 0x17 if "/" in name else 0,
                            salt, 0, len(data)))
    orphan_ct = bytearray((src / "data0001.bin").read_bytes())
    orphan_ct[23 * SECTOR + 17] ^= 1
    (src / "data0002.bin").write_bytes(orphan_ct)  # Same first sector, bad final sector.

    def check(label, wanted, plaintext_slots=0):
        dest = tmp / label
        dest.mkdir()
        error = ctypes.create_string_buffer(256)
        result = decode(os.fsencode(src), os.fsencode(dest), KEYS, plaintext_slots, error, len(error))
        actual = {p.relative_to(dest).as_posix(): p.read_bytes() for p in dest.rglob("*") if p.is_file()}
        if wanted is not None:
            assert result == 0, error.value.decode()
            assert actual == wanted
        else:
            assert result != 0 and error.value, f"{label} was accepted"
            assert not any(dest.iterdir()), f"{label} left staged output"

    db = src / "sce_pfs/files.db"
    db.write_bytes(files_db(3, entries))
    check("legacy-index", expected)
    v5 = files_db(5, entries)
    db.write_bytes(v5)
    check("multipage-index", expected)

    db.write_bytes(files_db(5, entries + [("DATA0001.BIN", 0, 9, 0, 0)]))
    check("vacant-record-with-retained-salt", expected)
    db.write_bytes(v5)

    indexed_path = src / "data0000.bin"
    indexed_ct = indexed_path.read_bytes()
    indexed_path.write_bytes(indexed)
    later = {name: data for name, data in expected.items() if name != "data0000.bin"}
    check("mixed-without-plaintext-slot", None)
    check("mixed-with-encrypted-table", later, plaintext_slots=1)
    slots_path = src / "sce_sys/sdslot.dat"
    slots_ct = slots_path.read_bytes()
    slots_path.write_bytes(slots)
    check("mixed-with-plaintext-table", {name: data for name, data in later.items() if name != "sce_sys/sdslot.dat"},
          plaintext_slots=1)
    slots_path.write_bytes(slots_ct)
    indexed_path.write_bytes(indexed_ct)

    ambiguous = src / "data0003.bin"
    ambiguous.write_bytes((src / "data0001.bin").read_bytes())
    check("ambiguous-orphan", {name: data for name, data in expected.items() if name != "data0001.bin"})
    ambiguous.unlink()

    tampered = bytearray(v5)
    tampered[3 * PAGE + 16 + 4] ^= 1  # Edit a name on a non-root page.
    db.write_bytes(tampered)
    check("tampered-index-child", None)
    db.write_bytes(v5)

    sealed = src / "sce_sys/sealedkey"
    tampered = bytearray(sealed_key())
    tampered[-1] ^= 1
    sealed.write_bytes(tampered)
    check("tampered-sealedkey", None)
    sealed.write_bytes(sealed_key())

    ct = bytearray((src / "sce_sys/sdslot.dat").read_bytes())
    ct[-1] ^= 1  # Encrypted padding participates in the ICV, too.
    (src / "sce_sys/sdslot.dat").write_bytes(ct)
    check("tampered-indexed-sector", None)


def main():
    native = Path(__file__).resolve().parents[1] / "app/src/main/cpp/import"
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        lib = tmp / "gr_save_test.so"
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-O2", "-Wall", "-Wextra",
                        "-shared", "-fPIC", str(native / "gr_save.c"), str(native / "gr_crypto.c"),
                        "-o", str(lib)], check=True)
        decode = ctypes.CDLL(str(lib)).gr_save_decode
        decode.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p,
                           ctypes.c_uint32, ctypes.c_char_p, ctypes.c_size_t]
        decode.restype = ctypes.c_int
        exercise(decode, tmp)
    print("Vita savedata decoder: synthetic cases passed")


if __name__ == "__main__":
    main()
