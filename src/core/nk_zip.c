/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Store-only ZIP reader and writer for save backups (#1883); nk_zip.h says what
   is written and what is refused. Written from PKWARE's APPNOTE.TXT (6.3.x):
   section 4.3.7 (local header), 4.3.9 (data descriptor), 4.3.12 (central
   directory header), 4.3.16 (end of central directory record), 4.3.14-4.3.15
   (the ZIP64 records), 4.4.4 (general purpose flags), 4.4.5 (method 8,
   DEFLATE), 4.5.3 (the ZIP64 extra field) and 4.5.5 (the NTFS extra field, for
   each file's own write time). */

#include "nk_zip.h"
#include "nk_psp_inflate.h"
#include "nk_shared_helpers.h"

#ifndef NK_ZIP_NO_HOST_IO
#include "nk_platform.h"
#include <errno.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ZIP_SIG_LOCAL 0x04034b50u
#define ZIP_SIG_CENTRAL 0x02014b50u
#define ZIP_SIG_END 0x06054b50u
#define ZIP_SIG_ZIP64_LOCATOR 0x07064b50u
#define ZIP_LOCAL_SIZE 30u
#define ZIP_CENTRAL_SIZE 46u
#define ZIP_END_SIZE 22u
#define ZIP_ZIP64_LOCATOR_SIZE 20u
#define ZIP_MAX_COMMENT 65535u
#define ZIP_FLAG_ENCRYPTED 0x0001u
#define ZIP_FLAG_DESCRIPTOR 0x0008u
#define ZIP_FLAG_DEFLATE_LEVEL 0x0006u  /* method 8: the compression level used */
#define ZIP_METHOD_STORED 0u
#define ZIP_METHOD_DEFLATE 8u
#define ZIP_DESCRIPTOR_MAX 16u          /* signature, CRC and two sizes */
#define ZIP_FLAG_STRONG_ENCRYPTION 0x0040u
#define ZIP_FLAG_UTF8 0x0800u
#define ZIP_FLAG_MASKED_HEADERS 0x2000u
#define ZIP_EXTRA_ZIP64 0x0001u
#define ZIP_EXTRA_NTFS 0x000Au
#define ZIP_NTFS_TIMES 0x0001u          /* its attribute with the three file times */
#define ZIP_NTFS_FIELD_SIZE 36u         /* the whole block the writer makes */
#define ZIP_NTFS_UNIX_EPOCH INT64_C(11644473600)  /* seconds from 1601-01-01 to 1970-01-01 */
#define ZIP_VERSION_STORED 10u   /* 1.0: stored entries and folders */
#define ZIP_VERSION_MADE_BY 20u  /* 2.0, MS-DOS attributes */
#define ZIP_DOS_FOLDER 0x10u
#define ZIP_CHUNK 65536u
/* Without ZIP64 the central directory starts below 4 GiB and the end record
   follows it: no archive this reader takes is longer. */
#define ZIP_MAX_ARCHIVE_BYTES_32 \
    (0xFFFFFFFFull + (uint64_t)NK_ZIP_MAX_CENTRAL_BYTES + ZIP_END_SIZE + ZIP_MAX_COMMENT)

/* ---- Status words ---- */

static const struct {
    const char *code;
    const char *message;
} k_zip_status[NK_ZIP_STATUS_COUNT] = {
    {"ZIP_OK", "The archive is whole."},
    {"ZIP_ARGUMENT", "A file or folder name was missing."},
    {"ZIP_IO", "A file could not be read or written."},
    {"ZIP_NO_MEMORY", "There was not enough memory to read the archive."},
    {"ZIP_NOT_ZIP", "It is not a ZIP file, or its end is missing."},
    {"ZIP_END_RECORD", "Its end record is damaged or appears more than once."},
    {"ZIP_TRUNCATED", "It is cut short: part of the file is missing."},
    {"ZIP_MULTI_DISK", "It is split across several files, which Nakagawa does not read."},
    {"ZIP_ZIP64", "It uses ZIP64, the format for very large archives, which Nakagawa does "
                  "not read."},
    {"ZIP_CENTRAL_DIRECTORY", "Its list of files is damaged or not where it should be."},
    /* The caps and the methods read are the caller's (NkZipReadOptions: save backups and
       texture packs differ), so these words name no number and no one kind of archive. */
    {"ZIP_TOO_MANY_ENTRIES", "It holds more files and folders than Nakagawa reads from this "
                             "kind of archive."},
    {"ZIP_TOO_LARGE", "Its files add up to more than Nakagawa reads from this kind of archive."},
    {"ZIP_OFFSET", "A file in it points past the end of its part of the archive."},
    {"ZIP_OVERLAP", "Two files in it share the same bytes."},
    {"ZIP_METHOD", "A file in it uses a compression method Nakagawa does not read here."},
    {"ZIP_ENCRYPTED", "A file in it is encrypted."},
    {"ZIP_DATA_DESCRIPTOR", "A file in it gives its size after its data, which Nakagawa "
                            "does not read."},
    {"ZIP_FLAGS", "A file in it uses a ZIP option Nakagawa does not read."},
    {"ZIP_SIZE_MISMATCH", "A file in it has two different sizes, or a folder in it holds "
                          "data."},
    {"ZIP_LOCAL_MISMATCH", "A file's own header disagrees with the archive's list of files."},
    {"ZIP_CRC", "A file in it is damaged: its checksum does not match."},
    {"ZIP_NAME_EMPTY", "A file in it has no name."},
    {"ZIP_NAME_TOO_LONG", "A file name in it is too long."},
    {"ZIP_NAME_NUL", "A file name in it holds a NUL byte."},
    {"ZIP_NAME_ABSOLUTE", "A file name in it starts at the top of a drive (\"/\")."},
    {"ZIP_NAME_BACKSLASH", "A file name in it uses a backslash; ZIP names use \"/\"."},
    {"ZIP_NAME_DRIVE", "A file name in it names a drive (\"C:\")."},
    {"ZIP_NAME_PARENT", "A file name in it climbs out of its folder (\"..\")."},
    {"ZIP_NAME_DOT", "A file name in it has a \".\" folder."},
    {"ZIP_NAME_EMPTY_SEGMENT", "A file name in it has an empty folder name (\"//\")."},
    {"ZIP_NAME_CHARACTER", "A file name in it has a character a Windows folder can't hold."},
    {"ZIP_NAME_RESERVED", "A file name in it is one Windows keeps for devices, such as CON "
                          "or NUL."},
    {"ZIP_NAME_ENCODING", "A file name in it is not valid UTF-8 text."},
    {"ZIP_NAME_TOO_DEEP", "A file in it is more than 32 folders deep."},
    {"ZIP_NAME_DUPLICATE", "Two files in it have the same name (upper and lower case are "
                           "the same on Windows)."},
    {"ZIP_NAME_CONFLICT", "A file in it has the name of a folder in it."},
    {"ZIP_EXISTS", "A file it would write is there already."},
    {"ZIP_LEFT_OUT", "A file or folder could not be put in the backup: a link, a junction, a "
                     "cloud file that is not on this device, or one that cannot be read."},
    {"ZIP_INFLATE", "A compressed file in it is damaged: it does not unpack."},
    {"ZIP_CHANGED", "A file changed while it was being copied."},
    {"ZIP_STOPPED", "It was stopped."},
};

const char *nk_zip_status_code(NkZipStatus status) {
    if ((unsigned)status >= (unsigned)NK_ZIP_STATUS_COUNT) return "ZIP_UNKNOWN";
    return k_zip_status[status].code;
}

const char *nk_zip_status_message(NkZipStatus status) {
    if ((unsigned)status >= (unsigned)NK_ZIP_STATUS_COUNT) return "The archive was refused.";
    return k_zip_status[status].message;
}

/* Records the status and, when given, the entry's name in printable bytes. */
static NkZipStatus zip_fail(NkZipError *err, NkZipStatus status, const char *name,
                            size_t name_size) {
    if (err) {
        size_t n = 0;
        err->status = status;
        err->output = NK_ZIP_OUTPUT_OK;
        err->os_error = 0;
        if (name) {
            for (size_t i = 0; i < name_size && n + 1 < sizeof(err->entry); ++i) {
                unsigned char c = (unsigned char)name[i];
                err->entry[n++] = (char)(c < 0x20u || c == 0x7Fu ? '?' : c);
            }
        }
        err->entry[n] = '\0';
    }
    return status;
}

static NkZipStatus zip_ok(NkZipError *err) {
    if (err) {
        err->status = NK_ZIP_OK;
        err->output = NK_ZIP_OUTPUT_OK;
        err->os_error = 0;
        err->entry[0] = '\0';
    }
    return NK_ZIP_OK;
}

/* ---- CRC-32 ---- */

/* CRC-32 (the reflected polynomial 0xEDB88320) of each byte value, as a constant: a caller that
   checks many small pieces (a PNG's chunks) pays nothing to build it. */
static const uint32_t kZipCrcTable[256] = {
    0x00000000u, 0x77073096u, 0xEE0E612Cu, 0x990951BAu, 0x076DC419u, 0x706AF48Fu,
    0xE963A535u, 0x9E6495A3u, 0x0EDB8832u, 0x79DCB8A4u, 0xE0D5E91Eu, 0x97D2D988u,
    0x09B64C2Bu, 0x7EB17CBDu, 0xE7B82D07u, 0x90BF1D91u, 0x1DB71064u, 0x6AB020F2u,
    0xF3B97148u, 0x84BE41DEu, 0x1ADAD47Du, 0x6DDDE4EBu, 0xF4D4B551u, 0x83D385C7u,
    0x136C9856u, 0x646BA8C0u, 0xFD62F97Au, 0x8A65C9ECu, 0x14015C4Fu, 0x63066CD9u,
    0xFA0F3D63u, 0x8D080DF5u, 0x3B6E20C8u, 0x4C69105Eu, 0xD56041E4u, 0xA2677172u,
    0x3C03E4D1u, 0x4B04D447u, 0xD20D85FDu, 0xA50AB56Bu, 0x35B5A8FAu, 0x42B2986Cu,
    0xDBBBC9D6u, 0xACBCF940u, 0x32D86CE3u, 0x45DF5C75u, 0xDCD60DCFu, 0xABD13D59u,
    0x26D930ACu, 0x51DE003Au, 0xC8D75180u, 0xBFD06116u, 0x21B4F4B5u, 0x56B3C423u,
    0xCFBA9599u, 0xB8BDA50Fu, 0x2802B89Eu, 0x5F058808u, 0xC60CD9B2u, 0xB10BE924u,
    0x2F6F7C87u, 0x58684C11u, 0xC1611DABu, 0xB6662D3Du, 0x76DC4190u, 0x01DB7106u,
    0x98D220BCu, 0xEFD5102Au, 0x71B18589u, 0x06B6B51Fu, 0x9FBFE4A5u, 0xE8B8D433u,
    0x7807C9A2u, 0x0F00F934u, 0x9609A88Eu, 0xE10E9818u, 0x7F6A0DBBu, 0x086D3D2Du,
    0x91646C97u, 0xE6635C01u, 0x6B6B51F4u, 0x1C6C6162u, 0x856530D8u, 0xF262004Eu,
    0x6C0695EDu, 0x1B01A57Bu, 0x8208F4C1u, 0xF50FC457u, 0x65B0D9C6u, 0x12B7E950u,
    0x8BBEB8EAu, 0xFCB9887Cu, 0x62DD1DDFu, 0x15DA2D49u, 0x8CD37CF3u, 0xFBD44C65u,
    0x4DB26158u, 0x3AB551CEu, 0xA3BC0074u, 0xD4BB30E2u, 0x4ADFA541u, 0x3DD895D7u,
    0xA4D1C46Du, 0xD3D6F4FBu, 0x4369E96Au, 0x346ED9FCu, 0xAD678846u, 0xDA60B8D0u,
    0x44042D73u, 0x33031DE5u, 0xAA0A4C5Fu, 0xDD0D7CC9u, 0x5005713Cu, 0x270241AAu,
    0xBE0B1010u, 0xC90C2086u, 0x5768B525u, 0x206F85B3u, 0xB966D409u, 0xCE61E49Fu,
    0x5EDEF90Eu, 0x29D9C998u, 0xB0D09822u, 0xC7D7A8B4u, 0x59B33D17u, 0x2EB40D81u,
    0xB7BD5C3Bu, 0xC0BA6CADu, 0xEDB88320u, 0x9ABFB3B6u, 0x03B6E20Cu, 0x74B1D29Au,
    0xEAD54739u, 0x9DD277AFu, 0x04DB2615u, 0x73DC1683u, 0xE3630B12u, 0x94643B84u,
    0x0D6D6A3Eu, 0x7A6A5AA8u, 0xE40ECF0Bu, 0x9309FF9Du, 0x0A00AE27u, 0x7D079EB1u,
    0xF00F9344u, 0x8708A3D2u, 0x1E01F268u, 0x6906C2FEu, 0xF762575Du, 0x806567CBu,
    0x196C3671u, 0x6E6B06E7u, 0xFED41B76u, 0x89D32BE0u, 0x10DA7A5Au, 0x67DD4ACCu,
    0xF9B9DF6Fu, 0x8EBEEFF9u, 0x17B7BE43u, 0x60B08ED5u, 0xD6D6A3E8u, 0xA1D1937Eu,
    0x38D8C2C4u, 0x4FDFF252u, 0xD1BB67F1u, 0xA6BC5767u, 0x3FB506DDu, 0x48B2364Bu,
    0xD80D2BDAu, 0xAF0A1B4Cu, 0x36034AF6u, 0x41047A60u, 0xDF60EFC3u, 0xA867DF55u,
    0x316E8EEFu, 0x4669BE79u, 0xCB61B38Cu, 0xBC66831Au, 0x256FD2A0u, 0x5268E236u,
    0xCC0C7795u, 0xBB0B4703u, 0x220216B9u, 0x5505262Fu, 0xC5BA3BBEu, 0xB2BD0B28u,
    0x2BB45A92u, 0x5CB36A04u, 0xC2D7FFA7u, 0xB5D0CF31u, 0x2CD99E8Bu, 0x5BDEAE1Du,
    0x9B64C2B0u, 0xEC63F226u, 0x756AA39Cu, 0x026D930Au, 0x9C0906A9u, 0xEB0E363Fu,
    0x72076785u, 0x05005713u, 0x95BF4A82u, 0xE2B87A14u, 0x7BB12BAEu, 0x0CB61B38u,
    0x92D28E9Bu, 0xE5D5BE0Du, 0x7CDCEFB7u, 0x0BDBDF21u, 0x86D3D2D4u, 0xF1D4E242u,
    0x68DDB3F8u, 0x1FDA836Eu, 0x81BE16CDu, 0xF6B9265Bu, 0x6FB077E1u, 0x18B74777u,
    0x88085AE6u, 0xFF0F6A70u, 0x66063BCAu, 0x11010B5Cu, 0x8F659EFFu, 0xF862AE69u,
    0x616BFFD3u, 0x166CCF45u, 0xA00AE278u, 0xD70DD2EEu, 0x4E048354u, 0x3903B3C2u,
    0xA7672661u, 0xD06016F7u, 0x4969474Du, 0x3E6E77DBu, 0xAED16A4Au, 0xD9D65ADCu,
    0x40DF0B66u, 0x37D83BF0u, 0xA9BCAE53u, 0xDEBB9EC5u, 0x47B2CF7Fu, 0x30B5FFE9u,
    0xBDBDF21Cu, 0xCABAC28Au, 0x53B39330u, 0x24B4A3A6u, 0xBAD03605u, 0xCDD70693u,
    0x54DE5729u, 0x23D967BFu, 0xB3667A2Eu, 0xC4614AB8u, 0x5D681B02u, 0x2A6F2B94u,
    0xB40BBE37u, 0xC30C8EA1u, 0x5A05DF1Bu, 0x2D02EF8Du,
};

static uint32_t zip_crc_update(uint32_t crc, const uint8_t *data, size_t size) {
    crc = ~crc;
    for (size_t i = 0; i < size; ++i) crc = kZipCrcTable[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    return ~crc;
}

uint32_t nk_zip_crc32(uint32_t crc, const void *data, size_t size) {
    if (!data || size == 0) return crc;
    return zip_crc_update(crc, (const uint8_t *)data, size);
}

/* ---- Little-endian fields ---- */

#ifndef NK_ZIP_NO_HOST_IO
static void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)(v >> 24);
}
#endif

/* ---- A file's write time: the NTFS extra field (APPNOTE 4.5.5) ---- */

#ifndef NK_ZIP_NO_HOST_IO
/* The time as 100 ns steps since 1601 (UTC); 0, the field's "no time", when it has none. */
static uint64_t zip_ntfs_ticks(NkFileWriteTime when) {
    if (when.seconds <= -ZIP_NTFS_UNIX_EPOCH ||
        when.seconds >= INT64_MAX / 10000000 - ZIP_NTFS_UNIX_EPOCH) {
        return 0u;
    }
    return (uint64_t)(when.seconds + ZIP_NTFS_UNIX_EPOCH) * 10000000u +
           when.nanoseconds / 100u;
}

static NkFileWriteTime zip_ntfs_time(uint64_t ticks) {
    NkFileWriteTime when;
    when.seconds = (int64_t)(ticks / 10000000u) - ZIP_NTFS_UNIX_EPOCH;
    when.nanoseconds = (uint32_t)(ticks % 10000000u) * 100u;
    return when;
}

/* The block for one file: header, reserved word, then the time as the write, access and
   creation time, since a save has only the one that matters. */
static void zip_ntfs_field(uint8_t out[ZIP_NTFS_FIELD_SIZE], uint64_t ticks) {
    wr16(out, ZIP_EXTRA_NTFS);
    wr16(out + 2, (uint16_t)(ZIP_NTFS_FIELD_SIZE - 4u));
    wr32(out + 4, 0u);
    wr16(out + 8, ZIP_NTFS_TIMES);
    wr16(out + 10, 24u);
    for (size_t at = 12u; at < ZIP_NTFS_FIELD_SIZE; at += 8u) {
        wr32(out + at, (uint32_t)(ticks & 0xFFFFFFFFu));
        wr32(out + at + 4u, (uint32_t)(ticks >> 32));
    }
}

/* The write time in an extra field that zip_extra_scan accepted, or 0 when it holds none, as in
   a backup made before the times were kept. A block that is cut short holds none. */
static uint64_t zip_ntfs_find(const uint8_t *extra, size_t size) {
    size_t at = 0;
    while (size - at >= 4u) {
        const uint8_t *block = extra + at + 4u;
        size_t len = nk_read_le16(extra + at + 2);
        if (nk_read_le16(extra + at) == ZIP_EXTRA_NTFS) {
            size_t tag = 4u;
            while (tag <= len && len - tag >= 4u) {
                size_t tag_size = nk_read_le16(block + tag + 2);
                if (tag_size > len - tag - 4u) break;
                if (nk_read_le16(block + tag) == ZIP_NTFS_TIMES && tag_size >= 8u) {
                    uint64_t ticks = (uint64_t)nk_read_le32(block + tag + 8) << 32 |
                                     nk_read_le32(block + tag + 4);
                    return ticks <= (uint64_t)INT64_MAX ? ticks : 0u;
                }
                tag += 4u + tag_size;
            }
        }
        at += 4u + len;
    }
    return 0u;
}
#endif

/* ---- Names ---- */

static bool zip_utf8_valid(const unsigned char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        size_t len = nk_utf8_char_len(s + i, n - i, 0u);
        if (len == 0u) return false;
        i += len;
    }
    return true;
}

static char zip_upper(char c) { return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }

/* A Windows device name, alone or before an extension ("NUL", "con.txt"), with the blanks
   Windows drops before the extension ignored ("CON .png" is CON). The name rule is a first
   line only: a reader that opens files checks the handle it gets, which is the real guard. */
static bool zip_reserved_device(const char *seg, size_t n) {
    static const char *const names[] = {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"};
    char stem[8];
    size_t len = 0;
    while (len < n && seg[len] != '.') ++len;
    while (len > 0 && seg[len - 1] == ' ') --len;
    if (len < 3 || len > 7) return false;
    for (size_t i = 0; i < len; ++i) stem[i] = zip_upper(seg[i]);
    stem[len] = '\0';
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (strcmp(stem, names[i]) == 0) return true;
    }
    if (memcmp(stem, "COM", 3) != 0 && memcmp(stem, "LPT", 3) != 0) return false;
    if (len == 4) return stem[3] >= '1' && stem[3] <= '9';
    /* COM¹-COM³ and LPT¹-LPT³ (U+00B9, U+00B2, U+00B3) are devices too. */
    return len == 5 && (uint8_t)stem[3] == 0xC2u &&
           ((uint8_t)stem[4] == 0xB9u || (uint8_t)stem[4] == 0xB2u || (uint8_t)stem[4] == 0xB3u);
}

NkZipStatus nk_zip_check_name(const char *name, size_t size, bool *is_folder) {
    bool folder;
    size_t end;
    size_t start = 0;
    size_t depth = 0;
    if (is_folder) *is_folder = false;
    if (!name || size == 0) return NK_ZIP_ERR_NAME_EMPTY;
    if (size > NK_ZIP_MAX_NAME_BYTES) return NK_ZIP_ERR_NAME_TOO_LONG;
    if (memchr(name, '\0', size)) return NK_ZIP_ERR_NAME_NUL;
    if (name[0] == '/') return NK_ZIP_ERR_NAME_ABSOLUTE;
    if (memchr(name, '\\', size)) return NK_ZIP_ERR_NAME_BACKSLASH;
    if (size >= 2 && name[1] == ':' &&
        ((name[0] >= 'A' && name[0] <= 'Z') || (name[0] >= 'a' && name[0] <= 'z'))) {
        return NK_ZIP_ERR_NAME_DRIVE;
    }
    if (!zip_utf8_valid((const unsigned char *)name, size)) return NK_ZIP_ERR_NAME_ENCODING;
    folder = name[size - 1] == '/';
    end = folder ? size - 1 : size;
    for (size_t i = 0; i <= end; ++i) {
        const char *seg;
        size_t len;
        if (i < end && name[i] != '/') continue;
        seg = name + start;
        len = i - start;
        if (len == 0) return NK_ZIP_ERR_NAME_EMPTY_SEGMENT;
        if (len == 2 && seg[0] == '.' && seg[1] == '.') return NK_ZIP_ERR_NAME_PARENT;
        if (len == 1 && seg[0] == '.') return NK_ZIP_ERR_NAME_DOT;
        for (size_t k = 0; k < len; ++k) {
            unsigned char c = (unsigned char)seg[k];
            if (c < 0x20u || c == '<' || c == '>' || c == ':' || c == '"' || c == '|' ||
                c == '?' || c == '*') {
                return NK_ZIP_ERR_NAME_CHARACTER;
            }
        }
        /* Windows drops a trailing dot or space, so "a." would land on "a". */
        if (seg[len - 1] == '.' || seg[len - 1] == ' ') return NK_ZIP_ERR_NAME_CHARACTER;
        if (zip_reserved_device(seg, len)) return NK_ZIP_ERR_NAME_RESERVED;
        if (++depth > NK_ZIP_MAX_DEPTH) return NK_ZIP_ERR_NAME_TOO_DEEP;
        start = i + 1;
    }
    if (is_folder) *is_folder = folder;
    return NK_ZIP_OK;
}

/* Two names that land on the same Windows path, or a file named like a folder
   another entry is in. A name is compared without a folder's trailing '/', with
   case folded and '/' sorted first, so everything inside "a/" follows "a"
   directly. Case folds as Windows folds it for ASCII, Latin-1, Latin
   Extended-A, Greek and Cyrillic: each pair there is two bytes in UTF-8 in
   either case, so two names that fold equal are equal byte for byte in length,
   and a byte offset in one is the same offset in the other. */
typedef struct {
    const char *name;
    size_t size;   /* without a folder's trailing '/' */
    bool folder;
} ZipNameRef;

/* A two-byte UTF-8 code point (U+0080..U+07FF) folded to its lower case, or
   itself. Only pairs whose two cases both take two bytes are listed. */
static uint32_t zip_fold_code_point(uint32_t c) {
    if (c >= 0xC0u && c <= 0xDEu && c != 0xD7u) return c + 0x20u;           /* Latin-1 */
    if (c == 0x178u) return 0xFFu;                                           /* Y diaeresis */
    if ((c >= 0x100u && c <= 0x12Fu) || (c >= 0x132u && c <= 0x137u) ||
        (c >= 0x14Au && c <= 0x177u)) {
        return c | 1u;                                                       /* even upper */
    }
    if ((c >= 0x139u && c <= 0x148u) || (c >= 0x179u && c <= 0x17Eu)) {
        return (c & 1u) ? c + 1u : c;                                        /* odd upper */
    }
    if (c == 0x386u) return 0x3ACu;                                          /* Greek */
    if (c >= 0x388u && c <= 0x38Au) return c + 0x25u;
    if (c == 0x38Cu) return 0x3CCu;
    if (c == 0x38Eu || c == 0x38Fu) return c + 0x3Fu;
    if ((c >= 0x391u && c <= 0x3A1u) || (c >= 0x3A3u && c <= 0x3ABu)) return c + 0x20u;
    if (c == 0x3C2u) return 0x3C3u;                                          /* final sigma */
    if (c >= 0x400u && c <= 0x40Fu) return c + 0x50u;                        /* Cyrillic */
    if (c >= 0x410u && c <= 0x42Fu) return c + 0x20u;
    if ((c >= 0x460u && c <= 0x481u) || (c >= 0x48Au && c <= 0x4BFu) ||
        (c >= 0x4D0u && c <= 0x52Fu)) {
        return c | 1u;
    }
    if (c == 0x4C0u) return 0x4CFu;
    if (c >= 0x4C1u && c <= 0x4CEu) return (c & 1u) ? c + 1u : c;
    return c;
}

/* The folded unit at name[*i] (a byte below `end`), advancing *i past it: an
   ASCII byte, a two-byte code point, or any other byte on its own above both. */
static uint32_t zip_fold_next(const char *name, size_t *i, size_t end) {
    unsigned char c = (unsigned char)name[*i];
    if (c >= 'A' && c <= 'Z') {
        ++*i;
        return c + 32u;
    }
    if (c == '/') {
        ++*i;
        return 1u;
    }
    if (c >= 0xC2u && c <= 0xDFu && *i + 1u < end &&
        ((unsigned char)name[*i + 1u] & 0xC0u) == 0x80u) {
        uint32_t cp = ((uint32_t)(c & 0x1Fu) << 6) | ((unsigned char)name[*i + 1u] & 0x3Fu);
        *i += 2u;
        return zip_fold_code_point(cp);
    }
    ++*i;
    return c < 0x80u ? c : 0x800u + c;
}

static int zip_name_compare(const void *a, const void *b) {
    NK_SORT_COMPARE_COUNT();
    const ZipNameRef *x = (const ZipNameRef *)a;
    const ZipNameRef *y = (const ZipNameRef *)b;
    size_t i = 0, j = 0;
    while (i < x->size && j < y->size) {
        uint32_t cx = zip_fold_next(x->name, &i, x->size);
        uint32_t cy = zip_fold_next(y->name, &j, y->size);
        if (cx != cy) return cx < cy ? -1 : 1;
    }
    return (i < x->size) - (j < y->size);
}

/* The first n bytes of a and b fold equal (n is at most either size). */
static bool zip_folded_prefix(const ZipNameRef *a, const ZipNameRef *b, size_t n) {
    size_t i = 0, j = 0;
    while (i < n && j < n) {
        if (zip_fold_next(a->name, &i, n) != zip_fold_next(b->name, &j, n)) return false;
    }
    return i == n && j == n;
}

/* Heapsort: at most about 2 n log2 n comparisons whatever the order, so an archive or a pack
   cannot choose an order that makes sorting it quadratic, as it can with a C library's qsort
   (UCRT's is a median-of-three quicksort with no fallback). Not stable; the callers' keys break
   their own ties. */
static void zip_sort_swap(unsigned char *a, unsigned char *b, size_t size) {
    while (size--) {
        unsigned char t = *a;
        *a++ = *b;
        *b++ = t;
    }
}

static void zip_sort_sift(unsigned char *base, size_t root, size_t n, size_t size,
                          int (*compare)(const void *, const void *)) {
    for (;;) {
        size_t child = 2u * root + 1u;
        if (child >= n) return;
        if (child + 1u < n && compare(base + child * size, base + (child + 1u) * size) < 0) ++child;
        if (compare(base + root * size, base + child * size) >= 0) return;
        zip_sort_swap(base + root * size, base + child * size, size);
        root = child;
    }
}

#ifdef NK_SORT_COUNT_COMPARES
unsigned long long nk_sort_compares;
#endif

void nk_zip_sort(void *items, size_t count, size_t size, int (*compare)(const void *, const void *)) {
    unsigned char *base = (unsigned char *)items;
    if (!items || count < 2u || size == 0u || !compare) return;
    for (size_t i = count / 2u; i-- > 0u;) zip_sort_sift(base, i, count, size, compare);
    for (size_t end = count - 1u; end > 0u; --end) {
        zip_sort_swap(base, base + end * size, size);
        zip_sort_sift(base, 0u, end, size, compare);
    }
}

static NkZipStatus zip_names_distinct(ZipNameRef *refs, size_t count, NkZipError *err) {
    if (count < 2) return NK_ZIP_OK;
    nk_zip_sort(refs, count, sizeof(refs[0]), zip_name_compare);
    for (size_t k = 0; k + 1 < count; ++k) {
        const ZipNameRef *a = &refs[k];
        const ZipNameRef *b = &refs[k + 1];
        if (a->size == b->size && zip_folded_prefix(a, b, a->size)) {
            return zip_fail(err, NK_ZIP_ERR_NAME_DUPLICATE, b->name, b->size);
        }
        if (!a->folder && b->size > a->size && b->name[a->size] == '/' &&
            zip_folded_prefix(a, b, a->size)) {
            return zip_fail(err, NK_ZIP_ERR_NAME_CONFLICT, a->name, a->size);
        }
    }
    return NK_ZIP_OK;
}

/* ---- Reader ---- */

typedef struct {
    char *name;            /* NUL-terminated copy */
    uint16_t name_size;
    uint16_t flags;
    uint16_t method;
    uint32_t crc;
    uint32_t size;         /* unpacked */
    uint32_t packed;       /* in the archive; the same as size when stored */
    uint32_t local_offset;
    uint64_t data_offset;
#ifndef NK_ZIP_NO_HOST_IO
    uint64_t write_ticks;  /* zip_ntfs_find; 0: the archive has no time for it */
#endif
    bool folder;
} ZipEntry;

struct NkZipReader {
    const uint8_t *mem;
    uint64_t size;
#ifndef NK_ZIP_NO_HOST_IO
    FILE *file;
    const NkZipWatch *watch;   /* nk_zip_reader_watch, or NULL */
#endif
    ZipEntry *entries;
    size_t slots;          /* entries allocated */
    size_t count;          /* entries checked */
    uint64_t total;
    uint8_t *chunk;
    char *comment;         /* or NULL */
    /* What this reader takes (NkZipReadOptions; the save caps without). */
    size_t max_entries;
    uint64_t max_total;
    bool deflate;
    bool descriptor;
};

#ifndef NK_ZIP_NO_HOST_IO
static bool zip_go_on(const NkZipWatch *watch, uint64_t bytes) {
    return !watch || !watch->step || watch->step(watch->ctx, bytes);
}
#define zip_reader_goes_on(r, bytes) zip_go_on((r)->watch, (bytes))
#else
#define zip_reader_goes_on(r, bytes) true
#endif

static NkZipStatus zip_read_at(NkZipReader *r, uint64_t offset, void *buf, size_t size) {
    if (offset > r->size || (uint64_t)size > r->size - offset) return NK_ZIP_ERR_TRUNCATED;
    if (size == 0) return NK_ZIP_OK;
    if (r->mem) {
        memcpy(buf, r->mem + (size_t)offset, size);
        return NK_ZIP_OK;
    }
#ifndef NK_ZIP_NO_HOST_IO
    if (r->file && nk_fseek64(r->file, (int64_t)offset, SEEK_SET) == 0 &&
        fread(buf, 1, size, r->file) == size) {
        return NK_ZIP_OK;
    }
#endif
    return NK_ZIP_ERR_IO;
}

/* The extra field's blocks: false when one runs past the field. A ZIP64 block
   sets *zip64. A tail shorter than a block header is padding and is ignored. */
static bool zip_extra_scan(const uint8_t *extra, size_t size, bool *zip64) {
    size_t at = 0;
    *zip64 = false;
    while (size - at >= 4u) {
        uint16_t id = nk_read_le16(extra + at);
        uint16_t len = nk_read_le16(extra + at + 2);
        if ((size_t)len > size - at - 4u) return false;
        if (id == ZIP_EXTRA_ZIP64) *zip64 = true;
        at += 4u + len;
    }
    return true;
}

/* The flag and method rules, the same for the central and the local header. */
static NkZipStatus zip_check_flags(const NkZipReader *r, uint16_t flags, uint16_t method) {
    uint16_t allowed = ZIP_FLAG_UTF8;
    if (flags & (ZIP_FLAG_ENCRYPTED | ZIP_FLAG_STRONG_ENCRYPTION | ZIP_FLAG_MASKED_HEADERS)) {
        return NK_ZIP_ERR_ENCRYPTED;
    }
    if ((flags & ZIP_FLAG_DESCRIPTOR) && !r->descriptor) return NK_ZIP_ERR_DATA_DESCRIPTOR;
    if (method != ZIP_METHOD_STORED && !(method == ZIP_METHOD_DEFLATE && r->deflate)) {
        return NK_ZIP_ERR_METHOD;
    }
    if (r->descriptor) allowed |= ZIP_FLAG_DESCRIPTOR;
    if (method == ZIP_METHOD_DEFLATE) allowed |= ZIP_FLAG_DEFLATE_LEVEL;
    if (flags & (uint16_t)~allowed) return NK_ZIP_ERR_FLAGS;
    return NK_ZIP_OK;
}

static uint64_t zip_add_capped(uint64_t a, uint64_t b) {
    return a > UINT64_MAX - b ? UINT64_MAX : a + b;
}

/* An archive's data, headers and central directory: bigger than this cannot
   be one the caps allow. DEFLATE data can be longer than what it unpacks to,
   so with it only the 32-bit bound holds. */
static uint64_t zip_max_archive_bytes(const NkZipReader *r) {
    uint64_t per_entry = (uint64_t)ZIP_LOCAL_SIZE + NK_ZIP_MAX_NAME_BYTES + 65535u +
                         (r->descriptor ? ZIP_DESCRIPTOR_MAX : 0u);
    uint64_t bound = ZIP_MAX_ARCHIVE_BYTES_32;
    if (!r->deflate) {
        bound = zip_add_capped(r->max_total, (uint64_t)NK_ZIP_MAX_CENTRAL_BYTES);
        bound = zip_add_capped(bound, (uint64_t)r->max_entries * per_entry);
        bound = zip_add_capped(bound, (uint64_t)ZIP_END_SIZE + ZIP_MAX_COMMENT);
    }
    return bound < ZIP_MAX_ARCHIVE_BYTES_32 ? bound : ZIP_MAX_ARCHIVE_BYTES_32;
}

/* Finds the one end record: the signature whose comment length reaches the
   end of the file exactly. */
static NkZipStatus zip_find_end(NkZipReader *r, uint64_t *end_offset, uint8_t record[ZIP_END_SIZE]) {
    uint64_t tail_size = r->size < (uint64_t)(ZIP_END_SIZE + ZIP_MAX_COMMENT)
                             ? r->size : (uint64_t)(ZIP_END_SIZE + ZIP_MAX_COMMENT);
    uint64_t tail_offset = r->size - tail_size;
    uint8_t *tail = (uint8_t *)malloc((size_t)tail_size);
    NkZipStatus status;
    bool found = false;
    bool signature_seen = false;
    size_t at = 0;
    if (!tail) return NK_ZIP_ERR_NO_MEMORY;
    status = zip_read_at(r, tail_offset, tail, (size_t)tail_size);
    if (status != NK_ZIP_OK) {
        free(tail);
        return status;
    }
    /* A signature in the last 21 bytes is an end record cut short: damaged,
       not "not a ZIP". */
    for (size_t pos = tail_size >= 4u ? (size_t)tail_size - 4u : 0u; tail_size >= 4u; --pos) {
        if (nk_read_le32(tail + pos) == ZIP_SIG_END) {
            signature_seen = true;
            if ((uint64_t)pos + ZIP_END_SIZE <= tail_size &&
                (uint64_t)pos + ZIP_END_SIZE + nk_read_le16(tail + pos + 20) == tail_size) {
                if (found) {
                    free(tail);
                    return NK_ZIP_ERR_END_RECORD;
                }
                found = true;
                at = pos;
            }
        }
        if (pos == 0) break;
    }
    if (found) {
        memcpy(record, tail + at, ZIP_END_SIZE);
        *end_offset = tail_offset + at;
    }
    free(tail);
    if (!found) return signature_seen ? NK_ZIP_ERR_END_RECORD : NK_ZIP_ERR_NOT_ZIP;
    return NK_ZIP_OK;
}

static int zip_entry_offset_compare(const void *a, const void *b) {
    NK_SORT_COMPARE_COUNT();
    const ZipEntry *const *x = (const ZipEntry *const *)a;
    const ZipEntry *const *y = (const ZipEntry *const *)b;
    return ((*x)->local_offset > (*y)->local_offset) - ((*x)->local_offset < (*y)->local_offset);
}

static NkZipStatus zip_reader_parse(NkZipReader *r, NkZipError *err) {
    uint8_t end[ZIP_END_SIZE];
    uint64_t end_offset = 0;
    uint16_t disk, central_disk, disk_entries, total_entries;
    uint32_t central_size, central_offset;
    uint8_t *central = NULL;
    ZipNameRef *refs = NULL;
    ZipEntry **by_offset = NULL;
    uint64_t previous_end = 0u;
    NkZipStatus status;
    size_t at = 0;

    if (r->size < ZIP_END_SIZE) return zip_fail(err, NK_ZIP_ERR_NOT_ZIP, NULL, 0);
    if (r->size > zip_max_archive_bytes(r)) return zip_fail(err, NK_ZIP_ERR_TOO_LARGE, NULL, 0);
    status = zip_find_end(r, &end_offset, end);
    if (status != NK_ZIP_OK) return zip_fail(err, status, NULL, 0);
    disk = nk_read_le16(end + 4);
    central_disk = nk_read_le16(end + 6);
    disk_entries = nk_read_le16(end + 8);
    total_entries = nk_read_le16(end + 10);
    central_size = nk_read_le32(end + 12);
    central_offset = nk_read_le32(end + 16);
    /* APPNOTE 4.4.1.4: these values say "look in the ZIP64 record". */
    if (disk == 0xFFFFu || central_disk == 0xFFFFu || disk_entries == 0xFFFFu ||
        total_entries == 0xFFFFu || central_size == 0xFFFFFFFFu ||
        central_offset == 0xFFFFFFFFu) {
        return zip_fail(err, NK_ZIP_ERR_ZIP64, NULL, 0);
    }
    if (disk != 0u || central_disk != 0u || disk_entries != total_entries) {
        return zip_fail(err, NK_ZIP_ERR_MULTI_DISK, NULL, 0);
    }
    const size_t comment_size = nk_read_le16(end + 20);
    if (comment_size > 0u && comment_size <= NK_ZIP_MAX_COMMENT) {
        r->comment = (char *)calloc(comment_size + 1u, 1u);
        if (!r->comment) return zip_fail(err, NK_ZIP_ERR_NO_MEMORY, NULL, 0);
        status = zip_read_at(r, end_offset + ZIP_END_SIZE, r->comment, comment_size);
        if (status != NK_ZIP_OK) return zip_fail(err, status, NULL, 0);
        if (strlen(r->comment) != comment_size) r->comment[0] = '\0';
    }
    if (total_entries > r->max_entries) {
        return zip_fail(err, NK_ZIP_ERR_TOO_MANY_ENTRIES, NULL, 0);
    }
    if ((uint64_t)central_offset + central_size != end_offset) {
        /* A ZIP64 end record and locator sit between the two. */
        uint8_t sig[4];
        if (end_offset >= ZIP_ZIP64_LOCATOR_SIZE &&
            zip_read_at(r, end_offset - ZIP_ZIP64_LOCATOR_SIZE, sig, sizeof(sig)) == NK_ZIP_OK &&
            nk_read_le32(sig) == ZIP_SIG_ZIP64_LOCATOR) {
            return zip_fail(err, NK_ZIP_ERR_ZIP64, NULL, 0);
        }
        return zip_fail(err, NK_ZIP_ERR_CENTRAL_DIRECTORY, NULL, 0);
    }
    if (central_size > NK_ZIP_MAX_CENTRAL_BYTES ||
        (uint64_t)central_size < (uint64_t)total_entries * ZIP_CENTRAL_SIZE) {
        return zip_fail(err, NK_ZIP_ERR_CENTRAL_DIRECTORY, NULL, 0);
    }
    central = (uint8_t *)malloc((size_t)central_size + 1u);
    r->entries = (ZipEntry *)calloc(total_entries ? total_entries : 1u, sizeof(ZipEntry));
    refs = (ZipNameRef *)calloc(total_entries ? total_entries : 1u, sizeof(ZipNameRef));
    by_offset = (ZipEntry **)calloc(total_entries ? total_entries : 1u, sizeof(ZipEntry *));
    if (r->entries) r->slots = total_entries;
    if (!central || !r->entries || !refs || !by_offset) {
        status = zip_fail(err, NK_ZIP_ERR_NO_MEMORY, NULL, 0);
        goto done;
    }
    status = zip_read_at(r, central_offset, central, central_size);
    if (status != NK_ZIP_OK) {
        status = zip_fail(err, status, NULL, 0);
        goto done;
    }

    /* The central directory, entry by entry. */
    for (size_t i = 0; i < total_entries; ++i) {
        const uint8_t *h;
        uint16_t flags, method, name_size, extra_size, comment_size, start_disk;
        uint32_t crc, packed, size, local;
        size_t record;
        bool zip64 = false;
        bool folder = false;
        ZipEntry *e = &r->entries[i];
        if ((size_t)central_size - at < ZIP_CENTRAL_SIZE) {
            status = zip_fail(err, NK_ZIP_ERR_CENTRAL_DIRECTORY, NULL, 0);
            goto done;
        }
        h = central + at;
        if (nk_read_le32(h) != ZIP_SIG_CENTRAL) {
            status = zip_fail(err, NK_ZIP_ERR_CENTRAL_DIRECTORY, NULL, 0);
            goto done;
        }
        flags = nk_read_le16(h + 8);
        method = nk_read_le16(h + 10);
        crc = nk_read_le32(h + 16);
        packed = nk_read_le32(h + 20);
        size = nk_read_le32(h + 24);
        name_size = nk_read_le16(h + 28);
        extra_size = nk_read_le16(h + 30);
        comment_size = nk_read_le16(h + 32);
        start_disk = nk_read_le16(h + 34);
        local = nk_read_le32(h + 42);
        record = (size_t)ZIP_CENTRAL_SIZE + name_size + extra_size + comment_size;
        if ((size_t)central_size - at < record) {
            status = zip_fail(err, NK_ZIP_ERR_CENTRAL_DIRECTORY, NULL, 0);
            goto done;
        }
        {
            const char *name = (const char *)(h + ZIP_CENTRAL_SIZE);
            NkZipStatus named = nk_zip_check_name(name, name_size, &folder);
            if (named != NK_ZIP_OK) {
                status = zip_fail(err, named, name, name_size);
                goto done;
            }
            e->name = (char *)malloc((size_t)name_size + 1u);
            if (!e->name) {
                status = zip_fail(err, NK_ZIP_ERR_NO_MEMORY, NULL, 0);
                goto done;
            }
            memcpy(e->name, name, name_size);
            e->name[name_size] = '\0';
            e->name_size = name_size;
        }
        if (!zip_extra_scan(h + ZIP_CENTRAL_SIZE + name_size, extra_size, &zip64)) {
            status = zip_fail(err, NK_ZIP_ERR_CENTRAL_DIRECTORY, e->name, e->name_size);
            goto done;
        }
        if (zip64 || packed == 0xFFFFFFFFu || size == 0xFFFFFFFFu || local == 0xFFFFFFFFu ||
            start_disk == 0xFFFFu) {
            status = zip_fail(err, NK_ZIP_ERR_ZIP64, e->name, e->name_size);
            goto done;
        }
        if (start_disk != 0u) {
            status = zip_fail(err, NK_ZIP_ERR_MULTI_DISK, e->name, e->name_size);
            goto done;
        }
        status = zip_check_flags(r, flags, method);
        if (status != NK_ZIP_OK) {
            status = zip_fail(err, status, e->name, e->name_size);
            goto done;
        }
        if ((method == ZIP_METHOD_STORED && packed != size) || (folder && size != 0u)) {
            status = zip_fail(err, NK_ZIP_ERR_SIZE_MISMATCH, e->name, e->name_size);
            goto done;
        }
        /* DEFLATE never needs much more room than the data: stored blocks cost 5 bytes in 65,535.
           A packed size far above the unpacked one is padding (empty blocks, bytes after the end)
           that would be read whole for nothing, so it is refused. */
        if (method == ZIP_METHOD_DEFLATE && (uint64_t)packed > (uint64_t)size + size / 8u + 64u) {
            status = zip_fail(err, NK_ZIP_ERR_SIZE_MISMATCH, e->name, e->name_size);
            goto done;
        }
        if (folder && crc != 0u) {
            status = zip_fail(err, NK_ZIP_ERR_CRC, e->name, e->name_size);
            goto done;
        }
        r->total += size;
        if (r->total > r->max_total) {
            status = zip_fail(err, NK_ZIP_ERR_TOO_LARGE, e->name, e->name_size);
            goto done;
        }
        e->flags = flags;
        e->method = method;
        e->crc = crc;
        e->size = size;
        e->packed = packed;
        e->local_offset = local;
        e->folder = folder;
#ifndef NK_ZIP_NO_HOST_IO
        e->write_ticks = zip_ntfs_find(h + ZIP_CENTRAL_SIZE + name_size, extra_size);
#endif
        refs[i].name = e->name;
        refs[i].size = folder ? (size_t)name_size - 1u : name_size;
        refs[i].folder = folder;
        r->count = i + 1;
        at += record;
    }
    if (at != central_size) {
        status = zip_fail(err, NK_ZIP_ERR_CENTRAL_DIRECTORY, NULL, 0);
        goto done;
    }
    status = zip_names_distinct(refs, r->count, err);
    if (status != NK_ZIP_OK) goto done;

    /* Each local header against its central entry, in file order. No two
       entries share bytes: an entry whose header starts before the previous
       one's data ends is refused before its header is read, so however far
       the headers' fields claim to reach, no byte of the file is read twice. */
    for (size_t i = 0; i < r->count; ++i) by_offset[i] = &r->entries[i];
    if (r->count > 1) {
        nk_zip_sort(by_offset, r->count, sizeof(by_offset[0]), zip_entry_offset_compare);
    }
    for (size_t i = 0; i < r->count; ++i) {
        ZipEntry *e = by_offset[i];
        uint8_t h[ZIP_LOCAL_SIZE];
        uint8_t *tail;
        uint16_t name_size, extra_size;
        uint64_t header_end;
        bool zip64 = false;
        if (e->local_offset < previous_end) {
            status = zip_fail(err, NK_ZIP_ERR_OVERLAP, e->name, e->name_size);
            goto done;
        }
        if ((uint64_t)e->local_offset + ZIP_LOCAL_SIZE > central_offset) {
            status = zip_fail(err, NK_ZIP_ERR_OFFSET, e->name, e->name_size);
            goto done;
        }
        status = zip_read_at(r, e->local_offset, h, sizeof(h));
        if (status != NK_ZIP_OK) {
            status = zip_fail(err, status, e->name, e->name_size);
            goto done;
        }
        if (nk_read_le32(h) != ZIP_SIG_LOCAL) {
            status = zip_fail(err, NK_ZIP_ERR_LOCAL_MISMATCH, e->name, e->name_size);
            goto done;
        }
        name_size = nk_read_le16(h + 26);
        extra_size = nk_read_le16(h + 28);
        header_end = (uint64_t)e->local_offset + ZIP_LOCAL_SIZE + name_size + extra_size;
        if (header_end > central_offset) {
            status = zip_fail(err, NK_ZIP_ERR_OFFSET, e->name, e->name_size);
            goto done;
        }
        {
            NkZipStatus local_flags = zip_check_flags(r, nk_read_le16(h + 6), nk_read_le16(h + 8));
            if (local_flags != NK_ZIP_OK) {
                status = zip_fail(err, local_flags, e->name, e->name_size);
                goto done;
            }
        }
        /* With a data descriptor the local header may leave the CRC and both
           sizes zero (APPNOTE 4.4.4, bit 3); the central entry has them. */
        if (nk_read_le16(h + 6) != e->flags || nk_read_le16(h + 8) != e->method ||
            name_size != e->name_size ||
            (!((e->flags & ZIP_FLAG_DESCRIPTOR) && nk_read_le32(h + 14) == 0u &&
               nk_read_le32(h + 18) == 0u && nk_read_le32(h + 22) == 0u) &&
             (nk_read_le32(h + 14) != e->crc || nk_read_le32(h + 18) != e->packed ||
              nk_read_le32(h + 22) != e->size))) {
            status = zip_fail(err, NK_ZIP_ERR_LOCAL_MISMATCH, e->name, e->name_size);
            goto done;
        }
        tail = (uint8_t *)malloc((size_t)name_size + extra_size + 1u);
        if (!tail) {
            status = zip_fail(err, NK_ZIP_ERR_NO_MEMORY, NULL, 0);
            goto done;
        }
        status = zip_read_at(r, (uint64_t)e->local_offset + ZIP_LOCAL_SIZE, tail,
                             (size_t)name_size + extra_size);
        if (status == NK_ZIP_OK && memcmp(tail, e->name, name_size) != 0) {
            status = NK_ZIP_ERR_LOCAL_MISMATCH;
        }
        if (status == NK_ZIP_OK && !zip_extra_scan(tail + name_size, extra_size, &zip64)) {
            status = NK_ZIP_ERR_LOCAL_MISMATCH;
        }
        if (status == NK_ZIP_OK && zip64) status = NK_ZIP_ERR_ZIP64;
        free(tail);
        if (status != NK_ZIP_OK) {
            status = zip_fail(err, status, e->name, e->name_size);
            goto done;
        }
        e->data_offset = header_end;
        if (header_end + e->packed > central_offset) {
            status = zip_fail(err, NK_ZIP_ERR_OFFSET, e->name, e->name_size);
            goto done;
        }
        previous_end = header_end + e->packed;
    }
    status = zip_ok(err);
done:
    free(central);
    free(refs);
    free(by_offset);
    return status;
}

static NkZipStatus zip_reader_start(NkZipReader *r, NkZipReader **out,
                                    const NkZipReadOptions *options, NkZipError *err) {
    NkZipStatus status;
    r->max_entries = NK_ZIP_MAX_ENTRIES;
    r->max_total = NK_ZIP_MAX_TOTAL_BYTES;
    if (options) {
        if (options->max_entries) {
            r->max_entries = options->max_entries < NK_ZIP_READ_MAX_ENTRIES
                                 ? options->max_entries : NK_ZIP_READ_MAX_ENTRIES;
        }
        if (options->max_total_bytes) r->max_total = options->max_total_bytes;
        r->deflate = options->deflate;
        r->descriptor = options->data_descriptor;
    }
    r->chunk = (uint8_t *)malloc(ZIP_CHUNK);
    if (!r->chunk) {
        nk_zip_reader_close(r);
        return zip_fail(err, NK_ZIP_ERR_NO_MEMORY, NULL, 0);
    }
    status = zip_reader_parse(r, err);
    if (status != NK_ZIP_OK) {
        nk_zip_reader_close(r);
        return status;
    }
    *out = r;
    return NK_ZIP_OK;
}

NkZipStatus nk_zip_reader_open_memory(NkZipReader **out, const void *data, size_t size,
                                      NkZipError *err) {
    return nk_zip_reader_open_memory_with(out, data, size, NULL, err);
}

NkZipStatus nk_zip_reader_open_memory_with(NkZipReader **out, const void *data, size_t size,
                                           const NkZipReadOptions *options, NkZipError *err) {
    NkZipReader *r;
    if (!out) return zip_fail(err, NK_ZIP_ERR_ARGUMENT, NULL, 0);
    *out = NULL;
    if (!data && size) return zip_fail(err, NK_ZIP_ERR_ARGUMENT, NULL, 0);
    if (size < ZIP_END_SIZE) return zip_fail(err, NK_ZIP_ERR_NOT_ZIP, NULL, 0);
    r = (NkZipReader *)calloc(1, sizeof(*r));
    if (!r) return zip_fail(err, NK_ZIP_ERR_NO_MEMORY, NULL, 0);
    r->mem = (const uint8_t *)data;
    r->size = size;
    return zip_reader_start(r, out, options, err);
}

size_t nk_zip_reader_count(const NkZipReader *reader) { return reader ? reader->count : 0; }

bool nk_zip_reader_entry(const NkZipReader *reader, size_t index, NkZipEntryInfo *out) {
    if (!reader || !out || index >= reader->count) return false;
    out->name = reader->entries[index].name;
    out->size = reader->entries[index].size;
    out->crc32 = reader->entries[index].crc;
    out->is_folder = reader->entries[index].folder;
    out->deflated = reader->entries[index].method == ZIP_METHOD_DEFLATE;
    out->packed_size = reader->entries[index].packed;
    return true;
}

/* Streams one entry's data through `sink` (when given) and checks its CRC-32. */
typedef bool (*ZipSink)(void *ctx, const uint8_t *data, size_t size);

/* A DEFLATE entry, unpacked whole; its CRC is checked before the sink sees a
   byte. With `into` (at least the entry's size), it is unpacked there instead,
   with no buffer of its own and no sink: the caller's buffer, the packed bytes
   and nothing more are held at once. */
static NkZipStatus zip_inflate_entry(NkZipReader *r, const ZipEntry *e, ZipSink sink, void *ctx,
                                     uint8_t *into, NkZipError *err) {
    uint8_t *packed;
    uint8_t *plain = NULL;
    size_t plain_size = 0;
    NkZipStatus status;
    int rc;
    if (e->packed == 0u && e->size == 0u) {
        /* No stream at all for an empty file: nothing to unpack. */
        return e->crc == 0u ? NK_ZIP_OK : zip_fail(err, NK_ZIP_ERR_CRC, e->name, e->name_size);
    }
    packed = (uint8_t *)malloc(e->packed ? (size_t)e->packed : 1u);
    if (!packed) return zip_fail(err, NK_ZIP_ERR_NO_MEMORY, e->name, e->name_size);
    status = zip_read_at(r, e->data_offset, packed, e->packed);
    if (status != NK_ZIP_OK) {
        free(packed);
        return zip_fail(err, status, e->name, e->name_size);
    }
    /* The declared size bounds the output: a stream that runs past it stops there. */
    if (into) {
        rc = nk_psp_inflate_raw_into(packed, e->packed, into, (size_t)e->size, &plain_size, NULL,
                                     NULL, 0);
    } else {
        rc = nk_psp_inflate_raw(packed, e->packed, &plain, &plain_size, e->size,
                                e->size ? (size_t)e->size : 1u, NULL, 0);
    }
    free(packed);
    if (rc != NK_INFLATE_OK) {
        status = rc == NK_INFLATE_ERR_MEMORY     ? NK_ZIP_ERR_NO_MEMORY
                 : rc == NK_INFLATE_ERR_OVERFLOW ? NK_ZIP_ERR_SIZE_MISMATCH
                                                 : NK_ZIP_ERR_INFLATE;
        return zip_fail(err, status, e->name, e->name_size);
    }
    if (plain_size != e->size) status = NK_ZIP_ERR_SIZE_MISMATCH;
    else if (zip_crc_update(0u, into ? into : plain, plain_size) != e->crc) status = NK_ZIP_ERR_CRC;
    else if (sink && plain_size && !sink(ctx, plain, plain_size)) status = NK_ZIP_ERR_IO;
    free(plain);
    return status == NK_ZIP_OK ? NK_ZIP_OK : zip_fail(err, status, e->name, e->name_size);
}

static NkZipStatus zip_stream_entry(NkZipReader *r, const ZipEntry *e, ZipSink sink, void *ctx,
                                    NkZipError *err) {
    uint64_t left = e->size;
    uint64_t at = e->data_offset;
    uint32_t crc = 0;
    if (!zip_reader_goes_on(r, 0u))
        return zip_fail(err, NK_ZIP_ERR_STOPPED, e->name, e->name_size);
    if (e->method == ZIP_METHOD_DEFLATE) return zip_inflate_entry(r, e, sink, ctx, NULL, err);
    while (left > 0) {
        size_t n = left > ZIP_CHUNK ? ZIP_CHUNK : (size_t)left;
        NkZipStatus status = zip_read_at(r, at, r->chunk, n);
        if (status != NK_ZIP_OK) return zip_fail(err, status, e->name, e->name_size);
        crc = zip_crc_update(crc, r->chunk, n);
        if (sink && !sink(ctx, r->chunk, n)) {
            return zip_fail(err, NK_ZIP_ERR_IO, e->name, e->name_size);
        }
        if (!zip_reader_goes_on(r, n))
            return zip_fail(err, NK_ZIP_ERR_STOPPED, e->name, e->name_size);
        at += n;
        left -= n;
    }
    if (crc != e->crc) return zip_fail(err, NK_ZIP_ERR_CRC, e->name, e->name_size);
    return NK_ZIP_OK;
}

NkZipStatus nk_zip_reader_verify(NkZipReader *reader, NkZipError *err) {
    if (!reader) return zip_fail(err, NK_ZIP_ERR_ARGUMENT, NULL, 0);
    for (size_t i = 0; i < reader->count; ++i) {
        NkZipStatus status = zip_stream_entry(reader, &reader->entries[i], NULL, NULL, err);
        if (status != NK_ZIP_OK) return status;
    }
    return zip_ok(err);
}

typedef struct {
    uint8_t *out;
    size_t at;
} ZipBufferSink;

static bool zip_buffer_sink(void *ctx, const uint8_t *data, size_t size) {
    ZipBufferSink *sink = (ZipBufferSink *)ctx;
    memcpy(sink->out + sink->at, data, size);
    sink->at += size;
    return true;
}

NkZipStatus nk_zip_reader_read(NkZipReader *reader, size_t index, void *buf, size_t cap,
                               NkZipError *err) {
    ZipBufferSink sink;
    NkZipStatus status;
    if (!reader || index >= reader->count || (!buf && reader->entries[index].size)) {
        return zip_fail(err, NK_ZIP_ERR_ARGUMENT, NULL, 0);
    }
    if (cap < reader->entries[index].size) return zip_fail(err, NK_ZIP_ERR_ARGUMENT, NULL, 0);
    sink.out = (uint8_t *)buf;
    sink.at = 0;
    if (reader->entries[index].method == ZIP_METHOD_DEFLATE) {
        status = zip_inflate_entry(reader, &reader->entries[index], NULL, NULL, (uint8_t *)buf, err);
    } else {
        status = zip_stream_entry(reader, &reader->entries[index], zip_buffer_sink, &sink, err);
    }
    return status == NK_ZIP_OK ? zip_ok(err) : status;
}

void nk_zip_reader_close(NkZipReader *reader) {
    if (!reader) return;
    /* Every slot, so a name copied for an entry that was then refused goes too. */
    for (size_t i = 0; reader->entries && i < reader->slots; ++i) free(reader->entries[i].name);
#ifndef NK_ZIP_NO_HOST_IO
    if (reader->file) fclose(reader->file);
#endif
    free(reader->entries);
    free(reader->comment);
    free(reader->chunk);
    free(reader);
}

const char *nk_zip_reader_comment(const NkZipReader *reader) {
    return reader && reader->comment ? reader->comment : "";
}

#ifndef NK_ZIP_NO_HOST_IO

/* ---- Host folders and the disk ---- */

static NkZipStatus zip_fail_host(NkZipError *err, NkZipStatus status, const char *name,
                                 size_t name_size, int os_error) {
    zip_fail(err, status, name, name_size);
    if (err) err->os_error = os_error;
    return status;
}

#if defined(NK_SAVES_TEST_SEAMS)
static unsigned s_seam_calls[NK_ZIP_SEAM_COUNT];
static unsigned s_seam_fail_at[NK_ZIP_SEAM_COUNT];

void nk_zip_test_fail(NkZipSeam seam, unsigned nth) {
    if ((unsigned)seam >= (unsigned)NK_ZIP_SEAM_COUNT) return;
    s_seam_fail_at[seam] = nth;
    s_seam_calls[seam] = 0;
}

unsigned nk_zip_test_calls(NkZipSeam seam) {
    return (unsigned)seam < (unsigned)NK_ZIP_SEAM_COUNT ? s_seam_calls[seam] : 0u;
}

void (*g_nk_zip_test_before_confirm)(void);

void nk_zip_test_reset(void) {
    memset(s_seam_calls, 0, sizeof(s_seam_calls));
    memset(s_seam_fail_at, 0, sizeof(s_seam_fail_at));
}

static bool zip_seam(NkZipSeam seam) {
    unsigned n = ++s_seam_calls[seam];
    return s_seam_fail_at[seam] == NK_ZIP_TEST_EVERY ||
           (s_seam_fail_at[seam] != 0u && n == s_seam_fail_at[seam]);
}
#else
#define zip_seam(seam) false
#endif

/* nk_platform_list_dir_counted: *skipped counts what a backup would leave out. */
static bool zip_list_folder(const char *folder, NkDirEntryFn fn, void *ctx, size_t *skipped) {
    *skipped = 0;
    if (zip_seam(NK_ZIP_SEAM_LIST_FAIL)) return false;
    if (!nk_platform_list_dir_counted(folder, fn, ctx, skipped)) return false;
    if (zip_seam(NK_ZIP_SEAM_LIST_SKIP)) ++*skipped;
    return true;
}

/* A written file's bytes on the disk, not only in a cache: a backup is kept,
   and the saves it holds may be deleted, only once it is. */
static bool zip_sync_file(FILE *f) {
    if (zip_seam(NK_ZIP_SEAM_SYNC_FAIL)) {
        errno = ENOSPC;
        return false;
    }
    return nk_platform_sync_file(f);
}

/* Each folder from path's own up to and including `top` keeps its new entry
   on the disk (nk_platform_sync_dir). */
static bool zip_sync_folders(const char *path, size_t top_length) {
    char folder[NK_ZIP_MAX_NAME_BYTES + 4096];
    size_t n = strlen(path);
    char sep = nk_platform_path_separator();
    if (n >= sizeof(folder)) return false;
    memcpy(folder, path, n + 1u);
    while (n > top_length) {
        while (n > top_length && folder[n - 1u] != sep) --n;
        if (n <= top_length) break;
        folder[--n] = '\0';
        if (!nk_platform_sync_dir(folder)) return false;
    }
    return true;
}

static bool zip_note_any(const char *name, bool is_dir, void *ctx) {
    (void)name;
    (void)is_dir;
    *(bool *)ctx = true;
    return false;
}

NkZipFolderState nk_zip_folder_state(const char *folder) {
    bool any = false;
    size_t skipped = 0;
    if (!folder || !folder[0]) return NK_ZIP_FOLDER_UNREADABLE;
    if (!zip_list_folder(folder, zip_note_any, &any, &skipped)) return NK_ZIP_FOLDER_UNREADABLE;
    return (any || skipped > 0u) ? NK_ZIP_FOLDER_HAS_ENTRIES : NK_ZIP_FOLDER_EMPTY;
}

/* ---- Reader: files and extraction ---- */

NkZipStatus nk_zip_reader_open_file(NkZipReader **out, const char *path, NkZipError *err) {
    return nk_zip_reader_open_file_with(out, path, NULL, err);
}

NkZipStatus nk_zip_reader_open_file_with(NkZipReader **out, const char *path,
                                         const NkZipReadOptions *options, NkZipError *err) {
    FILE *file;
    if (!out) return zip_fail(err, NK_ZIP_ERR_ARGUMENT, NULL, 0);
    *out = NULL;
    if (!path || !path[0]) return zip_fail(err, NK_ZIP_ERR_ARGUMENT, NULL, 0);
    file = nk_fopen_utf8(path, "rb");
    if (!file) return zip_fail_host(err, NK_ZIP_ERR_IO, NULL, 0,
                                    nk_platform_last_stream_error());
    return nk_zip_reader_open_stream_with(out, file, options, err);
}

NkZipStatus nk_zip_reader_open_stream_with(NkZipReader **out, FILE *file,
                                           const NkZipReadOptions *options, NkZipError *err) {
    NkZipReader *r;
    int64_t size;
    if (!out || !file) {
        if (file) fclose(file);
        if (out) *out = NULL;
        return zip_fail(err, NK_ZIP_ERR_ARGUMENT, NULL, 0);
    }
    *out = NULL;
    r = (NkZipReader *)calloc(1, sizeof(*r));
    if (!r) {
        fclose(file);
        return zip_fail(err, NK_ZIP_ERR_NO_MEMORY, NULL, 0);
    }
    r->file = file;
    if (nk_fseek64(r->file, 0, SEEK_END) != 0 || (size = nk_ftell64(r->file)) < 0) {
        const int os_error = nk_platform_last_stream_error();
        nk_zip_reader_close(r);
        return zip_fail_host(err, NK_ZIP_ERR_IO, NULL, 0, os_error);
    }
    r->size = (uint64_t)size;
    if (r->size < ZIP_END_SIZE) {
        nk_zip_reader_close(r);
        return zip_fail(err, NK_ZIP_ERR_NOT_ZIP, NULL, 0);
    }
    return zip_reader_start(r, out, options, err);
}

static bool zip_file_sink(void *ctx, const uint8_t *data, size_t size) {
    return fwrite(data, 1, size, (FILE *)ctx) == size;
}

/* folder + the entry's name, '/' turned into the host separator, without a
   folder entry's trailing one. */
static bool zip_host_path(const char *folder, const ZipEntry *e, char *out, size_t cap) {
    char sep = nk_platform_path_separator();
    size_t name_size = e->folder ? (size_t)e->name_size - 1u : e->name_size;
    int n = snprintf(out, cap, "%s%c%.*s", folder, sep, (int)name_size, e->name);
    if (n <= 0 || (size_t)n >= cap) return false;
    for (char *p = out + strlen(folder) + 1; *p; ++p) {
        if (*p == '/') *p = sep;
    }
    return true;
}

void nk_zip_reader_watch(NkZipReader *reader, const NkZipWatch *watch) {
    if (reader) reader->watch = watch;
}

NkZipStatus nk_zip_reader_extract(NkZipReader *reader, const char *folder, NkZipError *err) {
    char path[NK_ZIP_MAX_NAME_BYTES + 4096];
    NkZipStatus status;
    if (!reader || !folder || !folder[0]) return zip_fail(err, NK_ZIP_ERR_ARGUMENT, NULL, 0);
    if (!nk_platform_dir_exists(folder)) return zip_fail(err, NK_ZIP_ERR_IO, NULL, 0);
    /* Every checksum before the first byte is written. */
    status = nk_zip_reader_verify(reader, err);
    if (status != NK_ZIP_OK) return status;
    for (size_t i = 0; i < reader->count; ++i) {
        const ZipEntry *e = &reader->entries[i];
        FILE *f;
        char *cut;
        if (!zip_go_on(reader->watch, 0u))
            return zip_fail(err, NK_ZIP_ERR_STOPPED, e->name, e->name_size);
        if (!zip_host_path(folder, e, path, sizeof(path))) {
            return zip_fail(err, NK_ZIP_ERR_NAME_TOO_LONG, e->name, e->name_size);
        }
        if (e->folder) {
            if (!nk_platform_mkdir_p(path) || !zip_sync_folders(path, strlen(folder))) {
                return zip_fail(err, NK_ZIP_ERR_IO, e->name, e->name_size);
            }
            continue;
        }
        cut = strrchr(path, nk_platform_path_separator());
        if (cut && cut > path + strlen(folder)) {
            *cut = '\0';
            bool made = nk_platform_mkdir_p(path);
            *cut = nk_platform_path_separator();
            if (!made) return zip_fail(err, NK_ZIP_ERR_IO, e->name, e->name_size);
        }
        if (!nk_platform_path_missing(path)) {
            return zip_fail(err, NK_ZIP_ERR_EXISTS, e->name, e->name_size);
        }
        f = nk_fopen_utf8(path, "wb");
        if (!f) return zip_fail(err, NK_ZIP_ERR_IO, e->name, e->name_size);
        status = zip_stream_entry(reader, e, zip_file_sink, f, err);
        /* The save's date, which the game's list shows and sorts by (#5626). Where the file
           system takes no such time, only the date is lost; a write that fails here still
           fails the sync below. */
        if (status == NK_ZIP_OK && e->write_ticks != 0u) {
            (void)nk_platform_set_file_write_time(f, zip_ntfs_time(e->write_ticks));
        }
        if (status == NK_ZIP_OK &&
            (zip_seam(NK_ZIP_SEAM_EXTRACT_FAIL) || !zip_sync_file(f))) {
            status = zip_fail(err, NK_ZIP_ERR_IO, e->name, e->name_size);
        }
        if (fclose(f) != 0 && status == NK_ZIP_OK) {
            status = zip_fail(err, NK_ZIP_ERR_IO, e->name, e->name_size);
        }
        if (status == NK_ZIP_OK && !zip_sync_folders(path, strlen(folder))) {
            status = zip_fail(err, NK_ZIP_ERR_IO, e->name, e->name_size);
        }
        if (status != NK_ZIP_OK) return status;
    }
    return zip_ok(err);
}

/* ---- Writer ---- */

typedef struct {
    char *name;
    uint16_t name_size;
    uint16_t flags;
    uint32_t crc;
    uint32_t size;
    uint32_t offset;
    uint64_t write_ticks;    /* zip_ntfs_ticks; 0: no time is written */
    bool folder;
} ZipWriterEntry;

struct NkZipWriter {
    FILE *file;
    char *path;
    uint16_t dos_date;
    uint16_t dos_time;
    ZipWriterEntry *entries;
    size_t count;
    size_t capacity;
    uint64_t total;
    uint64_t offset;
    NkZipStatus failed;      /* the first failure; every later call returns it */
    NkZipOutput failed_output;
    int failed_os_error;
    char failed_entry[160];
    const NkZipWatch *watch; /* nk_zip_write_watched, or NULL */
    const char *comment;     /* the same */
    uint8_t *chunk;
};

static NkZipStatus zip_writer_note(NkZipWriter *w, NkZipError *err, const NkZipError *failure) {
    if (w && w->failed == NK_ZIP_OK) {
        w->failed = failure->status;
        w->failed_output = failure->output;
        w->failed_os_error = failure->os_error;
        memcpy(w->failed_entry, failure->entry, sizeof(w->failed_entry));
    }
    if (err) *err = *failure;
    return failure->status;
}

static NkZipStatus zip_writer_fail(NkZipWriter *w, NkZipError *err, NkZipStatus status,
                                   const char *name, size_t name_size) {
    NkZipError local;
    zip_fail(&local, status, name, name_size);
    if (status == NK_ZIP_ERR_IO) local.os_error = nk_platform_last_stream_error();
    return zip_writer_note(w, err, &local);
}

/* The archive's own file could not be made or written: called right after the call that failed,
   while the stream's error still says why. */
static NkZipStatus zip_output_fail(NkZipWriter *w, NkZipError *err, const char *name,
                                   size_t name_size) {
    const int os_error = nk_platform_last_stream_error();
    const bool full = nk_platform_os_error_is_disk_full(os_error);
    NkZipError local;
    zip_fail(&local, NK_ZIP_ERR_IO, name, name_size);
    local.output = full ? NK_ZIP_OUTPUT_FULL : NK_ZIP_OUTPUT_FAILED;
    local.os_error = os_error;
    return zip_writer_note(w, err, &local);
}

/* The writer's first failure again, for a call after it. */
static NkZipStatus zip_writer_failed(const NkZipWriter *w, NkZipError *err) {
    if (err) {
        err->status = w->failed;
        err->output = w->failed_output;
        err->os_error = w->failed_os_error;
        memcpy(err->entry, w->failed_entry, sizeof(err->entry));
    }
    return w->failed;
}

NkZipStatus nk_zip_writer_open(NkZipWriter **out, const char *path, uint16_t dos_date,
                               uint16_t dos_time, NkZipError *err) {
    NkZipWriter *w;
    size_t path_size;
    if (!out) return zip_fail(err, NK_ZIP_ERR_ARGUMENT, NULL, 0);
    *out = NULL;
    if (!path || !path[0]) return zip_fail(err, NK_ZIP_ERR_ARGUMENT, NULL, 0);
    w = (NkZipWriter *)calloc(1, sizeof(*w));
    path_size = strlen(path) + 1u;
    if (!w || !(w->path = (char *)malloc(path_size)) || !(w->chunk = (uint8_t *)malloc(ZIP_CHUNK))) {
        if (w) {
            free(w->path);
            free(w);
        }
        return zip_fail(err, NK_ZIP_ERR_NO_MEMORY, NULL, 0);
    }
    memcpy(w->path, path, path_size);
    nk_platform_clear_stream_error();
    w->file = nk_fopen_utf8(path, "wb");
    if (!w->file) {
        NkZipStatus status = zip_output_fail(NULL, err, NULL, 0);
        free(w->chunk);
        free(w->path);
        free(w);
        return status;
    }
    w->dos_date = dos_date;
    w->dos_time = dos_time;
    *out = w;
    return zip_ok(err);
}

static bool zip_name_ascii(const char *name, size_t size) {
    for (size_t i = 0; i < size; ++i) {
        if ((unsigned char)name[i] >= 0x80u) return false;
    }
    return true;
}

/* A new entry after the name and count checks, with its local header written
   (CRC and size as given; add_file fixes them up afterwards). */
static NkZipStatus zip_writer_begin_entry(NkZipWriter *w, const char *name, size_t name_size,
                                          bool folder, uint32_t crc, uint32_t size,
                                          ZipWriterEntry **out, NkZipError *err) {
    ZipWriterEntry *e;
    uint8_t h[ZIP_LOCAL_SIZE];
    bool is_folder = false;
    NkZipStatus status;
    if (w->failed != NK_ZIP_OK) return zip_writer_failed(w, err);
    status = nk_zip_check_name(name, name_size, &is_folder);
    if (status == NK_ZIP_OK && is_folder != folder) status = NK_ZIP_ERR_ARGUMENT;
    if (status != NK_ZIP_OK) return zip_writer_fail(w, err, status, name, name_size);
    if (w->count >= NK_ZIP_MAX_ENTRIES) {
        return zip_writer_fail(w, err, NK_ZIP_ERR_TOO_MANY_ENTRIES, name, name_size);
    }
    if (w->offset + ZIP_LOCAL_SIZE + name_size + (uint64_t)size > 0xFFFFFFFFull) {
        return zip_writer_fail(w, err, NK_ZIP_ERR_TOO_LARGE, name, name_size);
    }
    if (w->count == w->capacity) {
        size_t capacity = w->capacity ? w->capacity * 2u : 64u;
        ZipWriterEntry *grown =
            (ZipWriterEntry *)realloc(w->entries, capacity * sizeof(ZipWriterEntry));
        if (!grown) return zip_writer_fail(w, err, NK_ZIP_ERR_NO_MEMORY, name, name_size);
        w->entries = grown;
        w->capacity = capacity;
    }
    e = &w->entries[w->count];
    memset(e, 0, sizeof(*e));
    e->name = (char *)malloc(name_size + 1u);
    if (!e->name) return zip_writer_fail(w, err, NK_ZIP_ERR_NO_MEMORY, name, name_size);
    memcpy(e->name, name, name_size);
    e->name[name_size] = '\0';
    e->name_size = (uint16_t)name_size;
    e->flags = zip_name_ascii(name, name_size) ? 0u : ZIP_FLAG_UTF8;
    e->crc = crc;
    e->size = size;
    e->offset = (uint32_t)w->offset;
    e->folder = folder;
    w->count++;
    wr32(h, ZIP_SIG_LOCAL);
    wr16(h + 4, ZIP_VERSION_STORED);
    wr16(h + 6, e->flags);
    wr16(h + 8, 0u);
    wr16(h + 10, w->dos_time);
    wr16(h + 12, w->dos_date);
    wr32(h + 14, crc);
    wr32(h + 18, size);
    wr32(h + 22, size);
    wr16(h + 26, (uint16_t)name_size);
    wr16(h + 28, 0u);
    if (fwrite(h, 1, sizeof(h), w->file) != sizeof(h) ||
        fwrite(name, 1, name_size, w->file) != name_size) {
        return zip_output_fail(w, err, name, name_size);
    }
    w->offset += ZIP_LOCAL_SIZE + name_size;
    *out = e;
    return NK_ZIP_OK;
}

NkZipStatus nk_zip_writer_add_folder(NkZipWriter *writer, const char *name, NkZipError *err) {
    char folder[NK_ZIP_MAX_NAME_BYTES + 2];
    size_t size;
    ZipWriterEntry *e;
    NkZipStatus status;
    if (!writer || !name) return zip_fail(err, NK_ZIP_ERR_ARGUMENT, NULL, 0);
    size = strlen(name);
    if (size > NK_ZIP_MAX_NAME_BYTES) {
        return zip_writer_fail(writer, err, NK_ZIP_ERR_NAME_TOO_LONG, name, size);
    }
    memcpy(folder, name, size);
    if (size == 0 || folder[size - 1] != '/') folder[size++] = '/';
    status = zip_writer_begin_entry(writer, folder, size, true, 0u, 0u, &e, err);
    return status == NK_ZIP_OK ? zip_ok(err) : status;
}

NkZipStatus nk_zip_writer_add_bytes(NkZipWriter *writer, const char *name, const void *data,
                                    size_t size, NkZipError *err) {
    ZipWriterEntry *e;
    NkZipStatus status;
    size_t name_size;
    if (!writer || !name || (!data && size)) return zip_fail(err, NK_ZIP_ERR_ARGUMENT, NULL, 0);
    name_size = strlen(name);
    if ((uint64_t)size > 0xFFFFFFFEull || writer->total + size > NK_ZIP_MAX_TOTAL_BYTES) {
        return zip_writer_fail(writer, err, NK_ZIP_ERR_TOO_LARGE, name, name_size);
    }
    status = zip_writer_begin_entry(writer, name, name_size, false,
                                    size ? zip_crc_update(0u,
                                                          (const uint8_t *)data, size)
                                         : 0u,
                                    (uint32_t)size, &e, err);
    if (status != NK_ZIP_OK) return status;
    if (size && fwrite(data, 1, size, writer->file) != size) {
        return zip_output_fail(writer, err, name, name_size);
    }
    writer->offset += size;
    writer->total += size;
    return zip_ok(err);
}

NkZipStatus nk_zip_writer_add_file(NkZipWriter *writer, const char *name, const char *host_path,
                                   NkZipError *err) {
    ZipWriterEntry *e;
    NkZipStatus status;
    FILE *in;
    size_t name_size;
    uint64_t size = 0;
    uint32_t crc = 0;
    uint8_t fix[12];
    if (!writer || !name || !host_path || !host_path[0]) {
        return zip_fail(err, NK_ZIP_ERR_ARGUMENT, NULL, 0);
    }
    name_size = strlen(name);
    status = zip_writer_begin_entry(writer, name, name_size, false, 0u, 0u, &e, err);
    if (status != NK_ZIP_OK) return status;
    in = nk_fopen_utf8(host_path, "rb");
    if (!in) return zip_writer_fail(writer, err, NK_ZIP_ERR_IO, name, name_size);
    {
        NkFileWriteTime when;
        if (nk_platform_file_write_time(in, &when)) e->write_ticks = zip_ntfs_ticks(when);
    }
    for (;;) {
        size_t got = fread(writer->chunk, 1, ZIP_CHUNK, in);
        if (got == 0) break;
        size += got;
        if (size > 0xFFFFFFFEull || writer->total + size > NK_ZIP_MAX_TOTAL_BYTES ||
            writer->offset + size > 0xFFFFFFFFull) {
            fclose(in);
            return zip_writer_fail(writer, err, NK_ZIP_ERR_TOO_LARGE, name, name_size);
        }
        crc = zip_crc_update(crc, writer->chunk, got);
        if (fwrite(writer->chunk, 1, got, writer->file) != got) {
            status = zip_output_fail(writer, err, name, name_size);
            fclose(in);
            return status;
        }
        if (!zip_go_on(writer->watch, got)) {
            fclose(in);
            return zip_writer_fail(writer, err, NK_ZIP_ERR_STOPPED, name, name_size);
        }
    }
    if (ferror(in)) {
        status = zip_writer_fail(writer, err, NK_ZIP_ERR_IO, name, name_size);
        fclose(in);
        return status;
    }
    fclose(in);
    /* The CRC and sizes go back into the local header (offset 14). */
    wr32(fix, crc);
    wr32(fix + 4, (uint32_t)size);
    wr32(fix + 8, (uint32_t)size);
    if (nk_fseek64(writer->file, (int64_t)e->offset + 14, SEEK_SET) != 0 ||
        fwrite(fix, 1, sizeof(fix), writer->file) != sizeof(fix) ||
        nk_fseek64(writer->file, 0, SEEK_END) != 0) {
        return zip_output_fail(writer, err, name, name_size);
    }
    e->crc = crc;
    e->size = (uint32_t)size;
    writer->offset += size;
    writer->total += size;
    return zip_ok(err);
}

static void zip_writer_free(NkZipWriter *w) {
    for (size_t i = 0; i < w->count; ++i) free(w->entries[i].name);
    free(w->entries);
    free(w->chunk);
    free(w->path);
    free(w);
}

void nk_zip_writer_discard(NkZipWriter *writer) {
    if (!writer) return;
    if (writer->file) fclose(writer->file);
    (void)nk_remove_utf8(writer->path);
    zip_writer_free(writer);
}

NkZipStatus nk_zip_writer_finish(NkZipWriter *writer, NkZipError *err) {
    ZipNameRef *refs;
    uint64_t central_offset;
    uint8_t h[ZIP_CENTRAL_SIZE];
    NkZipStatus status = NK_ZIP_OK;
    NkZipError local;
    if (!writer) return zip_fail(err, NK_ZIP_ERR_ARGUMENT, NULL, 0);
    if (writer->failed != NK_ZIP_OK) {
        status = zip_writer_failed(writer, err);
        nk_zip_writer_discard(writer);
        return status;
    }
    /* What the reader would refuse is not written. */
    refs = (ZipNameRef *)calloc(writer->count ? writer->count : 1u, sizeof(ZipNameRef));
    if (!refs) {
        nk_zip_writer_discard(writer);
        return zip_fail(err, NK_ZIP_ERR_NO_MEMORY, NULL, 0);
    }
    for (size_t i = 0; i < writer->count; ++i) {
        refs[i].name = writer->entries[i].name;
        refs[i].size = writer->entries[i].folder ? writer->entries[i].name_size - 1u
                                                 : writer->entries[i].name_size;
        refs[i].folder = writer->entries[i].folder;
    }
    status = zip_names_distinct(refs, writer->count, &local);
    free(refs);
    if (status != NK_ZIP_OK) {
        if (err) *err = local;
        nk_zip_writer_discard(writer);
        return status;
    }
    central_offset = writer->offset;
    for (size_t i = 0; i < writer->count && status == NK_ZIP_OK; ++i) {
        const ZipWriterEntry *e = &writer->entries[i];
        uint8_t times[ZIP_NTFS_FIELD_SIZE];
        const size_t extra_size = e->write_ticks != 0u ? sizeof(times) : 0u;
        zip_ntfs_field(times, e->write_ticks);
        wr32(h, ZIP_SIG_CENTRAL);
        wr16(h + 4, ZIP_VERSION_MADE_BY);
        wr16(h + 6, ZIP_VERSION_STORED);
        wr16(h + 8, e->flags);
        wr16(h + 10, 0u);
        wr16(h + 12, writer->dos_time);
        wr16(h + 14, writer->dos_date);
        wr32(h + 16, e->crc);
        wr32(h + 20, e->size);
        wr32(h + 24, e->size);
        wr16(h + 28, e->name_size);
        wr16(h + 30, (uint16_t)extra_size);
        wr16(h + 32, 0u);
        wr16(h + 34, 0u);
        wr16(h + 36, 0u);
        wr32(h + 38, e->folder ? ZIP_DOS_FOLDER : 0u);
        wr32(h + 42, e->offset);
        if (fwrite(h, 1, sizeof(h), writer->file) != sizeof(h) ||
            fwrite(e->name, 1, e->name_size, writer->file) != e->name_size ||
            fwrite(times, 1, extra_size, writer->file) != extra_size) {
            status = zip_output_fail(writer, err, e->name, e->name_size);
        }
        writer->offset += ZIP_CENTRAL_SIZE + e->name_size + extra_size;
    }
    if (status == NK_ZIP_OK && writer->offset > 0xFFFFFFFFull) {
        status = zip_fail(err, NK_ZIP_ERR_TOO_LARGE, NULL, 0);
    }
    if (status == NK_ZIP_OK) {
        uint8_t end[ZIP_END_SIZE];
        const size_t comment_size = writer->comment ? strlen(writer->comment) : 0u;
        wr32(end, ZIP_SIG_END);
        wr16(end + 4, 0u);
        wr16(end + 6, 0u);
        wr16(end + 8, (uint16_t)writer->count);
        wr16(end + 10, (uint16_t)writer->count);
        wr32(end + 12, (uint32_t)(writer->offset - central_offset));
        wr32(end + 16, (uint32_t)central_offset);
        wr16(end + 20, (uint16_t)comment_size);
        if (fwrite(end, 1, sizeof(end), writer->file) != sizeof(end) ||
            fwrite(comment_size ? writer->comment : "", 1, comment_size, writer->file) != comment_size) {
            status = zip_output_fail(writer, err, NULL, 0);
        }
    }
    if (status == NK_ZIP_OK && !zip_sync_file(writer->file)) {
        status = zip_output_fail(writer, err, NULL, 0);
    }
    if (status == NK_ZIP_OK) {
        int closed = fclose(writer->file);
        writer->file = NULL;
        if (closed != 0) status = zip_output_fail(writer, err, NULL, 0);
    }
    if (status != NK_ZIP_OK) {
        nk_zip_writer_discard(writer);
        return status;
    }
    zip_writer_free(writer);
    return zip_ok(err);
}

/* ---- Writing a folder ---- */

typedef struct {
    char *name;
    bool folder;
} ZipListed;

typedef struct {
    ZipListed *items;
    size_t count;
    size_t capacity;
    bool failed;
} ZipListing;

static bool zip_list_add(const char *name, bool is_dir, void *ctx) {
    ZipListing *list = (ZipListing *)ctx;
    size_t size = strlen(name) + 1u;
    if (list->count == list->capacity) {
        size_t capacity = list->capacity ? list->capacity * 2u : 16u;
        ZipListed *grown = (ZipListed *)realloc(list->items, capacity * sizeof(ZipListed));
        if (!grown) {
            list->failed = true;
            return false;
        }
        list->items = grown;
        list->capacity = capacity;
    }
    list->items[list->count].name = (char *)malloc(size);
    if (!list->items[list->count].name) {
        list->failed = true;
        return false;
    }
    memcpy(list->items[list->count].name, name, size);
    list->items[list->count].folder = is_dir;
    list->count++;
    return true;
}

static int zip_listed_compare(const void *a, const void *b) {
    NK_SORT_COMPARE_COUNT();
    return strcmp(((const ZipListed *)a)->name, ((const ZipListed *)b)->name);
}

static void zip_listing_free(ZipListing *list) {
    for (size_t i = 0; i < list->count; ++i) free(list->items[i].name);
    free(list->items);
}

typedef NkZipStatus (*ZipTreeEntryFn)(void *ctx, const char *name, const char *path,
                                      bool folder, NkZipError *err);

static bool zip_no_entry(const char *name, bool is_dir, void *ctx) {
    (void)name;
    (void)is_dir;
    (void)ctx;
    return true;
}

typedef struct {
    const char *relative;
    char name[NK_ZIP_MAX_NAME_BYTES + 2];
} ZipLeftOut;

static bool zip_first_left_out(const char *name, void *ctx) {
    ZipLeftOut *left = (ZipLeftOut *)ctx;
    snprintf(left->name, sizeof(left->name), "%s%s%s", left->relative,
             left->relative[0] ? "/" : "", name);
    return false;
}

static NkZipStatus zip_walk_tree(const char *host, const char *relative, unsigned depth,
                                 ZipTreeEntryFn entry, void *ctx, NkZipError *err) {
    ZipListing list;
    NkZipStatus status = NK_ZIP_OK;
    char sep = nk_platform_path_separator();
    memset(&list, 0, sizeof(list));
    if (depth > NK_ZIP_MAX_DEPTH) {
        return zip_fail(err, NK_ZIP_ERR_NAME_TOO_DEEP, relative, strlen(relative));
    }
    size_t skipped = 0;
    if (!zip_list_folder(host, zip_list_add, &list, &skipped) || list.failed) {
        const int os_error = list.failed ? 0 : nk_platform_last_os_error();
        zip_listing_free(&list);
        return zip_fail_host(err, list.failed ? NK_ZIP_ERR_NO_MEMORY : NK_ZIP_ERR_IO,
                             relative, strlen(relative), os_error);
    }
    /* An entry the listing left out would be missing from the backup without a word,
       and whatever deletes the folder after a backup would delete it unsaved. */
    if (skipped > 0u) {
        /* The error names the entry; the folder, when the second listing no longer has it. */
        ZipLeftOut left = {relative, ""};
        zip_listing_free(&list);
        (void)nk_platform_list_dir_report_skipped(host, zip_no_entry, zip_first_left_out, &left);
        const char *named = left.name[0] ? left.name : relative;
        return zip_fail(err, NK_ZIP_ERR_LEFT_OUT, named, strlen(named));
    }
    nk_zip_sort(list.items, list.count, sizeof(list.items[0]), zip_listed_compare);
    for (size_t i = 0; i < list.count && status == NK_ZIP_OK; ++i) {
        char name[NK_ZIP_MAX_NAME_BYTES + 2];
        char path[NK_ZIP_MAX_NAME_BYTES + 4096];
        int n = snprintf(name, sizeof(name), "%s%s%s", relative, relative[0] ? "/" : "",
                         list.items[i].name);
        int m = snprintf(path, sizeof(path), "%s%c%s", host, sep, list.items[i].name);
        if (n <= 0 || (size_t)n > NK_ZIP_MAX_NAME_BYTES || m <= 0 || (size_t)m >= sizeof(path)) {
            status = zip_fail(err, NK_ZIP_ERR_NAME_TOO_LONG, list.items[i].name,
                                     strlen(list.items[i].name));
            break;
        }
        status = entry(ctx, name, path, list.items[i].folder, err);
        if (status == NK_ZIP_OK && list.items[i].folder) {
            status = zip_walk_tree(path, name, depth + 1u, entry, ctx, err);
        }
    }
    zip_listing_free(&list);
    return status;
}

typedef struct {
    NkZipWriter *writer;
    size_t entries;
    uint64_t bytes;
} ZipTreeWrite;

static NkZipStatus zip_write_tree_entry(void *ctx, const char *name, const char *path,
                                        bool folder, NkZipError *err) {
    ZipTreeWrite *write = (ZipTreeWrite *)ctx;
    uint64_t before = write->writer->total;
    if (!zip_go_on(write->writer->watch, 0u))
        return zip_fail(err, NK_ZIP_ERR_STOPPED, name, strlen(name));
    NkZipStatus status = folder ? nk_zip_writer_add_folder(write->writer, name, err)
                                : nk_zip_writer_add_file(write->writer, name, path, err);
    if (status == NK_ZIP_OK) {
        ++write->entries;
        write->bytes += write->writer->total - before;
    }
    return status;
}

typedef struct {
    NkZipWriter *writer;
    size_t next;             /* the archive's entry the walk comes to next */
} ZipTreeConfirm;

static bool zip_entry_is(const ZipWriterEntry *e, const char *name, size_t length, bool folder) {
    return e->folder == folder && e->name_size == length + (folder ? 1u : 0u) &&
           memcmp(e->name, name, length) == 0;
}

/* The second look at one entry: the archive holds it at the same place, with these bytes. */
static NkZipStatus zip_confirm_tree_entry(void *ctx, const char *name, const char *path,
                                          bool folder, NkZipError *err) {
    ZipTreeConfirm *confirm = (ZipTreeConfirm *)ctx;
    NkZipWriter *w = confirm->writer;
    const size_t length = strlen(name);
    const ZipWriterEntry *e = confirm->next < w->count ? &w->entries[confirm->next] : NULL;
    if (!e || !zip_entry_is(e, name, length, folder)) {
        /* The archive has this one further on: the entry in between is gone. Else it is new. */
        for (size_t i = confirm->next; i < w->count; ++i) {
            if (zip_entry_is(&w->entries[i], name, length, folder)) {
                return zip_fail(err, NK_ZIP_ERR_CHANGED, e->name, e->name_size);
            }
        }
        return zip_fail(err, NK_ZIP_ERR_CHANGED, name, length);
    }
    ++confirm->next;
    /* Asked, but with no bytes: this reading is not a part of the work that a total counts. */
    if (!zip_go_on(w->watch, 0u)) return zip_fail(err, NK_ZIP_ERR_STOPPED, name, length);
    if (folder) return NK_ZIP_OK;
    FILE *file = nk_platform_open_regular_file_shared(path);
    if (!file) {
        const int os_error = nk_platform_last_os_error();
        return zip_fail_host(err, nk_platform_path_missing(path) ? NK_ZIP_ERR_CHANGED : NK_ZIP_ERR_IO,
                             name, length, os_error);
    }
    uint64_t size = 0;
    uint32_t crc = 0;
    size_t got;
    bool stopped = false;
    while (!stopped && size <= e->size && (got = fread(w->chunk, 1, ZIP_CHUNK, file)) != 0) {
        size += got;
        crc = zip_crc_update(crc, w->chunk, got);
        stopped = !zip_go_on(w->watch, 0u);
    }
    const bool unread = ferror(file) != 0;
    const int os_error = unread ? nk_platform_last_stream_error() : 0;
    fclose(file);
    if (stopped) return zip_fail(err, NK_ZIP_ERR_STOPPED, name, length);
    if (unread) return zip_fail_host(err, NK_ZIP_ERR_IO, name, length, os_error);
    if (size != e->size || crc != e->crc) return zip_fail(err, NK_ZIP_ERR_CHANGED, name, length);
    return NK_ZIP_OK;
}

static NkZipStatus zip_visit_paths(const char *folder, const char *const *paths, size_t count,
                                   ZipTreeEntryFn entry, void *ctx, NkZipError *err);

/* The whole of `folder` when paths is NULL, else those paths of it. */
static NkZipStatus zip_visit_tree(const char *folder, const char *const *paths, size_t count,
                                  ZipTreeEntryFn entry, void *ctx, NkZipError *err) {
    return paths ? zip_visit_paths(folder, paths, count, entry, ctx, err)
                 : zip_walk_tree(folder, "", 1u, entry, ctx, err);
}

static NkZipStatus zip_write_tree_once(const char *folder, const char *const *paths, size_t count,
                                       const char *zip_path, uint16_t dos_date, uint16_t dos_time,
                                       const char *comment, const NkZipWatch *watch,
                                       ZipTreeWrite *write, NkZipError *err) {
    NkZipWriter *w = NULL;
    NkZipStatus status = nk_zip_writer_open(&w, zip_path, dos_date, dos_time, err);
    if (status != NK_ZIP_OK) return status;
    memset(write, 0, sizeof(*write));
    write->writer = w;
    w->watch = watch;
    w->comment = comment;
    status = zip_visit_tree(folder, paths, count, zip_write_tree_entry, write, err);
    if (status == NK_ZIP_OK) {
        /* Contents, not sizes and write times: Windows may bring a file's write time up to date
           only when the program writing it closes it. */
        ZipTreeConfirm confirm = {w, 0u};
#if defined(NK_SAVES_TEST_SEAMS)
        if (g_nk_zip_test_before_confirm) g_nk_zip_test_before_confirm();
#endif
        status = zip_visit_tree(folder, paths, count, zip_confirm_tree_entry, &confirm, err);
        if (status == NK_ZIP_OK && confirm.next < w->count) {
            const ZipWriterEntry *gone = &w->entries[confirm.next];
            status = zip_fail(err, NK_ZIP_ERR_CHANGED, gone->name, gone->name_size);
        }
    }
    if (status != NK_ZIP_OK) {
        nk_zip_writer_discard(w);
        return status;
    }
    return nk_zip_writer_finish(w, err);
}

static NkZipStatus zip_write_tree(const char *folder, const char *const *paths, size_t count,
                                  const char *zip_path, uint16_t dos_date, uint16_t dos_time,
                                  const char *comment, size_t *out_entries, uint64_t *out_bytes,
                                  const NkZipWatch *watch, NkZipError *err) {
    ZipTreeWrite write;
    NkZipStatus status = zip_write_tree_once(folder, paths, count, zip_path, dos_date, dos_time,
                                             comment, watch, &write, err);
    if (status == NK_ZIP_ERR_CHANGED) {
        status = zip_write_tree_once(folder, paths, count, zip_path, dos_date, dos_time, comment,
                                     watch, &write, err);
    }
    if (status != NK_ZIP_OK) return status;
    if (out_entries) *out_entries = write.entries;
    if (out_bytes) *out_bytes = write.bytes;
    return NK_ZIP_OK;
}

NkZipStatus nk_zip_write_folder(const char *folder, const char *zip_path, uint16_t dos_date,
                                uint16_t dos_time, size_t *out_entries, uint64_t *out_bytes,
                                NkZipError *err) {
    return nk_zip_write_watched(folder, NULL, 0u, zip_path, dos_date, dos_time, NULL, out_entries,
                                out_bytes, NULL, err);
}

/* Compare in writer order so a new, missing or renamed file also stops a removal. */
typedef struct {
    NkZipReader *reader;
    size_t next;
} ZipComparison;

static bool zip_compare_bytes(void *ctx, const uint8_t *data, size_t size) {
    uint8_t block[4096];
    while (size) {
        size_t n = size < sizeof(block) ? size : sizeof(block);
        if (fread(block, 1, n, (FILE *)ctx) != n || memcmp(block, data, n)) return false;
        data += n;
        size -= n;
    }
    return true;
}

static NkZipStatus zip_compare_entry(void *ctx, const char *name, const char *path,
                                      bool folder, NkZipError *err) {
    ZipComparison *walk = ctx;
    if (walk->next >= walk->reader->count) return NK_ZIP_ERR_CHANGED;
    const ZipEntry *entry = &walk->reader->entries[walk->next++];
    size_t length = strlen(name);
    if (folder != entry->folder || entry->name_size != length + (folder ? 1u : 0u) ||
        memcmp(entry->name, name, length)) return NK_ZIP_ERR_CHANGED;
    if (folder) return NK_ZIP_OK;
    FILE *file = nk_platform_open_regular_file(path);
    if (!file) return NK_ZIP_ERR_IO;
    NkZipStatus status = zip_stream_entry(walk->reader, entry, zip_compare_bytes, file, err);
    if (fgetc(file) != EOF || ferror(file)) status = NK_ZIP_ERR_CHANGED;
    if (fclose(file) != 0) status = NK_ZIP_ERR_IO;
    return status;
}

bool nk_zip_reader_matches_path(NkZipReader *reader, size_t *next, const char *name,
                                const char *path) {
    if (!reader || !next || !path) return false;
    ZipComparison walk = {reader, *next};
    NkZipError err;
    size_t length = name ? strlen(name) : 0u;
    if (name) {
        /* A shared stick's backup also holds parent folders and units that stay. */
        while (walk.next < reader->count) {
            const char *at = reader->entries[walk.next].name;
            if (!strncmp(at, name, length) && (!at[length] || at[length] == '/')) break;
            ++walk.next;
        }
        if (zip_compare_entry(&walk, name, path, nk_platform_dir_exists(path), &err) != NK_ZIP_OK)
            return false;
    }
    if (!name || reader->entries[walk.next - 1u].folder) {
        if (zip_walk_tree(path, name ? name : "", 1u, zip_compare_entry, &walk, &err) != NK_ZIP_OK)
            return false;
        if (walk.next < reader->count) {
            const char *at = reader->entries[walk.next].name;
            if (!name || (!strncmp(at, name, length) && at[length] == '/')) return false;
        }
    }
    *next = walk.next;
    return true;
}

/* Both streams use the writer's traversal order. A NUL-terminated ZIP path
   (with a trailing slash for directories) and a fixed-width content digest
   frame each entry independently of timestamps, file sizes and chunking. */
static void zip_digest_entry(NkSha256 *tree, const char *name, NkSha256 *content) {
    uint8_t digest[32];
    nk_sha256_finish(content, digest);
    nk_sha256_update(tree, (const uint8_t *)name, strlen(name) + 1u);
    nk_sha256_update(tree, digest, sizeof(digest));
}

static bool zip_digest_sink(void *ctx, const uint8_t *data, size_t size) {
    nk_sha256_update((NkSha256 *)ctx, data, size);
    return true;
}

typedef struct {
    NkSha256 hash;
    uint8_t chunk[ZIP_CHUNK];
    size_t entries;
    uint64_t bytes;
} ZipTreeDigest;

static NkZipStatus zip_digest_tree_entry(void *ctx, const char *name, const char *path,
                                         bool folder, NkZipError *err) {
    ZipTreeDigest *tree = (ZipTreeDigest *)ctx;
    NkSha256 content;
    char entry[NK_ZIP_MAX_NAME_BYTES + 2];
    int length = snprintf(entry, sizeof(entry), "%s%s", name, folder ? "/" : "");
    if (length <= 0 || (size_t)length > NK_ZIP_MAX_NAME_BYTES) {
        return zip_fail(err, NK_ZIP_ERR_NAME_TOO_LONG, name, strlen(name));
    }
    NkZipStatus status = nk_zip_check_name(entry, (size_t)length, NULL);
    if (status != NK_ZIP_OK) return zip_fail(err, status, entry, (size_t)length);
    if (++tree->entries > NK_ZIP_MAX_ENTRIES) {
        return zip_fail(err, NK_ZIP_ERR_TOO_MANY_ENTRIES, entry, (size_t)length);
    }
    nk_sha256_init(&content);
    if (!folder) {
        /* Also one another program is writing (#5900). When the digest is the last backup's,
           that backup holds what was read; else the new backup checks for changes. */
        FILE *file = nk_platform_open_regular_file_shared(path);
        if (!file) return zip_fail_host(err, NK_ZIP_ERR_IO, entry, (size_t)length,
                                        nk_platform_last_os_error());
        size_t size;
        while ((size = fread(tree->chunk, 1, sizeof(tree->chunk), file)) != 0) {
            tree->bytes += size;
            if (tree->bytes > NK_ZIP_MAX_TOTAL_BYTES) {
                status = NK_ZIP_ERR_TOO_LARGE;
                break;
            }
            nk_sha256_update(&content, tree->chunk, size);
        }
        int os_error = 0;
        if (ferror(file)) {
            status = NK_ZIP_ERR_IO;
            os_error = nk_platform_last_stream_error();
        }
        if (fclose(file) != 0) {
            status = NK_ZIP_ERR_IO;
            if (!os_error) os_error = nk_platform_last_stream_error();
        }
        if (status != NK_ZIP_OK)
            return zip_fail_host(err, status, entry, (size_t)length, os_error);
    }
    zip_digest_entry(&tree->hash, entry, &content);
    return NK_ZIP_OK;
}

NkZipStatus nk_zip_folder_digest(const char *folder, uint8_t out[32], NkZipError *err) {
    if (!folder || !folder[0] || !out) return zip_fail(err, NK_ZIP_ERR_ARGUMENT, NULL, 0);
    ZipTreeDigest *tree = (ZipTreeDigest *)calloc(1, sizeof(*tree));
    if (!tree) return zip_fail(err, NK_ZIP_ERR_NO_MEMORY, NULL, 0);
    nk_sha256_init(&tree->hash);
    NkZipStatus status = zip_walk_tree(folder, "", 1u, zip_digest_tree_entry, tree, err);
    if (status == NK_ZIP_OK) nk_sha256_finish(&tree->hash, out);
    free(tree);
    return status == NK_ZIP_OK ? zip_ok(err) : status;
}

NkZipStatus nk_zip_reader_digest(NkZipReader *reader, uint8_t out[32], NkZipError *err) {
    if (!reader || !out) return zip_fail(err, NK_ZIP_ERR_ARGUMENT, NULL, 0);
    NkSha256 tree;
    nk_sha256_init(&tree);
    for (size_t i = 0; i < reader->count; ++i) {
        const ZipEntry *entry = &reader->entries[i];
        NkSha256 content;
        nk_sha256_init(&content);
        NkZipStatus status = zip_stream_entry(reader, entry, zip_digest_sink, &content, err);
        if (status != NK_ZIP_OK) return status;
        zip_digest_entry(&tree, entry->name, &content);
    }
    nk_sha256_finish(&tree, out);
    return zip_ok(err);
}

/* The listing of the folder that held the last chosen path. The chosen paths of one folder follow
   each other, and listing it once for each took seconds with thousands of files in it. It belongs to
   one walk: the second look after writing lists every folder again. A listing has no link, junction
   or cloud file kept off this computer in it, so a chosen path that is one fails the archive like one
   inside a folder, and it has each name's own spelling and kind. */
typedef struct {
    char folder[NK_ZIP_MAX_NAME_BYTES + 4096];
    ZipListing list;          /* in zip_listed_compare's order */
    size_t skipped;           /* entries the listing left out */
    bool held;
} ZipParent;

static void zip_parent_drop(ZipParent *parent) {
    zip_listing_free(&parent->list);
    memset(&parent->list, 0, sizeof(parent->list));
    parent->held = false;
}

/* `folder` as the listing in `parent`: the one held when it is of that very folder. */
static NkZipStatus zip_parent_list(ZipParent *parent, const char *folder, const char *name,
                                   NkZipError *err) {
    if (parent->held && strcmp(parent->folder, folder) == 0) return NK_ZIP_OK;
    zip_parent_drop(parent);
    if (!zip_list_folder(folder, zip_list_add, &parent->list, &parent->skipped)) {
        return zip_fail(err, NK_ZIP_ERR_IO, name, strlen(name));
    }
    if (parent->list.failed) return zip_fail(err, NK_ZIP_ERR_NO_MEMORY, name, strlen(name));
    nk_zip_sort(parent->list.items, parent->list.count, sizeof(parent->list.items[0]),
                zip_listed_compare);
    snprintf(parent->folder, sizeof(parent->folder), "%s", folder);
    parent->held = true;
    return NK_ZIP_OK;
}

/* The folder entries above `name` ("PSP/", "PSP/SAVEDATA/"), each once per archive. */
static NkZipStatus zip_visit_parents(const char *name, ZipListing *added, ZipTreeEntryFn entry,
                                     void *ctx, NkZipError *err) {
    for (const char *slash = strchr(name, '/'); slash; slash = strchr(slash + 1, '/')) {
        char parent[NK_ZIP_MAX_NAME_BYTES + 2];
        size_t length = (size_t)(slash - name);
        bool seen = false;
        if (length + 1u >= sizeof(parent)) {
            return zip_fail(err, NK_ZIP_ERR_NAME_TOO_LONG, name, strlen(name));
        }
        memcpy(parent, name, length);
        parent[length] = '\0';
        for (size_t i = 0; i < added->count && !seen; ++i) seen = strcmp(added->items[i].name, parent) == 0;
        if (seen) continue;
        NkZipStatus status = entry(ctx, parent, NULL, true, err);
        if (status != NK_ZIP_OK) return status;
        if (!zip_list_add(parent, true, added)) {
            return zip_fail(err, NK_ZIP_ERR_NO_MEMORY, parent, length);
        }
    }
    return NK_ZIP_OK;
}

/* One chosen path of `folder` and, for a folder, everything in it, in the order the archive
   holds them: what nk_zip_write_paths writes and nk_zip_paths_digest hashes. */
static NkZipStatus zip_visit_one_path(const char *folder, const char *name, ZipParent *held,
                                      ZipListing *added, ZipTreeEntryFn entry, void *ctx,
                                      NkZipError *err) {
    char host[NK_ZIP_MAX_NAME_BYTES + 4096];
    char sep = nk_platform_path_separator();
    bool is_folder = false;
    size_t length = strlen(name);
    unsigned depth = 1u;
    NkZipStatus status = nk_zip_check_name(name, length, &is_folder);
    if (status != NK_ZIP_OK) return zip_fail(err, status, name, length);
    if (is_folder) return zip_fail(err, NK_ZIP_ERR_ARGUMENT, name, length);
    int n = snprintf(host, sizeof(host), "%s%c%s", folder, sep, name);
    if (n <= 0 || (size_t)n >= sizeof(host)) {
        return zip_fail(err, NK_ZIP_ERR_NAME_TOO_LONG, name, length);
    }
    for (size_t i = (size_t)n - length; host[i]; ++i) {
        if (host[i] == '/') {
            host[i] = sep;
            ++depth;
        }
    }
    /* The entry itself, as its folder lists it. */
    {
        char parent[NK_ZIP_MAX_NAME_BYTES + 4096];
        const char *leaf = strrchr(name, '/');
        size_t parent_length = (size_t)n - length + (leaf ? (size_t)(leaf - name) : 0u);
        memcpy(parent, host, parent_length);
        parent[parent_length > 0u && !leaf ? parent_length - 1u : parent_length] = '\0';
        status = zip_parent_list(held, parent, name, err);
        if (status != NK_ZIP_OK) return status;
        const ZipListed key = {(char *)(leaf ? leaf + 1 : name), false};
        const ZipListed *listed =
            held->list.count == 0u
                ? NULL
                : (const ZipListed *)bsearch(&key, held->list.items, held->list.count,
                                             sizeof(held->list.items[0]), zip_listed_compare);
        if (!listed) {
            return zip_fail(err, held->skipped > 0u ? NK_ZIP_ERR_LEFT_OUT : NK_ZIP_ERR_ARGUMENT,
                            name, length);
        }
        status = zip_visit_parents(name, added, entry, ctx, err);
        if (status != NK_ZIP_OK) return status;
        if (!listed->folder) return entry(ctx, name, host, false, err);
    }
    status = entry(ctx, name, host, true, err);
    if (status != NK_ZIP_OK) return status;
    return zip_walk_tree(host, name, depth + 1u, entry, ctx, err);
}

static NkZipStatus zip_visit_paths(const char *folder, const char *const *paths, size_t count,
                                   ZipTreeEntryFn entry, void *ctx, NkZipError *err) {
    ZipListing added;
    ZipParent parent;
    NkZipStatus status = NK_ZIP_OK;
    memset(&added, 0, sizeof(added));
    memset(&parent, 0, sizeof(parent));
    for (size_t i = 0; i < count && status == NK_ZIP_OK; ++i) {
        status = zip_visit_one_path(folder, paths[i], &parent, &added, entry, ctx, err);
    }
    zip_parent_drop(&parent);
    zip_listing_free(&added);
    return status;
}

static bool zip_paths_ok(const char *folder, const char *const *paths, size_t count) {
    if (!folder || !folder[0] || (count && !paths) || count > NK_ZIP_MAX_ENTRIES) return false;
    for (size_t i = 0; i < count; ++i) {
        if (!paths[i] || !paths[i][0]) return false;
    }
    return true;
}

NkZipStatus nk_zip_write_watched(const char *folder, const char *const *paths, size_t count,
                                 const char *zip_path, uint16_t dos_date, uint16_t dos_time,
                                 const char *comment, size_t *out_entries, uint64_t *out_bytes,
                                 const NkZipWatch *watch, NkZipError *err) {
    if (out_entries) *out_entries = 0;
    if (out_bytes) *out_bytes = 0;
    if (!zip_paths_ok(folder, paths, count) || !zip_path || !zip_path[0] ||
        (comment && strlen(comment) > NK_ZIP_MAX_COMMENT)) {
        return zip_fail(err, NK_ZIP_ERR_ARGUMENT, NULL, 0);
    }
    if (!nk_platform_dir_exists(folder)) return zip_fail(err, NK_ZIP_ERR_IO, NULL, 0);
    return zip_write_tree(folder, paths, count, zip_path, dos_date, dos_time, comment, out_entries,
                          out_bytes, watch, err);
}

NkZipStatus nk_zip_write_paths(const char *folder, const char *const *paths, size_t count,
                               const char *zip_path, uint16_t dos_date, uint16_t dos_time,
                               size_t *out_entries, uint64_t *out_bytes, NkZipError *err) {
    if (!paths && count) return zip_fail(err, NK_ZIP_ERR_ARGUMENT, NULL, 0);
    static const char *const none[1] = {NULL};
    return nk_zip_write_watched(folder, paths ? paths : none, count, zip_path, dos_date, dos_time, NULL,
                                out_entries, out_bytes, NULL, err);
}

typedef struct {
    size_t entries;
    uint64_t bytes;
    const NkZipWatch *watch;
} ZipTreeMeasure;

static NkZipStatus zip_measure_tree_entry(void *ctx, const char *name, const char *path,
                                          bool folder, NkZipError *err) {
    ZipTreeMeasure *tree = (ZipTreeMeasure *)ctx;
    if (!zip_go_on(tree->watch, 0u)) return zip_fail(err, NK_ZIP_ERR_STOPPED, name, strlen(name));
    if (++tree->entries > NK_ZIP_MAX_ENTRIES) {
        return zip_fail(err, NK_ZIP_ERR_TOO_MANY_ENTRIES, name, strlen(name));
    }
    if (folder) return NK_ZIP_OK;
    int64_t size = nk_platform_get_file_size(path);
    if (size < 0) return zip_fail(err, NK_ZIP_ERR_IO, name, strlen(name));
    if ((uint64_t)size > NK_ZIP_MAX_TOTAL_BYTES - tree->bytes) {
        return zip_fail(err, NK_ZIP_ERR_TOO_LARGE, name, strlen(name));
    }
    tree->bytes += (uint64_t)size;
    return NK_ZIP_OK;
}

NkZipStatus nk_zip_measure_paths(const char *folder, const char *const *paths, size_t count,
                                 size_t *out_entries, uint64_t *out_bytes,
                                 const NkZipWatch *watch, NkZipError *err) {
    ZipTreeMeasure tree = {0};
    tree.watch = watch;
    if (out_entries) *out_entries = 0;
    if (out_bytes) *out_bytes = 0;
    if (!zip_paths_ok(folder, paths, count)) return zip_fail(err, NK_ZIP_ERR_ARGUMENT, NULL, 0);
    NkZipStatus status = zip_visit_paths(folder, paths, count, zip_measure_tree_entry, &tree, err);
    if (status != NK_ZIP_OK) return status;
    if (out_entries) *out_entries = tree.entries;
    if (out_bytes) *out_bytes = tree.bytes;
    return zip_ok(err);
}

NkZipStatus nk_zip_paths_digest(const char *folder, const char *const *paths, size_t count,
                                uint8_t out[32], NkZipError *err) {
    if (!zip_paths_ok(folder, paths, count) || !out) {
        return zip_fail(err, NK_ZIP_ERR_ARGUMENT, NULL, 0);
    }
    if (!nk_platform_dir_exists(folder)) return zip_fail(err, NK_ZIP_ERR_IO, NULL, 0);
    ZipTreeDigest *tree = (ZipTreeDigest *)calloc(1, sizeof(*tree));
    if (!tree) return zip_fail(err, NK_ZIP_ERR_NO_MEMORY, NULL, 0);
    nk_sha256_init(&tree->hash);
    NkZipStatus status = zip_visit_paths(folder, paths, count, zip_digest_tree_entry, tree, err);
    if (status == NK_ZIP_OK) nk_sha256_finish(&tree->hash, out);
    free(tree);
    return status == NK_ZIP_OK ? zip_ok(err) : status;
}

#endif /* NK_ZIP_NO_HOST_IO */
