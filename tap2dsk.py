#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 4RCH4N63L-1111
"""tap2dsk - convert ZX Spectrum .tap files to Spectrum +3 .dsk images.

Every TAP is validated before anything is written: each data block must be
preceded by a standard ROM header. Headerless blocks, custom flag bytes and
custom (turbo) tape loaders are rejected, as they cannot become +3DOS files.

Needs only Python 3.8+. Run with --help for usage.
"""
import argparse
import os
import re
import shutil
import sys
from collections import namedtuple

# Standard +3 format: single sided, 40 tracks, 9 x 512 byte sectors, 1 reserved
# track, 1K blocks, 64 directory entries (held in blocks 0 and 1).
TRACKS, SECTORS, SECTOR_SIZE, RESERVED = 40, 9, 512, 1
BLOCK, DIR_BLOCKS, DIR_ENTRIES = 1024, 2, 64
TOTAL_BLOCKS = (TRACKS - RESERVED) * SECTORS * SECTOR_SIZE // BLOCK  # 175
EXTENT_BLOCKS = 16      # block pointers (and so KB) per directory entry
EMPTY = 0xE5
DOS_HEADER = 128

BASIC, NUM_ARRAY, CHR_ARRAY, CODE = range(4)
TYPE_NAMES = ["BASIC", "Number array", "Character array", "Code"]

# The ROM's tape edge timing loop: IN A,(#FE) / RRA / [RET NC] / XOR C / AND #20.
# A copy of it inside a program means it carries its own (turbo) tape loader.
EDGE_LOOP = re.compile(rb"\xDB\xFE\x1F.{0,3}\xA9\xE6\x20", re.S)
# CALL or JP to the ROM's LD-BYTES routine.
ROM_LOAD = re.compile(rb"[\xCD\xC3]\x56\x05", re.S)


class ConvertError(Exception):
    pass


# --------------------------------------------------------------------- TAP ---

class TapFile:
    """One header + data pair from a tape."""

    def __init__(self, header, data):
        self.type = header[0]
        self.raw_name = header[1:11]
        self.param1 = int.from_bytes(header[13:15], "little")
        self.param2 = int.from_bytes(header[15:17], "little")
        self.data = data
        self.disk_name = None

    @property
    def name(self):
        return "".join(chr(c) if 32 <= c < 127 else "?" for c in self.raw_name).rstrip()

    @property
    def size_on_disk(self):
        return len(self.data) + DOS_HEADER

    @property
    def describe(self):
        if self.type == BASIC:
            line = f" LINE {self.param1}" if self.param1 < 32768 else ""
            return "BASIC" + line
        if self.type == CODE:
            return f"Code @ {self.param1}"
        return TYPE_NAMES[self.type]


def split_blocks(raw):
    blocks, pos = [], 0
    while pos < len(raw):
        number = len(blocks) + 1
        if pos + 2 > len(raw):
            raise ConvertError(f"not a valid TAP: stray byte after block {number - 1}")
        size = int.from_bytes(raw[pos:pos + 2], "little")
        pos += 2
        if size < 2:
            raise ConvertError(f"not a valid TAP: block {number} has bad length {size}")
        if pos + size > len(raw):
            raise ConvertError(f"not a valid TAP: block {number} is truncated "
                               f"(needs {size} bytes, {len(raw) - pos} left)")
        blocks.append(raw[pos:pos + size])
        pos += size
    if not blocks:
        raise ConvertError("the TAP file is empty")
    return blocks


def checksum_ok(block):
    parity = 0
    for byte in block:
        parity ^= byte
    return parity == 0


def parse_tap(raw, allow_custom_loader=False):
    """Return (files, warnings), or raise ConvertError listing every problem."""
    files, problems, warnings = [], [], []
    header = None       # the header still waiting for its data
    header_number = 0
    bad_header = False  # the previous block was a header we already reported

    for number, block in enumerate(split_blocks(raw), 1):
        flag, body = block[0], block[1:-1]
        valid = checksum_ok(block)

        if flag == 0x00 and len(body) == 17:
            if header:
                problems.append(f"block {header_number}: header has no data block after it")
            header, bad_header = None, True
            if not valid:
                problems.append(f"block {number}: header checksum is wrong (corrupt tape)")
            elif body[0] > CODE:
                problems.append(f"block {number}: non-standard header type {body[0]}")
            else:
                header, header_number, bad_header = body, number, False
            continue

        if header is None:
            if not bad_header:
                kind = "headerless block" if flag == 0xFF else \
                    f"headerless block with custom flag #{flag:02X} (custom/turbo loader)"
                problems.append(f"block {number}: {kind}, {len(body)} bytes")
            bad_header = False
            continue

        expected = int.from_bytes(header[11:13], "little")
        current, header = header, None
        if flag != 0xFF:
            problems.append(f"block {number}: data has custom flag #{flag:02X} "
                            "instead of #FF (custom/turbo loader)")
        elif len(body) != expected:
            problems.append(f"block {number}: {len(body)} bytes, but its header "
                            f"says {expected} (custom loader or corrupt tape)")
        elif not valid:
            problems.append(f"block {number}: data checksum is wrong (corrupt tape)")
        else:
            item = TapFile(current, body)
            files.append(item)
            if EDGE_LOOP.search(body):
                message = f'block {number}: "{item.name}" contains its own tape loader (turboloader)'
                (warnings if allow_custom_loader else problems).append(message)
            elif ROM_LOAD.search(body):
                warnings.append(f'"{item.name}" seems to call the ROM tape loader from machine '
                                "code; it may still ask for a tape when run")
    if header:
        problems.append(f"block {header_number}: header has no data block after it")
    if problems:
        raise ConvertError("not a standard tape with headers:\n" +
                           "\n".join("    " + p for p in problems))
    return files, warnings


# ------------------------------------------------------------- Disk names ---

def assign_disk_names(files, taken):
    """Give each file a unique 8.3 name, as close as possible to the tape name."""
    taken = set(taken)
    for item in files:
        name = item.name.upper()
        match = re.fullmatch(r"([A-Z0-9_$#@]{1,8})\.([A-Z0-9_$#@]{1,3})", name)
        if match:
            base, ext = match.groups()
        else:
            base, ext = re.sub(r"[^A-Z0-9_$#@]", "", name)[:8] or "NONAME", ""
        if item.type == CODE:
            type_ext = "SCR" if (item.param1, len(item.data)) == (16384, 6912) else "BIN"
        else:
            type_ext = "BAS" if item.type == BASIC else "DAT"

        def candidates():
            yield base, ext
            yield base, type_ext
            for n in range(1, 1000):
                suffix = str(n)
                yield base[:8 - len(suffix)] + suffix, ext or type_ext

        for stem, extension in candidates():
            full = f"{stem}.{extension}" if extension else stem
            if full not in taken:
                break
        else:
            raise ConvertError(f'cannot find a free disk name for "{item.name}"')
        item.disk_name = full
        taken.add(full)


# ----------------------------------------------------------- BASIC loaders ---

T_REM, T_LOAD, T_MERGE, T_VERIFY = 0xEA, 0xEF, 0xD5, 0xD6
T_CODE, T_SCREEN, T_DATA = 0xAF, 0xAA, 0xE4
QUOTE = 0x22


def patch_line(text, files, position):
    """Point tape-style LOADs in one BASIC line at the disk files.

    Returns (new text, changes, unresolved, new tape position)."""
    out, changes, unresolved = bytearray(), [], []
    i, in_string, wanted = 0, False, False
    while i < len(text):
        c = text[i]
        if c == 0x0E:                       # hidden 5-byte number
            out += text[i:i + 6]
            i += 6
            continue
        if wanted and not in_string and c != 0x20:
            wanted = False
            if c != QUOTE:
                unresolved.append("a LOAD that uses a variable or expression")
            else:
                end = text.find(b'"', i + 1)
                if end < 0:
                    end = len(text)
                old = text[i + 1:end]
                after = text[end + 1:].lstrip(b" ")[:1]
                types = {T_CODE: (CODE,), T_SCREEN: (CODE,),
                         T_DATA: (NUM_ARRAY, CHR_ARRAY)}.get(after[0] if after else 0, (BASIC,))
                shown = old.decode("latin-1")
                found = next((n for n in range(position, len(files))
                              if files[n].type in types
                              and (not old or files[n].raw_name == old.ljust(10))), None)
                if found is None:
                    unresolved.append(f'LOAD "{shown}" (no matching file later on this tape)')
                    out += text[i:end + 1]
                else:
                    position = found + 1
                    new = files[found].disk_name
                    if shown.upper() == new:
                        new = shown         # +3DOS ignores case, so this works already
                    else:
                        changes.append(f'LOAD "{shown}" -> LOAD "{new}"')
                    out += b'"' + new.encode("latin-1") + b'"'
                i = end + 1
                continue
        if c == QUOTE:
            in_string = not in_string
        elif not in_string:
            if c == T_REM:
                out += text[i:]
                break
            if c in (T_LOAD, T_MERGE, T_VERIFY):
                wanted = True
        out.append(c)
        i += 1
    return bytes(out), changes, unresolved, position


def patch_loader(index, files):
    """Patch the BASIC program files[index]. Returns (data, param2, changes, unresolved)."""
    item = files[index]
    program_length = min(item.param2, len(item.data))
    program, variables = item.data[:program_length], item.data[program_length:]
    out, changes, unresolved = bytearray(), [], []
    pos, position = 0, index + 1
    while pos + 4 <= len(program):
        length = int.from_bytes(program[pos + 2:pos + 4], "little")
        if program[pos] >= 0x40 or pos + 4 + length > len(program):
            break                           # not BASIC from here on; leave it alone
        line = int.from_bytes(program[pos:pos + 2], "big")
        text, done, failed, position = patch_line(
            program[pos + 4:pos + 4 + length], files, position)
        changes += [f"line {line}: {c}" for c in done]
        unresolved += [f"line {line}: {u}" for u in failed]
        out += program[pos:pos + 2] + len(text).to_bytes(2, "little") + text
        pos += 4 + length
    out += program[pos:]
    param2 = item.param2 + len(out) - len(program)
    return bytes(out) + variables, param2, changes, unresolved


def handle_loaders(files, fix):
    messages = []
    for index, item in enumerate(files):
        if item.type != BASIC:
            continue
        data, param2, changes, unresolved = patch_loader(index, files)
        if changes and fix:
            if len(data) > 0xFFFF:
                raise ConvertError(f'"{item.name}" is too big to patch')
            item.data, item.param2 = data, param2
            messages += [f"{item.disk_name}: patched {c}" for c in changes]
        elif changes:
            messages += [f"{item.disk_name}: needs {c}" for c in changes]
            messages.append("warning: those LOADs will fail from disk; "
                            "use --fix-loader to patch them")
        messages += [f"warning: {item.disk_name}: cannot resolve {u}" for u in unresolved]
    return messages


# --------------------------------------------------------------------- DSK ---

DirFile = namedtuple("DirFile", "name size blocks")


def blocks_for(size):
    return (size + BLOCK - 1) // BLOCK


def entries_for(size):
    return max(1, (blocks_for(size) + EXTENT_BLOCKS - 1) // EXTENT_BLOCKS)


class Disk:
    """A +3 disk held as the bytes of its DSK file, changed in place."""

    def __init__(self, image=None):
        self.image = bytearray(image) if image is not None else self._blank()
        self._map_sectors()
        self._check_format()
        self._read_directory()

    @staticmethod
    def _blank():
        track_size = 256 + SECTORS * SECTOR_SIZE
        info = bytearray(256)
        info[0:34] = b"MV - CPCEMU Disk-File\r\nDisk-Info\r\n"
        info[34:48] = b"tap2dsk".ljust(14)
        info[48], info[49] = TRACKS, 1
        info[50:52] = track_size.to_bytes(2, "little")
        image = info
        for track in range(TRACKS):
            head = bytearray(256)
            head[0:12] = b"Track-Info\r\n"
            head[16] = track
            head[20:24] = bytes([2, SECTORS, 0x52, EMPTY])
            for n in range(SECTORS):
                head[24 + n * 8:28 + n * 8] = bytes([track, 0, n + 1, 2])
            image += head + bytes([EMPTY]) * (SECTORS * SECTOR_SIZE)
        return image

    def _map_sectors(self):
        image = self.image
        extended = image[:8] == b"EXTENDED"
        if len(image) < 256 or not (extended or image[:8] == b"MV - CPC"):
            raise ConvertError("not a DSK disk image")
        tracks, sides = image[48], image[49]
        if sides != 1 or not TRACKS <= tracks <= 43:
            raise ConvertError(f"not a standard +3 disk ({tracks} tracks, {sides} side(s); "
                               f"expected {TRACKS} tracks, 1 side)")
        self.sectors = {}
        offset = 256
        for track in range(tracks):
            size = image[52 + track] * 256 if extended else int.from_bytes(image[50:52], "little")
            if track < TRACKS:
                head = image[offset:offset + 256]
                if size == 0 or len(head) < 256 or head[:10] != b"Track-Info":
                    raise ConvertError(f"damaged or unformatted disk image (track {track})")
                data = offset + 256
                for n in range(min(head[21], 29)):
                    info = head[24 + n * 8:32 + n * 8]
                    length = int.from_bytes(info[6:8], "little") if extended \
                        else 128 << min(head[20], 8)
                    if length == SECTOR_SIZE and info[3] == 2 and data + length <= len(image):
                        self.sectors[track, info[2]] = data
                    data += length
            offset += size
        for track in range(TRACKS):
            if any((track, s) not in self.sectors for s in range(1, SECTORS + 1)):
                raise ConvertError(f"not a standard +3 disk (track {track} does not have "
                                   "512-byte sectors numbered 1-9)")

    def _check_format(self):
        start = self.sectors[0, 1]
        spec = self.image[start:start + 10]
        # All bytes equal means "no disk specification": a standard +3 disk.
        if len(set(spec)) > 1 and spec[:8] != bytes([0, 0, TRACKS, SECTORS, 2, RESERVED, 3, DIR_BLOCKS]):
            raise ConvertError("the disk specification is not the standard +3 180K format")

    def _block_offsets(self, block):
        for part in range(2):
            logical = RESERVED * SECTORS + block * 2 + part
            yield self.sectors[logical // SECTORS, logical % SECTORS + 1]

    def read_block(self, block):
        return b"".join(self.image[o:o + SECTOR_SIZE] for o in self._block_offsets(block))

    def write_block(self, block, data):
        data = data.ljust(BLOCK, b"\0")
        for part, offset in enumerate(self._block_offsets(block)):
            self.image[offset:offset + SECTOR_SIZE] = data[part * SECTOR_SIZE:(part + 1) * SECTOR_SIZE]

    def _read_directory(self):
        self.directory = bytearray(b"".join(self.read_block(b) for b in range(DIR_BLOCKS)))
        self.free_entries, used, found = [], set(range(DIR_BLOCKS)), {}
        for slot in range(DIR_ENTRIES):
            entry = self.directory[slot * 32:slot * 32 + 32]
            if entry[0] == EMPTY:
                self.free_entries.append(slot)
            if entry[0] > 31:
                continue                    # free, or a label/timestamp entry
            text = bytes(b & 0x7F for b in entry[1:12]).decode("ascii")
            name = text[:8].rstrip() + ("." + text[8:].rstrip() if text[8:].strip() else "")
            blocks = [b for b in entry[16:32] if b]
            for block in blocks:
                if block >= TOTAL_BLOCKS or block in used:
                    raise ConvertError(f"the disk directory is damaged (file {name})")
                used.add(block)
            extent = (entry[12] & 31) + entry[14] * 32
            size = extent * EXTENT_BLOCKS * BLOCK + entry[15] * 128
            key = entry[0], name
            old = found.get(key, DirFile(name, 0, 0))
            found[key] = DirFile(name, max(old.size, size), old.blocks + len(blocks))
        self.files = list(found.values())
        self.free_blocks = [b for b in range(TOTAL_BLOCKS) if b not in used]

    def check_space(self, files):
        """Raise ConvertError unless every file fits, in blocks and directory entries."""
        blocks = sum(blocks_for(f.size_on_disk) for f in files)
        entries = sum(entries_for(f.size_on_disk) for f in files)
        if blocks > len(self.free_blocks):
            raise ConvertError(f"not enough disk space: needs {blocks}K, "
                               f"only {len(self.free_blocks)}K free")
        if entries > len(self.free_entries):
            raise ConvertError(f"not enough directory space: needs {entries} entries, "
                               f"only {len(self.free_entries)} free")
        return blocks, entries

    def add(self, item):
        content = dos_header(item) + item.data
        records = (len(content) + 127) // 128
        stem, _, ext = item.disk_name.partition(".")
        name = stem.ljust(8).encode("ascii") + ext.ljust(3).encode("ascii")
        for extent in range(entries_for(len(content))):
            start = extent * EXTENT_BLOCKS * BLOCK
            chunk = content[start:start + EXTENT_BLOCKS * BLOCK]
            pointers = bytearray(16)
            for n in range(blocks_for(len(chunk))):
                pointers[n] = block = self.free_blocks.pop(0)
                self.write_block(block, chunk[n * BLOCK:(n + 1) * BLOCK])
            slot = self.free_entries.pop(0)
            self.directory[slot * 32:slot * 32 + 32] = (
                b"\0" + name +
                bytes([extent & 31, 0, extent >> 5, min(128, records - extent * 128)]) + pointers)
        for block in range(DIR_BLOCKS):
            self.write_block(block, bytes(self.directory[block * BLOCK:(block + 1) * BLOCK]))
        self.files.append(DirFile(item.disk_name, records * 128, blocks_for(len(content))))


def dos_header(item):
    head = bytearray(DOS_HEADER)
    head[0:11] = b"PLUS3DOS\x1A\x01\x00"
    head[11:15] = item.size_on_disk.to_bytes(4, "little")
    head[15] = item.type
    head[16:18] = len(item.data).to_bytes(2, "little")
    head[18:20] = item.param1.to_bytes(2, "little")
    head[20:22] = item.param2.to_bytes(2, "little")
    head[127] = sum(head[:127]) & 0xFF
    return bytes(head)


# ------------------------------------------------------------ Command line ---

def read_file(path):
    with open(path, "rb") as handle:
        return handle.read()


def save(path, data):
    """Write via a temporary file, so a failure never leaves a broken disk."""
    path = os.path.realpath(path)
    temp = f"{path}.{os.getpid()}.tmp"
    try:
        with open(temp, "xb") as handle:
            handle.write(data)
        if os.path.exists(path):
            shutil.copymode(path, temp)
        os.replace(temp, path)
    finally:
        if os.path.exists(temp):
            os.remove(temp)


def convert(tap_path, disk, args):
    """Validate one TAP and add it to disk. Nothing is added if anything is wrong."""
    print(f"{tap_path}:")
    files, warnings = parse_tap(read_file(tap_path), args.allow_custom_loader)
    print(f"  headers OK: {len(files)} file(s), no headerless or turbo blocks found")
    assign_disk_names(files, (f.name for f in disk.files))
    messages = handle_loaders(files, args.fix_loader)
    for item in files:
        print(f'  "{item.name}"'.ljust(15) + f"-> {item.disk_name:<12} "
              f"{len(item.data):>6} bytes  {item.describe}")
    for message in messages + ["warning: " + w for w in warnings]:
        print("  " + message)
    free = len(disk.free_blocks)
    blocks, entries = disk.check_space(files)
    print(f"  space OK: needs {blocks}K of {free}K free, "
          f"{entries} of {len(disk.free_entries)} directory entries")
    for item in files:
        disk.add(item)


def list_disk(path):
    disk = Disk(read_file(path))
    for item in sorted(disk.files):
        print(f"{item.name:<12} {item.blocks:>4}K")
    print(f"{len(disk.files)} file(s), {len(disk.free_blocks)}K free")


def parse_args(argv):
    parser = argparse.ArgumentParser(
        prog="tap2dsk", formatter_class=argparse.RawDescriptionHelpFormatter,
        description="Convert ZX Spectrum .tap files to Spectrum +3 .dsk disk images.",
        epilog="""examples:
  tap2dsk.py game.tap                     create game.dsk
  tap2dsk.py --fix-loader game.tap        ...and make its LOAD "" commands use the disk
  tap2dsk.py a.tap b.tap -o both.dsk      put several tapes on one new disk
  tap2dsk.py more.tap --add both.dsk      add to an existing disk
  tap2dsk.py --check game.tap             validate only, write nothing
  tap2dsk.py --list both.dsk              show what is on a disk""")
    parser.add_argument("tap", nargs="*", help="TAP file(s) to convert")
    target = parser.add_mutually_exclusive_group()
    target.add_argument("-o", "--output", metavar="DSK",
                        help="new disk to create (default: one per TAP, named after it)")
    target.add_argument("-a", "--add", metavar="DSK", help="add to this existing disk")
    target.add_argument("-l", "--list", metavar="DSK", help="list the files on a disk")
    parser.add_argument("-c", "--check", action="store_true",
                        help="check headers and disk space only; write nothing")
    parser.add_argument("-f", "--force", action="store_true", help="overwrite an existing DSK")
    parser.add_argument("--fix-loader", action="store_true",
                        help="rewrite LOAD commands in BASIC programs to use the disk file names")
    parser.add_argument("--allow-custom-loader", action="store_true",
                        help="accept files containing tape loader code if all blocks have headers")
    args = parser.parse_args(argv)
    if bool(args.list) == bool(args.tap):
        parser.error("give either TAP file(s) to convert or --list DSK")
    return args


def main(argv=None):
    args = parse_args(argv)
    failed = 0

    def report(path, error):
        print(f"tap2dsk: {path}: {error}", file=sys.stderr)

    if args.list:
        try:
            list_disk(args.list)
        except (ConvertError, OSError) as error:
            report(args.list, error)
            return 1
        return 0

    shared = args.add or args.output
    if shared:
        jobs = [(shared, args.tap)]
    else:
        jobs = [(os.path.splitext(tap)[0] + ".dsk", [tap]) for tap in args.tap]

    written = set()
    for target, taps in jobs:
        try:
            if not args.add and not args.check:
                if target in written or (os.path.exists(target) and not args.force):
                    raise ConvertError("already exists (use --add to add to it, "
                                       "or --force to overwrite it)")
                if any(os.path.realpath(t) == os.path.realpath(target) for t in taps):
                    raise ConvertError("output would overwrite the input")
            disk = Disk(read_file(target)) if args.add else Disk()
        except (ConvertError, OSError) as error:
            report(target, error)
            failed += len(taps)
            continue
        converted = 0
        for tap in taps:
            sys.stdout.flush()
            try:
                convert(tap, disk, args)
                converted += 1
            except (ConvertError, OSError) as error:
                sys.stdout.flush()
                report(tap, error)
                failed += 1
        if not converted:
            continue
        if args.check:
            print("check only: nothing written")
            continue
        try:
            save(target, disk.image)
        except OSError as error:
            report(target, error)
            failed += converted
            continue
        written.add(target)
        print(f"wrote {target}: {len(disk.files)} file(s), {len(disk.free_blocks)}K free")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
