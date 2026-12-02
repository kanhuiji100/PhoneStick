"""Run with python3 native/cdrw/tests/test_udf_reclaim.py on Linux."""

import binascii
import ctypes
import fcntl
import os
from pathlib import Path
import shlex
import struct
import subprocess
import tempfile
import unittest


SECTOR = 2048
SECTORS = 18000
PART = 512
PART_BLOCKS = 16384
MAIN = 96
RESERVE = SECTORS - 100
LVID = 128
ROOT = 8
ROOT_DATA = 9
FSD = 7
MARK = b"\xa5" * SECTOR
ZERO = bytes(SECTOR)
FREE_PHYSICAL = {100, 101, 102, 150, 151}
FREE_SPARABLE = {33, 34, 67, 100, 101, 102}


def fill(data, offset, fmt, *values):
    struct.pack_into("<" + fmt, data, offset, *values)


def read(data, offset, fmt):
    return struct.unpack_from("<" + fmt, data, offset)[0]


def entity(data, offset, name):
    data[offset + 1:offset + 1 + len(name)] = name
    fill(data, offset + 24, "H", 0x0201)


def tag(data, kind, location, length=None):
    if length is None:
        length = len(data) - 16
    crc = binascii.crc_hqx(data[16:16 + length], 0)
    fill(data, 0, "HHBBHHHI", kind, 3, 0, 0, 1, crc, length, location)
    data[4] = sum(data[:16]) % 256
    return data


def put(image, sector, data):
    if os.pwrite(image.fileno(), data, sector * SECTOR) != len(data):
        raise IOError("short fixture write")


def get(image, sector, blocks=1):
    return os.pread(image.fileno(), SECTOR * blocks, sector * SECTOR)


def allocated_bytes(image):
    return os.fstat(image.fileno()).st_blocks * 512


def make_lvid(free_count, state=1, next_location=0, next_blocks=0):
    lvid = bytearray(134)
    fill(lvid, 28, "III", state, SECTOR * next_blocks, next_location)
    fill(lvid, 72, "IIII", 1, 46, free_count, PART_BLOCKS)
    fill(lvid, 128, "HHH", 0x0201, 0x0201, 0x0201)
    return lvid


def make_bitmap(blocks, logical, crc_length):
    bitmap = bytearray(24 + PART_BLOCKS // 8)
    fill(bitmap, 16, "II", PART_BLOCKS, PART_BLOCKS // 8)
    for block in blocks:
        bitmap[24 + block // 8] |= 1 << (block % 8)
    return tag(bitmap, 264, logical, crc_length)


def make_table(kind, block, *short_ads):
    header = 40 if kind == 263 else 24
    table = bytearray(header + 8 * len(short_ads))
    if kind == 263:
        fill(table, 20, "HHHBB", 4, 0, 1, 0, 1)
    fill(table, header - 4, "I", len(short_ads) * 8)
    for i, (location, size, extent_type) in enumerate(short_ads):
        fill(table, header + 8 * i, "II", extent_type << 30 | size * SECTOR, location)
    return tag(table, kind, block)


def make_volume(image, mode):
    sparable = mode == "sparable"
    tables = mode == "tables"
    free = FREE_SPARABLE if sparable else FREE_PHYSICAL
    bitmap_start = 31 if sparable else 0
    image.truncate((SECTORS + 4) * SECTOR)
    for i, name in enumerate((b"BEA01", b"NSR03", b"TEA01")):
        put(image, 16 + i, b"\0" + name + b"\x01")

    anchor = bytearray(512)
    fill(anchor, 16, "IIII", 16 * SECTOR, MAIN, 16 * SECTOR, RESERVE)
    for sector in (256, SECTORS - 257, SECTORS - 1):
        put(image, sector, tag(anchor, 2, sector))

    pvd = bytearray(512)
    fill(pvd, 56, "HH", 1, 1)
    pd = bytearray(512)
    fill(pd, 16, "IHH", 1, 1, 0)
    entity(pd, 24, b"+NSR03")
    fill(pd, 184, "III", 3 if sparable else 4, PART, PART_BLOCKS)
    if tables:
        fill(pd, 56, "II", SECTOR, bitmap_start)
    else:
        fill(pd, 64, "II", 2 * SECTOR, bitmap_start)
        if not sparable:
            fill(pd, 88, "II", 2 * SECTOR, bitmap_start + 2)
    lvd = bytearray(440 + (64 if sparable else 6))
    fill(lvd, 16, "I", 2)
    fill(lvd, 212, "I", SECTOR)
    entity(lvd, 216, b"*OSTA UDF Compliant")
    fill(lvd, 248, "IIH", SECTOR, FSD, 0)
    fill(lvd, 264, "II", len(lvd) - 440, 1)
    fill(lvd, 432, "II", 8 * SECTOR, LVID)
    if sparable:
        fill(lvd, 440, "BB", 2, 64)
        entity(lvd, 444, b"*UDF Sparable Partition")
        fill(lvd, 476, "HHHBBIII", 1, 0, 32, 2, 0, 56 + 251 * 8, 320, 448)
    else:
        fill(lvd, 440, "BBHH", 1, 6, 1, 0)
    for start in (MAIN, RESERVE):
        for i, (kind, data) in enumerate(((1, pvd), (5, pd), (6, lvd), (8, bytearray(512)))):
            put(image, start + i, tag(data, kind, start + i))

    # The previous open descriptor may precede a close written to a linked sequence.
    put(image, LVID, tag(make_lvid(len(free), 0, LVID + 16, 4), 9, LVID))
    put(image, LVID + 1, tag(bytearray(512), 8, LVID + 1))
    put(image, LVID + 16, tag(make_lvid(len(free)), 9, LVID + 16))
    put(image, LVID + 17, tag(bytearray(512), 8, LVID + 17))

    fsd = bytearray(512)
    fill(fsd, 400, "IIH", SECTOR, ROOT, 0)
    entity(fsd, 416, b"*OSTA UDF Compliant")
    root = bytearray(216 + 16)
    root[27] = 4
    fill(root, 34, "H", 1)
    fill(root, 56, "Q", SECTOR)
    fill(root, 212, "IIIH", 16, SECTOR, ROOT_DATA, 0)
    put(image, PART + FSD, tag(fsd, 256, FSD))
    put(image, PART + ROOT, tag(root, 266, ROOT))
    put(image, PART + ROOT_DATA, MARK)

    if sparable:
        sparing = bytearray(56 + 251 * 8)
        entity(sparing, 16, b"*UDF Sparing Table")
        fill(sparing, 48, "HHI", 251, 0, 5)
        fill(sparing, 56, "II", 32, 352)
        for i in range(1, 251):
            # Spare area inside the partition must be reserved from direct allocation.
            fill(sparing, 56 + i * 8, "II", 0xffffffff, PART + 4096 + 32 * i)
        for location in (320, 448):
            put(image, location, tag(sparing, 0, location))
        bitmap = make_bitmap(free, bitmap_start, None)
        put(image, PART + bitmap_start, bitmap[:SECTOR])
        put(image, 352, bitmap[SECTOR:])
        for block in (33, 34, 35):
            put(image, 352 + block - 32, MARK)
            put(image, PART + block, MARK)
    elif tables:
        put(image, PART, make_table(263, 0, (100, 3, 1), (220, 1, 3)))
        put(image, PART + 220, make_table(258, 220, (150, 2, 1)))
    else:
        put(image, PART, make_bitmap({100, 101, 102}, 0, 8))
        put(image, PART + 2, make_bitmap({150, 151}, 2, 0))

    for block in free | {103, 149}:
        put(image, PART + block, MARK)
    put(image, SECTORS + 1, MARK)
    return len(free) * SECTOR


class UdfReclaimTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.scratch = tempfile.TemporaryDirectory(prefix="test-udf-reclaim-")
        cls.addClassCleanup(cls.scratch.cleanup)
        source = Path(__file__).resolve().parents[1] / "udf_reclaim.c"
        library = Path(cls.scratch.name) / "udf_reclaim.so"
        command = shlex.split(os.environ.get("CC", "cc"))
        subprocess.run(command + ["-O2", "-std=c11", "-Wall", "-Wextra", "-Werror",
                                  "-shared", "-fPIC", str(source), "-o", str(library)], check=True)
        cls.reclaim = ctypes.CDLL(str(library)).udf_reclaim
        cls.reclaim.argtypes = [ctypes.c_int, ctypes.c_uint64, ctypes.POINTER(ctypes.c_uint64)]
        cls.reclaim.restype = ctypes.c_int

    def fixture(self, mode):
        image = tempfile.TemporaryFile(dir=self.scratch.name)
        self.addCleanup(image.close)
        fcntl.flock(image, fcntl.LOCK_EX)
        return image, make_volume(image, mode)

    def call(self, image):
        reclaimed = ctypes.c_uint64(0xffff)
        code = self.reclaim(image.fileno(), SECTORS * SECTOR, ctypes.byref(reclaimed))
        return code, reclaimed.value

    def rejected_without_writes(self, image):
        before = allocated_bytes(image)
        code, got = self.call(image)
        self.assertLess(code, 0)
        self.assertEqual(got, 0)
        self.assertEqual(get(image, PART + 100), MARK)
        self.assertEqual(allocated_bytes(image), before)

    def test_physical_bitmap_pair_preserves_live_and_oversized_tail(self):
        image, expected = self.fixture("physical")
        before = allocated_bytes(image)
        self.assertEqual(self.call(image), (0, expected))
        self.assertLess(allocated_bytes(image), before)
        self.assertEqual(os.fstat(image.fileno()).st_size, (SECTORS + 4) * SECTOR)
        for block in FREE_PHYSICAL:
            self.assertEqual(get(image, PART + block), ZERO)
        for block in (ROOT_DATA, 103, 149):
            self.assertEqual(get(image, PART + block), MARK)
        self.assertEqual(get(image, SECTORS + 1), MARK)
        self.assertEqual(self.call(image), (0, expected))

    def test_sparable_uses_replacement_and_reads_mapped_bitmap_tail(self):
        image, expected = self.fixture("sparable")
        self.assertEqual(self.call(image), (0, expected))
        for block in (33, 34):
            self.assertEqual(get(image, 352 + block - 32), ZERO)
            self.assertEqual(get(image, PART + block), MARK)
        self.assertEqual(get(image, 355), MARK)
        self.assertEqual(get(image, PART + 67), ZERO)

    def test_allocation_table_continuation(self):
        image, expected = self.fixture("tables")
        self.assertEqual(self.call(image), (0, expected))
        self.assertEqual(get(image, PART + 150, 2), ZERO * 2)
        self.assertEqual(get(image, PART + 149), MARK)

    def test_latest_integrity_open(self):
        image, _ = self.fixture("physical")
        put(image, LVID + 16, tag(make_lvid(len(FREE_PHYSICAL), 0), 9, LVID + 16))
        self.rejected_without_writes(image)

    def test_integrity_count_disagrees_with_bitmap(self):
        image, _ = self.fixture("physical")
        put(image, LVID + 16, tag(make_lvid(len(FREE_PHYSICAL) - 1), 9, LVID + 16))
        self.rejected_without_writes(image)

    def test_corrupt_full_bitmap_crc(self):
        image, _ = self.fixture("sparable")
        bitmap_sector = bytearray(get(image, PART + 31))
        bitmap_sector[24 + 100 // 8] ^= 1 << (100 % 8)
        put(image, PART + 31, bitmap_sector)
        self.rejected_without_writes(image)

    def test_free_bitmap_claims_root_with_same_free_count(self):
        image, _ = self.fixture("physical")
        put(image, PART, make_bitmap({ROOT, 101, 102}, 0, 8))
        self.rejected_without_writes(image)

    def test_free_bitmap_claims_root_data_with_same_free_count(self):
        image, _ = self.fixture("physical")
        put(image, PART, make_bitmap({ROOT_DATA, 101, 102}, 0, 8))
        self.rejected_without_writes(image)

    def test_duplicate_free_bits_across_tables(self):
        image, _ = self.fixture("physical")
        put(image, PART + 2, make_bitmap({100, 150}, 2, 0))
        self.rejected_without_writes(image)

    def test_corrupt_anchor_and_unknown_mapping(self):
        image, _ = self.fixture("physical")
        anchor = bytearray(get(image, SECTORS - 257))
        anchor[4] ^= 1
        put(image, SECTORS - 257, anchor)
        self.rejected_without_writes(image)

        image, _ = self.fixture("physical")
        for seq in (MAIN, RESERVE):
            lvd = bytearray(get(image, seq + 2)[:446])
            lvd[440] = 3
            put(image, seq + 2, tag(lvd, 6, seq + 2))
        self.rejected_without_writes(image)

    def test_conflicting_sparing_tables(self):
        image, _ = self.fixture("sparable")
        sparing = bytearray(get(image, 448, 2)[:56 + 251 * 8])
        fill(sparing, 52, "I", 6)
        put(image, 448, tag(sparing, 0, 448))
        self.rejected_without_writes(image)

    def test_cyclic_allocation_table(self):
        image, _ = self.fixture("tables")
        put(image, PART + 220, make_table(258, 220, (220, 1, 3)))
        self.rejected_without_writes(image)


if __name__ == "__main__":
    unittest.main(verbosity=2)
