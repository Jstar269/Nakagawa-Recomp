/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include "nk_xb.h"
#include "nk_platform.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Overflow-checked size arithmetic from portable-snippets (CC0, pinned in
   third_party/portable-snippets/PROVENANCE.md). The header declares
   __int128 helpers, which -Wpedantic reports, so it is included quietly. */
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#endif
#include "../../third_party/portable-snippets/safe-math/safe-math.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#endif

#if defined(_MSC_VER)
#define strcasecmp _stricmp
#endif

#define NK_XB_HUFFMAN_LOOKAHEAD_BITS 10u
#define NK_XB_HUFFMAN_TABLE_SIZE (1u << NK_XB_HUFFMAN_LOOKAHEAD_BITS)

typedef struct {
    const uint8_t *data;
    size_t size;
    size_t pos;
    bool big_endian;
} XbReader;

typedef struct {
    uint32_t expanded_size;
    uint64_t offset;
    NkXbCompression compression;
} XbFstRow;

typedef struct {
    uint64_t offset;
    size_t index;
} XbOffsetIndex;

typedef struct {
    bool valid;
    uint8_t length;
    uint8_t symbol;
} XbHuffmanSymbol;

/* Opens the archive for the cached member-read handle. On Windows the handle shares
 * delete as well as read and write, so a mounted archive can still be deleted or
 * replaced, as on POSIX; the next read then fails its size check. */
static FILE *xb_fopen_shared_read(const char *path) {
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wpath[32768];
    if (!path ||
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wpath,
                            (int)(sizeof(wpath) / sizeof(wpath[0]))) <= 0) {
        return NULL;
    }
    HANDLE handle = CreateFileW(wpath, GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (handle == INVALID_HANDLE_VALUE) return NULL;
    int fd = _open_osfhandle((intptr_t)handle, _O_RDONLY | _O_BINARY);
    if (fd < 0) {
        CloseHandle(handle);
        return NULL;
    }
    FILE *file = _fdopen(fd, "rb");
    if (!file) _close(fd); /* also closes the OS handle */
    return file;
#else
    return fopen(path, "rb");
#endif
}

static void xb_close_file_handle(NkXbArchive *archive) {
    if (archive && archive->file_handle) {
        fclose(archive->file_handle);
        archive->file_handle = NULL;
    }
}

/* Member reads reuse one handle per archive instead of a stat, fopen and fclose per
 * read; it is opened on the first read and closed on a read error, a size change,
 * nk_xb_release_file_handle and nk_xb_close. */
static FILE *xb_get_file_handle(NkXbArchive *archive) {
    if (!archive || !archive->file_backed || !archive->file_path) return NULL;
    if (!archive->file_handle) {
        archive->file_handle = xb_fopen_shared_read(archive->file_path);
    }
    return archive->file_handle;
}

void nk_xb_release_file_handle(NkXbArchive *archive) {
    xb_close_file_handle(archive);
}

static void xb_error(char *message, size_t message_size, const char *format, ...) {
    if (!message || message_size == 0) return;
    va_list args;
    va_start(args, format);
    vsnprintf(message, message_size, format, args);
    va_end(args);
    message[message_size - 1] = '\0';
}

static NkResult xb_fail(char *message, size_t message_size, const char *format, ...) {
    if (message && message_size > 0) {
        va_list args;
        va_start(args, format);
        vsnprintf(message, message_size, format, args);
        va_end(args);
        message[message_size - 1] = '\0';
    }
    return NK_ERROR_INVALID_XB;
}

/* On overflow *out is left unchanged. */
static bool checked_mul_size(size_t left, size_t right, size_t *out) {
    size_t product;
    if (!psnip_safe_size_mul(&product, left, right)) return false;
    *out = product;
    return true;
}

static bool reader_require(const XbReader *reader, size_t amount) {
    if (!reader || reader->pos > reader->size) return false;
    return amount <= reader->size - reader->pos;
}

static bool reader_read(XbReader *reader, void *out, size_t amount) {
    if (!reader || !reader_require(reader, amount)) return false;
    if (out && amount > 0) memcpy(out, reader->data + reader->pos, amount);
    reader->pos += amount;
    return true;
}

static bool reader_u8(XbReader *reader, uint8_t *out) {
    return reader_read(reader, out, 1);
}

static bool reader_u16(XbReader *reader, uint16_t *out) {
    uint8_t bytes[2];
    if (!reader_read(reader, bytes, sizeof(bytes))) return false;
    if (reader->big_endian) {
        *out = (uint16_t)(((uint16_t)bytes[0] << 8) | bytes[1]);
    } else {
        *out = (uint16_t)(((uint16_t)bytes[1] << 8) | bytes[0]);
    }
    return true;
}

static bool reader_u32(XbReader *reader, uint32_t *out) {
    uint8_t bytes[4];
    if (!reader_read(reader, bytes, sizeof(bytes))) return false;
    if (reader->big_endian) {
        *out = ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) |
               ((uint32_t)bytes[2] << 8) | bytes[3];
    } else {
        *out = ((uint32_t)bytes[3] << 24) | ((uint32_t)bytes[2] << 16) |
               ((uint32_t)bytes[1] << 8) | bytes[0];
    }
    return true;
}

static bool bytes_are_zero(const uint8_t *data, size_t size) {
    if (!data && size > 0) return false;
    for (size_t i = 0; i < size; i++) {
        if (data[i] != 0) return false;
    }
    return true;
}

static bool reader_align_zero(XbReader *reader, size_t alignment) {
    if (!reader || alignment == 0 || (alignment & (alignment - 1)) != 0) return false;
    size_t padding = (alignment - (reader->pos & (alignment - 1))) & (alignment - 1);
    if (!reader_require(reader, padding)) return false;
    if (!bytes_are_zero(reader->data + reader->pos, padding)) return false;
    reader->pos += padding;
    return true;
}

static bool sjis_lead(uint8_t value) {
    return (value >= 0x81u && value <= 0x9fu) ||
           (value >= 0xe0u && value <= 0xfcu);
}

static bool sjis_trail(uint8_t value) {
    return (value >= 0x40u && value <= 0x7eu) ||
           (value >= 0x80u && value <= 0xfcu && value != 0x7fu);
}

static uint8_t sjis_hash(const uint8_t *data, size_t size) {
    uint8_t value = 0;
    for (size_t i = 0; i < size; i++) {
        value = (uint8_t)((((value & 0x7fu) << 1) | ((value & 0x80u) >> 7)) ^ data[i]);
    }
    return value;
}

static uint32_t path_hash(const char *path) {
    uint32_t value = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        value ^= *p;
        value *= 16777619u;
    }
    return value;
}

/* Keep Shift-JIS bytes byte-for-byte. The native writer accepts UTF-8 paths
 * from the host, but XB names are format bytes; preserving them here avoids a
 * platform-specific codec while still validating every multi-byte sequence.
 * ASCII separators are normalized only when they are standalone bytes. */
static bool normalize_inner_path(const uint8_t *raw, size_t raw_size,
                                 size_t max_name_bytes,
                                 char *out_path, size_t out_size) {
    if (!raw || raw_size == 0 || raw_size > max_name_bytes ||
        !out_path || out_size <= raw_size) return false;

    size_t out_pos = 0;
    size_t component_start = 0;
    for (size_t i = 0; i < raw_size;) {
        uint8_t value = raw[i];
        if (value < 0x20u || value == 0x7fu ||
            value == '<' || value == '>' || value == ':' || value == '"' ||
            value == '|' || value == '?' || value == '*') return false;
        if (sjis_lead(value)) {
            if (i + 1 >= raw_size || !sjis_trail(raw[i + 1])) return false;
            out_path[out_pos++] = (char)value;
            out_path[out_pos++] = (char)raw[i + 1];
            i += 2;
            continue;
        }
        if (value >= 0x80u && value <= 0xa0u) return false;
        if (value >= 0xfdu) return false;

        if (value == '/' || value == '\\') {
            if (out_pos == component_start) return false;
            if (out_pos - component_start == 1 && out_path[component_start] == '.') return false;
            if (out_pos - component_start == 2 && out_path[component_start] == '.' &&
                out_path[component_start + 1] == '.') return false;
            out_path[out_pos++] = '/';
            component_start = out_pos;
        } else {
            out_path[out_pos++] = (char)value;
        }
        i++;
    }

    if (out_pos == 0 || out_pos == component_start) return false;
    if (out_pos - component_start == 1 && out_path[component_start] == '.') return false;
    if (out_pos - component_start == 2 && out_path[component_start] == '.' &&
        out_path[component_start + 1] == '.') return false;
    if (out_pos >= 2 && ((out_path[0] >= 'A' && out_path[0] <= 'Z') ||
                         (out_path[0] >= 'a' && out_path[0] <= 'z')) &&
        out_path[1] == ':') return false;

    out_path[out_pos] = '\0';
    return true;
}

static NkXbLimits normalized_limits(const NkXbLimits *requested) {
    NkXbLimits limits = {
        NK_XB_MAX_ARCHIVE_BYTES,
        NK_XB_MAX_FILES,
        NK_XB_MAX_NAME_BYTES,
        NK_XB_MAX_STRING_TABLE_BYTES,
        NK_XB_MAX_ENTRY_BYTES,
        NK_XB_MAX_TOTAL_EXPANDED_BYTES,
        NK_XB_MAX_HUFFMAN_DEPTH,
        NK_XB_MAX_HUFFMAN_CODES
    };
    if (!requested) return limits;
    if (requested->max_archive_bytes > 0 && requested->max_archive_bytes < limits.max_archive_bytes)
        limits.max_archive_bytes = requested->max_archive_bytes;
    if (requested->max_files > 0 && requested->max_files < limits.max_files)
        limits.max_files = requested->max_files;
    if (requested->max_name_bytes > 0 && requested->max_name_bytes < limits.max_name_bytes)
        limits.max_name_bytes = requested->max_name_bytes;
    if (requested->max_string_table_bytes > 0 && requested->max_string_table_bytes < limits.max_string_table_bytes)
        limits.max_string_table_bytes = requested->max_string_table_bytes;
    if (requested->max_entry_bytes > 0 && requested->max_entry_bytes < limits.max_entry_bytes)
        limits.max_entry_bytes = requested->max_entry_bytes;
    if (requested->max_total_expanded_bytes > 0 && requested->max_total_expanded_bytes < limits.max_total_expanded_bytes)
        limits.max_total_expanded_bytes = requested->max_total_expanded_bytes;
    if (requested->max_huffman_depth > 0 && requested->max_huffman_depth < limits.max_huffman_depth)
        limits.max_huffman_depth = requested->max_huffman_depth;
    if (requested->max_huffman_codes > 0 && requested->max_huffman_codes < limits.max_huffman_codes)
        limits.max_huffman_codes = requested->max_huffman_codes;
    return limits;
}

NkXbLimits nk_xb_default_limits(void) {
    return normalized_limits(NULL);
}

static NkResult decode_lzs_body(const uint8_t *payload, size_t payload_size,
                                size_t expanded_size, const NkXbLimits *limits,
                                uint8_t *output, char *error_message,
                                size_t error_message_size) {
    if (!payload || !limits || !output || expanded_size == 0 ||
        expanded_size > limits->max_entry_bytes) {
        return xb_fail(error_message, error_message_size,
                       "invalid or oversized LZS expanded size");
    }

    XbReader reader = { payload, payload_size, 0, false };
    size_t produced = 0;
    while (produced < expanded_size) {
        uint8_t code = 0;
        if (!reader_u8(&reader, &code)) {
            return xb_fail(error_message, error_message_size,
                           "truncated LZS control byte");
        }
        if ((code & 0x03u) == 0) {
            size_t copy_len = ((size_t)code >> 2) + 1u;
            if (copy_len > expanded_size - produced ||
                !reader_require(&reader, copy_len)) {
                return xb_fail(error_message, error_message_size,
                               "LZS literal exceeds expanded size or payload");
            }
            memcpy(output + produced, reader.data + reader.pos, copy_len);
            reader.pos += copy_len;
            produced += copy_len;
            continue;
        }

        uint32_t value = code;
        size_t run_length;
        size_t run_offset;
        if (code & 0x01u) {
            uint8_t b0 = 0;
            if (!reader_u8(&reader, &b0)) {
                return xb_fail(error_message, error_message_size,
                               "truncated LZS short-run distance");
            }
            value = ((uint32_t)b0 << 8) | code;
            run_length = ((value & 0x0eu) >> 1) + 3u;
            run_offset = value >> 4;
        } else {
            uint8_t b0 = 0;
            uint8_t b1 = 0;
            if (!reader_u8(&reader, &b0) || !reader_u8(&reader, &b1)) {
                return xb_fail(error_message, error_message_size,
                               "truncated LZS long-run distance");
            }
            value = ((uint32_t)b1 << 16) | ((uint32_t)b0 << 8) | code;
            run_length = ((value & 0x0ffcu) >> 2) + 3u;
            run_offset = value >> 12;
        }

        if (run_offset == 0 || run_offset > produced) {
            return xb_fail(error_message, error_message_size,
                           "LZS back-reference leaves output");
        }
        if (run_length > expanded_size - produced) {
            return xb_fail(error_message, error_message_size,
                           "LZS run exceeds expanded size");
        }
        size_t source = produced - run_offset;
        for (size_t i = 0; i < run_length; i++) {
            output[produced++] = output[source++];
        }
    }

    return NK_OK;
}

static NkResult decode_huffman_body(const uint8_t *payload, size_t payload_size,
                                    size_t expanded_size, const NkXbLimits *limits,
                                    bool big_endian, uint8_t *output,
                                    char *error_message, size_t error_message_size) {
    if (!payload || !limits || !output || expanded_size == 0 ||
        expanded_size > limits->max_entry_bytes) {
        return xb_fail(error_message, error_message_size,
                       "invalid or oversized Huffman expanded size");
    }

    XbReader reader = { payload, payload_size, 0, big_endian };
    uint8_t max_length = 0;
    if (!reader_u8(&reader, &max_length) || max_length == 0 ||
        max_length > limits->max_huffman_depth ||
        max_length > NK_XB_MAX_HUFFMAN_DEPTH) {
        return xb_fail(error_message, error_message_size,
                       "unsupported or invalid Huffman depth");
    }

    XbHuffmanSymbol table[NK_XB_HUFFMAN_TABLE_SIZE];
    memset(table, 0, sizeof(table));
    uint32_t code = 0;
    size_t code_count = 0;
    for (unsigned length = 1; length <= max_length; length++) {
        uint8_t count = 0;
        if (!reader_u8(&reader, &count)) {
            return xb_fail(error_message, error_message_size,
                           "truncated Huffman code table");
        }
        code_count += count;
        if (code_count > limits->max_huffman_codes ||
            code_count > NK_XB_MAX_HUFFMAN_CODES) {
            return xb_fail(error_message, error_message_size,
                           "Huffman code table is too large");
        }
        for (unsigned n = 0; n < count; n++) {
            if (length <= NK_XB_HUFFMAN_LOOKAHEAD_BITS && code >= (1u << length)) {
                return xb_fail(error_message, error_message_size,
                               "oversubscribed Huffman table");
            }
            uint32_t code_bits = code;
            uint32_t index = 0;
            for (unsigned bit = 0; bit < length; bit++) {
                index = (index << 1) | (code_bits & 1u);
                code_bits >>= 1;
            }
            uint8_t symbol = 0;
            if (!reader_u8(&reader, &symbol)) {
                return xb_fail(error_message, error_message_size,
                               "truncated Huffman symbol table");
            }
            uint32_t stride = 1u << length;
            for (uint32_t slot = index; slot < NK_XB_HUFFMAN_TABLE_SIZE; slot += stride) {
                table[slot].valid = true;
                table[slot].length = (uint8_t)length;
                table[slot].symbol = symbol;
            }
            if (length <= NK_XB_HUFFMAN_LOOKAHEAD_BITS) {
                code++;
            }
        }
        code <<= 1;
    }

    if ((reader.pos & 1u) != 0) {
        if (!reader_require(&reader, 1)) {
            return xb_fail(error_message, error_message_size,
                           "truncated Huffman table alignment");
        }
        reader.pos++;
    }

    uint64_t bit_buffer = 0;
    unsigned bit_count = 0;
    size_t produced = 0;
    /* This mirrors _decode_huffman_body in tools/xb_probe.py, the decoder the
     * Python extraction path uses, step for step. The refill rule is the whole
     * point: a word is pulled only when the buffer is empty, when the prefix
     * currently buffered maps to no table entry, or when the matched code is
     * longer than the bits in hand. Refilling eagerly instead reports a
     * truncated stream for a well-formed archive whose last code ends inside
     * the final stored word. Every refill that finds no word left, an unmapped
     * prefix, or a literal without its 8 bits still fails closed. */
    while (produced < expanded_size) {
        if (bit_count == 0) {
            uint16_t word = 0;
            if (!reader_u16(&reader, &word)) {
                return xb_fail(error_message, error_message_size,
                               "truncated Huffman bitstream");
            }
            bit_buffer |= (uint64_t)word << bit_count;
            bit_count += 16;
        }

        XbHuffmanSymbol symbol = table[bit_buffer & (NK_XB_HUFFMAN_TABLE_SIZE - 1u)];
        if (!symbol.valid && bit_count < NK_XB_HUFFMAN_LOOKAHEAD_BITS) {
            uint16_t word = 0;
            if (!reader_u16(&reader, &word)) {
                return xb_fail(error_message, error_message_size,
                               "truncated Huffman bitstream");
            }
            bit_buffer |= (uint64_t)word << bit_count;
            bit_count += 16;
            symbol = table[bit_buffer & (NK_XB_HUFFMAN_TABLE_SIZE - 1u)];
        }
        if (!symbol.valid) {
            return xb_fail(error_message, error_message_size,
                           "Huffman code has no table entry");
        }
        if (symbol.length > bit_count) {
            uint16_t word = 0;
            if (!reader_u16(&reader, &word)) {
                return xb_fail(error_message, error_message_size,
                               "truncated Huffman bitstream");
            }
            bit_buffer |= (uint64_t)word << bit_count;
            bit_count += 16;
            continue;
        }
        if (symbol.length <= NK_XB_HUFFMAN_LOOKAHEAD_BITS) {
            output[produced++] = symbol.symbol;
            bit_buffer >>= symbol.length;
            bit_count -= symbol.length;
        } else {
            bit_buffer >>= NK_XB_HUFFMAN_LOOKAHEAD_BITS;
            bit_count -= NK_XB_HUFFMAN_LOOKAHEAD_BITS;
            if (bit_count < 8) {
                uint16_t word = 0;
                if (!reader_u16(&reader, &word)) {
                    return xb_fail(error_message, error_message_size,
                                   "truncated Huffman literal");
                }
                bit_buffer |= (uint64_t)word << bit_count;
                bit_count += 16;
            }
            output[produced++] = (uint8_t)(bit_buffer & 0xffu);
            bit_buffer >>= 8;
            bit_count -= 8;
        }
    }
    return NK_OK;
}

static NkResult decode_prefixed(const uint8_t *payload, size_t payload_size,
                                NkXbCompression compression, size_t expected_size,
                                const NkXbLimits *limits, bool big_endian,
                                uint8_t *output, char *error_message,
                                size_t error_message_size) {
    if (!payload || !limits || !output || payload_size < 8) {
        return xb_fail(error_message, error_message_size,
                       "compressed entry is missing its size header");
    }
    XbReader reader = { payload, payload_size, 0, big_endian };
    uint32_t expanded_u32 = 0;
    uint32_t compressed_u32 = 0;
    if (!reader_u32(&reader, &expanded_u32) || !reader_u32(&reader, &compressed_u32)) {
        return xb_fail(error_message, error_message_size,
                       "truncated compressed entry size header");
    }
    size_t expanded_size = (size_t)expanded_u32;
    size_t compressed_size = (size_t)compressed_u32;
    if (expanded_size == 0 || expanded_size > limits->max_entry_bytes) {
        return xb_fail(error_message, error_message_size,
                       "invalid or oversized compressed expanded size");
    }
    size_t body_size = payload_size >= 8 ? payload_size - 8 : 0;
    if (compression == NK_XB_COMPRESSION_LZS) {
        if (compressed_size > 0 && compressed_size <= body_size) {
            body_size = compressed_size;
        } else if (compressed_size > 8 && compressed_size - 8 <= body_size) {
            body_size = compressed_size - 8;
        }
    }
    if (!reader_require(&reader, body_size)) {
        return xb_fail(error_message, error_message_size,
                       "compressed payload is truncated");
    }
    const uint8_t *body = reader.data + reader.pos;
    reader.pos += body_size;

    if (compression == NK_XB_COMPRESSION_LZS || compression == NK_XB_COMPRESSION_HUFFMAN) {
        if (expanded_size != expected_size) {
            return xb_fail(error_message, error_message_size,
                           "compressed expanded size disagrees with FST");
        }
        if (compressed_size == 0) {
            /* A stored entry carries its expanded bytes verbatim, so the body must
             * hold every one of them; a shorter span would copy past the payload. */
            if (expected_size > body_size) {
                return xb_fail(error_message, error_message_size,
                               "stored entry is shorter than its expanded size");
            }
            memcpy(output, body, expected_size);
            return NK_OK;
        }
        if (compression == NK_XB_COMPRESSION_LZS) {
            return decode_lzs_body(body, body_size, expected_size, limits,
                                   output, error_message, error_message_size);
        }
        return decode_huffman_body(body, body_size, expected_size, limits,
                                   big_endian, output, error_message,
                                   error_message_size);
    }

    if (compression == NK_XB_COMPRESSION_DEFLATE) {
        /* In this archive family tag 0 is the source-owned nested
         * Huffman -> LZS stream documented by xb_probe.py. It is not a zlib
         * stream; using zlib here would accept a different format. */
        if (compressed_size == 0 && expanded_size > body_size) {
            return xb_fail(error_message, error_message_size,
                           "stored entry is shorter than its expanded size");
        }
        uint8_t *intermediate = (uint8_t *)malloc(expanded_size);
        if (!intermediate) {
            return NK_ERROR_OUT_OF_MEMORY;
        }
        NkResult result;
        if (compressed_size == 0) {
            memcpy(intermediate, body, expanded_size);
            result = NK_OK;
        } else {
            result = decode_huffman_body(body, body_size, expanded_size, limits,
                                         big_endian, intermediate, error_message,
                                         error_message_size);
        }
        if (result == NK_OK) {
            result = decode_prefixed(intermediate, expanded_size,
                                     NK_XB_COMPRESSION_LZS, expected_size,
                                     limits, big_endian, output, error_message,
                                     error_message_size);
        }
        free(intermediate);
        return result;
    }

    return xb_fail(error_message, error_message_size,
                   "unsupported XB compression tag");
}

/* The checks a compressed entry's 8-byte size header passes against its FST row and
 * its span, and the span bytes the entry stores. The whole-file reader runs them for
 * every entry at open. A lazy mount holds no payload bytes, so it runs them on each
 * member read, before decoding, and refuses what the whole-file reader refuses with
 * the same text. */
static NkResult xb_check_compressed_header(const uint8_t *payload, uint64_t span_size,
                                           NkXbCompression compression,
                                           uint64_t fst_expanded_size,
                                           const NkXbLimits *limits, bool big_endian,
                                           uint64_t *stored_size, char *error_message,
                                           size_t error_message_size) {
    if (!payload || span_size < 8u) {
        return xb_fail(error_message, error_message_size,
                       "compressed entry is missing its size header");
    }
    XbReader header = { payload, 8u, 0, big_endian };
    uint32_t header_expanded = 0;
    uint32_t header_compressed = 0;
    if (!reader_u32(&header, &header_expanded) ||
        !reader_u32(&header, &header_compressed) ||
        header_expanded == 0 || header_expanded > limits->max_entry_bytes ||
        header_expanded > NK_XB_MAX_ENTRY_BYTES) {
        return xb_fail(error_message, error_message_size,
                       "invalid compressed entry expanded size");
    }
    if ((compression == NK_XB_COMPRESSION_LZS ||
         compression == NK_XB_COMPRESSION_HUFFMAN) &&
        header_expanded != fst_expanded_size) {
        return xb_fail(error_message, error_message_size,
                       "compressed entry expanded size disagrees with FST");
    }
    uint64_t compressed_body_size = header_compressed == 0
        ? (uint64_t)header_expanded : (uint64_t)header_compressed;
    if (compression == NK_XB_COMPRESSION_DEFLATE) {
        *stored_size = span_size;
    } else if (header_compressed > 8u && (uint64_t)header_compressed <= span_size) {
        *stored_size = (uint64_t)header_compressed;
    } else if (8u + compressed_body_size <= span_size) {
        *stored_size = 8u + compressed_body_size;
    } else {
        return xb_fail(error_message, error_message_size,
                       "compressed entry exceeds its FST span");
    }
    return NK_OK;
}

static int offset_index_compare(const void *left, const void *right) {
    const XbOffsetIndex *a = (const XbOffsetIndex *)left;
    const XbOffsetIndex *b = (const XbOffsetIndex *)right;
    if (a->offset < b->offset) return -1;
    if (a->offset > b->offset) return 1;
    return a->index < b->index ? -1 : (a->index > b->index ? 1 : 0);
}

static bool xb_file_read_at(FILE *file, uint64_t offset, void *output,
                            size_t amount) {
    if (!file || (!output && amount != 0u) || offset > (uint64_t)INT64_MAX ||
        (nk_fseek64(file, (int64_t)offset, SEEK_SET) != 0)) return 0;
    return amount == 0u || fread(output, 1, amount, file) == amount;
}

#ifdef SR_HLE_THREAD_SELFTEST
#include <stdatomic.h>
/* Selftest observability: the host filesystem calls a lazy mount makes by path. Each
 * is a full name lookup, and a title mounts every archive it ships at boot. Atomic:
 * Windows archive discovery opens archives on several threads at once (#4813). */
static atomic_ullong s_xb_test_lazy_path_calls;
unsigned long long nk_xb_test_lazy_path_calls(void);
void nk_xb_test_reset_lazy_path_calls(void);
unsigned long long nk_xb_test_lazy_path_calls(void) { return atomic_load(&s_xb_test_lazy_path_calls); }
/* Lazy mounts whose metadata buffer held the whole archive, member data included;
 * reset with the path-call count. */
static atomic_ullong s_xb_test_lazy_whole_archive_buffers;
void nk_xb_test_reset_lazy_path_calls(void) {
    atomic_store(&s_xb_test_lazy_path_calls, 0u);
    atomic_store(&s_xb_test_lazy_whole_archive_buffers, 0u);
}
#define XB_TEST_COUNT_LAZY_PATH_CALL() ((void)atomic_fetch_add(&s_xb_test_lazy_path_calls, 1u))
unsigned long long nk_xb_test_lazy_whole_archive_buffers(void);
unsigned long long nk_xb_test_lazy_whole_archive_buffers(void) {
    return atomic_load(&s_xb_test_lazy_whole_archive_buffers);
}
#define XB_TEST_NOTE_LAZY_METADATA(archive) \
    ((archive)->data_size >= (archive)->source_size \
         ? (void)atomic_fetch_add(&s_xb_test_lazy_whole_archive_buffers, 1u) : (void)0)
#else
#define XB_TEST_COUNT_LAZY_PATH_CALL() ((void)0)
#define XB_TEST_NOTE_LAZY_METADATA(archive) ((void)0)
#endif

/* The size of an open archive, through the handle: the file the metadata is read
 * from, at the cost of one seek instead of a lookup by path. */
static int64_t xb_file_handle_size(FILE *file) {
    if (!file || nk_fseek64(file, 0, SEEK_END) != 0) return -1;
    return nk_ftell64(file);
}

/* Grows a lazy mount's metadata prefix to the archive's first `end` bytes, or to its
 * end when the file is shorter, reading the new bytes from the file. Returns 1, 0 when
 * a read fails, or -1 when memory runs out. */
static int xb_file_extend_metadata(FILE *file, NkXbArchive *archive, uint64_t end) {
    if (end > archive->source_size) end = archive->source_size;
    if (end <= (uint64_t)archive->data_size) return 1;
    uint8_t *grown = (uint8_t *)realloc((void *)archive->data, (size_t)end);
    if (!grown) return -1;
    archive->data = grown;
    if (!xb_file_read_at(file, (uint64_t)archive->data_size, grown + archive->data_size,
                         (size_t)end - archive->data_size)) return 0;
    archive->data_size = (size_t)end;
    return 1;
}

/* Loads a lazy mount's metadata prefix: everything parse_archive reads before the data
 * section (the header, the FST and its padding, the string-table header, the string
 * table and its padding), never the member data. A region that runs past the end of
 * the file is loaded up to that end, so the parser sees exactly the bytes the
 * whole-file reader parses and fails where it fails. Returns 1, 0 when a read fails,
 * or -1 when memory runs out. */
static int xb_file_load_metadata(FILE *file, NkXbArchive *archive) {
    if (!file || !archive || archive->source_size < 8u) return 0;
    int loaded = xb_file_extend_metadata(file, archive, 8u);
    if (loaded != 1) return loaded;
    XbReader count_reader = { archive->data + 4u, 4u, 0u, archive->big_endian };
    uint32_t file_count = 0;
    if (!reader_u32(&count_reader, &file_count) || file_count == 0u ||
        file_count > archive->limits.max_files || file_count > NK_XB_MAX_FILES) {
        return 1;
    }
    /* file_count is at most NK_XB_MAX_FILES, so these sums cannot overflow. */
    uint64_t string_header_offset = (8u + (uint64_t)file_count * 8u + 3u) & ~(uint64_t)3u;
    loaded = xb_file_extend_metadata(file, archive, string_header_offset + 8u);
    if (loaded != 1 || (uint64_t)archive->data_size < string_header_offset + 8u) {
        return loaded;
    }
    XbReader string_reader = { archive->data + (size_t)string_header_offset, 8u, 0u,
                               archive->big_endian };
    uint32_t string_expanded = 0;
    uint32_t string_compressed = 0;
    if (!reader_u32(&string_reader, &string_expanded) ||
        !reader_u32(&string_reader, &string_compressed) ||
        string_expanded == 0u ||
        string_expanded > archive->limits.max_string_table_bytes ||
        string_expanded > NK_XB_MAX_STRING_TABLE_BYTES ||
        string_compressed > archive->limits.max_string_table_bytes ||
        string_compressed > NK_XB_MAX_STRING_TABLE_BYTES) {
        return 1;
    }
    uint64_t string_offset = string_header_offset + 8u;
    uint64_t string_size = string_compressed == 0u ? string_expanded : string_compressed;
    /* A retail table's compressed size counts its own 8-byte header, so its body and
     * its padding also end inside this region. */
    return xb_file_extend_metadata(file, archive,
                                   (string_offset + string_size + 3u) & ~(uint64_t)3u);
}

/* Decodes a lazy mount's compressed member from its span, read from the file: first
 * the header checks the whole-file reader ran at open, then the payload. */
static NkResult xb_decode_file_payload(const NkXbArchive *archive, const NkXbEntry *entry,
                                       const uint8_t *payload, size_t payload_size,
                                       uint8_t *decoded, char *error_message,
                                       size_t error_message_size) {
    uint64_t stored_size = 0;
    NkResult result = xb_check_compressed_header(payload, payload_size, entry->compression,
                                                 entry->expanded_size, &archive->limits,
                                                 archive->big_endian, &stored_size,
                                                 error_message, error_message_size);
    if (result != NK_OK) return result;
    return decode_prefixed(payload, payload_size, entry->compression,
                           (size_t)entry->expanded_size, &archive->limits,
                           archive->big_endian, decoded, error_message,
                           error_message_size);
}

static NkResult xb_file_read_entry(const NkXbArchive *archive,
                                    const NkXbEntry *entry,
                                    uint8_t *decoded) {
    if (!archive || !archive->file_backed || !archive->file_path || !entry || !decoded ||
        entry->expanded_size > SIZE_MAX || entry->span_size > SIZE_MAX ||
        entry->offset > archive->source_size ||
        entry->span_size > archive->source_size - entry->offset) {
        return NK_ERROR_INVALID_XB;
    }
    FILE *file = xb_get_file_handle((NkXbArchive *)archive);
    if (!file) return NK_ERROR_IO;
    NkResult result = NK_OK;
    if (entry->compression == NK_XB_COMPRESSION_NONE) {
        if (!xb_file_read_at(file, entry->offset, decoded,
                             (size_t)entry->expanded_size)) {
            xb_close_file_handle((NkXbArchive *)archive);
            result = NK_ERROR_IO;
        }
    } else {
        size_t payload_size = (size_t)entry->span_size;
        uint8_t *payload = (uint8_t *)malloc(payload_size);
        if (!payload) {
            result = NK_ERROR_OUT_OF_MEMORY;
        } else if (!xb_file_read_at(file, entry->offset, payload, payload_size)) {
            xb_close_file_handle((NkXbArchive *)archive);
            result = NK_ERROR_IO;
        } else {
            char error[128];
            result = xb_decode_file_payload(archive, entry, payload, payload_size,
                                            decoded, error, sizeof(error));
        }
        free(payload);
    }
    return result;
}

static bool entries_content_identical(const NkXbArchive *archive,
                                      const NkXbEntry *a,
                                      const NkXbEntry *b) {
    if (a->expanded_size != b->expanded_size || a->compression != b->compression) {
        return false;
    }
    if (a->offset == b->offset && a->span_size == b->span_size) {
        return true;
    }
    if (archive->file_backed) {
        if (a->expanded_size > SIZE_MAX) return false;
        size_t size = (size_t)a->expanded_size;
        uint8_t *buf_a = (uint8_t *)malloc(size);
        uint8_t *buf_b = (uint8_t *)malloc(size);
        if (!buf_a || !buf_b) {
            free(buf_a); free(buf_b);
            return false;
        }
        NkResult res_a = xb_file_read_entry(archive, a, buf_a);
        NkResult res_b = xb_file_read_entry(archive, b, buf_b);
        bool identical = (res_a == NK_OK && res_b == NK_OK &&
                          memcmp(buf_a, buf_b, size) == 0);
        free(buf_a);
        free(buf_b);
        return identical;
    }
    if (a->compression == NK_XB_COMPRESSION_NONE) {
        if (a->offset + a->expanded_size > archive->data_size ||
            b->offset + b->expanded_size > archive->data_size) return false;
        return memcmp(archive->data + a->offset, archive->data + b->offset,
                      (size_t)a->expanded_size) == 0;
    }
    uint8_t *buf_a = (uint8_t *)malloc((size_t)a->expanded_size);
    uint8_t *buf_b = (uint8_t *)malloc((size_t)b->expanded_size);
    if (!buf_a || !buf_b) {
        free(buf_a); free(buf_b);
        return false;
    }
    char err[128];
    NkResult res_a = decode_prefixed(archive->data + a->offset, (size_t)a->span_size,
                                     a->compression, (size_t)a->expanded_size,
                                     &archive->limits, archive->big_endian,
                                     buf_a, err, sizeof(err));
    NkResult res_b = decode_prefixed(archive->data + b->offset, (size_t)b->span_size,
                                     b->compression, (size_t)b->expanded_size,
                                     &archive->limits, archive->big_endian,
                                     buf_b, err, sizeof(err));
    bool identical = (res_a == NK_OK && res_b == NK_OK &&
                      memcmp(buf_a, buf_b, (size_t)a->expanded_size) == 0);
    free(buf_a);
    free(buf_b);
    return identical;
}

static NkResult parse_archive(NkXbArchive *archive, char *error_message,
                              size_t error_message_size) {
    if (!archive || !archive->data || archive->data_size < 8) {
        return xb_fail(error_message, error_message_size,
                       "archive is shorter than its header");
    }

    /* The metadata is read from data: the whole archive, or for a lazy mount only the
     * metadata prefix it loaded. The data section is bounded by source_size, the
     * archive's size, which is data_size whenever the whole archive is in memory. */
    XbReader reader = { archive->data, archive->data_size, 0, archive->big_endian };
    const uint8_t signature[4] = {
        NK_XB_SIGNATURE_0, NK_XB_SIGNATURE_1,
        NK_XB_SIGNATURE_2, NK_XB_SIGNATURE_3
    };
    uint8_t actual_signature[4];
    if (!reader_read(&reader, actual_signature, sizeof(actual_signature)) ||
        memcmp(actual_signature, signature, sizeof(signature)) != 0) {
        return xb_fail(error_message, error_message_size,
                       "not an XB archive");
    }

    uint32_t file_count_u32 = 0;
    if (!reader_u32(&reader, &file_count_u32) || file_count_u32 == 0 ||
        file_count_u32 > archive->limits.max_files ||
        file_count_u32 > NK_XB_MAX_FILES) {
        return xb_fail(error_message, error_message_size,
                       "invalid or excessive XB file count");
    }
    size_t file_count = (size_t)file_count_u32;
    size_t fst_bytes = 0;
    if (!checked_mul_size(file_count, 8, &fst_bytes) || !reader_require(&reader, fst_bytes)) {
        return xb_fail(error_message, error_message_size,
                       "truncated XB filesystem table");
    }

    XbFstRow *fst = (XbFstRow *)calloc(file_count, sizeof(*fst));
    NkXbEntry *entries = (NkXbEntry *)calloc(file_count, sizeof(*entries));
    XbOffsetIndex *offsets = (XbOffsetIndex *)calloc(file_count, sizeof(*offsets));
    if (!fst || !entries || !offsets) {
        free(fst);
        free(entries);
        free(offsets);
        return NK_ERROR_OUT_OF_MEMORY;
    }

    for (size_t i = 0; i < file_count; i++) {
        uint32_t expanded_size = 0;
        uint32_t packed = 0;
        if (!reader_u32(&reader, &expanded_size) || !reader_u32(&reader, &packed)) {
            free(fst); free(entries); free(offsets);
            return xb_fail(error_message, error_message_size,
                           "truncated XB filesystem row");
        }
        uint32_t compression_code = packed >> 28;
        if (compression_code > (uint32_t)NK_XB_COMPRESSION_NONE) {
            free(fst); free(entries); free(offsets);
            return xb_fail(error_message, error_message_size,
                           "unknown XB compression tag");
        }
        fst[i].expanded_size = expanded_size;
        fst[i].offset = (uint64_t)(packed & 0x0fffffffu) * 4u;
        fst[i].compression = (NkXbCompression)compression_code;
    }

    uint32_t string_expanded_u32 = 0;
    uint32_t string_compressed_u32 = 0;
    if (!reader_align_zero(&reader, 4) ||
        !reader_u32(&reader, &string_expanded_u32) ||
        !reader_u32(&reader, &string_compressed_u32)) {
        free(fst); free(entries); free(offsets);
        return xb_fail(error_message, error_message_size,
                       "truncated XB string-table header");
    }
    size_t string_expanded = (size_t)string_expanded_u32;
    size_t string_compressed = (size_t)string_compressed_u32;
    if (string_expanded == 0 || string_expanded > archive->limits.max_string_table_bytes ||
        string_expanded > NK_XB_MAX_STRING_TABLE_BYTES) {
        free(fst); free(entries); free(offsets);
        return xb_fail(error_message, error_message_size,
                       "invalid or oversized string-table expanded size");
    }
    if (string_compressed > archive->limits.max_string_table_bytes ||
        string_compressed > NK_XB_MAX_STRING_TABLE_BYTES) {
        free(fst); free(entries); free(offsets);
        return xb_fail(error_message, error_message_size,
                       "oversized string-table compressed size");
    }

    uint8_t *string_table = (uint8_t *)malloc(string_expanded);
    if (!string_table) {
        free(fst); free(entries); free(offsets);
        return NK_ERROR_OUT_OF_MEMORY;
    }
    NkResult result = NK_OK;
    if (string_compressed == 0) {
        if (!reader_read(&reader, string_table, string_expanded)) {
            result = xb_fail(error_message, error_message_size,
                             "truncated XB string table");
        }
    } else {
        NkResult lzs_result = NK_ERROR_GENERIC;
        if (string_compressed > 8 && reader_require(&reader, string_compressed - 8)) {
            size_t retail_body_size = string_compressed - 8;
            lzs_result = decode_lzs_body(reader.data + reader.pos, retail_body_size,
                                         string_expanded, &archive->limits,
                                         string_table, error_message,
                                         error_message_size);
            if (lzs_result == NK_OK) {
                reader.pos += retail_body_size;
            }
        }
        if (lzs_result != NK_OK) {
            if (!reader_require(&reader, string_compressed)) {
                result = xb_fail(error_message, error_message_size,
                                 "truncated compressed XB string table");
            } else {
                result = decode_lzs_body(reader.data + reader.pos, string_compressed,
                                         string_expanded, &archive->limits,
                                         string_table, error_message,
                                         error_message_size);
                if (result == NK_OK) {
                    reader.pos += string_compressed;
                }
            }
        } else {
            result = NK_OK;
        }
    }
    if (result != NK_OK) {
        free(string_table); free(fst); free(entries); free(offsets);
        return result;
    }
    if (!reader_align_zero(&reader, 4)) {
        free(string_table); free(fst); free(entries); free(offsets);
        return xb_fail(error_message, error_message_size,
                       "invalid XB string-table alignment");
    }

    XbReader names = { string_table, string_expanded, 0, archive->big_endian };
    for (size_t i = 0; i < file_count; i++) {
        uint8_t name_length = 0;
        uint8_t expected_hash = 0;
        if (!reader_u8(&names, &name_length) || !reader_u8(&names, &expected_hash) ||
            name_length == 0 || name_length > archive->limits.max_name_bytes) {
            free(string_table); free(fst); free(entries); free(offsets);
            return xb_fail(error_message, error_message_size,
                           "invalid XB string-table name length");
        }
        size_t start = names.pos;
        while (names.pos < names.size && names.data[names.pos] != 0) names.pos++;
        if (names.pos >= names.size || names.pos - start != name_length ||
            expected_hash != sjis_hash(names.data + start, name_length) ||
            !normalize_inner_path(names.data + start, name_length,
                                  archive->limits.max_name_bytes,
                                  entries[i].path, sizeof(entries[i].path))) {
            free(string_table); free(fst); free(entries); free(offsets);
            return xb_fail(error_message, error_message_size,
                           "invalid or unsafe XB string-table path");
        }
        names.pos++;
    }
    if (names.pos != names.size) {
        free(string_table); free(fst); free(entries); free(offsets);
        return xb_fail(error_message, error_message_size,
                       "string table has trailing bytes");
    }
    free(string_table);

    size_t data_start = reader.pos;
    if (data_start >= archive->source_size) {
        free(fst); free(entries); free(offsets);
        return xb_fail(error_message, error_message_size,
                       "archive has no file-data section");
    }

    for (size_t i = 0; i < file_count; i++) {
        offsets[i].offset = fst[i].offset;
        offsets[i].index = i;
    }
    qsort(offsets, file_count, sizeof(*offsets), offset_index_compare);

    uint64_t total_expanded = 0;
    uint64_t previous_offset = UINT64_MAX;
    for (size_t position = 0; position < file_count; position++) {
        size_t index = offsets[position].index;
        uint64_t offset = offsets[position].offset;
        XbFstRow row = fst[index];
        if (row.expanded_size == 0 || row.expanded_size > archive->limits.max_entry_bytes ||
            row.expanded_size > NK_XB_MAX_ENTRY_BYTES ||
            offset < data_start || offset >= archive->source_size || (offset & 3u) != 0) {
            free(fst); free(entries); free(offsets);
            return xb_fail(error_message, error_message_size,
                           "FST entry is outside the bounded data section");
        }
        if (previous_offset == offset) {
            free(fst); free(entries); free(offsets);
            return xb_fail(error_message, error_message_size,
                           "duplicate FST data offset");
        }
        previous_offset = offset;
        uint64_t next_offset = position + 1 < file_count
            ? offsets[position + 1].offset : archive->source_size;
        if (next_offset <= offset || next_offset > archive->source_size) {
            free(fst); free(entries); free(offsets);
            return xb_fail(error_message, error_message_size,
                           "FST data offsets are not increasing");
        }
        uint64_t span_size = next_offset - offset;
        uint64_t stored_size = row.expanded_size;
        if (row.compression != NK_XB_COMPRESSION_NONE) {
            if (span_size < 8u) {
                free(fst); free(entries); free(offsets);
                return xb_fail(error_message, error_message_size,
                               "compressed entry is missing its size header");
            }
            if (archive->file_backed) {
                /* The header is checked on the member's first read. */
                stored_size = span_size;
            } else {
                NkResult header_result = xb_check_compressed_header(
                    archive->data + (size_t)offset, span_size, row.compression,
                    row.expanded_size, &archive->limits, archive->big_endian,
                    &stored_size, error_message, error_message_size);
                if (header_result != NK_OK) {
                    free(fst); free(entries); free(offsets);
                    return header_result;
                }
            }
        } else if (stored_size > span_size) {
            free(fst); free(entries); free(offsets);
            return xb_fail(error_message, error_message_size,
                           "raw entry is truncated or exceeds its FST span");
        }

        total_expanded += row.expanded_size;
        if (total_expanded > archive->limits.max_total_expanded_bytes ||
            total_expanded > NK_XB_MAX_TOTAL_EXPANDED_BYTES) {
            free(fst); free(entries); free(offsets);
            return xb_fail(error_message, error_message_size,
                           "total expanded size exceeds the configured limit");
        }
        entries[index].index = index;
        entries[index].offset = offset;
        entries[index].expanded_size = row.expanded_size;
        entries[index].compression = row.compression;
        entries[index].stored_size = stored_size;
        entries[index].span_size = span_size;
    }

    size_t slot_count = 1;
    while (slot_count < file_count * 2u) slot_count <<= 1;
    int32_t *slots = (int32_t *)malloc(slot_count * sizeof(int32_t));
    if (!slots) {
        free(fst); free(entries); free(offsets);
        return NK_ERROR_OUT_OF_MEMORY;
    }
    for (size_t s = 0; s < slot_count; s++) slots[s] = -1;

    for (size_t i = 0; i < file_count; i++) {
        size_t slot = (size_t)path_hash(entries[i].path) & (slot_count - 1u);
        while (slots[slot] != -1) {
            size_t prev_i = (size_t)slots[slot];
            if (strcmp(entries[prev_i].path, entries[i].path) == 0) {
                if (!entries_content_identical(archive, &entries[prev_i], &entries[i])) {
                    free(slots); free(fst); free(entries); free(offsets);
                    return xb_fail(error_message, error_message_size,
                                   "duplicate canonical XB path");
                }
                break;
            }
            slot = (slot + 1u) & (slot_count - 1u);
        }
        if (slots[slot] == -1) {
            slots[slot] = (int32_t)i;
        }
    }
    free(slots);

    free(fst);
    free(offsets);
    archive->entries = entries;
    archive->entry_count = file_count;
    archive->data_start = data_start;
    return NK_OK;
}

void nk_xb_close(NkXbArchive *archive) {
    if (!archive) return;
    xb_close_file_handle(archive);
    free(archive->entries);
    if (archive->owns_data) free((void *)archive->data);
    free(archive->file_path);
    memset(archive, 0, sizeof(*archive));
}

NkResult nk_xb_open_memory(const void *data, size_t data_size,
                           const char *source_name, bool big_endian,
                           const NkXbLimits *limits, NkXbArchive *out_archive,
                           char *error_message, size_t error_message_size) {
    if (error_message && error_message_size > 0) error_message[0] = '\0';
    if (!out_archive || (!data && data_size > 0) || data_size == 0) {
        return xb_fail(error_message, error_message_size,
                       "invalid XB memory input");
    }
    memset(out_archive, 0, sizeof(*out_archive));
    out_archive->limits = normalized_limits(limits);
    out_archive->big_endian = big_endian;
    if (data_size > out_archive->limits.max_archive_bytes ||
        data_size > NK_XB_MAX_ARCHIVE_BYTES) {
        return xb_fail(error_message, error_message_size,
                       "archive exceeds the configured byte limit");
    }
    uint8_t *copy = (uint8_t *)malloc(data_size);
    if (!copy) return NK_ERROR_OUT_OF_MEMORY;
    memcpy(copy, data, data_size);
    out_archive->data = copy;
    out_archive->data_size = data_size;
    out_archive->owns_data = true;
    out_archive->source_size = data_size;
    snprintf(out_archive->source_name, sizeof(out_archive->source_name), "%s",
             source_name && source_name[0] ? source_name : "memory.xb");
    NkResult result = parse_archive(out_archive, error_message, error_message_size);
    if (result != NK_OK) nk_xb_close(out_archive);
    return result;
}

/* Archive member identifiers are stored as Shift-JIS bytes. On POSIX those
 * bytes remain the filesystem name, matching the format-native VFS view. The
 * Win32 path backend is UTF-8, so transcode the validated identifier before
 * passing it to the wide-character writer. */
static bool xb_member_path_to_host_utf8(const char *member,
                                        char *out_path, size_t out_size) {
    if (!member || !out_path || out_size == 0) return false;
#if defined(_WIN32) || defined(_WIN64)
    int wide_count = MultiByteToWideChar(932, MB_ERR_INVALID_CHARS, member, -1,
                                         NULL, 0);
    if (wide_count <= 0) return false;
    WCHAR *wide = (WCHAR *)malloc((size_t)wide_count * sizeof(*wide));
    if (!wide) return false;
    bool okay = MultiByteToWideChar(932, MB_ERR_INVALID_CHARS, member, -1,
                                    wide, wide_count) == wide_count;
    if (okay) {
        int utf8_count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                                             wide, -1, NULL, 0, NULL, NULL);
        if (utf8_count <= 0 || (size_t)utf8_count > out_size) {
            okay = false;
        } else {
            okay = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                                       wide, -1, out_path, utf8_count,
                                       NULL, NULL) == utf8_count;
        }
    }
    free(wide);
    return okay;
#else
    size_t length = strlen(member);
    if (length >= out_size) return false;
    memcpy(out_path, member, length + 1);
    return true;
#endif
}

static char *xb_strdup(const char *value) {
    if (!value) return NULL;
    size_t length = strlen(value);
    if (length == SIZE_MAX) return NULL;
    char *copy = (char *)malloc(length + 1u);
    if (!copy) return NULL;
    memcpy(copy, value, length + 1u);
    return copy;
}

NkResult nk_xb_open_file(const char *path, bool big_endian,
                         const NkXbLimits *limits, NkXbArchive *out_archive,
                         char *error_message, size_t error_message_size) {
    if (error_message && error_message_size > 0) error_message[0] = '\0';
    if (!path || !out_archive) {
        return xb_fail(error_message, error_message_size,
                       "invalid XB file input");
    }
    NkXbLimits effective = normalized_limits(limits);
    int64_t file_size = nk_platform_get_file_size(path);
    if (file_size <= 0) {
        return xb_fail(error_message, error_message_size,
                       "cannot stat XB archive");
    }
    if ((uint64_t)file_size > effective.max_archive_bytes ||
        (uint64_t)file_size > NK_XB_MAX_ARCHIVE_BYTES ||
        (uint64_t)file_size > SIZE_MAX) {
        return xb_fail(error_message, error_message_size,
                       "archive exceeds the configured byte limit");
    }
    size_t size = (size_t)file_size;
    uint8_t *data = (uint8_t *)malloc(size);
    if (!data) return NK_ERROR_OUT_OF_MEMORY;
    FILE *file = nk_fopen_utf8(path, "rb");
    if (!file) {
        free(data);
        return xb_fail(error_message, error_message_size,
                       "cannot open XB archive");
    }
    size_t read_total = 0;
    while (read_total < size) {
        size_t n = fread(data + read_total, 1, size - read_total, file);
        if (n == 0) break;
        read_total += n;
    }
    int close_failed = fclose(file) != 0;
    if (read_total != size || close_failed) {
        free(data);
        return xb_fail(error_message, error_message_size,
                       "XB archive changed or could not be read");
    }

    memset(out_archive, 0, sizeof(*out_archive));
    out_archive->data = data;
    out_archive->data_size = size;
    out_archive->owns_data = true;
    out_archive->source_size = size;
    out_archive->limits = effective;
    out_archive->big_endian = big_endian;
    snprintf(out_archive->source_name, sizeof(out_archive->source_name), "%s", path);
    NkResult result = parse_archive(out_archive, error_message, error_message_size);
    if (result != NK_OK) nk_xb_close(out_archive);
    return result;
}

NkResult nk_xb_open_file_lazy(const char *path, bool big_endian,
                         const NkXbLimits *limits, NkXbArchive *out_archive,
                         char *error_message, size_t error_message_size) {
    if (error_message && error_message_size > 0) error_message[0] = '\0';
    if (!path || !out_archive) {
        return xb_fail(error_message, error_message_size,
                       "invalid XB file input");
    }
    NkXbLimits effective = normalized_limits(limits);
    /* The open is the mount's only lookup by path: both size checks, before the
     * metadata read and after it, ask the handle. */
    XB_TEST_COUNT_LAZY_PATH_CALL();
    FILE *file = nk_fopen_utf8(path, "rb");
    if (!file) {
        /* The strict reader's text for the same input (a missing path or a directory). */
        return xb_fail(error_message, error_message_size,
                       "cannot stat XB archive");
    }
    int64_t file_size = xb_file_handle_size(file);
    if (file_size <= 0) {
        fclose(file);
        return xb_fail(error_message, error_message_size,
                       "cannot stat XB archive");
    }
    if ((uint64_t)file_size > effective.max_archive_bytes ||
        (uint64_t)file_size > NK_XB_MAX_ARCHIVE_BYTES ||
        (uint64_t)file_size > SIZE_MAX) {
        fclose(file);
        return xb_fail(error_message, error_message_size,
                       "archive exceeds the configured byte limit");
    }
    /* Only the metadata prefix is held in memory, never the member data. */
    memset(out_archive, 0, sizeof(*out_archive));
    out_archive->data = NULL;
    out_archive->data_size = 0u;
    out_archive->owns_data = true;
    out_archive->file_backed = true;
    out_archive->file_path = xb_strdup(path);
    out_archive->file_handle = file;
    out_archive->source_size = (uint64_t)file_size;
    out_archive->limits = effective;
    out_archive->big_endian = big_endian;
    snprintf(out_archive->source_name, sizeof(out_archive->source_name), "%s", path);
    int loaded = out_archive->file_path ? xb_file_load_metadata(file, out_archive) : 0;
    XB_TEST_NOTE_LAZY_METADATA(out_archive);
    if (loaded != 1) {
        nk_xb_close(out_archive);
        if (loaded < 0) return NK_ERROR_OUT_OF_MEMORY;
        return xb_fail(error_message, error_message_size,
                       "XB archive metadata could not be read");
    }
    int64_t size_after = xb_file_handle_size(file);
    if (size_after != file_size) {
        nk_xb_close(out_archive);
        return xb_fail(error_message, error_message_size,
                       "XB archive changed or could not be read");
    }
    NkResult result = parse_archive(out_archive, error_message, error_message_size);
    if (result == NK_OK) {
        free((void *)out_archive->data);
        out_archive->data = NULL;
        out_archive->data_size = 0u;
        out_archive->owns_data = false;
        /* A mount holds no descriptor: a title can mount hundreds of archives. The
         * first member read opens the shared handle. */
        xb_close_file_handle(out_archive);
    }
    if (result != NK_OK) nk_xb_close(out_archive);
    return result;
}

NkResult nk_xb_read_entry_range(const NkXbArchive *archive, size_t entry_index,
                                uint64_t offset, void *output,
                                size_t output_capacity, size_t *output_size,
                                char *error_message, size_t error_message_size) {
    if (error_message && error_message_size > 0) error_message[0] = '\0';
    if (output_size) *output_size = 0;
    if (!archive || !archive->entries || entry_index >= archive->entry_count) {
        return xb_fail(error_message, error_message_size,
                       "XB entry index is out of range");
    }
    const NkXbEntry *entry = &archive->entries[entry_index];
    if (entry->expanded_size > SIZE_MAX || entry->span_size > SIZE_MAX ||
        entry->offset > archive->source_size ||
        entry->span_size > archive->source_size - entry->offset ||
        offset > entry->expanded_size) {
        return xb_fail(error_message, error_message_size,
                       "XB entry span exceeds archive");
    }
    uint64_t available = entry->expanded_size - offset;
    size_t amount = output_capacity;
    if ((uint64_t)amount > available) amount = (size_t)available;
    if (amount == 0u) return NK_OK;
    if (!output) return xb_fail(error_message, error_message_size,
                                "XB output buffer is too small");

    NkResult result = NK_OK;
    if (archive->file_backed) {
        int64_t current_size = nk_platform_get_file_size(archive->file_path);
        if (current_size < 0 || (uint64_t)current_size != archive->source_size) {
            xb_close_file_handle((NkXbArchive *)archive);
            return xb_fail(error_message, error_message_size,
                           "XB archive changed or could not be read");
        }
        FILE *file = xb_get_file_handle((NkXbArchive *)archive);
        if (!file) return xb_fail(error_message, error_message_size,
                                  "cannot open XB archive member");
        if (entry->compression == NK_XB_COMPRESSION_NONE) {
            if (!xb_file_read_at(file, entry->offset + offset, output, amount)) {
                xb_close_file_handle((NkXbArchive *)archive);
                result = xb_fail(error_message, error_message_size,
                                 "cannot read XB archive member");
            }
        } else {
            size_t payload_size = (size_t)entry->span_size;
            uint8_t *payload = (uint8_t *)malloc(payload_size);
            uint8_t *decoded = (uint8_t *)malloc((size_t)entry->expanded_size);
            if (!payload || !decoded) {
                result = NK_ERROR_OUT_OF_MEMORY;
            } else if (!xb_file_read_at(file, entry->offset, payload, payload_size)) {
                xb_close_file_handle((NkXbArchive *)archive);
                result = xb_fail(error_message, error_message_size,
                                 "cannot read XB archive member");
            } else {
                result = xb_decode_file_payload(archive, entry, payload, payload_size,
                                                decoded, error_message, error_message_size);
                if (result == NK_OK) {
                    memcpy(output, decoded + (size_t)offset, amount);
                }
            }
            free(payload);
            free(decoded);
        }
    } else {
        if (!archive->data) {
            return xb_fail(error_message, error_message_size,
                           "XB archive data is unavailable");
        }
        if (entry->compression == NK_XB_COMPRESSION_NONE) {
            memcpy(output, archive->data + (size_t)entry->offset + (size_t)offset,
                   amount);
        } else {
            size_t expanded = (size_t)entry->expanded_size;
            uint8_t *decoded = (uint8_t *)malloc(expanded);
            if (!decoded) {
                result = NK_ERROR_OUT_OF_MEMORY;
            } else {
                result = decode_prefixed(archive->data + (size_t)entry->offset,
                                         (size_t)entry->span_size,
                                         entry->compression, expanded,
                                         &archive->limits, archive->big_endian,
                                         decoded, error_message, error_message_size);
                if (result == NK_OK) memcpy(output, decoded + (size_t)offset, amount);
                free(decoded);
            }
        }
    }
    if (result == NK_OK && output_size) *output_size = amount;
    return result;
}

NkResult nk_xb_read_entry(const NkXbArchive *archive, size_t entry_index,
                          void *output, size_t output_capacity,
                          size_t *output_size, char *error_message,
                          size_t error_message_size) {
    if (error_message && error_message_size > 0) error_message[0] = '\0';
    if (output_size) *output_size = 0;
    if (!archive || !archive->entries || entry_index >= archive->entry_count) {
        return xb_fail(error_message, error_message_size,
                       "XB entry index is out of range");
    }
    const NkXbEntry *entry = &archive->entries[entry_index];
    if (entry->expanded_size > SIZE_MAX || entry->expanded_size > output_capacity ||
        (!output && entry->expanded_size > 0)) {
        return xb_fail(error_message, error_message_size,
                       "XB output buffer is too small");
    }
    return nk_xb_read_entry_range(archive, entry_index, 0u, output,
                                  output_capacity, output_size,
                                  error_message, error_message_size);
}

static bool make_member_path(const char *root, const char *member,
                             char *out_path, size_t out_size) {
    if (!root || !root[0] || !member || !member[0] || !out_path || out_size == 0) return false;
    size_t root_len = strlen(root);
    while (root_len > 0 && (root[root_len - 1] == '/' || root[root_len - 1] == '\\')) root_len--;
    int written = snprintf(out_path, out_size, "%.*s%c%s", (int)root_len, root,
                           nk_platform_path_separator(), member);
    return written >= 0 && (size_t)written < out_size;
}

/* The last path separator in a host path: '/' or the host's own separator. On POSIX a
   member name keeps its Shift-JIS bytes, where 0x5C is the trail byte of a character
   such as 0x83 0x5C, never a separator (the parser has already turned every
   standalone backslash into '/'). */
static char *last_host_separator(char *path) {
    char *slash = strrchr(path, '/');
    char host_separator = nk_platform_path_separator();
    if (host_separator != '/') {
        char *other = strrchr(path, host_separator);
        if (other && (!slash || other > slash)) slash = other;
    }
    return slash;
}

static bool make_parent_directory(const char *path) {
    char parent[4096];
    size_t length = strlen(path);
    if (length >= sizeof(parent)) return false;
    memcpy(parent, path, length + 1);
    char *slash = last_host_separator(parent);
    if (!slash) return false;
    *slash = '\0';
    return nk_platform_mkdir_p_private(parent);
}

/* Whether the folder make_parent_directory makes for `path` is past the host's
   path limit. */
static bool parent_path_exceeds_limit(const char *path) {
    char parent[4096];
    size_t length = strlen(path);
    if (length >= sizeof(parent)) return true;
    memcpy(parent, path, length + 1);
    char *slash = last_host_separator(parent);
    if (!slash) return false;
    *slash = '\0';
    return nk_platform_path_exceeds_limit(parent, true);
}

static char xb_ascii_upper(char c) { return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }

/* A Windows device name, alone or before an extension ("NUL", "con.txt"), with the
   blanks Windows drops before the extension ignored ("CON .png" is CON); the same rule
   as a ZIP entry name's (nk_zip.c). The component is parser-normalized Shift-JIS, so a
   stem holding a two-byte character never matches. */
static bool xb_reserved_device(const char *seg, size_t n) {
    static const char *const names[] = { "CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$" };
    char stem[8];
    size_t len = 0;
    while (len < n && seg[len] != '.') ++len;
    while (len > 0 && seg[len - 1] == ' ') --len;
    if (len < 3 || len > 7) return false;
    for (size_t i = 0; i < len; ++i) stem[i] = xb_ascii_upper(seg[i]);
    stem[len] = '\0';
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (strcmp(stem, names[i]) == 0) return true;
    }
    if (memcmp(stem, "COM", 3) != 0 && memcmp(stem, "LPT", 3) != 0) return false;
    return len == 4 && stem[3] >= '1' && stem[3] <= '9';
}

/* Refuses a member name Windows would write somewhere other than the file it names: a
   component ending in a dot or a space, which Windows drops ("a." lands on "a"), or a
   device name (a member "NUL" would be written to the null device). It applies on
   every host, as the ZIP name rules do, so one archive unpacks the same everywhere. A
   Shift-JIS trail byte is never '.' or ' ', so the last byte of a component is ASCII
   when it is one of them. */
static NkResult xb_check_host_member_name(const char *member, char *error_message,
                                          size_t error_message_size) {
    size_t start = 0;
    for (size_t i = 0;; ++i) {
        if (member[i] != '/' && member[i] != '\0') continue;
        const char *seg = member + start;
        size_t len = i - start;
        if (len > 0 && (seg[len - 1] == '.' || seg[len - 1] == ' ')) {
            return xb_fail(error_message, error_message_size,
                           "an XB member name ends in a dot or a space, which Windows "
                           "drops, so it would replace another file");
        }
        if (xb_reserved_device(seg, len)) {
            return xb_fail(error_message, error_message_size,
                           "an XB member is named like a Windows device (CON, NUL, COM1 "
                           "and the like), so it cannot be written as a file");
        }
        if (member[i] == '\0') break;
        start = i + 1u;
    }
    return NK_OK;
}

/* The trail byte of the upper-case letter a two-byte Shift-JIS full-width Latin
   (U+FF41 onto U+FF21), Greek or Cyrillic letter folds onto, or the trail byte itself:
   the letter pairs CP932 encodes after the lead bytes 0x82, 0x83 and 0x84, refused on
   every host so an archive with them unpacks nowhere. Katakana (0x83 0x41 and 0x83
   0x61) are distinct characters. This is not every pair Windows writes as one file:
   CP932 has two encodings of some characters (0xED 0x40 and 0xFA 0x5C are both
   U+7E8A) and NTFS folds other cases (small Roman numerals, 0xFA 0x40, onto capital
   ones, 0x87 0x54); xb_check_host_names_distinct finds those on such a host from the
   names it writes. */
static uint8_t xb_sjis_upper_trail(uint8_t lead, uint8_t trail) {
    if (lead == 0x82u && trail >= 0x81u && trail <= 0x9au) return (uint8_t)(trail - 0x21u);
    if (lead == 0x83u && trail >= 0xbfu && trail <= 0xd6u) return (uint8_t)(trail - 0x20u);
    if (lead == 0x84u && trail >= 0x70u && trail <= 0x7eu) return (uint8_t)(trail - 0x30u);
    if (lead == 0x84u && trail >= 0x80u && trail <= 0x91u) return (uint8_t)(trail - 0x31u);
    return trail;
}

/* Member names compared with ASCII letters folded to upper case and each two-byte
   Shift-JIS character folded by xb_sjis_upper_trail; the hash and the comparison fold
   the same way. The parser has validated every pair. */
static uint32_t xb_folded_name_hash(const char *name) {
    uint32_t value = 2166136261u;
    for (size_t i = 0; name[i] != '\0'; i++) {
        bool pair = sjis_lead((uint8_t)name[i]) && name[i + 1] != '\0';
        value ^= (uint8_t)xb_ascii_upper(name[i]);
        value *= 16777619u;
        if (pair) {
            value ^= xb_sjis_upper_trail((uint8_t)name[i], (uint8_t)name[i + 1]);
            value *= 16777619u;
            i++;
        }
    }
    return value;
}

static bool xb_folded_names_equal(const char *a, const char *b) {
    for (size_t i = 0;; i++) {
        if (xb_ascii_upper(a[i]) != xb_ascii_upper(b[i])) return false;
        if (a[i] == '\0') return true;
        if (sjis_lead((uint8_t)a[i]) && a[i + 1] != '\0') {
            /* a[i] == b[i]: a lead byte is not a letter. */
            uint8_t lead = (uint8_t)a[i];
            i++;
            if (xb_sjis_upper_trail(lead, (uint8_t)a[i]) !=
                xb_sjis_upper_trail(lead, (uint8_t)b[i])) return false;
        }
    }
}

/* Whether members a and b decode to the same bytes: the same expanded size, then the
   same content, compared after decoding so a different compression of the same bytes
   counts as the same. A member that cannot be read is an error, named in
   error_message, not a difference. (The parser's entries_content_identical works on
   entries not yet in the archive, wants one compression, and reads a failed decode as
   a difference, so it does not fit here.) */
static NkResult xb_members_same_content(const NkXbArchive *archive, size_t a, size_t b,
                                        bool *same, char *error_message,
                                        size_t error_message_size) {
    *same = false;
    const NkXbEntry *first = &archive->entries[a];
    const NkXbEntry *second = &archive->entries[b];
    if (first->expanded_size != second->expanded_size) return NK_OK;
    if (first->expanded_size > SIZE_MAX) {
        return xb_fail(error_message, error_message_size,
                       "XB member is too large for this host");
    }
    size_t size = (size_t)first->expanded_size;
    if (size == 0u) {
        *same = true;
        return NK_OK;
    }
    uint8_t *first_bytes = (uint8_t *)malloc(size);
    uint8_t *second_bytes = (uint8_t *)malloc(size);
    NkResult result = NK_OK;
    if (!first_bytes || !second_bytes) {
        result = NK_ERROR_OUT_OF_MEMORY;
    } else {
        size_t first_size = 0;
        size_t second_size = 0;
        result = nk_xb_read_entry(archive, a, first_bytes, size, &first_size,
                                  error_message, error_message_size);
        if (result == NK_OK) {
            result = nk_xb_read_entry(archive, b, second_bytes, size, &second_size,
                                      error_message, error_message_size);
        }
        if (result == NK_OK) {
            *same = first_size == size && second_size == size &&
                    memcmp(first_bytes, second_bytes, size) == 0;
        }
    }
    free(first_bytes);
    free(second_bytes);
    return result;
}

/* A member name for an error message: printable ASCII kept, every other byte (a
   Shift-JIS character, for one) shown as '?', cut to fit. */
static void xb_name_for_message(const char *name, char *out, size_t out_size) {
    size_t used = 0;
    for (size_t i = 0; name[i] != '\0' && used + 1u < out_size; i++) {
        unsigned char c = (unsigned char)name[i];
        out[used++] = c >= 0x20u && c < 0x7fu ? (char)c : '?';
    }
    out[used] = '\0';
}

/* Two different names that land on one host file are safe to unpack exactly when the
   two members hold the same bytes: writing either gives the same file, and the guest
   reads the right bytes under either name. Otherwise the second would silently replace
   the first, so the pair is refused, naming both members. The names come first and the
   message stays under 256 bytes with both at their longest (63 characters each), so a
   256-byte buffer, staging's included, never cuts the second name. `what` follows them. */
static NkResult xb_check_folded_pair(const NkXbArchive *archive, size_t a, size_t b,
                                     const char *what, char *error_message,
                                     size_t error_message_size) {
    bool same = false;
    NkResult result = xb_members_same_content(archive, a, b, &same, error_message,
                                              error_message_size);
    if (result != NK_OK || same) return result;
    char first[64];
    char second[64];
    xb_name_for_message(archive->entries[a].path, first, sizeof(first));
    xb_name_for_message(archive->entries[b].path, second, sizeof(second));
    return xb_fail(error_message, error_message_size,
                   "XB members '%s' and '%s' %s; their contents differ", first, second, what);
}

/* Refuses two members whose names differ only in letter case (ASCII, or the
   full-width Latin, Greek and Cyrillic letters of xb_sjis_upper_trail) and whose
   contents differ: Windows opens both names as one file, so the second would silently
   replace the first. It applies on every host, as the ZIP reader's duplicate rule does;
   xb_check_host_names_distinct adds the rest of the host's own aliases. A pair with the
   same content is kept (a retail disc has them: Hot Shots Tennis, #3262), and each
   further name of the group is compared with the group's first. Names that are
   byte-identical are the parser's accepted duplicates (their bytes were found
   identical), and writing either gives the same file. */
static NkResult xb_check_member_names_distinct(const NkXbArchive *archive,
                                               char *error_message,
                                               size_t error_message_size) {
    size_t count = archive->entry_count;
    if (count < 2u) return NK_OK;
    size_t slot_count = 1u;
    while (slot_count < count * 2u) slot_count <<= 1;
    int32_t *slots = (int32_t *)malloc(slot_count * sizeof(int32_t));
    if (!slots) return NK_ERROR_OUT_OF_MEMORY;
    for (size_t s = 0; s < slot_count; s++) slots[s] = -1;
    NkResult result = NK_OK;
    for (size_t i = 0; i < count && result == NK_OK; i++) {
        const char *name = archive->entries[i].path;
        size_t slot = (size_t)xb_folded_name_hash(name) & (slot_count - 1u);
        while (slots[slot] != -1) {
            size_t prev_index = (size_t)slots[slot];
            const char *prev = archive->entries[prev_index].path;
            if (xb_folded_names_equal(prev, name)) {
                if (strcmp(prev, name) != 0) {
                    result = xb_check_folded_pair(
                        archive, prev_index, i,
                        "have names that differ only in letter case",
                        error_message, error_message_size);
                }
                break;
            }
            slot = (slot + 1u) & (slot_count - 1u);
        }
        if (result == NK_OK && slots[slot] == -1) slots[slot] = (int32_t)i;
    }
    free(slots);
    return result;
}

typedef struct {
    char *host;          /* the name as the host writes it (UTF-8) */
    const char *member;  /* the archive's Shift-JIS name */
    size_t index;        /* the member's entry index */
} XbHostName;

static int xb_host_name_order(const void *a, const void *b) {
    return nk_platform_compare_file_names(((const XbHostName *)a)->host,
                                          ((const XbHostName *)b)->host);
}

/* Refuses two members the host writes as one file, judged on the names it is given:
   on Windows the CP932 name converted to UTF-16, compared as the file system matches
   names (nk_platform_compare_file_names). That covers what xb_sjis_upper_trail does
   not: two CP932 encodings of one character, and case pairs outside its letters. As
   there, two such names with the same content are kept (xb_check_folded_pair); the
   names are sorted, so neighbours are compared and equal content runs through a group.
   On a host whose names are bytes there is nothing more to find. Byte-identical names
   stay the parser's accepted duplicates. A name that cannot be converted is refused
   here, as the unpack would refuse it, so nothing is written. */
static NkResult xb_check_host_names_distinct(const NkXbArchive *archive,
                                             char *error_message,
                                             size_t error_message_size) {
    size_t count = archive->entry_count;
    if (count < 2u || !nk_platform_paths_fold_case()) return NK_OK;
    if (count > SIZE_MAX / sizeof(XbHostName)) return NK_ERROR_OUT_OF_MEMORY;
    XbHostName *names = (XbHostName *)calloc(count, sizeof(XbHostName));
    if (!names) return NK_ERROR_OUT_OF_MEMORY;
    NkResult result = NK_OK;
    char host[NK_PLATFORM_FILE_NAME_UNITS];
    for (size_t i = 0; i < count && result == NK_OK; i++) {
        names[i].member = archive->entries[i].path;
        names[i].index = i;
        if (!xb_member_path_to_host_utf8(names[i].member, host, sizeof(host))) {
            result = xb_fail(error_message, error_message_size,
                             "XB member path is too long or cannot be contained");
        } else if (!(names[i].host = xb_strdup(host))) {
            result = NK_ERROR_OUT_OF_MEMORY;
        }
    }
    if (result == NK_OK) {
        qsort(names, count, sizeof(XbHostName), xb_host_name_order);
        for (size_t i = 1; i < count; i++) {
            if (nk_platform_compare_file_names(names[i - 1u].host, names[i].host) == 0 &&
                strcmp(names[i - 1u].member, names[i].member) != 0) {
                result = xb_check_folded_pair(
                    archive, names[i - 1u].index, names[i].index,
                    "are one file on this host (letter case or Shift-JIS spelling)",
                    error_message, error_message_size);
                if (result != NK_OK) break;
            }
        }
    }
    for (size_t i = 0; i < count; i++) free(names[i].host);
    free(names);
    return result;
}

NkResult nk_xb_unpack(const char *archive_path, const char *destination_root,
                      NkXbProgressCallback progress, void *userdata,
                      char *error_message, size_t error_message_size) {
    if (error_message && error_message_size > 0) error_message[0] = '\0';
    if (!archive_path || !destination_root || !destination_root[0]) {
        return xb_fail(error_message, error_message_size,
                       "invalid XB unpack destination");
    }
    /* The folder is the archive's alone. A disc folder of the same name (FOO.XB.d beside
       FOO.XB) or an earlier unpack would otherwise share it, and a member written with the
       same name as one already there would replace it. */
    if (nk_platform_dir_exists(destination_root) || nk_platform_file_exists(destination_root)) {
        const char *folder = destination_root + strlen(destination_root);
        while (folder > destination_root && folder[-1] != '/' && folder[-1] != '\\') folder--;
        xb_error(error_message, error_message_size,
                 "the archive's unpack folder %s already exists, so nothing was unpacked "
                 "into it", folder);
        return NK_ERROR_ALREADY_EXISTS;
    }
    if (!nk_platform_mkdir_p_private(destination_root)) {
        if (nk_platform_path_exceeds_limit(destination_root, true)) {
            xb_error(error_message, error_message_size,
                     "the archive's unpack folder path is %zu characters, longer than this "
                     "system allows", strlen(destination_root));
            return NK_ERROR_PATH_TOO_LONG;
        }
        return xb_fail(error_message, error_message_size,
                       "cannot create XB unpack destination");
    }

    NkXbArchive archive;
    NkResult result = nk_xb_open_file(archive_path, false, NULL, &archive,
                                      error_message, error_message_size);
    if (result != NK_OK) return result;

    /* Every name is checked before the first member is written, so a refused archive
       writes no member at all. */
    for (size_t i = 0; i < archive.entry_count && result == NK_OK; i++) {
        result = xb_check_host_member_name(archive.entries[i].path, error_message,
                                           error_message_size);
    }
    if (result == NK_OK) {
        result = xb_check_member_names_distinct(&archive, error_message, error_message_size);
    }
    if (result == NK_OK) {
        result = xb_check_host_names_distinct(&archive, error_message, error_message_size);
    }
    if (result != NK_OK) {
        nk_xb_close(&archive);
        if (result == NK_ERROR_OUT_OF_MEMORY && error_message && error_message_size > 0) {
            xb_error(error_message, error_message_size,
                     "out of memory while checking XB member names");
        }
        return result;
    }

    for (size_t i = 0; i < archive.entry_count; i++) {
        const NkXbEntry *entry = &archive.entries[i];
        if (entry->expanded_size > SIZE_MAX) {
            result = xb_fail(error_message, error_message_size,
                             "XB member is too large for this host");
            break;
        }
        uint8_t *decoded = (uint8_t *)malloc((size_t)entry->expanded_size);
        if (!decoded) {
            result = NK_ERROR_OUT_OF_MEMORY;
            break;
        }
        size_t decoded_size = 0;
        result = nk_xb_read_entry(&archive, i, decoded,
                                  (size_t)entry->expanded_size, &decoded_size,
                                  error_message, error_message_size);
        if (result == NK_OK) {
            char host_member[4096];
            char output_path[4096];
            if (!xb_member_path_to_host_utf8(entry->path, host_member,
                                             sizeof(host_member)) ||
                !make_member_path(destination_root, host_member,
                                  output_path, sizeof(output_path))) {
                result = xb_fail(error_message, error_message_size,
                                 "XB member path is too long or cannot be contained");
            } else if (!make_parent_directory(output_path)) {
                /* The member's folder could not be made. When the path is past
                   the host's limit, that is the folder's length, not the archive. */
                if (parent_path_exceeds_limit(output_path)) {
                    xb_error(error_message, error_message_size,
                             "an unpacked archive member's path is %zu characters, longer "
                             "than this system allows", strlen(output_path));
                    result = NK_ERROR_PATH_TOO_LONG;
                } else {
                    result = xb_fail(error_message, error_message_size,
                                     "XB member folder could not be created");
                }
            } else {
                FILE *file = nk_platform_fopen_private(output_path, "wb");
                if (!file) {
                    if (nk_platform_path_exceeds_limit(output_path, false)) {
                        xb_error(error_message, error_message_size,
                                 "an unpacked archive member's path is %zu characters, "
                                 "longer than this system allows", strlen(output_path));
                        result = NK_ERROR_PATH_TOO_LONG;
                    } else {
                        result = NK_ERROR_IO;
                    }
                } else {
                    size_t written = fwrite(decoded, 1, decoded_size, file);
                    int close_failed = fclose(file) != 0;
                    if (written != decoded_size || close_failed) result = NK_ERROR_IO;
                }
            }
        }
        free(decoded);
        if (result != NK_OK) break;
        if (progress && !progress(entry, i + 1, archive.entry_count, userdata)) {
            result = NK_ERROR_CANCELLED;
            break;
        }
    }
    nk_xb_close(&archive);
    if (result == NK_ERROR_IO && error_message && error_message_size > 0 && !error_message[0]) {
        xb_error(error_message, error_message_size, "failed writing XB member");
    }
    if (result == NK_ERROR_OUT_OF_MEMORY && error_message && error_message_size > 0 && !error_message[0]) {
        xb_error(error_message, error_message_size, "out of memory while unpacking XB member");
    }
    return result;
}
