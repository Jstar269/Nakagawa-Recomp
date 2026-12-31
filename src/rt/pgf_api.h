// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#ifndef SR_PGF_API_H
#define SR_PGF_API_H

#include <stddef.h>
#include <stdint.h>
#ifdef _WIN32
#include <wchar.h>
#endif

typedef struct PGF PGF;

/* The first rule the reader refuses an image by. PGF_REFUSE_NONE means accepted. The
 * order of the checks and the names are a contract: tools/nk_core/fonts.py mirrors this
 * reader and its parity test compares these codes, so change both together. */
typedef enum PgfRefusal {
    PGF_REFUSE_NONE = 0,
    PGF_REFUSE_TOO_LARGE,      /* the image is above the 16 MiB ceiling */
    PGF_REFUSE_TRUNCATED,      /* the image is below the 392-byte base header, shorter than its
                                  declared header, or a declared section runs past its end */
    PGF_REFUSE_HEADER_OFFSET,  /* the header offset field is not zero */
    PGF_REFUSE_MAGIC,          /* bytes 4..7 of the header are not "PGF0" */
    PGF_REFUSE_REVISION,       /* revision outside 0..3, or a negative version */
    PGF_REFUSE_HEADER_SIZE,    /* declared header size is neither 392 nor 412, or 412 without revision 3 */
    PGF_REFUSE_GLYPH_RANGE,    /* first glyph index greater than last glyph index */
    PGF_REFUSE_COUNTS,         /* a count or bit width, or the shadow map, is out of range */
    PGF_REFUSE_NO_GLYPHS,      /* the character-pointer count is zero */
    PGF_REFUSE_GLYPH           /* a glyph record, shadow, or composite fails the reader's checks */
} PgfRefusal;

/* What the reader found in an image it accepted, or the refusal it gave for one it did not.
 * Coverage flags say whether the character map resolves a drawable glyph for a probe code:
 * has_latin needs U+0041 and U+0061, has_kana needs U+3042 or U+30A2, has_hangul needs
 * U+AC00 or U+D55C. They feed the slot classification in nk_font.c. */
typedef struct PgfVerdict {
    PgfRefusal refusal;
    uint32_t revision;
    uint32_t header_size;
    uint32_t first_glyph;
    uint32_t last_glyph;
    uint32_t glyph_count;     /* character-pointer entries: the number of glyphs */
    uint32_t char_map_count;  /* character-map entries: the code span from first to last */
    int32_t nominal_h;        /* header 0x24: horizontal size, 26.6 units */
    int32_t nominal_v;        /* header 0x28: vertical size, 26.6 units */
    uint8_t has_latin;
    uint8_t has_kana;
    uint8_t has_hangul;
} PgfVerdict;

/* Run the reader's own open checks on an in-memory image without copying it or keeping
 * it. Returns 1 when the reader would accept the image, and then fills every verdict field.
 * Returns 0 and sets verdict->refusal to the first rule the image fails, or leaves it
 * PGF_REFUSE_NONE when the host could not allocate the reader's subcharmap index, so the
 * image was not judged. Never touches guest memory. */
int pgf_validate_memory(const void *data, size_t size, PgfVerdict *verdict);

/* Built with PGF_COUNT_RANGE_STEPS (test_pgf_public only), every subcharmap range the reader
 * reads, every entry it visits while filling its subcharmap index, and every lookup in that
 * index counts here, so a test can bound what a font with many ranges costs. Without it the
 * count compiles to nothing. */
#ifdef PGF_COUNT_RANGE_STEPS
extern unsigned long long pgf_range_steps;
#endif

PGF *pgf_open(const char *path);
#ifdef _WIN32
PGF *pgf_open_w(const wchar_t *path);
#endif
PGF *pgf_open_memory(const void *data, size_t size);
void pgf_close(PGF *p);
/* The font file an open font was read from: pgf_open_memory of the same bytes gives the same font but for
 * the file name. */
const uint8_t *pgf_image(const PGF *p, size_t *size);
int pgf_has_char(const PGF *p, int char_code);
void pgf_get_font_info(const PGF *p, uint32_t guest_info);
/* The font's tables in the file's order: dimensions, X adjustments, Y adjustments, advances, the shadow
 * map, the two extension tables of revision 3, the character map and the character pointers. Fills in
 * the bytes each takes and returns the size of the whole font. */
#define PGF_TABLES 9
uint32_t pgf_memory_sizes(const PGF *p, uint32_t tables[PGF_TABLES]);
int pgf_get_char_info(const PGF *p, int char_code, int alt_char_code, uint32_t guest_info);
/* What a glyph draw did. The negative results name a glyph image this backend cannot place, so a
 * caller can surface it instead of answering success with nothing drawn. Every byte the draw would
 * touch is still checked before the first pixel is written; a negative result writes nothing. */
typedef enum {
    PGF_DRAW_BAD_BUFFER = -2, /* a bitmap row the glyph covers is not writable guest memory */
    PGF_DRAW_BAD_IMAGE = -1,  /* the 0x18-byte glyph image is not readable guest memory, or has a
                                 NULL buffer with a nonzero size */
    PGF_DRAW_NOTHING = 0,     /* no font or glyph, an empty glyph, a pixel format a PSP does not
                                 draw in, a zero-sized buffer, or a glyph outside the buffer */
    PGF_DRAW_DONE = 1
} PgfDrawStatus;
PgfDrawStatus pgf_draw_glyph_status(const PGF *p, int char_code, int alt_char_code,
                                    uint32_t guest_image);
PgfDrawStatus pgf_draw_glyph_by_id_status(const PGF *p, int glyph_id, uint32_t guest_image);
/* 1 when the draw is PGF_DRAW_DONE, else 0. */
int pgf_draw_glyph(const PGF *p, int char_code, int alt_char_code, uint32_t guest_image);
int pgf_draw_glyph_by_id(const PGF *p, int glyph_id, uint32_t guest_image);

#endif
