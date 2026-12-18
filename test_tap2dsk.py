# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 4RCH4N63L-1111
"""Run with: python3 -m unittest test_tap2dsk"""
import contextlib
import io
import os
import tempfile
import unittest

import tap2dsk as t


def block(flag, body):
    parity = flag
    for b in body:
        parity ^= b
    data = bytes([flag]) + body + bytes([parity])
    return len(data).to_bytes(2, "little") + data


def header(kind, name, length, p1=0, p2=0):
    return block(0, bytes([kind]) + name.encode().ljust(10) +
                 b"".join(v.to_bytes(2, "little") for v in (length, p1, p2)))


def pair(kind, name, data, p1=0, p2=0):
    return header(kind, name, len(data), p1, p2) + block(0xFF, data)


def line(number, text):
    text += b"\r"
    return number.to_bytes(2, "big") + len(text).to_bytes(2, "little") + text


def basic(name, program, variables=b""):
    return pair(0, name, program + variables, 10, len(program))


def read_back(disk, name):
    """Independent reader: raw sectors -> directory -> file content."""
    img = bytes(disk.image)
    raw = b"".join(img[256 + tr * 4864 + 256:256 + (tr + 1) * 4864] for tr in range(40))[4608:]
    entries = [raw[i:i + 32] for i in range(0, 2048, 32)]
    stem, _, ext = name.partition(".")
    mine = [e for e in entries if e[0] == 0 and e[1:12] == f"{stem:<8}{ext:<3}".encode()]
    mine.sort(key=lambda e: e[12])
    return b"".join(b"".join(raw[b * 1024:b * 1024 + 1024] for b in e[16:] if b)[:e[15] * 128]
                    for e in mine)


class TapTests(unittest.TestCase):
    def rejects(self, raw, text):
        with self.assertRaisesRegex(t.ConvertError, text):
            t.parse_tap(raw)

    def test_good(self):
        files, warnings = t.parse_tap(pair(3, "a", b"x" * 20, 32768) + pair(3, "b", b"y" * 17))
        self.assertEqual([f.name for f in files], ["a", "b"])
        self.assertEqual(warnings, [])

    def test_bad(self):
        good = pair(3, "a", b"hello")
        self.rejects(good + block(0xFF, b"data"), "block 3: headerless")
        self.rejects(good + block(0x55, b"data"), "custom flag #55")
        self.rejects(header(3, "a", 4) + block(0x12, b"data"), "custom flag #12")
        self.rejects(header(3, "a", 9) + block(0xFF, b"data"), "header says 9")
        self.rejects(header(3, "a", 9), "no data block")
        self.rejects(header(3, "a", 9) + good, "no data block")
        self.rejects(header(7, "a", 4) + block(0xFF, b"data"), "type 7")
        self.rejects(good[:-1] + bytes([good[-1] ^ 1]), "checksum")
        self.rejects(good[:-1], "truncated")
        self.rejects(good + b"\0", "stray")
        self.rejects(b"", "empty")

    def test_turboloader_code(self):
        # LD A,#7F / IN A,(#FE) / RRA / RET NC / XOR C / AND #20
        raw = pair(3, "turbo", bytes.fromhex("3E7FDBFE1FD0A9E62028F3"))
        self.rejects(raw, "turboloader")
        self.assertEqual(len(t.parse_tap(raw, True)[0]), 1)
        self.assertIn("ROM", t.parse_tap(pair(3, "x", b"\xCD\x56\x05"))[1][0])


class NameTests(unittest.TestCase):
    def test_names(self):
        raw = (basic("manic", line(1, b"\xE2")) + pair(3, "manic", b"1") + pair(3, "manic", b"2") +
               pair(3, "Jet Set W!", b"3") + pair(3, "\x10\x02", b"4") + pair(3, "a.bin", b"5") +
               pair(3, "manic", bytes(6912), 16384))
        files, _ = t.parse_tap(raw)
        t.assign_disk_names(files, {"MANIC"})
        self.assertEqual([f.disk_name for f in files],
                         ["MANIC.BAS", "MANIC.BIN", "MANIC1.BIN", "JETSETW", "NONAME",
                          "A.BIN", "MANIC.SCR"])


class LoaderTests(unittest.TestCase):
    def test_patch(self):
        program = (line(10, b'\xEF""\xAA:\xEF ""\xAF' + b'1\x0E\x00\x00"\xEF\x00') +
                   line(20, b'\xF5"\xEF":\xEF"long name"\xE4 a()') +
                   line(25, b'\xEFa$') +
                   line(30, b'\xEA\xEF""'))
        raw = (basic("load", program, b"VARS") + pair(3, "pic", b"1") + pair(3, "main", b"2") +
               pair(1, "long name", b"3"))
        files, _ = t.parse_tap(raw)
        t.assign_disk_names(files, ())
        messages = t.handle_loaders(files, True)
        expected = (line(10, b'\xEF"PIC"\xAA:\xEF "MAIN"\xAF' + b'1\x0E\x00\x00"\xEF\x00') +
                    line(20, b'\xF5"\xEF":\xEF"LONGNAME"\xE4 a()') +
                    line(25, b'\xEFa$') +
                    line(30, b'\xEA\xEF""'))
        self.assertEqual(files[0].data, expected + b"VARS")
        self.assertEqual(files[0].param2, len(expected))
        self.assertEqual(len(messages), 4)


class DiskTests(unittest.TestCase):
    def add(self, disk, raw):
        files, _ = t.parse_tap(raw)
        t.assign_disk_names(files, (f.name for f in disk.files))
        disk.check_space(files)
        for f in files:
            disk.add(f)

    def test_round_trip(self):
        disk = t.Disk()
        self.assertEqual(len(disk.image), 256 + 40 * 4864)
        sizes = [1, 896, 897, 16256, 16257, 40000]
        contents = [bytes((i * 7 + n) & 255 for i in range(n)) for n in sizes]
        for n, data in enumerate(contents):
            self.add(disk, pair(3, f"f{n}", data, 30000 + n, 32768))
        disk = t.Disk(disk.image)           # reparse
        for n, data in enumerate(contents):
            got = read_back(disk, f"F{n}")
            self.assertEqual(got[:11], b"PLUS3DOS\x1A\x01\x00")
            self.assertEqual(int.from_bytes(got[11:15], "little"), len(data) + 128)
            self.assertEqual(got[15:22], b"\x03" + b"".join(
                v.to_bytes(2, "little") for v in (len(data), 30000 + n, 32768)))
            self.assertEqual(got[127], sum(got[:127]) & 255)
            self.assertEqual(got[128:128 + len(data)], data)

    def test_space_exact(self):
        disk = t.Disk()
        self.assertEqual(len(disk.free_blocks), 173)
        for n in range(3):
            self.add(disk, pair(3, "big", bytes(57 * 1024 - 128)))
        self.add(disk, pair(3, "last", bytes(2 * 1024 - 128)))
        self.assertEqual(len(disk.free_blocks), 0)
        with self.assertRaisesRegex(t.ConvertError, "needs 1K, only 0K"):
            self.add(disk, pair(3, "no", b"1"))

    def test_directory_full(self):
        disk = t.Disk()
        for n in range(64):
            self.add(disk, pair(3, f"f{n}", b"1"))
        with self.assertRaisesRegex(t.ConvertError, "directory space"):
            self.add(disk, pair(3, "no", b"1"))

    def test_extended_dsk(self):
        blank = t.Disk().image
        ext = bytearray(blank)
        ext[0:34] = b"EXTENDED CPC DSK File\r\nDisk-Info\r\n"
        ext[50:52] = b"\0\0"
        ext[52:92] = bytes([19]) * 40
        for tr in range(40):
            for s in range(9):
                ext[256 + tr * 4864 + 24 + s * 8 + 7] = 2
        disk = t.Disk(ext)
        self.add(disk, pair(3, "a", b"hello"))
        self.assertEqual(read_back(t.Disk(disk.image), "A")[128:133], b"hello")

    def test_rejects_other_disks(self):
        for change in ((49, 2), (48, 80), (256 + 26, 0xC1), (0, 0), (512, 3)):
            image = t.Disk().image
            image[change[0]] = change[1]
            with self.assertRaises(t.ConvertError):
                t.Disk(image)
        with self.assertRaises(t.ConvertError):
            t.Disk(t.Disk().image[:5000])


class CliTests(unittest.TestCase):
    def run_cli(self, *args):
        with contextlib.redirect_stdout(io.StringIO()) as out, \
                contextlib.redirect_stderr(out):
            return t.main(list(args)), out.getvalue()

    def test_cli(self):
        with tempfile.TemporaryDirectory() as folder:
            path = lambda n: os.path.join(folder, n)
            for name, raw in (("a.tap", pair(3, "a", bytes(40000))),
                              ("big.tap", b"".join(pair(3, "b", bytes(48000)) for _ in range(3))),
                              ("c.tap", pair(3, "c", b"1")),
                              ("bad.tap", block(255, b"123"))):
                with open(path(name), "wb") as f:
                    f.write(raw)
            self.assertEqual(self.run_cli("--check", path("a.tap"))[0], 0)
            self.assertFalse(os.path.exists(path("a.dsk")))
            self.assertEqual(self.run_cli(path("a.tap"))[0], 0)
            self.assertEqual(self.run_cli(path("a.tap"))[0], 1)     # no overwrite
            self.assertEqual(self.run_cli(path("bad.tap"))[0], 1)
            self.assertFalse(os.path.exists(path("bad.dsk")))
            before = t.read_file(path("a.dsk"))
            code, text = self.run_cli(path("big.tap"), "--add", path("a.dsk"))
            self.assertEqual(code, 1)
            self.assertIn("not enough disk space", text)
            self.assertEqual(t.read_file(path("a.dsk")), before)
            # A tape that does not fit is skipped; later ones still go on.
            self.assertEqual(self.run_cli(path("big.tap"), path("c.tap"), "--add", path("a.dsk"))[0], 1)
            names = [f.name for f in t.Disk(t.read_file(path("a.dsk"))).files]
            self.assertEqual(names, ["A", "C"])
            self.assertEqual(self.run_cli("--list", path("a.dsk"))[0], 0)
            self.assertEqual(sorted(os.listdir(folder)),
                             ["a.dsk", "a.tap", "bad.tap", "big.tap", "c.tap"])


if __name__ == "__main__":
    unittest.main()
