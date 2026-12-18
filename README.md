# tap2dsk

Converts ZX Spectrum `.tap` tape files into `.dsk` disk images for the
Spectrum +3, from the Linux terminal.

Each tape is checked before anything is written. Headerless tapes and
turboloaders are rejected, and so is any tape that won't fit on the disk.

There are two versions that do the same job and take the same options:

- `tap2dsk.c`: the C version, which needs nothing else installed once built
- `tap2dsk.py`: the Python version, which needs Python 3.8 or later

**Status:** tested with generated tapes only. It has not yet been tried with a
real game tape, a +3 emulator or a real +3.

## Building the C version

You need a C compiler and `make`.

```
make
make install      # optional: copies it to ~/.local/bin
```

The Python version needs no building. Use `./tap2dsk.py` in place of
`./tap2dsk` in the examples below.

## Usage

```
./tap2dsk game.tap                     # create game.dsk
./tap2dsk --fix-loader game.tap        # also make its LOAD "" commands use the disk
./tap2dsk a.tap b.tap -o both.dsk      # put several tapes on one new disk
./tap2dsk more.tap --add both.dsk      # add to an existing disk
./tap2dsk --check game.tap             # check only, write nothing
./tap2dsk --list both.dsk              # show files and free space
```

| Option | What it does |
|---|---|
| `-o`, `--output DSK` | Create this disk. Without it, each tape gets its own disk, named after the tape |
| `-a`, `--add DSK` | Add to an existing disk |
| `-l`, `--list DSK` | List the files on a disk |
| `-c`, `--check` | Check headers and disk space only; write nothing |
| `-f`, `--force` | Overwrite an existing disk |
| `--fix-loader` | Rewrite `LOAD` commands in BASIC programs to use the disk file names |
| `--allow-custom-loader` | Accept files containing tape loader code, if every block has a header |
| `-h`, `--help` | Show help |

The exit code is 0 if everything worked, 1 if any tape or disk failed, and 2 if
the command was wrong.

## Loading a game on the +3

Choose +3 BASIC, list the disk, then load the BASIC program by name:

```
CAT
LOAD "MYGAME"
```

Type the name as `CAT` shows it, including any extension.

### Most games need `--fix-loader`

Tape loaders usually use `LOAD ""`, meaning "load the next file on the tape".
That doesn't work from disk. `--fix-loader` puts the right disk file name into
each of these commands. Without it, files are copied unchanged and you get a
warning listing the lines that need changing.

## What is checked

**Headers.** Every data block must follow a standard header. A tape is rejected,
with the block numbers listed, if it has:

- headerless blocks
- custom flag bytes
- data lengths that don't match the header
- bad checksums, or a truncated file
- code that looks like a turboloader's tape-reading routine

**Space.** A blank disk has 173K free and room for 64 directory entries. A large
file uses more than one entry. Each tape must fit completely or none of it is
added. The program then carries on with the next tape.

## File names

+3 names allow 8 characters plus a 3-character extension, so tape names are
shortened where needed: `My Game` becomes `MYGAME`. If a name is already taken,
the new file gets an extension (`.BAS`, `.BIN`, `.SCR` or `.DAT`), then a number.

## Limits

- Only standard +3 disks are supported: 180K, single sided, 40 tracks. Both
  normal and extended `.dsk` files can be added to.
- TAP files don't store timing, so turboloaders are recognised by the signs
  above. A heavily disguised one could get through.
- Some games load more data from tape using machine code, and may still ask for
  a tape. You get a warning when this is spotted, but not every case can be.
- `--fix-loader` can't fix a `LOAD` that uses a variable for the name. It warns
  you instead.
- `--fix-loader` can make the BASIC program slightly longer, which may upset
  programs with machine code stored inside their BASIC.

## Tests

```
python3 -m unittest test_tap2dsk
```

These cover the Python version only. The C version was checked by comparing it
with the Python version on randomly generated tapes and disks: the disk files
and exit codes matched every time.

## Licence

Copyright (C) 2026 4RCH4N63L-1111

This program is free software: you can redistribute it and/or modify it under
the terms of the GNU General Public License, version 3 or (at your option) any
later version. It comes with no warranty. See [LICENSE](LICENSE) for the full
text.
