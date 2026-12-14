#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Tests for tools/mkimage.py: the hybrid USB image's partition table and ESP,
and the stage 1 bytes some BIOSes write when booting USB."""

import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import mkimage  # noqa: E402

SECTOR = 512


def stage1(code: bytes = b"\xeb\x58\x90") -> bytes:
    return code.ljust(510, b"\0") + b"\x55\xaa"


def stage2() -> bytes:
    s2 = bytearray(mkimage.STAGE2_SECTORS * SECTOR)
    s2[4:8] = mkimage.STAGE2_MAGIC
    return bytes(s2)


def esp(sectors: int = 64, backup: int = 6) -> bytes:
    """A FAT32-like volume: boot sector signature, the backup boot sector's location."""
    vol = bytearray(sectors * SECTOR)
    for s in (0, backup):
        vol[s * SECTOR + 510:s * SECTOR + 512] = b"\x55\xaa"
    struct.pack_into("<H", vol, mkimage.FAT32_BACKUP_BOOT_OFF, backup)
    return bytes(vol)


def entries(image: bytes) -> list[tuple[int, int, int, int]]:
    """(boot flag, type, first LBA, sectors) of each used MBR partition entry."""
    out = []
    for i in range(4):
        e = image[446 + 16 * i:462 + 16 * i]
        if e[4]:
            out.append((e[0], e[4], *struct.unpack("<II", e[8:16])))
    return out


class HybridImage(unittest.TestCase):
    kernel = b"\x7fELF" + bytes(3000)

    def test_without_esp_one_active_partition(self):
        img = mkimage.build(stage1(), stage2(), self.kernel, "ktest", b"")
        self.assertEqual(entries(img), [(0x80, 0x7F, 1, len(img) // SECTOR - 1)])

    def test_esp_is_partition_two_at_a_mib_boundary(self):
        part = esp()
        img = mkimage.build(stage1(), stage2(), self.kernel, "ktest", b"", part)
        (flag1, kind1, lba1, n1), (flag2, kind2, lba2, n2) = entries(img)
        self.assertEqual((flag1, kind1, lba1), (0x80, 0x7F, 1))
        self.assertEqual((flag2, kind2, n2), (0, 0xEF, len(part) // SECTOR))
        self.assertEqual(lba2 % 2048, 0)
        self.assertGreaterEqual(lba2, lba1 + n1)  # after the BIOS payload, not over it
        self.assertEqual(len(img), (lba2 + n2) * SECTOR)
        placed = img[lba2 * SECTOR:]
        for s in (0, 6):  # the boot sector and its backup know where the partition starts
            self.assertEqual(struct.unpack_from("<I", placed, s * SECTOR + 0x1C)[0], lba2)
        self.assertEqual(placed[:0x1C], part[:0x1C])

    def test_refuses_an_esp_that_is_not_fat(self):
        with self.assertRaises(SystemExit):
            mkimage.build(stage1(), stage2(), self.kernel, "", b"", bytes(4 * SECTOR))

    def test_refuses_stage1_code_where_a_bios_may_write_a_bpb(self):
        with self.assertRaises(SystemExit):
            mkimage.build(stage1(b"\xeb\x58\x90\x31\xc0"), stage2(), self.kernel, "", b"")


if __name__ == "__main__":
    unittest.main()
