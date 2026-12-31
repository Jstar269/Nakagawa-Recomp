// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-11.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors

/* Fonts: sceFont (libfont) over parsed PGF fonts. Extracted from hle.c on 2026-10-31 (#307). */

#include "hle_internal.h"
#include "state_direct.h" /* direct save states: libraries and open fonts (#2146) */

/* sceLibFont. The PSP firmware fonts (flash0 font PGFs) are not on the game ISO, so we load the
 * user-supplied PGF fonts (a font imported into the user-data directory comes first, then an
 * explicit SR_FONTDIR or the executable's sibling `font` directory) and rasterise glyphs with the
 * PGF reader (src/rt/pgf_public.c). A missing configured font is reported as a
 * path/configuration error; there is no current-working-directory retry or synthetic fallback that
 * could hide a bad root. */
static PGF *s_pgf_slot[NK_FONT_SLOT_COUNT];
/* Where each slot's font came from: "user-imported", "project", "unreadable" or "none". */
static const char *s_pgf_slot_source[NK_FONT_SLOT_COUNT];
/* A Latin registry index owns its own opened PGF handle even when it falls back to another
 * same-size index or the project font. This keeps sceFontOpen and flash0: on one resolver. */
static PGF *s_pgf_latin_index[NK_FONT_LATIN_INDEX_COUNT];
static Flash0Sources s_pgf_sources;
static atomic_int s_pgf_state;

/* The SR_FONTLOG switch, read once (hle_env_switch): sceFontNewLib and the opens test it on
 * every call. */
static int font_log_on(void) {
    static int enabled = -1;
    return hle_env_switch(&enabled, "SR_FONTLOG");
}

static PGF *font_open_host_path(const char *path, const char *label, const char *source) {
#ifdef _WIN32
    /* Host paths are UTF-8 (the asset-index convention); Windows opens them wide. */
    wchar_t *wide = NULL;
    PGF *font = NULL;
    if (sr_utf8_to_wide_alloc(path, &wide)) {
        font = pgf_open_w(wide);
        if (!font)
            fprintf(stderr, "font_load: %s %s font could not be opened (%ls)\n", source, label, wide);
        free(wide);
    } else {
        fprintf(stderr, "font_load: %s %s font path is not convertible\n", source, label);
    }
    return font;
#else
    PGF *font = pgf_open(path);
    if (!font)
        fprintf(stderr, "font_load: %s %s font could not be opened (%s)\n", source, label, path);
    return font;
#endif
}

static void font_load(void) {
    int expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&s_pgf_state, &expected, 1,
                                                  memory_order_acq_rel, memory_order_acquire)) {
        while (atomic_load_explicit(&s_pgf_state, memory_order_acquire) == 1) { }
        return;
    }
#ifdef SR_LITE_TITLE_DISC_ID
    flash0_font_sources(&s_pgf_sources);
#else
    /* SR_FONTDIR is read once here, and a bad value is named once; the result is the project
     * root the flash0: device also serves from, so both font paths read the same directories. */
    wchar_t *root = NULL;
    wchar_t *configured = NULL;
    int configured_present = 0;
    int env_ok = sr_wide_env_alloc(L"SR_FONTDIR", &configured, &configured_present);
    if (!env_ok) {
        fprintf(stderr, "font_load: SR_FONTDIR could not be read\n");
    } else if (configured_present) {
        if (!configured[0] || !sr_wide_configured_root_wide_alloc(configured, &root))
            fprintf(stderr, "font_load: SR_FONTDIR is configured but is not a valid absolute path\n");
    } else if (!sr_wide_module_font_root(&root)) {
        fprintf(stderr, "font_load: no SR_FONTDIR and executable font root could not be resolved\n");
    }
    free(configured);
    Flash0Sources sources;
    memset(&sources, 0, sizeof(sources));
    flash0_user_data_root(sources.user_data_dir, sizeof(sources.user_data_dir));
    sources.project_dir[0] = '\0';
    char *root_utf8 = NULL;
    if (root && sr_wide_to_utf8_alloc(root, &root_utf8))
        flash0_copy_root(sources.project_dir, sizeof(sources.project_dir), root_utf8);
    free(root_utf8);
    free(root);
    s_pgf_sources = sources;
#endif
    /* Japanese, the legacy unindexed Latin alias, and Korean keep the slot resolver. The
     * registry's sixteen Latin files resolve separately below, through the same indexed route
     * the flash0: device uses. */
    for (int slot = 0; slot < NK_FONT_SLOT_COUNT; slot++) {
        char path[SR_FLASH0_PATH_MAX + 64];
        const char *from = "none";
        PGF *pgf = NULL;
        if (sr_flash0_font_resolve_path(&s_pgf_sources, (NkFontSlot)slot, path, sizeof(path), &from)) {
            pgf = font_open_host_path(path, sr_flash0_font_slot_label((NkFontSlot)slot), from);
            if (!pgf) from = "unreadable";
        } else {
            fprintf(stderr,
                    "font_load: no %s font in the user-imported cache or the project font directory\n",
                    sr_flash0_font_slot_label((NkFontSlot)slot));
        }
        s_pgf_slot[slot] = pgf;
        s_pgf_slot_source[slot] = from;
    }
    for (int index = 0; index < NK_FONT_LATIN_INDEX_COUNT; index++) {
        char path[SR_FLASH0_PATH_MAX + 64];
        char label[64];
        const char *from = "none";
        int served_index = -3;
        PGF *pgf = NULL;
        snprintf(label, sizeof(label), "Latin registry index %d", index + 1);
        if (sr_flash0_font_resolve_latin_index_path(&s_pgf_sources, index, path, sizeof(path),
                                                    &from, &served_index)) {
            pgf = font_open_host_path(path, label, from);
            if (!pgf) from = "unreadable";
        } else {
            fprintf(stderr, "font_load: no source for Latin registry index %d (%s)\n",
                    index + 1, nk_font_latin_index_filename(index));
        }
        s_pgf_latin_index[index] = pgf;
    }
    if (font_log_on())
        fprintf(stderr, "font_load: japanese=%s legacy-latin=%s korean=%s\n",
                s_pgf_slot_source[NK_FONT_SLOT_JAPANESE], s_pgf_slot_source[NK_FONT_SLOT_LATIN],
                s_pgf_slot_source[NK_FONT_SLOT_KOREAN]);
    atomic_store_explicit(&s_pgf_state, 2, memory_order_release);
}
#ifdef SR_HLE_THREAD_SELFTEST
/* Test seam: drop the loaded fonts so the next font_load resolves them again, and name the
 * source a slot came from ("user-imported", "project", "unreadable" or "none"). */
void sr_font_test_reset(void) {
    for (int slot = 0; slot < NK_FONT_SLOT_COUNT; slot++) {
        if (s_pgf_slot[slot]) pgf_close(s_pgf_slot[slot]);
        s_pgf_slot[slot] = NULL;
        s_pgf_slot_source[slot] = NULL;
    }
    for (int index = 0; index < NK_FONT_LATIN_INDEX_COUNT; index++) {
        if (s_pgf_latin_index[index]) pgf_close(s_pgf_latin_index[index]);
        s_pgf_latin_index[index] = NULL;
    }
    memset(&s_pgf_sources, 0, sizeof(s_pgf_sources));
    atomic_store_explicit(&s_pgf_state, 0, memory_order_release);
}
const char *sr_font_test_slot_source(int slot) {
    font_load();
    if (slot < 0 || slot >= NK_FONT_SLOT_COUNT || !s_pgf_slot_source[slot]) return "none";
    return s_pgf_slot_source[slot];
}
#endif

/* sceFont library layer (PPSSPP model). The bookkeeping lives host-side (mirrors PPSSPP's FontLib and
 * LoadedFont). The library and its open fonts lie in blocks from the game's own allocator, the same ones
 * that a PSP asks for, so that a game's memory fills as it does there. Measured on a PSP-3000
 * (PSP-HLE-FONT-CALLS-001); pspautotests tests/font at f573fe8c, recorded on a PSP, agrees:
 *   - A library takes four blocks: its struct, whose address is the handle; a place of 0x4c bytes for
 *     each font it may have open; 0x230 bytes more for each; and 0xbd0 bytes.
 *   - Every open takes the lowest free place, whose address is the font's handle. Without a free place
 *     it answers TOO_MANY, whichever font it asks for.
 *   - A font takes its whole file and 0x0c bytes in mode 1, 0x0c bytes when the game holds it in memory,
 *     and one block for each of its nine tables in any other mode. Two opens of the same font in one
 *     library share that memory, and the last close gives it back.
 *   - A closed place keeps its font until another open takes the place: the old handle still answers,
 *     and closing it again answers 0. */
#define SR_FONTLIB_MAGIC    0x464C4942u   /* 'FLIB' */
#define SR_FONTLIB_SIZE     0x4cu
#define SR_FONTLIB_BLOCKS   4
#define SR_FONT_PLACE_SIZE  0x4cu
#define SR_FONT_HEADER_SIZE 0x0cu
#define SR_FONT_ERROR_OOM          0x80460001u
#define SR_FONT_ERROR_INVALID_LIB  0x80460002u
#define SR_FONT_ERROR_INVALID_ARG  0x80460003u
#define SR_FONT_ERROR_TOO_MANY     0x80460009u
#define SR_FONT_ERROR_INVALID_DATA 0x8046000au
/* A new library's fallback character: 0x005F ('_'), pspautotests tests/font/altcharcode.expected
 * "Initial value: 005f" (rev 2ed7c9c5, recorded on a PSP). */
#define SR_FONT_DEFAULT_ALT_CHAR   0x005fu
/* A new library's resolution: 128 x 128 (pspautotests tests/font/newlib.expected and
 * resolution.expected at f573fe8c, recorded on a PSP). */
#define SR_FONT_DEFAULT_RESOLUTION 128.0f
/* sceFontNewLib serves at most 9 fonts: a larger count, a negative one included (the field is
 * read unsigned), gets a 9-font library, and 0 is accepted (pspautotests tests/font/newlib.expected
 * at f573fe8c: -1, 9, 10 and 100 allocate the same total, 0 allocates the least). */
#define SR_FONT_MAX_FONTS          9u
#define SR_FONT_FROM_FILE          0xffffffffu /* no system font's index and mode, and no address */
/* sceFont uses the same measured index map and served-header values as /DATA/FONT. */

typedef struct { uint32_t addr, size; } SrFontBlock; /* a block that the game's allocator gave */

typedef struct {
    int used;             /* 1 live, -1 being made, 0 free */
    uint32_t handle;      /* guest pointer to the FontLibrary struct, the first block */
    SrFontBlock blocks[SR_FONTLIB_BLOCKS];
    uint32_t allocFn, freeFn, userData;
    int numFonts;         /* the places it has for open fonts */
    uint32_t params[11];  /* complete FontNewLibParams (0x2c), retained for callbacks */
    uint16_t altCharCode; /* the fallback character for a missing glyph (sceFontSetAltCharacterCode) */
    float hRes, vRes;     /* sceFontSetResolution; a new library has 128 x 128 */
} SrFontLib;
typedef struct {
    int used;             /* 1 open, -1 being opened, 0 closed or never opened */
    int closing;          /* its library is gone: font_release clears the record */
    unsigned refs;
    uint32_t handle;      /* guest address of the place */
    uint32_t lib;         /* owning FontLibrary handle */
    uint32_t source;      /* index and mode, the address in memory, or SR_FONT_FROM_FILE (font_same_source) */
    SrFontBlock blocks[PGF_TABLES]; /* that memory, in the record of one of the opens that share it */
    const PGF *pgf;       /* PGF backend this font resolves against */
    PGF *ownedPgf;        /* non-NULL for sceFontOpenUserMemory and sceFontOpenUserFile */
    int index;
    int has_registry_info;
    SrFontRegistryInfo registry_info;
} SrFont;
#define SR_FONTLIB_MAX 32
static SrFontLib s_fontlibs[SR_FONTLIB_MAX];
static SrFont s_fonts[SR_FONTLIB_MAX * SR_FONT_MAX_FONTS]; /* library i has the nine from 9 * i on */

/* LoadExec: the old program's libraries and fonts were structs in its own RAM, which the next
 * program reuses. Their records go, so a new library's block at the same address is not taken
 * for a live object and the 32 library slots start free; the PGF copies sceFontOpenUserMemory
 * and sceFontOpenUserFile made are closed. The loaded system fonts stay cached. No guest code
 * runs during the reset, so no font is held (refs) across it. */
void hle_font_loadexec_reset(void) {
    PGF *owned[sizeof(s_fonts) / sizeof(s_fonts[0])];
    size_t owned_count = 0;
    hle_lock();
    for (size_t i = 0; i < sizeof(s_fonts) / sizeof(s_fonts[0]); i++)
        if (s_fonts[i].ownedPgf) owned[owned_count++] = s_fonts[i].ownedPgf;
    memset(s_fontlibs, 0, sizeof(s_fontlibs));
    memset(s_fonts, 0, sizeof(s_fonts));
    hle_unlock();
    for (size_t i = 0; i < owned_count; i++) pgf_close(owned[i]);
}

/* The live library with this handle, or NULL. Holds hle_lock. */
static SrFontLib *fontlib_find_locked(uint32_t handle) {
    for (size_t i = 0; handle && i < SR_FONTLIB_MAX; i++)
        if (s_fontlibs[i].used == 1 && s_fontlibs[i].handle == handle) return &s_fontlibs[i];
    return NULL;
}
static SrFont *font_places(const SrFontLib *lib) { return &s_fonts[(lib - s_fontlibs) * SR_FONT_MAX_FONTS]; }
/* Whether two opens share their memory: the same system font in the same mode, the same address, or files with the
 * same bytes. Holds hle_lock. */
static int font_same_source(const SrFont *a, const SrFont *b) {
    size_t a_size = 0, b_size = 0;
    if (a->source != b->source || a->source != SR_FONT_FROM_FILE) return a->source == b->source;
    const uint8_t *a_bytes = pgf_image(a->ownedPgf, &a_size), *b_bytes = pgf_image(b->ownedPgf, &b_size);
    return a_size == b_size && memcmp(a_bytes, b_bytes, a_size) == 0;
}

static int fontlib_snapshot(uint32_t handle, SrFontLib *out) {
    hle_lock();
    const SrFontLib *lib = fontlib_find_locked(handle);
    if (lib && out) *out = *lib;
    hle_unlock();
    return lib != NULL;
}
/* The PGF a handle is bound to, open or closed, with a reference the caller releases. Handle
 * identity is preserved: a missing glyph is reported by pgf.c rather than silently switching to
 * another registry font. */
static const PGF *font_acquire(uint32_t handle, SrFont **record) {
    const PGF *pgf = NULL;
    if (record) *record = NULL;
    if (!handle) return NULL;
    hle_lock();
    for (size_t i = 0; i < sizeof(s_fonts) / sizeof(s_fonts[0]); i++)
        if (s_fonts[i].pgf && !s_fonts[i].closing && s_fonts[i].handle == handle) {
            s_fonts[i].refs++;
            pgf = s_fonts[i].pgf;
            if (record) *record = &s_fonts[i];
            break;
        }
    hle_unlock();
    return pgf;
}
static void font_release(SrFont *f) {
    PGF *destroy = NULL;
    if (!f) return;
    hle_lock();
    if (f->refs) f->refs--;
    if (f->closing && f->refs == 0 && f->ownedPgf) {
        destroy = f->ownedPgf; f->ownedPgf = NULL; f->pgf = NULL;
    }
    if (f->closing && f->refs == 0 && !f->ownedPgf)
        memset(f, 0, sizeof(*f));
    hle_unlock();
    if (destroy) pgf_close(destroy);
}

/* A guest allocator result is usable only when it is word-aligned, its whole span is
 * guest-writable and it overlaps no block of a library or an open font; a duplicate or
 * overlapping return would alias one handle's state onto another's. The PSP's libfont keeps
 * words in these blocks, and an Allegrex word store to an address that is not a
 * multiple of 4 raises an address error, so the PSP's libfont cannot have used a misaligned
 * block either. Rejected blocks are not passed to freeFunc: an out-of-range block is not the
 * guest's, and an overlapping one belongs to a live object. Host policy: what the PSP's libfont
 * does with such a block is UNMEASURED, so this fails closed. The caller answers OOM; a refused
 * non-NULL block is named on stderr so it is not mistaken for the guest allocator running out
 * (a NULL return is that, and is not logged). Holds hle_lock. */
static int font_alloc_refused(uint32_t addr, uint32_t size, const char *reason) {
    fprintf(stderr, "sceFont: allocator block 0x%08x (0x%x bytes) refused: %s; answering OOM\n",
            addr, size, reason);
    return 0;
}
static int font_blocks_overlap(const SrFontBlock *blocks, int count, uint32_t addr, uint32_t size) {
    for (int i = 0; i < count; i++)
        if (blocks[i].size && blocks[i].addr < (uint64_t)addr + size &&
            addr < (uint64_t)blocks[i].addr + blocks[i].size) return 1;
    return 0;
}
static int font_alloc_span_free_locked(uint32_t addr, uint32_t size) {
    if (!addr) return 0;
    if ((addr & 3u) != 0u) return font_alloc_refused(addr, size, "not word-aligned");
    if (!sr_guest_span_writable(addr, size))
        return font_alloc_refused(addr, size, "not writable guest memory");
    for (size_t i = 0; i < sizeof(s_fontlibs) / sizeof(s_fontlibs[0]); i++)
        if (font_blocks_overlap(s_fontlibs[i].blocks, SR_FONTLIB_BLOCKS, addr, size))
            return font_alloc_refused(addr, size, "overlaps a live font library");
    for (size_t i = 0; i < sizeof(s_fonts) / sizeof(s_fonts[0]); i++)
        if (font_blocks_overlap(s_fonts[i].blocks, PGF_TABLES, addr, size))
            return font_alloc_refused(addr, size, "overlaps a live font");
    return 1;
}
/* Hand blocks back to the game in this order, with no HLE lock held: its own code runs. */
static void font_give_back(CpuState *s, const SrFontLib *lib, const SrFontBlock *blocks, int count) {
    for (int i = 0; i < count; i++)
        if (blocks[i].addr) (void)ge_call_guest_rv(s, lib->freeFn, lib->userData, blocks[i].addr, 0);
}
/* Ask the game for blocks of these sizes, one after the other, and note them in `into`, which belongs to a
 * record that the caller has reserved. A block of 0 bytes is asked for as well and may be NULL. When the
 * game refuses one, nothing more is asked for, the others go back and the answer is 0. (A PSP was seen to
 * stop at the first refusal; that it gives the earlier blocks back is host policy.) */
static int font_ask(CpuState *s, const SrFontLib *lib, const uint32_t *sizes, int count, SrFontBlock *into) {
    for (int i = 0; i < count; i++) {
        SrFontBlock got[PGF_TABLES];
        uint32_t addr = ge_call_guest_rv(s, lib->allocFn, lib->userData, sizes[i], 0);
        hle_lock();
        int usable = !sizes[i] || font_alloc_span_free_locked(addr, sizes[i]);
        if (usable) {
            into[i] = (SrFontBlock){ addr, sizes[i] };
        } else {
            memcpy(got, into, (size_t)i * sizeof(*into));
            memset(into, 0, (size_t)i * sizeof(*into));
        }
        hle_unlock();
        if (usable) continue;
        font_give_back(s, lib, got, i);
        return 0;
    }
    return 1;
}
static void font_zero(uint32_t addr, uint32_t size) {
    if (!addr) return;
    for (uint32_t i = 0; i < size; i += 4) MEM_W32(addr + i, 0u);
}

static SrFontRegistryStatus font_registry_info_for_index(uint32_t index, SrFontRegistryInfo *info) {
    font_load();
    return sr_flash0_font_registry_info(&s_pgf_sources, index, info);
}

static const PGF *font_pgf_for_index(uint32_t index) {
    NkFontSlot slot;
    font_load();
    if (!sr_flash0_font_registry_slot(index, &slot) || (unsigned)slot >= NK_FONT_SLOT_COUNT)
        return NULL;
    if (slot == NK_FONT_SLOT_LATIN) {
        if (index == 0u || index > NK_FONT_LATIN_INDEX_COUNT) return NULL;
        return s_pgf_latin_index[index - 1u];
    }
    return s_pgf_slot[slot];
}

/* One 0xA8-byte PGFFontStyle at `st` from a registry index's values: the shape FontInfo embeds
 * at +0x5c and sceFontGetFontList writes one of per font. */
static void font_write_style(uint32_t st, const SrFontRegistryInfo *info);

static void font_overlay_style(uint32_t fi, const SrFontRegistryInfo *info, int userMemory) {
    if (!fi) return;
    /* PGFFontStyle begins at +0x5c. For user-memory PGFs, intrinsic metrics remain useful but
     * registry identity is deliberately unknown. */
    if (!info || userMemory) {
        for (uint32_t i = 0; i < 0x90; i++) MEM_W8(fi + 0x70u + i, 0);
        return;
    }
    font_write_style(fi + 0x5cu, info);
}

static void font_write_style(uint32_t st, const SrFontRegistryInfo *info) {
    const uint32_t fi = st - 0x5cu; /* the offsets below are FontInfo's */
    float f[4] = {
        (float)info->h_size / 64.0f, (float)info->v_size / 64.0f,
        (float)info->h_resolution / 64.0f, (float)info->v_resolution / 64.0f,
    };
    for (int i = 0; i < 4; i++) {
        uint32_t w;
        memcpy(&w, &f[i], sizeof(w));
        MEM_W32(fi + 0x5cu + (uint32_t)i * 4u, w);
    }
    MEM_W32(fi + 0x6c, info->weight);
    MEM_W16(fi + 0x70, (uint16_t)info->family_code);
    MEM_W16(fi + 0x72, (uint16_t)info->style);
    MEM_W16(fi + 0x74, (uint16_t)info->sub_style);
    MEM_W16(fi + 0x76, (uint16_t)info->language_code);
    MEM_W16(fi + 0x78, (uint16_t)info->region_code);
    MEM_W16(fi + 0x7a, (uint16_t)info->country_code);
    for (uint32_t i = 0; i < 64; i++) MEM_W8(fi + 0x7c + i, 0);
    for (uint32_t i = 0; info->font_name[i] && i < 63; i++)
        MEM_W8(fi + 0x7c + i, (uint8_t)info->font_name[i]);
    for (uint32_t i = 0; i < 64; i++) MEM_W8(fi + 0xbc + i, 0);
    const char *file_name = info->file_name ? info->file_name : "";
    for (uint32_t i = 0; file_name[i] && i < 63; i++)
        MEM_W8(fi + 0xbc + i, (uint8_t)file_name[i]);
    MEM_W32(fi + 0xfc, info->extra_attributes);
    MEM_W32(fi + 0x100, info->expire_date);
}

static void font_write_info(uint32_t addr, const PGF *pgf,
                            const SrFontRegistryInfo *info, int userMemory) {
    for (uint32_t i = 0; i < 0x108u; i++) MEM_W8(addr + i, 0u);
    pgf_get_font_info(pgf, addr);
    font_overlay_style(addr, info, userMemory);
}

/* The error-code output of the Open and NewLib calls is written without a NULL check on the PSP,
 * which crashes on a NULL one, so a NULL or unwritable pointer is an unmeasured stop, not a refusal. */
#define FONT_REQUIRE_ERR_PTR(name, ptr)     do {         if (!(ptr) || !sr_guest_span_writable((ptr), 4u))             return hle_unmodelled_stop((name), "with an unwritable error pointer 0x%08x is not measured", (ptr));     } while (0)

static uint32_t h_FontNewLib(CpuState *s) {
    /* sceFontNewLib(a0=FontNewLibParams*, a1=u32* errorCode). PPSSPP param layout:
     * +0 userData, +4 numFonts, +8 cacheData, +0xc allocFunc, +0x10 freeFunc, ... */
    uint32_t params = A0, errPtr = A1;
    FONT_REQUIRE_ERR_PTR("sceFontNewLib", errPtr);
    /* The whole 0x2c-byte FontNewLibParams block is retained, so all of it must be guest memory
     * before any word is read or the allocator is called. */
    SrFontLib L;
    memset(&L, 0, sizeof(L));
    if (params && sr_guest_span_readable(params, (uint32_t)sizeof(L.params)))
        for (uint32_t i = 0; i < 11u; i++) L.params[i] = MEM_R32(params + i * 4u);
    L.userData = L.params[0];
    /* Measured clamp, not a refusal: see SR_FONT_MAX_FONTS. */
    const uint32_t fonts = L.params[1] > SR_FONT_MAX_FONTS ? SR_FONT_MAX_FONTS : L.params[1];
    L.numFonts = (int)fonts;
    L.allocFn = L.params[3];
    L.freeFn = L.params[4];
    L.altCharCode = SR_FONT_DEFAULT_ALT_CHAR;
    L.hRes = L.vRes = SR_FONT_DEFAULT_RESOLUTION;
    if (!L.allocFn || !L.freeFn) { MEM_W32(errPtr, SR_FONT_ERROR_INVALID_ARG); return 0; }
    font_load();
    SrFontLib *record = NULL;
    hle_lock();
    for (size_t i = 0; i < SR_FONTLIB_MAX && !record; i++)
        if (!s_fontlibs[i].used) { record = &s_fontlibs[i]; record->used = -1; }
    hle_unlock();
    if (!record) { MEM_W32(errPtr, SR_FONT_ERROR_TOO_MANY); return 0; }
    const uint32_t sizes[SR_FONTLIB_BLOCKS] = {
        SR_FONTLIB_SIZE, fonts * SR_FONT_PLACE_SIZE, fonts * 0x230u, 0xbd0u
    };
    const int made = font_ask(s, &L, sizes, SR_FONTLIB_BLOCKS, record->blocks);
    if (made) {
        L.handle = record->blocks[0].addr;
        font_zero(L.handle, SR_FONTLIB_SIZE);
        MEM_W32(L.handle + 0x00, SR_FONTLIB_MAGIC);
        MEM_W32(L.handle + 0x04, fonts);
        MEM_W32(L.handle + 0x08, L.userData);
        MEM_W32(L.handle + 0x0c, L.allocFn);
        MEM_W32(L.handle + 0x10, L.freeFn);
        L.used = 1;
    }
    hle_lock();
    memcpy(L.blocks, record->blocks, sizeof(L.blocks));
    if (made) *record = L;
    else memset(record, 0, sizeof(*record));
    hle_unlock();
    MEM_W32(errPtr, made ? 0u : SR_FONT_ERROR_OOM);
    if (font_log_on())
        fprintf(stderr, "h_FontNewLib: params=0x%08x numFonts=%u alloc=0x%08x free=0x%08x -> lib=0x%08x\n",
                params, fonts, L.allocFn, L.freeFn, L.handle);
    return L.handle;
}
/* The end of every open: give `font` the lowest free place of the library, and ask the game for blocks of
 * these sizes unless an open font of the same source holds them already. Answers the handle. When it
 * fails, the font's own PGF is closed. */
static uint32_t font_open_common(CpuState *s, uint32_t lib, SrFont font, const uint32_t *sizes, int count,
                                 uint32_t errPtr) {
    uint32_t error = 0u;
    SrFont *place = NULL;
    PGF *replaced = NULL;
    SrFontLib L;
    int shared = 0;
    hle_lock();
    const SrFontLib *live = fontlib_find_locked(lib);
    if (!live) error = SR_FONT_ERROR_INVALID_LIB;
    else if (!font.pgf) error = SR_FONT_ERROR_INVALID_DATA;
    else {
        L = *live;
        SrFont *places = font_places(live);
        for (int i = 0; i < L.numFonts; i++) {
            SrFont *f = &places[i];
            if (f->used == 1 && font_same_source(f, &font)) shared = 1;
            if (!place && !f->used && !f->closing && !f->refs) {
                place = f;
                font.handle = L.blocks[1].addr + (uint32_t)i * SR_FONT_PLACE_SIZE;
            }
        }
        if (place) {
            replaced = place->ownedPgf;
            memset(place, 0, sizeof(*place));
            place->used = -1;
        } else {
            error = SR_FONT_ERROR_TOO_MANY;
        }
    }
    hle_unlock();
    if (replaced) pgf_close(replaced);
    if (!error && !shared && !font_ask(s, &L, sizes, count, place->blocks)) error = SR_FONT_ERROR_OOM;
    if (place) {
        font.used = 1;
        font.lib = lib;
        hle_lock();
        memcpy(font.blocks, place->blocks, sizeof(font.blocks));
        if (error) memset(place, 0, sizeof(*place));
        else *place = font;
        hle_unlock();
    }
    if (error && font.ownedPgf) pgf_close(font.ownedPgf);
    MEM_W32(errPtr, error);
    return error ? 0u : font.handle;
}
/* The blocks of a system font, in order. The runtime reads its own copy of the font and leaves the blocks
 * alone; it asks for them only so that the game's memory fills as on a PSP. A stand-in can be larger than
 * the font it stands for, so it asks for no more than the console's largest font of its kind (the sizes of
 * jpn0, ltn6 and kr0, and the largest sums of tables in tests/font/open.expected): a game whose memory is
 * enough on a PSP must not run out of it here. The PSP-3000 gave nine blocks and the sizes of the first
 * five; the order of the other four is that of the reads in tests/font/openfile.expected. */
static int font_system_sizes(const SrFontRegistryInfo *info, const PGF *pgf, int whole,
                             uint32_t sizes[PGF_TABLES]) {
    static const struct { uint32_t file, tables; } most[NK_FONT_SLOT_COUNT] = {
        [NK_FONT_SLOT_JAPANESE] = { 1581700u, 145844u },
        [NK_FONT_SLOT_LATIN] = { 77032u, 17160u },
        [NK_FONT_SLOT_KOREAN] = { 394192u, 51856u },
    };
    const uint32_t file = pgf_memory_sizes(pgf, sizes);
    if (whole) {
        const uint32_t limit = most[info->slot].file;
        sizes[0] = (file < limit ? file : limit) + SR_FONT_HEADER_SIZE;
        return 1;
    }
    uint32_t left = most[info->slot].tables;
    for (int i = 0; i < PGF_TABLES; i++) {
        if (sizes[i] > left) sizes[i] = left;
        left -= sizes[i];
    }
    return PGF_TABLES;
}
static uint32_t h_FontOpen(CpuState *s) {
    FONT_REQUIRE_ERR_PTR("sceFontOpen", A3);
    /* sceFontOpen(a0=lib, a1=index, a2=mode, a3=u32* errorCode). A NULL library answers
     * INVALID_LIB, and an index past the system font list (-1 and 50 measured) INVALID_ARG
     * (pspautotests tests/font/open.expected at f573fe8c, recorded on a PSP). */
    if (!fontlib_snapshot(A0, NULL)) {
        if (A3) MEM_W32(A3, SR_FONT_ERROR_INVALID_LIB);
        return 0;
    }
    if (A1 >= SR_FONT_REGISTRY_COUNT) {
        if (A3) MEM_W32(A3, SR_FONT_ERROR_INVALID_ARG);
        return 0;
    }
    SrFontRegistryInfo info;
    SrFontRegistryStatus status = font_registry_info_for_index(A1, &info);
    const PGF *pgf = status == SR_FONT_REGISTRY_PRESENT ? font_pgf_for_index(A1) : NULL;
    if (!pgf || !info.file_name) {
        if (A3) MEM_W32(A3, SR_FONT_ERROR_INVALID_DATA);
        return 0;
    }
    const int whole = A2 == 1u;
    uint32_t sizes[PGF_TABLES];
    SrFont font;
    memset(&font, 0, sizeof(font));
    font.source = A1 * 2u + (uint32_t)whole;
    font.pgf = pgf;
    font.index = (int)A1;
    font.has_registry_info = 1;
    font.registry_info = info;
    const int count = font_system_sizes(&info, pgf, whole, sizes);
    uint32_t fh = font_open_common(s, A0, font, sizes, count, A3);
    if (font_log_on())
        fprintf(stderr, "h_FontOpen: lib=0x%08x index=%u mode=%u -> font=0x%08x\n", A0, A1, A2, fh);
    return fh;
}
/* Reads via the same VFS as sceIoOpen, defined with the descriptor implementation below. */
static uint32_t font_read_user_file(uint32_t guest_path, uint8_t **bytes, uint32_t *size);
static uint32_t h_FontOpenUserFile(CpuState *s) {
    FONT_REQUIRE_ERR_PTR("sceFontOpenUserFile", A3);
    if (!A1) { MEM_W32(A3, SR_FONT_ERROR_INVALID_ARG); return 0; }
    SrFontLib lib;
    if (!fontlib_snapshot(A0, &lib)) { MEM_W32(A3, SR_FONT_ERROR_INVALID_LIB); return 0; }
    /* Mode 0 uses guest file callbacks, which are not implemented here. */
    if (A2 != 1u) { MEM_W32(A3, 0x80010086u); return 0; }
    uint8_t *bytes = NULL;
    uint32_t size = 0, error = font_read_user_file(A1, &bytes, &size);
    if (error) { MEM_W32(A3, error); return 0; }
    SrFont font;
    memset(&font, 0, sizeof(font));
    font.pgf = font.ownedPgf = pgf_open_memory(bytes, size);
    font.source = SR_FONT_FROM_FILE;
    free(bytes);
    size += SR_FONT_HEADER_SIZE;
    return font_open_common(s, A0, font, &size, 1, A3);
}
static uint32_t h_FontOpenUserMemory(CpuState *s) {
    /* sceFontOpenUserMemory(a0=lib, a1=memAddr, a2=memLen, a3=u32* errorCode). A PSP refuses NULL and a
     * length of 0, and takes any other length, -1 included (pspautotests tests/font/openmem.expected at
     * f573fe8c), so a length beyond guest memory ends with it here. */
    FONT_REQUIRE_ERR_PTR("sceFontOpenUserMemory", A3);
    font_load();
    if (!fontlib_snapshot(A0, NULL)) { MEM_W32(A3, SR_FONT_ERROR_INVALID_LIB); return 0; }
    if (!A1 || !A2) { MEM_W32(A3, SR_FONT_ERROR_INVALID_ARG); return 0; }
    SrFont font;
    memset(&font, 0, sizeof(font));
    font.source = A1;
    uint32_t size = A2 < 16u * 1024u * 1024u ? A2 : 16u * 1024u * 1024u;
    if (A1 < SR_GUEST_RAM_END && size > SR_GUEST_RAM_END - A1) size = SR_GUEST_RAM_END - A1;
    uint8_t *copy = sr_guest_span_readable(A1, size) ? (uint8_t *)malloc(size) : NULL;
    if (copy && sr_guest_copy_in(copy, A1, size)) font.pgf = font.ownedPgf = pgf_open_memory(copy, size);
    free(copy);
    const uint32_t header = SR_FONT_HEADER_SIZE;
    uint32_t fh = font_open_common(s, A0, font, &header, 1, A3);
    if (font_log_on())
        fprintf(stderr, "h_FontOpenUserMemory: lib=0x%08x mem=0x%08x len=%u -> font=0x%08x\n", A0, A1, A2, fh);
    return fh;
}
static uint32_t h_FontClose(CpuState *s) {
    /* sceFontClose(a0=font). The font's memory goes to another open font of the same source, or back to the
     * game (freeFunc(userData, block), PSP ABI) when this was the last one. A closed font and the library's
     * own handle answer 0 too, and nothing happens. */
    SrFontBlock blocks[PGF_TABLES];
    SrFontLib L;
    int known = 0;
    memset(blocks, 0, sizeof(blocks));
    hle_lock();
    for (size_t i = 0; A0 && i < SR_FONTLIB_MAX && !known; i++) {
        if (s_fontlibs[i].used != 1) continue;
        L = s_fontlibs[i];
        known = L.handle == A0;
        SrFont *places = font_places(&s_fontlibs[i]), *font = NULL, *heir = NULL;
        for (int n = 0; n < L.numFonts; n++)
            if (places[n].used >= 0 && places[n].handle == A0) font = &places[n];
        if (!font) continue;
        known = 1;
        if (!font->used) break;
        font->used = 0;
        for (int n = 0; n < L.numFonts; n++)
            if (places[n].used == 1 && font_same_source(&places[n], font) && !places[n].blocks[0].size)
                heir = &places[n];
        memcpy(heir ? heir->blocks : blocks, font->blocks, sizeof(blocks));
        memset(font->blocks, 0, sizeof(font->blocks));
    }
    hle_unlock();
    if (!known) return SR_FONT_ERROR_INVALID_ARG;
    font_give_back(s, &L, blocks, PGF_TABLES);
    return 0;
}
static uint32_t h_FontDoneLib(CpuState *s) {
    /* sceFontDoneLib(a0=lib): retire the library and any fonts still open under it. Their memory goes back
     * first (not measured), then the library's: the fourth block, the second, the third and the first. */
    PGF *destroy[SR_FONT_MAX_FONTS] = { NULL };
    SrFontBlock blocks[SR_FONT_MAX_FONTS][PGF_TABLES];
    SrFontLib L;
    uint32_t error = 0u;
    hle_lock();
    SrFontLib *live = fontlib_find_locked(A0);
    if (!live) error = SR_FONT_ERROR_INVALID_LIB;
    for (uint32_t n = 0; live && n < SR_FONT_MAX_FONTS; n++)
        if (font_places(live)[n].used < 0) error = SR_FONT_ERROR_INVALID_ARG; /* an open waits for the game */
    if (!error) {
        SrFont *places = font_places(live);
        L = *live;
        memset(live, 0, sizeof(*live));
        for (uint32_t n = 0; n < SR_FONT_MAX_FONTS; n++) {
            SrFont *f = &places[n];
            memcpy(blocks[n], f->blocks, sizeof(blocks[n]));
            memset(f->blocks, 0, sizeof(f->blocks));
            f->used = 0;
            f->closing = f->refs != 0u;
            if (f->closing) continue;
            destroy[n] = f->ownedPgf;
            memset(f, 0, sizeof(*f));
        }
    }
    hle_unlock();
    if (error) return error;
    for (uint32_t n = 0; n < SR_FONT_MAX_FONTS; n++) {
        if (destroy[n]) pgf_close(destroy[n]);
        font_give_back(s, &L, blocks[n], PGF_TABLES);
    }
    const SrFontBlock own[SR_FONTLIB_BLOCKS] = { L.blocks[3], L.blocks[1], L.blocks[2], L.blocks[0] };
    font_give_back(s, &L, own, SR_FONTLIB_BLOCKS);
    return 0;
}
static uint32_t h_FontGetFontInfo(CpuState *s) {
    font_load();
    SrFont *f = NULL; const PGF *p = font_acquire(A0, &f);
    /* FontInfo is 0x108 bytes; the whole output span must be guest memory before any write. */
    if (!p || !A1 || !sr_guest_span_writable(A1, 0x108u)) {
        font_release(f);
        return SR_FONT_ERROR_INVALID_ARG;
    }
    font_write_info(A1, p, f && f->has_registry_info ? &f->registry_info : NULL,
                    f ? (f->ownedPgf != NULL) : 1);
    font_release(f);
    return 0;
}
#ifdef SR_HLE_THREAD_SELFTEST
uint32_t sr_font_test_info_for_index(uint32_t index, uint32_t info_addr) {
    SrFontRegistryInfo info;
    if (font_registry_info_for_index(index, &info) != SR_FONT_REGISTRY_PRESENT)
        return SR_FONT_ERROR_INVALID_DATA;
    const PGF *pgf = font_pgf_for_index(index);
    if (!info_addr || !pgf) return SR_FONT_ERROR_INVALID_DATA;
    font_write_info(info_addr, pgf, &info, 0);
    return 0u;
}
#endif
/* The fallback character of the library that owns font record `f` (the default with none). */
static int font_alt_char_for(const SrFont *f) {
    SrFontLib L;
    if (f && fontlib_snapshot(f->lib, &L)) return (int)L.altCharCode;
    return (int)SR_FONT_DEFAULT_ALT_CHAR;
}
/* sceFontSetAltCharacterCode(lib, charCode): set the character a missing glyph falls back to.
 * Measured on a PSP by pspautotests tests/font/altcharcode.expected (rev 2ed7c9c5): a live library
 * returns 0 and stores the code as 16 bits (0 -> 0000, -1 -> ffff, 0xFFFF -> ffff, 0x10000 ->
 * 0000), a NULL library returns 0x80460002; sceFontGetCharInfo for the missing character 0xFFFF
 * then reports a bitmap height of 0 with fallback 0x0000 or 0xFFFF and 2 (the '_' glyph's) with
 * 0x005F. The capture's DoneLib cell writes freed memory and answers 0, which is not modelled:
 * a library handle that is not live stops the run by name. The fallback is kept host-side; the
 * field the PSP's own library struct holds it in is not part of this runtime's library layout. */
static uint32_t h_FontSetAltCharacterCode(CpuState *s) {
    if (!A0) return SR_FONT_ERROR_INVALID_LIB;
    int found = 0;
    hle_lock();
    for (size_t i = 0; i < sizeof(s_fontlibs) / sizeof(s_fontlibs[0]); i++)
        if (s_fontlibs[i].used == 1 && s_fontlibs[i].handle == A0) {
            s_fontlibs[i].altCharCode = (uint16_t)A1;
            found = 1;
            break;
        }
    hle_unlock();
    if (!found)
        return hle_unmodelled_stop("sceFontSetAltCharacterCode",
                                   "on library 0x%08x, which is not live, is not measured", A0);
    return 0;
}
uint32_t h_FontGetCharInfo(CpuState *s) {
    /* CharInfo is 0x3c bytes; the whole output span must be guest memory before any write. */
    uint32_t ci = A2; if (!ci || !sr_guest_span_writable(ci, 0x3cu)) return SR_FONT_ERROR_INVALID_ARG;
    uint32_t cc = A1 & 0xffff;
    SrFont *f = NULL; const PGF *p = font_acquire(A0, &f);
    if (p) { pgf_get_char_info(p, (int)cc, font_alt_char_for(f), ci); font_release(f); return 0; }
    font_release(f);
    return SR_FONT_ERROR_INVALID_ARG;
}


/* A glyph image the draw cannot place: the 0x18-byte GlyphImage is not guest memory or has a
 * NULL buffer, or a bitmap row the glyph covers is not writable guest memory. The PSP's libfont
 * reads and stores through these pointers unchecked, so the run stops by name instead of
 * answering success with nothing drawn. A glyph that is missing or lies wholly outside the
 * buffer is not this, nor is a pixel format a PSP does not draw in: both answer 0. */
static uint32_t font_glyph_image_stop(const char *name, uint32_t gi, PgfDrawStatus status) {
    if (status == PGF_DRAW_BAD_BUFFER)
        return hle_unmodelled_stop(name, "with glyph image 0x%08x, whose bitmap rows are not "
                                   "writable guest memory, is not measured", gi);
    return hle_unmodelled_stop(name, "with glyph image 0x%08x, which is not readable guest "
                               "memory or has a NULL buffer, is not measured", gi);
}

uint32_t h_FontGetCharGlyphImage(CpuState *s) {
    uint32_t cc = A1 & 0xffff, gi = A2;
    if (!gi) return SR_FONT_ERROR_INVALID_ARG;
    SrFont *f = NULL; const PGF *p = font_acquire(A0, &f);
    if (!p) { font_release(f); return SR_FONT_ERROR_INVALID_ARG; }
    PgfDrawStatus drawn = pgf_draw_glyph_status(p, (int)cc, font_alt_char_for(f), gi);
    font_release(f);
    if (drawn < 0) return font_glyph_image_stop("sceFontGetCharGlyphImage", gi, drawn);
    return 0;
}

/* sceFontSetResolution(lib, float hRes, float vRes): the library's resolution, which
 * sceFontFindOptimumFont uses for a style that names none. Measured on a PSP (pspautotests
 * tests/font/resolution.expected at f573fe8c): 1 and infinity are stored and answer 0; -1, 0,
 * -1/128 and -infinity answer INVALID_ARG and change nothing; a NULL library answers
 * INVALID_LIB. The test sets both values alike, so a pair with one bad value is refused whole
 * here, and NaN, which it does not try, is refused with the non-positive values (UNMEASURED).
 * The floats arrive in $f12 and $f13 (MIPS EABI). A library that is not live stops by name, as
 * the other library calls do. */
static uint32_t h_FontSetResolution(CpuState *s) {
    float h = s->f[12], v = s->f[13];
    if (!A0) return SR_FONT_ERROR_INVALID_LIB;
    if (!fontlib_snapshot(A0, NULL))
        return hle_unmodelled_stop("sceFontSetResolution",
                                   "on library 0x%08x, which is not live, is not measured", A0);
    if (!(h > 0.0f) || !(v > 0.0f)) return SR_FONT_ERROR_INVALID_ARG;
    hle_lock();
    for (size_t i = 0; i < sizeof(s_fontlibs) / sizeof(s_fontlibs[0]); i++)
        if (s_fontlibs[i].used == 1 && s_fontlibs[i].handle == A0) {
            s_fontlibs[i].hRes = h;
            s_fontlibs[i].vRes = v;
            break;
        }
    hle_unlock();
    return 0;
}

/* sceFontPixelToPointH/V and sceFontPointToPixelH/V (lib, float value, u32 *errorCode): a size
 * converted between pixels and points at the library's resolution, 72 points to the inch:
 * points = pixels * 72 / res and pixels = points * res / 72, the horizontal pair using hRes and
 * the vertical pair vRes.  pspautotests tests/font/resolution.expected (f573fe8c, recorded on a
 * PSP): at 128 x 128, 5.0 pixels is 2.812500 points and 5.0 points is 8.888889 pixels; at
 * 64 x 64 they are 5.625000 and 4.444445; -5.0 gives the negated result and 0.0 gives 0.0; each
 * writes errorCode 0.  A NULL library writes 0x80460002 and returns 0.0.  The float argument
 * arrives in $f12 (MIPS EABI), the result leaves in $f0, and errorCode is $a1.  The hardware run
 * converts on a library already closed with sceFontDoneLib, and crashes on a NULL errorCode;
 * neither is modeled, so a library that is not live and an unwritable errorCode stop by name.
 * The result is rounded to float after the multiply and divide, as the reference arithmetic. */
static uint32_t font_convert(CpuState *s, const char *name, int vertical, int to_points) {
    const float value = s->f[12];
    if (!A1 || !sr_guest_span_writable(A1, 4u))
        return hle_unmodelled_stop(name, "with an unwritable errorCode 0x%08x is not measured", A1);
    if (!A0) {
        MEM_W32(A1, SR_FONT_ERROR_INVALID_LIB);
        s->f[0] = 0.0f;
        return 0;
    }
    SrFontLib L;
    if (!fontlib_snapshot(A0, &L))
        return hle_unmodelled_stop(name, "on library 0x%08x, which is not live, is not measured", A0);
    const float res = vertical ? L.vRes : L.hRes;
    MEM_W32(A1, 0u);
    s->f[0] = to_points ? value * 72.0f / res : value * res / 72.0f;
    return 0;
}
static uint32_t h_FontPixelToPointH(CpuState *s) { return font_convert(s, "sceFontPixelToPointH", 0, 1); }
static uint32_t h_FontPixelToPointV(CpuState *s) { return font_convert(s, "sceFontPixelToPointV", 1, 1); }
static uint32_t h_FontPointToPixelH(CpuState *s) { return font_convert(s, "sceFontPointToPixelH", 0, 0); }
static uint32_t h_FontPointToPixelV(CpuState *s) { return font_convert(s, "sceFontPointToPixelV", 1, 0); }

/* One served system font's style, as sceFontFindOptimumFont compares it. */
typedef struct {
    float h, v, h_res, v_res;
    uint16_t family, style, language, country;
    const char *name, *file_name;
} SrFontMatchStyle;

/* The requested PGFFontStyle (0xA8 bytes): five floats, then u16 family, style, sub-style,
 * language, region and country, a 64-byte name and a 64-byte file name. */
typedef struct {
    float h, v, h_res, v_res;
    uint16_t family, style, language, country;
    char name[64], file_name[64];
} SrFontStyleRequest;

/* sceFontFindOptimumFont's choice among `count` served fonts, in registry index order: the
 * first font nearest the requested height when one is given, else the last font every given
 * field matches, else index 0. A field that is zero (or an empty string) is not compared; any
 * given field that differs excludes the font. The vertical distance compares the font's
 * vertical size against the requested HEIGHT (fontH), not fontV, which is what reproduces the
 * PSP's "V match" answers. Algorithm from PPSSPP 7fab97c0 Core/HLE/sceFont.cpp
 * (sceFontFindOptimumFont, Font::MatchesStyle; GPL-2.0-or-later, derived-translated); every
 * answer of pspautotests tests/font/optimum.expected at f573fe8c, recorded on a PSP, follows
 * from it. `index_of[i]` is the registry index of fonts[i]. */
static int font_find_optimum_index(const SrFontMatchStyle *fonts, const int *index_of, int count,
                                   const SrFontStyleRequest *req, float lib_h_res,
                                   float lib_v_res) {
    float h_res = req->h_res > 0.0f ? req->h_res : lib_h_res;
    float v_res = req->v_res > 0.0f ? req->v_res : lib_v_res;
    int optimum = -1, nearest = -1;
    float nearest_dist = INFINITY;
    int given = req->family || req->style || req->language || req->country || req->name[0] ||
                req->file_name[0];
    for (int i = 0; i < count; i++) {
        const SrFontMatchStyle *f = &fonts[i];
        if ((req->family && req->family != f->family) ||
            (req->style && req->style != f->style) ||
            (req->language && req->language != f->language) ||
            (req->country && req->country != f->country) ||
            (req->name[0] && strcmp(req->name, f->name ? f->name : "") != 0) ||
            (req->file_name[0] && strcmp(req->file_name, f->file_name ? f->file_name : "") != 0))
            continue;
        if (req->h > 0.0f) {
            float d = fabsf(f->h_res * f->h - h_res * req->h);
            if (d < nearest_dist) { nearest_dist = d; nearest = index_of[i]; }
        }
        if (req->v > 0.0f) {
            float d = fabsf(f->v_res * f->v - v_res * req->h);
            if (d < nearest_dist) { nearest_dist = d; nearest = index_of[i]; }
        }
        if (given) optimum = index_of[i];
    }
    if (nearest >= 0) optimum = nearest;
    return optimum >= 0 ? optimum : 0;
}

#ifdef SR_HLE_THREAD_SELFTEST
/* Test-build-only: font_find_optimum_index over a synthetic inventory (sizes: h, v, h_res,
 * v_res; codes: family, style, language, country) and request. */
int sr_font_test_find_optimum(const float sizes[][4], const uint16_t codes[][4],
                              const char *const names[], const char *const files[], int count,
                              const float req_sizes[4], const uint16_t req_codes[4],
                              const char *req_name, const char *req_file, float lib_h_res,
                              float lib_v_res) {
    SrFontMatchStyle fonts[SR_FONT_REGISTRY_COUNT];
    int index_of[SR_FONT_REGISTRY_COUNT];
    SrFontStyleRequest req;
    if (count < 0 || count > (int)SR_FONT_REGISTRY_COUNT) return -1;
    memset(&req, 0, sizeof(req));
    for (int i = 0; i < count; i++) {
        fonts[i] = (SrFontMatchStyle){ sizes[i][0], sizes[i][1], sizes[i][2], sizes[i][3],
                                       codes[i][0], codes[i][1], codes[i][2], codes[i][3],
                                       names[i], files[i] };
        index_of[i] = i;
    }
    req.h = req_sizes[0]; req.v = req_sizes[1]; req.h_res = req_sizes[2]; req.v_res = req_sizes[3];
    req.family = req_codes[0]; req.style = req_codes[1];
    req.language = req_codes[2]; req.country = req_codes[3];
    snprintf(req.name, sizeof(req.name), "%s", req_name ? req_name : "");
    snprintf(req.file_name, sizeof(req.file_name), "%s", req_file ? req_file : "");
    return font_find_optimum_index(fonts, index_of, count, &req, lib_h_res, lib_v_res);
}
#endif

/* sceFontFindOptimumFont(lib, const SceFontStyle *style, u32 *errorCode): the index of the
 * served system font that best fits the style (font_find_optimum_index), with *errorCode 0.
 * Measured on a PSP (pspautotests tests/font/optimum.expected at f573fe8c): a NULL library and
 * a NULL style both answer 0 with *errorCode INVALID_LIB (0x80460002). Only fonts this runtime
 * serves are candidates; on a console all 18 are. Not measured, so the run stops by name: a
 * library that is not live, an unreadable style and an unwritable error pointer (a NULL one
 * crashes the PSP). */
static uint32_t h_FontFindOptimumFont(CpuState *s) {
    const uint32_t style_size = 0xa8u;
    if (!A2 || !sr_guest_span_writable(A2, 4u))
        return hle_unmodelled_stop("sceFontFindOptimumFont",
                                   "with an unwritable error pointer 0x%08x is not measured", A2);
    if (!A0 || !A1) { MEM_W32(A2, SR_FONT_ERROR_INVALID_LIB); return 0; }
    SrFontLib lib;
    if (!fontlib_snapshot(A0, &lib))
        return hle_unmodelled_stop("sceFontFindOptimumFont",
                                   "on library 0x%08x, which is not live, is not measured", A0);
    if (!sr_guest_span_readable(A1, style_size))
        return hle_unmodelled_stop("sceFontFindOptimumFont",
                                   "with an unreadable style 0x%08x is not measured", A1);
    SrFontStyleRequest req;
    memset(&req, 0, sizeof(req));
    uint32_t w[4];
    for (int i = 0; i < 4; i++) w[i] = MEM_R32(A1 + (uint32_t)i * 4u);
    memcpy(&req.h, &w[0], 4); memcpy(&req.v, &w[1], 4);
    memcpy(&req.h_res, &w[2], 4); memcpy(&req.v_res, &w[3], 4);
    req.family = MEM_R16(A1 + 0x14u);
    req.style = MEM_R16(A1 + 0x16u);
    req.language = MEM_R16(A1 + 0x1au);
    req.country = MEM_R16(A1 + 0x1eu);
    for (uint32_t i = 0; i < 63u; i++) {
        req.name[i] = (char)MEM_R8(A1 + 0x20u + i);
        req.file_name[i] = (char)MEM_R8(A1 + 0x60u + i);
    }
    SrFontRegistryInfo info[SR_FONT_REGISTRY_COUNT];
    SrFontMatchStyle fonts[SR_FONT_REGISTRY_COUNT];
    int index_of[SR_FONT_REGISTRY_COUNT], count = 0;
    for (uint32_t i = 0; i < SR_FONT_REGISTRY_COUNT; i++) {
        if (font_registry_info_for_index(i, &info[i]) != SR_FONT_REGISTRY_PRESENT) continue;
        const SrFontRegistryInfo *r = &info[i];
        fonts[count] = (SrFontMatchStyle){
            (float)r->h_size / 64.0f, (float)r->v_size / 64.0f,
            (float)r->h_resolution / 64.0f, (float)r->v_resolution / 64.0f,
            (uint16_t)r->family_code, (uint16_t)r->style, (uint16_t)r->language_code,
            (uint16_t)r->country_code, r->font_name, r->file_name };
        index_of[count++] = (int)i;
    }
    int index = font_find_optimum_index(fonts, index_of, count, &req, lib.hRes, lib.vRes);
    MEM_W32(A2, 0u);
    return (uint32_t)index;
}
/* ---- sceFontGetNumFontList / sceFontGetFontList: the system font list ----------------------
 * Measured on a PSP by pspautotests tests/font/fontlist.expected (rev 2ed7c9c5, the console's
 * own libfont.prx, a library made with numFonts 4):
 *   - GetNumFontList(lib, &err) returns 18 and sets err 0; a NULL library returns 0 and sets
 *     err 0x80460002.
 *   - GetFontList(lib, styles, num) returns 0 and writes one 0xA8-byte style per font: with num 1
 *     exactly one (the word after it is left alone), the first being the Japanese font (index 0:
 *     10.125 x 10.125 at 128 x 128, family 1, style 103, language 1, country 1). num -1 and 0
 *     return 0 and write nothing. A NULL library returns 0x80460002; NULL styles with a live
 *     library return 0x80460003.
 * 18 is SR_FONT_REGISTRY_COUNT, the measured index map /DATA/FONT and sceFontOpen already use,
 * and each style comes from the same per-index registry values (font_write_style). A count
 * above 1 writes min(num, 18) styles in index order; only the first of them is shown by the
 * capture. Not measured, so the run stops by name: a library handle that is not live (the
 * capture's DoneLib cell reads freed memory and answers like an empty library), a NULL error
 * pointer (the capture notes it crashes), an unwritable style array, and an index whose font is
 * not served (the console has all 18; a missing user font would leave a hole the PSP never
 * shows). */
static uint32_t h_FontGetNumFontList(CpuState *s) {
    if (!A1 || !sr_guest_span_writable(A1, 4u))
        return hle_unmodelled_stop("sceFontGetNumFontList",
                                   "with an unwritable error pointer 0x%08x is not measured", A1);
    if (!A0) { MEM_W32(A1, SR_FONT_ERROR_INVALID_LIB); return 0; }
    if (!fontlib_snapshot(A0, NULL))
        return hle_unmodelled_stop("sceFontGetNumFontList",
                                   "on library 0x%08x, which is not live, is not measured", A0);
    MEM_W32(A1, 0u);
    return SR_FONT_REGISTRY_COUNT;
}
static uint32_t h_FontGetFontList(CpuState *s) {
    const uint32_t style_size = 0xa8u;
    if (!A0) return SR_FONT_ERROR_INVALID_LIB;
    if (!fontlib_snapshot(A0, NULL))
        return hle_unmodelled_stop("sceFontGetFontList",
                                   "on library 0x%08x, which is not live, is not measured", A0);
    if (!A1) return SR_FONT_ERROR_INVALID_ARG;
    int32_t num = (int32_t)A2;
    if (num <= 0) return 0;
    uint32_t count = (uint32_t)num < SR_FONT_REGISTRY_COUNT ? (uint32_t)num : SR_FONT_REGISTRY_COUNT;
    if (!sr_guest_span_writable(A1, count * style_size))
        return hle_unmodelled_stop("sceFontGetFontList",
                                   "with an unwritable style array 0x%08x is not measured", A1);
    SrFontRegistryInfo info[SR_FONT_REGISTRY_COUNT];
    for (uint32_t i = 0; i < count; i++) {
        if (font_registry_info_for_index(i, &info[i]) != SR_FONT_REGISTRY_PRESENT)
            return hle_unmodelled_stop("sceFontGetFontList",
                                       "with font index %u not served is not measured", i);
    }
    for (uint32_t i = 0; i < count; i++) font_write_style(A1 + i * style_size, &info[i]);
    return 0;
}
/* Read an entire user font through the descriptor's actual backing, in the order io_read_now
 * serves it: an enhancement package's rewritten bytes first, then an archive, a host file, or
 * the ISO extent. */
static uint32_t font_read_user_file(uint32_t guest_path, uint8_t **bytes, uint32_t *size) {
    char path[512];
    if (io_guest_path(guest_path, path, sizeof(path)) != 0u) return SR_FONT_ERROR_INVALID_ARG;
    uint32_t fd = h_io_open_path(path, 1u, -1);
    if ((int32_t)fd < 0) return 0x80460005u; /* handler open failed */
    Fd *f = &s_fds[fd];
    uint32_t error = 0u, n = f->size;
    uint8_t *data = NULL;
    if (f->kind != FD_KIND_FILE || n < 16u || n > 16u * 1024u * 1024u) error = SR_FONT_ERROR_INVALID_DATA;
    else if (!(data = (uint8_t *)malloc(n))) error = SR_FONT_ERROR_OOM;
    else if (f->enhancement_data) memcpy(data, f->enhancement_data, n);
    else if (f->archive_vfs) {
        SrArchiveFile file = { f->archive_mount, f->archive_entry, f->size, -1 };
        size_t got = 0;
        if (sr_archive_vfs_read(f->archive_vfs, &file, 0, data, n, &got) != NK_OK || got != n)
            error = 0x80460005u;
    } else if (f->host) {
        if (fseek(f->host, 0, SEEK_SET) != 0 || fread(data, 1, n, f->host) != n) error = 0x80460005u;
    } else if (iso_read(f->lba, 0, data, n) != (int)n) error = 0x80460005u;
    hle_fd_release(f, 0);
    if (error) { free(data); return error; }
    *bytes = data; *size = n;
    return 0;
}

/* ---- direct save states (state_direct.h) ----
 *
 * A system font is the host's file, so a state holds which one a place has and a SHA-256 over all of them:
 * a load finds the same font again, or is refused. A font the game brought is held with its bytes: the
 * game may have reused the memory it came from. A closed place is held like an open one, because its old
 * handle still answers. No library or font is half made at a save point: the thread that makes one waits
 * in an import that no state describes. */

#define FONT_SYSTEM_COUNT (NK_FONT_SLOT_COUNT + NK_FONT_LATIN_INDEX_COUNT)

static void font_system_digest(uint8_t digest[32]) {
    static uint8_t s_digest[32];   /* the system fonts stay loaded, unchanged, for the whole run */
    static int s_digest_ready;
    if (!s_digest_ready) {
        uint8_t each[FONT_SYSTEM_COUNT][32] = {{0}};
        for (int i = 0; i < FONT_SYSTEM_COUNT; i++) {
            const PGF *pgf = i < NK_FONT_SLOT_COUNT ? s_pgf_slot[i] : s_pgf_latin_index[i - NK_FONT_SLOT_COUNT];
            size_t size = 0;
            const uint8_t *image = pgf ? pgf_image(pgf, &size) : NULL;
            if (image) sr_vfpu_sha256(image, size, each[i]);
        }
        sr_vfpu_sha256(each[0], sizeof each, s_digest);
        s_digest_ready = 1;
    }
    memcpy(digest, s_digest, sizeof s_digest);
}

static void font_state_walk(SrStateIo *io, SrFont *f) {
    const size_t at = (size_t)(f - s_fonts);
    const SrFontLib *lib = &s_fontlibs[at / SR_FONT_MAX_FONTS];
    const uint32_t place = (uint32_t)(at % SR_FONT_MAX_FONTS);
    SrFont v = *f;
    int32_t held = v.pgf != NULL, own = v.ownedPgf != NULL;
    size_t image_size = 0;
    const uint8_t *image = own ? pgf_image(v.ownedPgf, &image_size) : NULL;
    uint32_t size = (uint32_t)image_size;
    SR_STATE_FIELD(io, v.used);
    SR_STATE_FIELD(io, v.handle);
    SR_STATE_FIELD(io, v.lib);
    SR_STATE_FIELD(io, v.source);
    SR_STATE_FIELD(io, v.blocks);
    SR_STATE_FIELD(io, v.index);
    SR_STATE_FIELD(io, v.has_registry_info);
    SR_STATE_FIELD(io, held);
    SR_STATE_FIELD(io, own);
    SR_STATE_FIELD(io, size);
    if (io->failed) return;
    if ((v.used != 0 && v.used != 1) || v.closing || v.refs || (held != 0 && held != 1) || (own != 0 && own != 1) ||
        v.used > held || v.has_registry_info != (held && !own) ||
        size > (own ? 16u * 1024u * 1024u : 0u) || (v.source == SR_FONT_FROM_FILE && !own) ||
        (held && (lib->used != 1 || place >= (uint32_t)lib->numFonts || v.lib != lib->handle ||
                  v.handle != lib->blocks[1].addr + place * SR_FONT_PLACE_SIZE))) {
        sr_state_fail(io, "font 0x%08x is not one an open or a close leaves", v.handle);
        return;
    }
    if (!io->loading) {
        if (own) sr_state_bytes(io, (void *)(uintptr_t)image, size);
        return;
    }
    v.pgf = NULL;
    v.ownedPgf = NULL;
    memset(&v.registry_info, 0, sizeof v.registry_info);
    if (own) {
        uint8_t *copy = (uint8_t *)malloc(size ? size : 1u);
        if (!copy) sr_state_fail(io, "out of memory for a font of %u bytes", size);
        else sr_state_bytes(io, copy, size);
        if (!io->failed) v.pgf = v.ownedPgf = pgf_open_memory(copy, size);
        free(copy);
    } else if (held && font_registry_info_for_index((uint32_t)v.index, &v.registry_info) == SR_FONT_REGISTRY_PRESENT) {
        v.pgf = font_pgf_for_index((uint32_t)v.index);
    }
    if (!io->failed && held && !v.pgf) sr_state_fail(io, "font 0x%08x cannot be opened again", v.handle);
    if (io->failed) {
        if (v.ownedPgf) pgf_close(v.ownedPgf);
        return;
    }
    if (f->ownedPgf) pgf_close(f->ownedPgf);
    *f = v;
}

void hle_font_state_walk(SrStateIo *io) {
    int32_t loaded = atomic_load_explicit(&s_pgf_state, memory_order_acquire) == 2;
    SR_STATE_FIELD(io, loaded);
    if (!io->failed && loaded) {
        uint8_t digest[32], held[32];
        font_load();
        font_system_digest(digest);
        memcpy(held, digest, sizeof held);
        sr_state_bytes(io, held, sizeof held);
        if (!io->failed && memcmp(held, digest, sizeof held) != 0)
            sr_state_fail(io, "the fonts installed here are not the ones it was saved with");
    }
    for (size_t i = 0; i < sizeof(s_fontlibs) / sizeof(s_fontlibs[0]) && !io->failed; i++) {
        SrFontLib v = s_fontlibs[i];
        SR_STATE_FIELD(io, v);
        if (io->failed) return;
        if ((v.used != 0 && v.used != 1) || v.numFonts < 0 || v.numFonts > (int)SR_FONT_MAX_FONTS ||
            (v.used && !loaded)) {
            sr_state_fail(io, "font library 0x%08x is not one a call leaves", v.handle);
            return;
        }
        if (io->loading) s_fontlibs[i] = v;
    }
    for (size_t i = 0; i < sizeof(s_fonts) / sizeof(s_fonts[0]) && !io->failed; i++) font_state_walk(io, &s_fonts[i]);
}

void hle_register_font_handlers(void) {
    sr_hle_register(0x67f17ed7, "sceFontNewLib", h_FontNewLib);
    sr_hle_register(0xa834319d, "sceFontOpen", h_FontOpen);
    sr_hle_register(0x574b6fbc, "sceFontDoneLib", h_FontDoneLib);
    sr_hle_register(0x0da7535e, "sceFontGetFontInfo", h_FontGetFontInfo);
    sr_hle_register(0xdcc80c2f, "sceFontGetCharInfo", h_FontGetCharInfo);
    sr_hle_register(0x980f4895, "sceFontGetCharGlyphImage", h_FontGetCharGlyphImage);
    sr_hle_register(0x099ef33c, "sceFontFindOptimumFont", h_FontFindOptimumFont);
    sr_hle_register(0x48293280, "sceFontSetResolution", h_FontSetResolution);
    sr_hle_register(0x3aea8cb6, "sceFontClose", h_FontClose);
    sr_hle_register(0xbb8e7fe6, "sceFontOpenUserMemory", h_FontOpenUserMemory);
    sr_hle_register(0x57fcb733, "sceFontOpenUserFile", h_FontOpenUserFile);
}

/* Registration runs of the shared helpers in hle.c (#307). Each holds one run of this file's
 * registrations, in their order, and is called from the helper where the run stood. */

/* From hle_register_launch_sweep_blocker_handlers(). */
void hle_register_launch_sweep_blocker_font(void) {
    sr_hle_register(0x27f6e642, "sceFontGetNumFontList", h_FontGetNumFontList);
    sr_hle_register(0xbc75d85b, "sceFontGetFontList", h_FontGetFontList);
    sr_hle_register(0xee232411, "sceFontSetAltCharacterCode", h_FontSetAltCharacterCode);
    sr_hle_register(0x74b21701, "sceFontPixelToPointH", h_FontPixelToPointH);
    sr_hle_register(0xf8f0752e, "sceFontPixelToPointV", h_FontPixelToPointV);
    sr_hle_register(0x472694cd, "sceFontPointToPixelH", h_FontPointToPixelH);
    sr_hle_register(0x3c4b7e82, "sceFontPointToPixelV", h_FontPointToPixelV);
}
