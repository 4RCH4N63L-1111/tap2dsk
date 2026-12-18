/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 4RCH4N63L-1111
 *
 * tap2dsk - convert ZX Spectrum .tap files to Spectrum +3 .dsk images.
 *
 * Every TAP is validated before anything is written: each data block must be
 * preceded by a standard ROM header. Headerless blocks, custom flag bytes and
 * custom (turbo) tape loaders are rejected, as they cannot become +3DOS files.
 *
 * Build:  cc -O2 -Wall -Wextra -o tap2dsk tap2dsk.c     (or just: make)
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Standard +3 format: single sided, 40 tracks, 9 x 512 byte sectors, 1 reserved
 * track, 1K blocks, 64 directory entries (held in blocks 0 and 1). */
enum {
    TRACKS = 40, SECTORS = 9, SECTOR_SIZE = 512, RESERVED = 1,
    BLOCK = 1024, DIR_BLOCKS = 2, DIR_ENTRIES = 64, ENTRY_SIZE = 32,
    TOTAL_BLOCKS = (TRACKS - RESERVED) * SECTORS * SECTOR_SIZE / BLOCK, /* 175 */
    EXTENT_BLOCKS = 16,         /* block pointers (and so KB) per directory entry */
    EMPTY = 0xE5,
    DOS_HEADER = 128,
    INFO_SIZE = 256,            /* DSK disk and track information blocks */
    TRACK_SIZE = INFO_SIZE + SECTORS * SECTOR_SIZE,
    NAME_SIZE = 13              /* "FILENAME.EXT" and its terminator */
};

enum { BASIC, NUM_ARRAY, CHR_ARRAY, CODE };

/* ------------------------------------------------------- Growable buffer --- */

typedef struct {
    uint8_t *data;              /* always has a zero byte after the contents */
    size_t len, cap;
} Buf;

static void *xrealloc(void *old, size_t size)
{
    void *p = realloc(old, size ? size : 1);
    if (!p) {
        fputs("tap2dsk: out of memory\n", stderr);
        exit(1);
    }
    return p;
}

static void buf_add(Buf *b, const void *data, size_t len)
{
    if (b->len + len + 1 > b->cap) {
        b->cap = (b->len + len + 1) * 2;
        b->data = xrealloc(b->data, b->cap);
    }
    if (len)
        memcpy(b->data + b->len, data, len);
    b->len += len;
    b->data[b->len] = 0;
}

static void buf_byte(Buf *b, uint8_t c) { buf_add(b, &c, 1); }

__attribute__((format(printf, 2, 3)))
static void buf_printf(Buf *b, const char *format, ...)
{
    char *text;
    va_list args;
    va_start(args, format);
    int len = vasprintf(&text, format, args);
    va_end(args);
    if (len < 0) {
        fputs("tap2dsk: out of memory\n", stderr);
        exit(1);
    }
    buf_add(b, text, (size_t)len);
    free(text);
}

static void buf_free(Buf *b)
{
    free(b->data);
    *b = (Buf){0};
}

static const char *buf_text(const Buf *b) { return b->data ? (char *)b->data : ""; }

static unsigned get16(const uint8_t *p) { return p[0] | p[1] << 8; }

static void put16(uint8_t *p, unsigned v)
{
    p[0] = v & 0xFF;
    p[1] = v >> 8 & 0xFF;
}

/* Functions that can fail return false and leave a message in `error`. */
static Buf error;

__attribute__((format(printf, 1, 2)))
static bool fail(const char *format, ...)
{
    char *text;
    va_list args;
    va_start(args, format);
    int len = vasprintf(&text, format, args);
    va_end(args);
    error.len = 0;
    if (len < 0)
        buf_printf(&error, "out of memory");
    else
        buf_add(&error, text, (size_t)len);
    if (len >= 0)
        free(text);
    return false;
}

/* ------------------------------------------------------------------- TAP --- */

typedef struct {                /* one header + data pair from a tape */
    int type;
    uint8_t raw_name[10];
    char name[11];              /* printable, without trailing spaces */
    char disk_name[NAME_SIZE];
    unsigned param1, param2;
    const uint8_t *data;        /* inside the TAP, or `patched` */
    size_t len;
    uint8_t *patched;
} TapFile;

typedef struct {
    Buf raw;
    TapFile *files;
    size_t count;
    Buf warnings;
} Tape;

static void tape_free(Tape *t)
{
    for (size_t i = 0; i < t->count; i++)
        free(t->files[i].patched);
    free(t->files);
    buf_free(&t->raw);
    buf_free(&t->warnings);
}

static char printable(uint8_t c) { return c >= 32 && c < 127 ? (char)c : '?'; }

/* The ROM's edge timing loop: IN A,(#FE) / RRA / [RET NC] / XOR C / AND #20.
 * A copy of it inside a program means it carries its own (turbo) tape loader. */
static bool has_edge_loop(const uint8_t *p, size_t len)
{
    for (size_t i = 0; i + 6 <= len; i++)
        if (!memcmp(p + i, "\xDB\xFE\x1F", 3))
            for (size_t j = i + 3; j <= i + 6 && j + 3 <= len; j++)
                if (!memcmp(p + j, "\xA9\xE6\x20", 3))
                    return true;
    return false;
}

/* CALL or JP to the ROM's LD-BYTES routine. */
static bool calls_rom_loader(const uint8_t *p, size_t len)
{
    for (size_t i = 0; i + 3 <= len; i++)
        if ((p[i] == 0xCD || p[i] == 0xC3) && p[i + 1] == 0x56 && p[i + 2] == 0x05)
            return true;
    return false;
}

static void add_tap_file(Tape *t, const uint8_t *header, const uint8_t *data, size_t len)
{
    t->files = xrealloc(t->files, (t->count + 1) * sizeof *t->files);
    TapFile *f = &t->files[t->count++];
    memset(f, 0, sizeof *f);
    f->type = header[0];
    memcpy(f->raw_name, header + 1, 10);
    for (int i = 0; i < 10; i++)
        f->name[i] = printable(f->raw_name[i]);
    for (int i = 9; i >= 0 && f->name[i] == ' '; i--)
        f->name[i] = 0;
    f->param1 = get16(header + 13);
    f->param2 = get16(header + 15);
    f->data = data;
    f->len = len;
}

/* Split t->raw into files. On failure, `error` lists every problem found. */
static bool parse_tap(Tape *t, bool allow_custom_loader)
{
    const uint8_t *raw = t->raw.data, *header = NULL;
    Buf problems = {0};
    size_t pos = 0;
    int number = 0, header_number = 0;
    bool bad_header = false;    /* previous block was a header already reported */

    /* Check the overall structure first: nothing else makes sense without it. */
    if (!t->raw.len)
        return fail("the TAP file is empty");
    while (pos < t->raw.len) {
        number++;
        if (pos + 2 > t->raw.len)
            return fail("not a valid TAP: stray byte after block %d", number - 1);
        size_t size = get16(raw + pos);
        pos += 2;
        if (size < 2)
            return fail("not a valid TAP: block %d has bad length %zu", number, size);
        if (size > t->raw.len - pos)
            return fail("not a valid TAP: block %d is truncated (needs %zu bytes, %zu left)",
                        number, size, t->raw.len - pos);
        pos += size;
    }

    number = 0;
    for (pos = 0; pos < t->raw.len;) {
        size_t size = get16(raw + pos), len = size - 2;
        const uint8_t *block = raw + pos + 2, *body = block + 1;
        uint8_t flag = block[0], parity = 0;
        pos += 2 + size;
        number++;
        for (size_t i = 0; i < size; i++)
            parity ^= block[i];

        if (flag == 0x00 && len == 17) {
            if (header)
                buf_printf(&problems, "\n    block %d: header has no data block after it",
                           header_number);
            header = NULL;
            bad_header = true;
            if (parity) {
                buf_printf(&problems, "\n    block %d: header checksum is wrong (corrupt tape)",
                           number);
            } else if (body[0] > CODE) {
                buf_printf(&problems, "\n    block %d: non-standard header type %d",
                           number, body[0]);
            } else {
                header = body;
                header_number = number;
                bad_header = false;
            }
            continue;
        }

        if (!header) {
            if (!bad_header) {
                buf_printf(&problems, "\n    block %d: headerless block", number);
                if (flag != 0xFF)
                    buf_printf(&problems, " with custom flag #%02X (custom/turbo loader)", flag);
                buf_printf(&problems, ", %zu bytes", len);
            }
            bad_header = false;
            continue;
        }

        unsigned expected = get16(header + 11);
        if (flag != 0xFF) {
            buf_printf(&problems, "\n    block %d: data has custom flag #%02X instead of #FF "
                       "(custom/turbo loader)", number, flag);
        } else if (len != expected) {
            buf_printf(&problems, "\n    block %d: %zu bytes, but its header says %u "
                       "(custom loader or corrupt tape)", number, len, expected);
        } else if (parity) {
            buf_printf(&problems, "\n    block %d: data checksum is wrong (corrupt tape)", number);
        } else {
            add_tap_file(t, header, body, len);
            const char *name = t->files[t->count - 1].name;
            if (has_edge_loop(body, len))
                buf_printf(allow_custom_loader ? &t->warnings : &problems,
                           "%sblock %d: \"%s\" contains its own tape loader (turboloader)%s",
                           allow_custom_loader ? "  warning: " : "\n    ", number, name,
                           allow_custom_loader ? "\n" : "");
            else if (calls_rom_loader(body, len))
                buf_printf(&t->warnings, "  warning: \"%s\" seems to call the ROM tape loader from "
                           "machine code; it may still ask for a tape when run\n", name);
        }
        header = NULL;
    }
    if (header)
        buf_printf(&problems, "\n    block %d: header has no data block after it", header_number);

    bool ok = !problems.len;
    if (!ok)
        fail("not a standard tape with headers:%s", buf_text(&problems));
    buf_free(&problems);
    return ok;
}

/* ------------------------------------------------------------------- DSK --- */

typedef struct {
    int user;
    char name[NAME_SIZE];
    int blocks;
} DirFile;

typedef struct {                /* a DSK file in memory, changed in place */
    Buf image;
    size_t sector[TRACKS][SECTORS + 1];     /* image offset of sectors 1-9 */
    uint8_t directory[DIR_BLOCKS * BLOCK];
    bool used[TOTAL_BLOCKS];
    int free_blocks, free_entries;
    DirFile files[DIR_ENTRIES];
    int file_count;
} Disk;

static void blank_image(Buf *image)
{
    uint8_t info[INFO_SIZE] = {0}, sectors[SECTORS * SECTOR_SIZE];
    memcpy(info, "MV - CPCEMU Disk-File\r\nDisk-Info\r\n", 34);
    memcpy(info + 34, "tap2dsk       ", 14);
    info[48] = TRACKS;
    info[49] = 1;
    put16(info + 50, TRACK_SIZE);
    buf_add(image, info, sizeof info);

    memset(sectors, EMPTY, sizeof sectors);
    for (int track = 0; track < TRACKS; track++) {
        memset(info, 0, sizeof info);
        memcpy(info, "Track-Info\r\n", 12);
        info[16] = (uint8_t)track;
        info[20] = 2;           /* 512 byte sectors */
        info[21] = SECTORS;
        info[22] = 0x52;        /* format gap */
        info[23] = EMPTY;
        for (int n = 0; n < SECTORS; n++) {
            info[24 + n * 8] = (uint8_t)track;
            info[26 + n * 8] = (uint8_t)(n + 1);
            info[27 + n * 8] = 2;
        }
        buf_add(image, info, sizeof info);
        buf_add(image, sectors, sizeof sectors);
    }
}

static bool map_sectors(Disk *d)
{
    const uint8_t *image = d->image.data;
    size_t total = d->image.len, offset = INFO_SIZE;
    bool extended = total >= INFO_SIZE && !memcmp(image, "EXTENDED", 8);
    if (total < INFO_SIZE || !(extended || !memcmp(image, "MV - CPC", 8)))
        return fail("not a DSK disk image");
    if (image[49] != 1 || image[48] < TRACKS || image[48] > 43)
        return fail("not a standard +3 disk (%d tracks, %d side(s); expected %d tracks, 1 side)",
                    image[48], image[49], TRACKS);

    for (int track = 0; track < TRACKS; track++) {
        size_t size = extended ? image[52 + track] * 256u : get16(image + 50);
        const uint8_t *head = image + offset;
        if (!size || offset + INFO_SIZE > total || memcmp(head, "Track-Info", 10))
            return fail("damaged or unformatted disk image (track %d)", track);
        size_t data = offset + INFO_SIZE;
        for (int n = 0; n < head[21] && n < 29; n++) {
            const uint8_t *info = head + 24 + n * 8;
            size_t len = extended ? get16(info + 6) : 128u << (head[20] < 8 ? head[20] : 8);
            if (len == SECTOR_SIZE && info[3] == 2 && data + len <= total
                && info[2] >= 1 && info[2] <= SECTORS)
                d->sector[track][info[2]] = data;
            data += len;
        }
        for (int s = 1; s <= SECTORS; s++)
            if (!d->sector[track][s])
                return fail("not a standard +3 disk (track %d does not have 512-byte sectors "
                            "numbered 1-9)", track);
        offset += size;
    }
    return true;
}

static bool check_format(const Disk *d)
{
    static const uint8_t standard[8] = {0, 0, TRACKS, SECTORS, 2, RESERVED, 3, DIR_BLOCKS};
    const uint8_t *spec = d->image.data + d->sector[0][1];
    /* All bytes equal means "no disk specification": a standard +3 disk. */
    if (memcmp(spec, spec + 1, 9) && memcmp(spec, standard, 8))
        return fail("the disk specification is not the standard +3 180K format");
    return true;
}

static uint8_t *block_half(Disk *d, int block, int half)
{
    int logical = RESERVED * SECTORS + block * 2 + half;
    return d->image.data + d->sector[logical / SECTORS][logical % SECTORS + 1];
}

static void write_block(Disk *d, int block, const uint8_t *data, size_t len)
{
    uint8_t padded[BLOCK] = {0};
    memcpy(padded, data, len);
    for (int half = 0; half < 2; half++)
        memcpy(block_half(d, block, half), padded + half * SECTOR_SIZE, SECTOR_SIZE);
}

static void entry_name(const uint8_t *entry, char *name)
{
    int n = 0;
    for (int i = 1; i <= 11; i++) {
        char c = printable(entry[i] & 0x7F);
        if (i == 9)
            name[n++] = '.';
        if (c != ' ')
            name[n++] = c;
    }
    if (name[n - 1] == '.')
        n--;
    name[n] = 0;
}

static bool read_directory(Disk *d)
{
    for (int b = 0; b < DIR_BLOCKS * 2; b++)
        memcpy(d->directory + b * SECTOR_SIZE, block_half(d, b / 2, b % 2), SECTOR_SIZE);
    d->free_blocks = TOTAL_BLOCKS - DIR_BLOCKS;
    for (int b = 0; b < DIR_BLOCKS; b++)
        d->used[b] = true;

    for (int slot = 0; slot < DIR_ENTRIES; slot++) {
        const uint8_t *entry = d->directory + slot * ENTRY_SIZE;
        if (entry[0] == EMPTY)
            d->free_entries++;
        if (entry[0] > 31)
            continue;           /* free, or a label/timestamp entry */
        char name[NAME_SIZE];
        entry_name(entry, name);
        int n = 0;
        while (n < d->file_count &&
               (d->files[n].user != entry[0] || strcmp(d->files[n].name, name)))
            n++;
        DirFile *file = &d->files[n];
        if (n == d->file_count) {
            d->file_count++;
            file->user = entry[0];
            strcpy(file->name, name);
        }
        for (int i = 16; i < 32; i++) {
            int block = entry[i];
            if (!block)
                continue;
            if (block >= TOTAL_BLOCKS || d->used[block])
                return fail("the disk directory is damaged (file %s)", name);
            d->used[block] = true;
            d->free_blocks--;
            file->blocks++;
        }
    }
    return true;
}

/* Takes d->image as it is, or makes a blank disk if it is empty. */
static bool disk_open(Disk *d, bool create)
{
    if (create)
        blank_image(&d->image);
    return map_sectors(d) && check_format(d) && read_directory(d);
}

static int blocks_for(size_t size) { return (int)((size + BLOCK - 1) / BLOCK); }

static int entries_for(size_t size)
{
    return (blocks_for(size) + EXTENT_BLOCKS - 1) / EXTENT_BLOCKS;
}

/* Every file must fit, both in blocks and in directory entries. */
static bool check_space(const Disk *d, const Tape *t, int *blocks, int *entries)
{
    *blocks = *entries = 0;
    for (size_t i = 0; i < t->count; i++) {
        *blocks += blocks_for(t->files[i].len + DOS_HEADER);
        *entries += entries_for(t->files[i].len + DOS_HEADER);
    }
    if (*blocks > d->free_blocks)
        return fail("not enough disk space: needs %dK, only %dK free", *blocks, d->free_blocks);
    if (*entries > d->free_entries)
        return fail("not enough directory space: needs %d entries, only %d free",
                    *entries, d->free_entries);
    return true;
}

static void dos_header(const TapFile *f, uint8_t *head)
{
    size_t total = f->len + DOS_HEADER;
    memset(head, 0, DOS_HEADER);
    memcpy(head, "PLUS3DOS\x1A\x01", 10);          /* issue 1, version 0 */
    put16(head + 11, total & 0xFFFF);
    put16(head + 13, (unsigned)(total >> 16));
    head[15] = (uint8_t)f->type;
    put16(head + 16, (unsigned)f->len);
    put16(head + 18, f->param1);
    put16(head + 20, f->param2);
    for (int i = 0; i < 127; i++)
        head[127] += head[i];
}

/* The caller has already used check_space(), so free space cannot run out. */
static void disk_add(Disk *d, const TapFile *f)
{
    uint8_t head[DOS_HEADER];
    Buf content = {0};
    dos_header(f, head);
    buf_add(&content, head, sizeof head);
    buf_add(&content, f->data, f->len);

    DirFile *file = &d->files[d->file_count++];
    file->user = 0;
    strcpy(file->name, f->disk_name);
    file->blocks = blocks_for(content.len);

    int block = 0, slot = 0;
    size_t pos = 0, records = (content.len + 127) / 128;
    for (int extent = 0; pos < content.len; extent++) {
        while (d->directory[slot * ENTRY_SIZE] != EMPTY)
            slot++;
        uint8_t *entry = d->directory + slot * ENTRY_SIZE;
        size_t left = records - (size_t)extent * 128;
        memset(entry, 0, ENTRY_SIZE);
        memset(entry + 1, ' ', 11);
        const char *dot = strchr(f->disk_name, '.');
        size_t stem = dot ? (size_t)(dot - f->disk_name) : strlen(f->disk_name);
        memcpy(entry + 1, f->disk_name, stem);
        if (dot)
            memcpy(entry + 9, dot + 1, strlen(dot + 1));
        entry[12] = (uint8_t)extent;                /* a file is at most 5 extents */
        entry[15] = (uint8_t)(left < 128 ? left : 128);
        d->free_entries--;
        for (int n = 0; n < EXTENT_BLOCKS && pos < content.len; n++) {
            while (d->used[block])
                block++;
            size_t len = content.len - pos < BLOCK ? content.len - pos : BLOCK;
            write_block(d, block, content.data + pos, len);
            entry[16 + n] = (uint8_t)block;
            d->used[block] = true;
            d->free_blocks--;
            pos += len;
        }
    }
    for (int b = 0; b < DIR_BLOCKS; b++)
        write_block(d, b, d->directory + b * BLOCK, BLOCK);
    buf_free(&content);
}

/* ------------------------------------------------------------ Disk names --- */

static bool name_char(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (c && strchr("_$#@", c));
}

static bool name_taken(const char *name, const Disk *d, const Tape *t, size_t count)
{
    for (int i = 0; i < d->file_count; i++)
        if (!strcmp(d->files[i].name, name))
            return true;
    for (size_t i = 0; i < count; i++)
        if (!strcmp(t->files[i].disk_name, name))
            return true;
    return false;
}

/* Give each file a unique 8.3 name, as close as possible to the tape name. */
static bool assign_disk_names(Tape *t, const Disk *d)
{
    for (size_t i = 0; i < t->count; i++) {
        TapFile *f = &t->files[i];
        char name[11], base[9] = "", ext[4] = "";
        for (int n = 0; n < 11; n++)
            name[n] = (char)toupper((unsigned char)f->name[n]);

        size_t stem = 0, tail = 0;
        while (name_char(name[stem]))
            stem++;
        if (name[stem] == '.')
            while (name_char(name[stem + 1 + tail]))
                tail++;
        if (stem >= 1 && stem <= 8 && tail >= 1 && tail <= 3 && !name[stem + 1 + tail]) {
            memcpy(base, name, stem);
            memcpy(ext, name + stem + 1, tail);
        } else {
            size_t n = 0;
            for (const char *p = name; *p && n < 8; p++)
                if (name_char(*p))
                    base[n++] = *p;
            if (!n)
                strcpy(base, "NONAME");
        }

        const char *type_ext = f->type == BASIC ? "BAS" : f->type != CODE ? "DAT"
            : f->param1 == 16384 && f->len == 6912 ? "SCR" : "BIN";
        const char *numbered_ext = ext[0] ? ext : type_ext;

        snprintf(f->disk_name, NAME_SIZE, "%s%s%s", base, ext[0] ? "." : "", ext);
        if (name_taken(f->disk_name, d, t, i))
            snprintf(f->disk_name, NAME_SIZE, "%s.%s", base, type_ext);
        for (int n = 1; name_taken(f->disk_name, d, t, i); n++) {
            int digits = n < 10 ? 1 : n < 100 ? 2 : 3;
            if (n > 999 || snprintf(f->disk_name, NAME_SIZE, "%.*s%d.%s", 8 - digits, base,
                                    n, numbered_ext) >= NAME_SIZE)
                return fail("cannot find a free disk name for \"%s\"", f->name);
        }
    }
    return true;
}

/* --------------------------------------------------------- BASIC loaders --- */

enum {
    T_REM = 0xEA, T_LOAD = 0xEF, T_MERGE = 0xD5, T_VERIFY = 0xD6,
    T_CODE = 0xAF, T_SCREEN = 0xAA, T_DATA = 0xE4, NUMBER = 0x0E
};

typedef struct {
    const Tape *tape;
    size_t position;            /* next file the tape would reach */
    const char *program;        /* disk name of the program being patched */
    bool fix;
    int changes;
    Buf changed, unresolved;    /* messages */
} Patcher;

/* Finds the file a LOAD would reach on tape, or returns tape->count. */
static size_t find_on_tape(const Patcher *p, const uint8_t *name, size_t len, uint8_t keyword)
{
    uint8_t padded[10];
    memset(padded, ' ', sizeof padded);
    memcpy(padded, name, len < 10 ? len : 10);
    size_t n = p->position;
    for (; n < p->tape->count && len <= 10; n++) {
        const TapFile *f = &p->tape->files[n];
        bool type_ok = keyword == T_CODE || keyword == T_SCREEN ? f->type == CODE
            : keyword == T_DATA ? f->type == NUM_ARRAY || f->type == CHR_ARRAY
            : f->type == BASIC;
        if (type_ok && (!len || !memcmp(f->raw_name, padded, 10)))
            return n;
    }
    return p->tape->count;
}

/* Copies one BASIC line to `out`, pointing tape-style LOADs at the disk files. */
static void patch_line(Patcher *p, int line, const uint8_t *text, size_t len, Buf *out)
{
    bool in_string = false, wanted = false;
    for (size_t i = 0; i < len;) {
        uint8_t c = text[i];
        if (c == NUMBER) {                          /* hidden 5-byte number */
            size_t n = len - i < 6 ? len - i : 6;
            buf_add(out, text + i, n);
            i += n;
            continue;
        }
        if (wanted && !in_string && c != ' ') {
            wanted = false;
            if (c != '"') {
                buf_printf(&p->unresolved, "  warning: %s: cannot resolve line %d: "
                           "a LOAD that uses a variable or expression\n", p->program, line);
            } else {
                const uint8_t *old = text + i + 1;
                size_t old_len = 0;
                while (i + 1 + old_len < len && old[old_len] != '"')
                    old_len++;
                size_t end = i + 1 + old_len, after = end + 1;
                while (after < len && text[after] == ' ')
                    after++;
                char *shown = xrealloc(NULL, old_len + 1);
                for (size_t n = 0; n < old_len; n++)
                    shown[n] = printable(old[n]);
                shown[old_len] = 0;

                size_t found = find_on_tape(p, old, old_len, after < len ? text[after] : 0);
                if (found == p->tape->count) {
                    buf_printf(&p->unresolved, "  warning: %s: cannot resolve line %d: LOAD \"%s\" "
                               "(no matching file later on this tape)\n", p->program, line, shown);
                    buf_add(out, text + i, (end < len ? end + 1 : len) - i);
                } else {
                    const char *name = p->tape->files[found].disk_name;
                    p->position = found + 1;
                    buf_byte(out, '"');
                    if (!strcasecmp(shown, name)) { /* +3DOS ignores case: works already */
                        buf_add(out, old, old_len);
                    } else {
                        buf_add(out, name, strlen(name));
                        buf_printf(&p->changed, "  %s: %s line %d: LOAD \"%s\" -> LOAD \"%s\"\n",
                                   p->program, p->fix ? "patched" : "needs", line, shown, name);
                        p->changes++;
                    }
                    buf_byte(out, '"');
                }
                free(shown);
                i = end + 1;
                continue;
            }
        }
        if (c == '"') {
            in_string = !in_string;
        } else if (!in_string) {
            if (c == T_REM) {
                buf_add(out, text + i, len - i);
                return;
            }
            if (c == T_LOAD || c == T_MERGE || c == T_VERIFY)
                wanted = true;
        }
        buf_byte(out, c);
        i++;
    }
}

/* Find (and with `fix`, rewrite) tape LOADs in every BASIC program. */
static bool handle_loaders(Tape *t, bool fix, Buf *messages)
{
    for (size_t index = 0; index < t->count; index++) {
        TapFile *f = &t->files[index];
        if (f->type != BASIC)
            continue;
        Patcher p = {.tape = t, .position = index + 1, .program = f->disk_name, .fix = fix};
        Buf out = {0}, text = {0};
        const uint8_t *prog = f->data;
        size_t prog_len = f->param2 < f->len ? f->param2 : f->len, pos = 0;
        while (pos + 4 <= prog_len) {
            size_t len = get16(prog + pos + 2);
            if (prog[pos] >= 0x40 || len > prog_len - pos - 4)
                break;          /* not BASIC from here on; leave it alone */
            text.len = 0;
            patch_line(&p, prog[pos] << 8 | prog[pos + 1], prog + pos + 4, len, &text);
            uint8_t size[2];
            put16(size, (unsigned)text.len);
            buf_add(&out, prog + pos, 2);
            buf_add(&out, size, 2);
            buf_add(&out, text.data, text.len);
            pos += 4 + len;
        }
        buf_add(&out, prog + pos, prog_len - pos);
        size_t new_prog_len = out.len;
        buf_add(&out, prog + prog_len, f->len - prog_len);      /* variables */

        bool ok = true;
        if (p.changes && fix) {
            size_t param2 = f->param2 + new_prog_len - prog_len;
            if (out.len > 0xFFFF || param2 > 0xFFFF) {
                ok = fail("\"%s\" is too big to patch", f->name);
            } else {
                f->param2 = (unsigned)param2;
                f->data = f->patched = out.data;
                f->len = out.len;
                out = (Buf){0};
            }
        }
        buf_add(messages, p.changed.data, p.changed.len);
        if (p.changes && !fix)
            buf_printf(messages, "  warning: those LOADs will fail from disk; "
                       "use --fix-loader to patch them\n");
        buf_add(messages, p.unresolved.data, p.unresolved.len);
        buf_free(&p.changed);
        buf_free(&p.unresolved);
        buf_free(&out);
        buf_free(&text);
        if (!ok)
            return false;
    }
    return true;
}

/* ----------------------------------------------------------------- Files --- */

static bool read_file(const char *path, Buf *out)
{
    uint8_t chunk[65536];
    size_t n;
    FILE *file = fopen(path, "rb");
    if (!file)
        return fail("%s", strerror(errno));
    while ((n = fread(chunk, 1, sizeof chunk, file)) > 0)
        buf_add(out, chunk, n);
    bool ok = !ferror(file);
    if (!ok)
        fail("%s", strerror(errno));
    fclose(file);
    return ok;
}

/* Write via a temporary file, so a failure never leaves a broken disk. */
static bool save_file(const char *path, const Buf *data)
{
    char *real = realpath(path, NULL);      /* follow links; NULL if it is new */
    const char *target = real ? real : path;
    Buf temp = {0};
    struct stat info;
    buf_printf(&temp, "%s.%ld.tmp", target, (long)getpid());
    const char *temp_path = buf_text(&temp);

    bool ok = false;
    int fd = open(temp_path, O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (fd < 0) {
        fail("%s", strerror(errno));
    } else {
        ok = true;
        for (size_t pos = 0; ok && pos < data->len;) {
            ssize_t n = write(fd, data->data + pos, data->len - pos);
            if (n > 0)
                pos += (size_t)n;
            else if (n == 0 || errno != EINTR)
                ok = false;
        }
        if (ok && real && !stat(real, &info))
            ok = !fchmod(fd, info.st_mode & 07777);
        int saved = errno;
        if (close(fd) && ok) {
            ok = false;
            saved = errno;
        }
        if (ok && rename(temp_path, target)) {
            ok = false;
            saved = errno;
        }
        if (!ok) {
            fail("%s", strerror(saved));
            unlink(temp_path);
        }
    }
    buf_free(&temp);
    free(real);
    return ok;
}

/* ---------------------------------------------------------- Command line --- */

typedef struct {
    const char *output, *add, *list;
    bool check, force, fix_loader, allow_custom_loader;
} Options;

static void report(const char *path)
{
    fflush(stdout);
    fprintf(stderr, "tap2dsk: %s: %s\n", path, buf_text(&error));
}

static void describe(const TapFile *f)
{
    char label[24];
    snprintf(label, sizeof label, "  \"%s\"", f->name);
    printf("%-15s-> %-12s %6zu bytes  ", label, f->disk_name, f->len);
    if (f->type == CODE)
        printf("Code @ %u\n", f->param1);
    else if (f->type == BASIC && f->param1 < 32768)
        printf("BASIC LINE %u\n", f->param1);
    else
        puts(f->type == BASIC ? "BASIC" : f->type == NUM_ARRAY ? "Number array" : "Character array");
}

/* Validate one TAP and add it to the disk. Adds nothing if anything is wrong. */
static bool convert(const char *path, Disk *d, const Options *o)
{
    Tape tape = {0};
    Buf messages = {0};
    int blocks, entries;
    printf("%s:\n", path);
    bool ok = read_file(path, &tape.raw) && parse_tap(&tape, o->allow_custom_loader);
    if (ok) {
        printf("  headers OK: %zu file(s), no headerless or turbo blocks found\n", tape.count);
        ok = assign_disk_names(&tape, d) && handle_loaders(&tape, o->fix_loader, &messages);
    }
    if (ok) {
        for (size_t i = 0; i < tape.count; i++)
            describe(&tape.files[i]);
        fputs(buf_text(&messages), stdout);
        fputs(buf_text(&tape.warnings), stdout);
        ok = check_space(d, &tape, &blocks, &entries);
    }
    if (ok) {
        printf("  space OK: needs %dK of %dK free, %d of %d directory entries\n",
               blocks, d->free_blocks, entries, d->free_entries);
        for (size_t i = 0; i < tape.count; i++)
            disk_add(d, &tape.files[i]);
    }
    buf_free(&messages);
    tape_free(&tape);
    return ok;
}

static bool may_create(const char *target, char **taps, int count, bool force)
{
    struct stat out, in;
    if (stat(target, &out))
        return true;
    for (int i = 0; i < count; i++)
        if (!stat(taps[i], &in) && in.st_dev == out.st_dev && in.st_ino == out.st_ino)
            return fail("output would overwrite the input");
    if (!force)
        return fail("already exists (use --add to add to it, or --force to overwrite it)");
    return true;
}

/* Put `count` tapes on one disk. Returns how many failed. */
static int run_job(const char *target, char **taps, int count, const Options *o)
{
    Disk *d = xrealloc(NULL, sizeof *d);
    int converted = 0, failed = 0;
    memset(d, 0, sizeof *d);

    bool ok = o->add ? read_file(target, &d->image)
        : o->check || may_create(target, taps, count, o->force);
    if (!ok || !disk_open(d, !o->add)) {
        report(target);
        failed = count;
    } else {
        for (int i = 0; i < count; i++) {
            if (convert(taps[i], d, o)) {
                converted++;
            } else {
                report(taps[i]);
                failed++;
            }
        }
        if (converted && o->check) {
            puts("check only: nothing written");
        } else if (converted && !save_file(target, &d->image)) {
            report(target);
            failed = count;
        } else if (converted) {
            printf("wrote %s: %d file(s), %dK free\n", target, d->file_count, d->free_blocks);
        }
    }
    buf_free(&d->image);
    free(d);
    return failed;
}

static int by_name(const void *a, const void *b)
{
    return strcmp(((const DirFile *)a)->name, ((const DirFile *)b)->name);
}

static bool list_disk(const char *path)
{
    Disk *d = xrealloc(NULL, sizeof *d);
    memset(d, 0, sizeof *d);
    bool ok = read_file(path, &d->image) && disk_open(d, false);
    if (ok) {
        qsort(d->files, (size_t)d->file_count, sizeof d->files[0], by_name);
        for (int i = 0; i < d->file_count; i++)
            printf("%-12s %4dK\n", d->files[i].name, d->files[i].blocks);
        printf("%d file(s), %dK free\n", d->file_count, d->free_blocks);
    } else {
        report(path);
    }
    buf_free(&d->image);
    free(d);
    return ok;
}

static void usage(FILE *out)
{
    fputs("usage: tap2dsk [options] file.tap [more.tap ...]\n"
          "Convert ZX Spectrum .tap files to Spectrum +3 .dsk disk images.\n"
          "\n"
          "  -o, --output DSK   new disk to create (default: one per TAP, named after it)\n"
          "  -a, --add DSK      add to this existing disk\n"
          "  -l, --list DSK     list the files on a disk\n"
          "  -c, --check        check headers and disk space only; write nothing\n"
          "  -f, --force        overwrite an existing DSK\n"
          "      --fix-loader   rewrite LOAD commands in BASIC programs to use the\n"
          "                     disk file names\n"
          "      --allow-custom-loader\n"
          "                     accept files containing tape loader code if all blocks\n"
          "                     have headers\n"
          "  -h, --help         show this help\n"
          "\n"
          "examples:\n"
          "  tap2dsk game.tap                   create game.dsk\n"
          "  tap2dsk --fix-loader game.tap      ...and make its LOAD \"\" commands use the disk\n"
          "  tap2dsk a.tap b.tap -o both.dsk    put several tapes on one new disk\n"
          "  tap2dsk more.tap --add both.dsk    add to an existing disk\n", out);
}

int main(int argc, char **argv)
{
    static const struct option longs[] = {
        {"output", required_argument, NULL, 'o'}, {"add", required_argument, NULL, 'a'},
        {"list", required_argument, NULL, 'l'}, {"check", no_argument, NULL, 'c'},
        {"force", no_argument, NULL, 'f'}, {"fix-loader", no_argument, NULL, 'x'},
        {"allow-custom-loader", no_argument, NULL, 'u'}, {"help", no_argument, NULL, 'h'},
        {0}
    };
    Options o = {0};
    int c, failed = 0;
    while ((c = getopt_long(argc, argv, "o:a:l:cfh", longs, NULL)) != -1) {
        switch (c) {
        case 'o': o.output = optarg; break;
        case 'a': o.add = optarg; break;
        case 'l': o.list = optarg; break;
        case 'c': o.check = true; break;
        case 'f': o.force = true; break;
        case 'x': o.fix_loader = true; break;
        case 'u': o.allow_custom_loader = true; break;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }
    char **taps = argv + optind;
    int count = argc - optind;
    if (!!o.output + !!o.add + !!o.list > 1) {
        fputs("tap2dsk: use only one of --output, --add and --list\n", stderr);
        return 2;
    }
    if (!!o.list == (count > 0)) {
        usage(stderr);
        return 2;
    }

    if (o.list) {
        failed = !list_disk(o.list);
    } else if (o.add || o.output) {
        failed = run_job(o.add ? o.add : o.output, taps, count, &o);
    } else {
        for (int i = 0; i < count; i++) {
            /* game.tap -> game.dsk, in the same folder */
            const char *slash = strrchr(taps[i], '/'), *name = slash ? slash + 1 : taps[i];
            const char *dot = strrchr(name, '.');
            int stem = (int)(dot && dot != name ? (size_t)(dot - taps[i]) : strlen(taps[i]));
            Buf target = {0};
            buf_printf(&target, "%.*s.dsk", stem, taps[i]);
            failed += run_job(buf_text(&target), taps + i, 1, &o);
            buf_free(&target);
        }
    }
    buf_free(&error);
    if (fflush(stdout) || ferror(stdout))
        return 1;
    return failed ? 1 : 0;
}
