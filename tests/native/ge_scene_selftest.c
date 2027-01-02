// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors
//
// ge-scene-selftest: the GE scene record (src/rt/ge_scene.h, #1330 phase 1) against the
// production GE object.
//
// Source-owned display lists run through ge_run_list() with a GPU backend stand-in that records
// every screen-space triangle and sprite ge.c hands it (the real ge_set_gpu_hooks() seam). The
// lists cover a static triangle list, an indexed strip, a 4-weight skinned mesh, a 2-target
// morph, a lit draw with one directional light, a draw into a second target and a through-mode
// sprite. Six checks:
//
// 1. The dump. SR_GESCENE=0 with SR_GESCENE_DIR=<argv[1]> is set before the first PRIM, so ge.c
//    registers its dump; the file is read back and every record is compared, field by field at
//    the offsets ge_scene.h documents, with the record and state the consumer below saw: the
//    identity, the transforms, targets, texture, output and lighting blocks, and every vertex.
// 2. Record and draw agree. For every transform-mode triangle the stand-in received, the three
//    vertices equal, bit for bit, ge_scene_project_for_test() of the record's vertex references
//    in the order draw_prim forms that triangle. That function runs ge.c's own vertex decode,
//    transform and projection under the record's state, the code draw_prim uses, so the check
//    proves that the record names the vertices drawn (its vertex address, stride, indices and
//    triangle order), not that ge.c's transform is right: a transform error would appear on
//    both sides. Stored vertices, weights, morph results, spans and identities are checked
//    against the values written.
// 3. No effect. The same lists with no consumer give the stand-in the same submissions, byte for
//    byte, as with the consumer registered.
// 4. The dump's outcomes: frame numbers that are not plain digits and an empty folder are
//    CONFIG_FAIL, a folder that does not exist is WRITE_FAIL, and a frame that never comes, passes
//    with nothing drawn, or is cut short by the end of the run is NOT_CAPTURED.
// 5. The fixed-function plan of the fragment colour stage (#3494). The record is how a second
//    renderer receives the GE's state; one with no pixel shaders (the New 3DS's PICA200 first)
//    colours a fragment with texture-combiner stages that ge_ff_plan_fragment
//    (src/rt/gpu_fixed/ff_plan.h) plans from the record's texture function, environment colour,
//    fog, alpha test and clear state. Its integer model, ge_ff_model_eval, is compared with ge.c's
//    own arithmetic (ge_shared.h ge_tex_func_apply, ge_fog_mix, ge_alpha_test_compare) over every
//    input of each row of the feature map in k_ff_map, under every multiplier rounding the model
//    offers, because the console's rounding is not measured. The channels are computed
//    independently, so a row whose colour reads two values sweeps both over 0..255, and a row
//    that reads a third (decal over texel alpha, blend toward the environment colour, fog) sweeps
//    all three. A row the plan calls exact must not differ at all; a row it calls approximate
//    must differ by at most its bound, and the bound must equal the largest difference measured,
//    so neither a worse plan nor a loose bound passes. Since the sweeps give every channel one
//    value, each texture-function and fog row adds 4096 fixed points with each channel its own.
//    The alpha-test rows sweep function, reference and alpha on a fragment whose alpha the plan
//    passes exactly (untextured, or a GU_TCC_RGBA replace); a test that would read an
//    approximate alpha must be refused, since a one-code difference can drop a fragment. Two
//    two-stage rows check the composed bound (texture function, then fog), the RGBA add one for
//    equality. A malformed plan must be refused by the evaluator. These cases set the plan's
//    inputs directly; they run no display list.
//
// 6. Frame classes and counts of geometry absent from the dump, from further display lists.
//
// No game input. Runtime entry points a GE list must not reach abort.

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* setenv/unsetenv under a strict -std */
#endif

#include "recomp.h"
#include "debug.h"
#include "ge_shared.h"
#include "ge_scene.h"
#include "gpu_fixed/ff_plan.h"

#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <io.h>
#define dup _dup
#define dup2 _dup2
#define close _close
#define fileno _fileno
#else
#include <unistd.h>
#endif

/* ge.c: the GE frame number, as the scheduler hands it each vblank. */
extern void ge_set_frame(uint32_t frame);

extern uint32_t ge_run_list(uint32_t addr, int resume);

/* ---- Runtime state at its disabled values, and entry points that must stay cold ---- */

uint8_t *g_mem;
CpuState *s_cpu;
uint32_t g_sr_debug;
int g_sr_heap_watch_storage;
int g_sr_metadata_watch;
int g_sr_last_writer_enabled_storage;
int g_sr_mem_watch_count_storage;
atomic_uint_least32_t g_sr_store_armed;
SrMemWatch g_sr_mem_watches[SR_MAX_MEM_WATCHES];
uint32_t g_sr_store_context_pc_storage;
unsigned g_sr_store_context_count;
unsigned g_sr_store_context_limit;
uint32_t g_sr_mem_watch_context_pc;
unsigned g_sr_mem_watch_context_limit;
unsigned g_sr_mem_watch_context_count;
int g_sr_mem_watch_context_fpr = -1;
uint32_t g_sr_mem_watch_context_fpr_value;
int g_sr_store_context_mem_gpr = -1;
uint32_t g_sr_store_context_mem_offset;
unsigned g_sr_store_context_mem_words;

static void unexpected(const char *what, uint32_t addr) {
    fprintf(stderr, "ge_scene_selftest: unexpected runtime call %s addr=0x%08" PRIx32 "\n", what, addr);
    fflush(stderr);
    abort();
}

void sr_oor(uint32_t a, uint32_t v, int store) { (void)v; (void)store; unexpected("sr_oor", a); }
void sr_heap_note_write(uint32_t addr, uint32_t width, uint32_t value, uint32_t pc) {
    (void)width; (void)value; (void)pc;
    unexpected("sr_heap_note_write", addr);
}
void sr_heap_note_bulk_write(uint32_t addr, uint32_t width, uint32_t pc) {
    (void)width; (void)pc;
    unexpected("sr_heap_note_bulk_write", addr);
}
void sr_note_mem_write(uint32_t addr, uint32_t width, uint32_t value, uint32_t pc) {
    (void)width; (void)value; (void)pc;
    unexpected("sr_note_mem_write", addr);
}
int sr_find_last_writer(uint32_t addr, uint32_t width, uint32_t *write_addr,
                        uint32_t *write_width, uint32_t *value, uint32_t *pc) {
    (void)width; (void)write_addr; (void)write_width; (void)value; (void)pc;
    unexpected("sr_find_last_writer", addr);
    return 0;
}
void sr_add_mem_watch(uint32_t start, uint32_t end, const char *label) {
    (void)end; (void)label;
    unexpected("sr_add_mem_watch", start);
}
uint32_t sr_get_ge_status(void) {
    unexpected("sr_get_ge_status", 0u);
    return 0u;
}

static uint64_t s_clock_ns = 1000000u;
uint64_t SDL_GetTicksNS(void) {
    s_clock_ns += 7u;
    return s_clock_ns;
}

static void env_set(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

static int s_failures;
static void expect(int ok, const char *what) {
    if (!ok) {
        fprintf(stderr, "ge_scene_selftest: FAIL %s\n", what);
        s_failures++;
    }
}

/* ---- Source-owned display lists ---- */

#define LIST_MAIN 0x08100000u
#define VERTS     0x08200000u
#define INDICES   0x08280000u

/* col 8888, float normal, float position: 28 bytes. */
#define VT_PLAIN   ((7u << 2) | (3u << 5) | (3u << 7))
#define VT_THROUGH (VT_PLAIN | (1u << 23))
#define VT_INDEX16 (2u << 11)
/* 4 float weights first: 16 + 28 = 44 bytes. */
#define VT_SKIN4   (VT_PLAIN | (3u << 9) | (3u << 14))
/* 2 morph targets of the plain vertex: 56 bytes. */
#define VT_MORPH2  (VT_PLAIN | (1u << 18))

static uint32_t s_pc;
static uint32_t s_vtx = VERTS;

static void W(uint32_t cmd, uint32_t data) {
    uint32_t word = (cmd << 24) | (data & 0xFFFFFFu);
    memcpy(SR_HOST(s_pc), &word, 4);
    s_pc += 4;
}

static uint32_t f24(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u >> 8;
}

static void put_plain(uint32_t addr, float x, float y, float z, uint32_t color) {
    const float normal[3] = { 0.0f, 0.0f, 1.0f };
    const float pos[3] = { x, y, z };
    memcpy(SR_HOST(addr), &color, 4);
    memcpy(SR_HOST(addr + 4u), normal, sizeof normal);
    memcpy(SR_HOST(addr + 16u), pos, sizeof pos);
}

static uint32_t vtx(float x, float y, float z) {
    uint32_t addr = s_vtx;
    put_plain(addr, x, y, z, 0xFF80C040u);
    s_vtx += 28u;
    return addr;
}

static uint32_t skin_vtx(float x, float y, float z, const float w[4]) {
    uint32_t addr = s_vtx;
    memcpy(SR_HOST(addr), w, 16);
    put_plain(addr + 16u, x, y, z, 0xFF2060A0u);
    s_vtx += 44u;
    return addr;
}

static uint32_t morph_vtx(float x0, float y0, float x1, float y1, float z) {
    uint32_t addr = s_vtx;
    put_plain(addr, x0, y0, z, 0xFF0000FFu);
    put_plain(addr + 28u, x1, y1, z, 0xFF00FF00u);
    s_vtx += 56u;
    return addr;
}

/* The expected identity of each PRIM, recorded as the list is written. */
typedef struct {
    uint32_t cmd_addr, type, count, vtype, through, weights, morphs, index_format;
    uint32_t vertex_addr, vertex_stride, vertex_span, index_addr, index_bytes;
} ExpectPrim;
#define MAX_PRIMS 16
static ExpectPrim s_expect[MAX_PRIMS];
static unsigned s_nexpect;

static void prim(uint32_t vtype, uint32_t type, uint32_t count, uint32_t vaddr, uint32_t stride,
                 uint32_t weights, uint32_t morphs, uint32_t iaddr, uint32_t span) {
    W(0x12, vtype);
    if (iaddr) W(0x02, iaddr);
    W(0x01, vaddr);
    ExpectPrim *e = &s_expect[s_nexpect++];
    memset(e, 0, sizeof(*e));
    e->cmd_addr = s_pc;
    e->type = type;
    e->count = count;
    e->vtype = vtype;
    e->through = (vtype >> 23) & 1u;
    e->weights = weights;
    e->morphs = morphs;
    e->index_format = (vtype >> 11) & 3u;
    e->vertex_addr = vaddr;
    e->vertex_stride = stride;
    e->vertex_span = span;
    e->index_addr = iaddr;
    e->index_bytes = iaddr ? count << (e->index_format - 1u) : 0u;
    W(0x04, (type << 16) | count);
}

static void matrix(uint32_t select, uint32_t data, const float *m, int n) {
    W(select, 0);
    for (int i = 0; i < n; i++) W(data, f24(m[i]));
}

#define FRONT (-5.0f)

static const float s_skin_w[4][4] = {
    { 1.0f, 0.0f, 0.0f, 0.0f },
    { 0.5f, 0.5f, 0.0f, 0.0f },
    { 0.25f, 0.25f, 0.25f, 0.25f },
};

static void build_list(void) {
    static const float identity43[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
    static const float world43[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0.125f, -0.0625f, 0 };
    static const float perspective[16] = {
        1, 0, 0, 0,
        0, 1, 0, 0,
        0, 0, -101.0f / 99.0f, -1,
        0, 0, -200.0f / 99.0f, 0,
    };
    /* Bones: four translations. */
    static const float bones[4][12] = {
        { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0.0f, 0.0f, 0.0f },
        { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0.25f, 0.0f, 0.0f },
        { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0.0f, 0.25f, 0.0f },
        { 1, 0, 0, 0, 1, 0, 0, 0, 1, -0.25f, -0.25f, 0.0f },
    };

    uint32_t tris = vtx(-0.4f, -0.4f, FRONT);
    vtx(0.4f, -0.4f, FRONT); vtx(0.0f, 0.4f, FRONT);
    vtx(-0.3f, 0.1f, -6.0f); vtx(0.2f, 0.3f, -7.0f); vtx(0.1f, -0.2f, -4.0f);
    static const uint16_t idx16[6] = { 0, 1, 2, 4, 3, 5 };
    memcpy(SR_HOST(INDICES), idx16, sizeof idx16);
    uint32_t skin = skin_vtx(-0.3f, -0.3f, FRONT, s_skin_w[0]);
    skin_vtx(0.3f, -0.3f, FRONT, s_skin_w[1]);
    skin_vtx(0.0f, 0.3f, FRONT, s_skin_w[2]);
    uint32_t morph = morph_vtx(-0.25f, -0.25f, -0.75f, -0.75f, FRONT);
    morph_vtx(0.25f, -0.25f, 0.75f, -0.75f, FRONT);
    morph_vtx(0.25f, 0.25f, 0.75f, 0.75f, FRONT);
    uint32_t sprite = vtx(10.0f, 12.0f, 0.0f);
    vtx(40.0f, 30.0f, 0.0f);

    s_pc = LIST_MAIN;
    W(0x10, 0x080000);              /* BASE */
    W(0x13, 0);                     /* OFFSETADDR */
    W(0x9C, 0x044000);              /* FRAMEBUFPTR -> 0x04044000 */
    W(0x9D, 512);
    W(0xD2, 3);                     /* PIXFORMAT 8888 */
    W(0xD4, 0);
    W(0xD5, (271u << 10) | 479u);
    W(0x1E, 0);                     /* no texture */
    W(0x23, 0);                     /* no depth test */
    W(0x1D, 0);                     /* no culling: triangles reach the backend in list order */
    W(0x1C, 1);                     /* CLIPENABLE */
    W(0x17, 0);                     /* no lighting */
    W(0x42, f24(240.0f)); W(0x43, f24(-136.0f)); W(0x44, f24(1000.0f));
    W(0x45, f24(240.0f)); W(0x46, f24(136.0f)); W(0x47, f24(30000.0f));
    W(0x4C, 0); W(0x4D, 0);
    matrix(0x3A, 0x3B, world43, 12);
    matrix(0x3C, 0x3D, identity43, 12);
    matrix(0x3E, 0x3F, perspective, 16);
    W(0x2A, 0);                     /* BONEMATRIXNUMBER 0 */
    for (int b = 0; b < 4; b++)
        for (int k = 0; k < 12; k++) W(0x2B, f24(bones[b][k]));
    W(0x2C, f24(0.5f)); W(0x2D, f24(0.5f));    /* MORPHWEIGHT0/1 */

    prim(VT_PLAIN, 3, 6, tris, 28u, 0u, 1u, 0u, 6u);                  /* static list */
    prim(VT_PLAIN | VT_INDEX16, 4, 6, tris, 28u, 0u, 1u, INDICES, 6u); /* indexed strip */
    prim(VT_SKIN4, 3, 3, skin, 44u, 4u, 1u, 0u, 3u);                  /* skinned */
    prim(VT_MORPH2, 5, 3, morph, 56u, 0u, 2u, 0u, 3u);                /* morphed fan */
    /* Lit: one directional light, ambient and diffuse colour. */
    W(0x17, 1);
    W(0x5C, 0x202020); W(0x5D, 0xFF);           /* AMBIENTCOLOR, AMBIENTALPHA */
    W(0x53, 0);                                  /* MATERIALUPDATE: material colours */
    W(0x55, 0x808080); W(0x56, 0xC0C0C0);        /* MATERIALAMBIENT, MATERIALDIFFUSE */
    W(0x18, 1);                                  /* LIGHTENABLE0 */
    W(0x5F, 0);                                  /* LIGHTTYPE0: directional, diffuse */
    W(0x63, f24(0.0f)); W(0x64, f24(0.0f)); W(0x65, f24(1.0f));
    W(0x8F, 0x101010); W(0x90, 0xFFE0C0);        /* LAC0, LDC0 */
    prim(VT_PLAIN, 3, 3, tris + 3u * 28u, 28u, 0u, 1u, 0u, 3u);
    W(0x17, 0);
    /* PSP-GE-RASTER-001 (docs/HARDWARE_ORACLE.md). Distinct test, mask and blend words. */
    W(0xDB, 0xAB3405); W(0xE8, 0x102030); W(0xE9, 0x45);
    W(0xE0, 0x123456); W(0xE1, 0x654321);
    W(0xDC, 0xF07B02); W(0xDD, 0x020401);
    W(0xD8, 3); W(0xD9, 0x456789); W(0xDA, 0xFEDCBA); W(0xE6, 6);
    /* A second target. */
    W(0x9C, 0x088000);
    prim(VT_PLAIN, 3, 3, tris, 28u, 0u, 1u, 0u, 3u);
    W(0x9C, 0x044000);
    prim(VT_THROUGH, 6, 2, sprite, 28u, 0u, 1u, 0u, 2u);             /* through-mode sprite */
    W(0x0F, 0);                     /* FINISH */
    W(0x0C, 0);                     /* END */
}

/* ---- The GPU backend stand-in: every submission, in order ---- */

typedef struct { int kind; GeVtx v[3]; int persp; } Sub;
#define MAX_SUBS 64
static Sub s_subs[MAX_SUBS];
static unsigned s_nsubs;

static void sub_put(int kind, const GeVtx *a, const GeVtx *b, const GeVtx *c, int persp) {
    if (s_nsubs >= MAX_SUBS) { expect(0, "submission log overflow"); return; }
    Sub *s = &s_subs[s_nsubs++];
    memset(s, 0, sizeof(*s));
    s->kind = kind;
    s->persp = persp;
    if (a) s->v[0] = *a;
    if (b) s->v[1] = *b;
    if (c) s->v[2] = *c;
}
static int hook_tri(const GeVtx *a, const GeVtx *b, const GeVtx *c, int persp) {
    sub_put(3, a, b, c, persp);
    return 1;
}
static int hook_sprite(const GeVtx *a, const GeVtx *b, int persp) {
    sub_put(6, a, b, NULL, persp);
    return 1;
}
static int hook_line(const GeVtx *a, const GeVtx *b, int persp) {
    sub_put(1, a, b, NULL, persp);
    return 1;
}
static int hook_point(const GeVtx *a, int persp) {
    sub_put(0, a, NULL, NULL, persp);
    return 1;
}
static void hook_flush(const char *reason) { (void)reason; }
static void hook_vram_dirty(uint32_t addr, uint32_t bytes) { (void)addr; (void)bytes; }

static void hooks_on(void) {
    static GeGpuHooks hooks;
    memset(&hooks, 0, sizeof hooks);
    hooks.tri = hook_tri;
    hooks.sprite = hook_sprite;
    hooks.line = hook_line;
    hooks.point = hook_point;
    hooks.flush = hook_flush;
    hooks.vram_dirty = hook_vram_dirty;
    ge_set_gpu_hooks(&hooks);
}

/* ---- The dump's layout, written here from ge_scene.h's format description ---- */

/* 314 words: magic and size 2, identity 17, transforms 162, targets 5, texture 20, output 25,
 * lighting 83. A vertex is 17 words. */
#define DUMP_FIXED 1256u
#define DUMP_VERTEX 68u

/* The bytes ge_scene.h says a record holds, built field by field in the documented order from
 * the record and its state, independently of ge.c's writer: a writer that swapped, dropped or
 * reordered a field would differ here. record_bytes (bytes 4-7) is left zero. */
typedef struct { uint8_t b[DUMP_FIXED]; size_t n; } DumpImage;
static void di_put(DumpImage *d, const void *p, size_t n) {
    if (d->n + n <= sizeof d->b) memcpy(d->b + d->n, p, n);
    d->n += n;
}
static void di_u32(DumpImage *d, uint32_t v) { di_put(d, &v, 4); }
static void di_i32(DumpImage *d, int v) { int32_t w = (int32_t)v; di_put(d, &w, 4); }
static void di_f32(DumpImage *d, float v) { di_put(d, &v, 4); }
static void di_f32s(DumpImage *d, const float *v, size_t n) {
    for (size_t i = 0; i < n; i++) di_f32(d, v[i]);
}
static void di_u32s(DumpImage *d, const uint32_t *v, size_t n) {
    for (size_t i = 0; i < n; i++) di_u32(d, v[i]);
}

static void dump_image(const GeSceneRecord *rec, DumpImage *d) {
    const GeState *g = rec->ge;
    memset(d, 0, sizeof *d);
    di_u32(d, 0x4D495250u); di_u32(d, 0u);
    /* identity */
    di_u32(d, rec->frame); di_u32(d, rec->list_addr); di_u32(d, rec->cmd_addr);
    di_put(d, &rec->prim_index, 8);
    di_u32(d, rec->type); di_u32(d, rec->count); di_u32(d, rec->vtype); di_u32(d, rec->through);
    di_u32(d, rec->weights); di_u32(d, rec->morphs); di_u32(d, rec->index_format);
    di_u32(d, rec->vertex_addr); di_u32(d, rec->vertex_stride); di_u32(d, rec->vertex_span);
    di_u32(d, rec->index_addr); di_u32(d, rec->index_bytes);
    /* transforms */
    di_f32s(d, g->world, 12); di_f32s(d, g->view, 12); di_f32s(d, g->proj, 16);
    di_f32s(d, g->bone, 96); di_f32s(d, g->tgen, 12);
    di_u32s(d, g->viewport_raw, 6); di_u32(d, g->offsetx); di_u32(d, g->offsety);
    di_i32(d, g->scis_x1); di_i32(d, g->scis_y1); di_i32(d, g->scis_x2); di_i32(d, g->scis_y2);
    di_u32(d, g->minz); di_u32(d, g->maxz);
    /* targets */
    di_u32(d, g->fbp); di_u32(d, g->fbw); di_u32(d, g->fbfmt); di_u32(d, g->zbp); di_u32(d, g->zbw);
    /* texture */
    di_u32(d, (uint32_t)g->tex_enable); di_u32(d, g->tex_addr); di_u32(d, g->tex_bufw);
    di_u32(d, g->tex_fmt); di_u32(d, (uint32_t)g->tex_w); di_u32(d, (uint32_t)g->tex_h);
    di_u32(d, (uint32_t)g->tex_swizzle); di_u32(d, g->tex_wrap); di_u32(d, g->tex_func);
    di_u32(d, g->tex_env); di_u32(d, g->tex_filter); di_u32(d, g->tex_map_mode);
    di_u32(d, g->tex_shade_ls); di_u32(d, g->clut_addr); di_u32(d, g->clut_fmt);
    di_u32(d, g->clut_gen);
    di_f32(d, g->tex_scale_u); di_f32(d, g->tex_scale_v);
    di_f32(d, g->tex_off_u); di_f32(d, g->tex_off_v);
    /* output */
    di_u32(d, (uint32_t)g->blend_enable); di_u32(d, g->blend_mode); di_u32(d, g->blend_fixa);
    di_u32(d, g->blend_fixb); di_u32(d, (uint32_t)g->atest_enable); di_u32(d, g->atest);
    di_u32(d, (uint32_t)g->ztest_enable); di_u32(d, g->ztest);
    di_u32(d, (uint32_t)g->zwrite_disable); di_u32(d, g->depth_clip);
    di_u32(d, (uint32_t)g->fog_enable); di_f32(d, g->fog_end); di_f32(d, g->fog_slope);
    di_u32(d, g->fog_color); di_u32(d, (uint32_t)g->dither_enable);
    di_u32(d, (uint32_t)g->cull_enable); di_u32(d, g->cull); di_u32(d, (uint32_t)g->clear);
    di_u32(d, g->clear_mode); di_u32(d, (uint32_t)g->shade_gouraud);
    di_u32(d, (uint32_t)g->stencil_enable); di_u32(d, (uint32_t)g->color_test_enable);
    di_u32(d, (uint32_t)g->logic_op_enable); di_u32(d, g->mask_rgb);
    di_u32(d, (uint32_t)g->mask_alpha);
    /* lighting */
    di_u32(d, (uint32_t)g->lighting_enable); di_u32(d, (uint32_t)g->light_mode);
    di_u32(d, (uint32_t)g->reverse_normal);
    for (int i = 0; i < 4; i++) di_u32(d, (uint32_t)g->light_on[i]);
    di_u32s(d, g->light_type, 4);
    for (int i = 0; i < 4; i++) di_f32s(d, g->light_pos[i], 3);
    for (int i = 0; i < 4; i++) di_f32s(d, g->light_dir[i], 3);
    for (int i = 0; i < 4; i++) di_f32s(d, g->light_att[i], 3);
    di_f32s(d, g->light_spot_exp, 4); di_f32s(d, g->light_spot_cut, 4);
    di_u32s(d, g->light_acol, 4); di_u32s(d, g->light_dcol, 4); di_u32s(d, g->light_scol, 4);
    di_u32(d, g->amb_color); di_u32(d, (uint32_t)g->amb_alpha); di_u32(d, g->material);
    di_u32(d, g->mat_emissive); di_u32(d, g->mat_diffuse); di_u32(d, g->mat_specular);
    di_u32(d, g->mat_update);
    di_f32(d, g->spec_coef); di_f32s(d, g->morph_weight, 8);
}

/* One vertex as ge_scene.h lays it out: pos[3], nrm[3], uv[2], rgba, weight[8]. */
static void dump_vertex(const GeSceneVertex *v, uint8_t out[DUMP_VERTEX]) {
    memcpy(out, v->pos, 12);
    memcpy(out + 12, v->nrm, 12);
    memcpy(out + 24, v->uv, 8);
    memcpy(out + 32, &v->rgba, 4);
    memcpy(out + 36, v->weight, 4u * GE_SCENE_MAX_WEIGHTS);
}

/* ---- The consumer: a copy of each record, its vertices and their projections ---- */

#define MAX_VERTS 8
typedef struct {
    GeSceneRecord rec;
    uint32_t fbp;
    int lit;
    DumpImage image;           /* the record's fixed part, from its state (dump_image) */
    GeSceneVertex v[MAX_VERTS];
    int vok[MAX_VERTS];
    GeVtx p[MAX_VERTS];
    int pok[MAX_VERTS];
} Seen;
static Seen s_seen[MAX_PRIMS];
static unsigned s_nseen;

static void consumer(const GeSceneRecord *rec, void *user) {
    expect(user == (void *)&s_seen, "the consumer gets its user pointer");
    if (s_nseen >= MAX_PRIMS) { expect(0, "record log overflow"); return; }
    Seen *s = &s_seen[s_nseen++];
    memset(s, 0, sizeof(*s));
    s->rec = *rec;
    s->rec.ge = NULL;
    s->fbp = rec->ge->fbp;
    s->lit = rec->ge->lighting_enable;
    dump_image(rec, &s->image);
    expect(s->image.n == DUMP_FIXED, "the documented fixed part is DUMP_FIXED bytes");
    for (uint32_t i = 0; i < rec->count && i < MAX_VERTS; i++) {
        s->vok[i] = ge_scene_vertex(rec, i, &s->v[i]);
        s->pok[i] = ge_scene_project_for_test(rec, i, &s->p[i]);
    }
    GeSceneVertex junk;
    expect(!ge_scene_vertex(rec, rec->count, &junk), "a reference past count is refused");
    if (rec->index_format) {
        /* The same indexed PRIM with its vertices, then its indices, ending past guest memory: the
         * reference is refused and left zeroed (the dump writes such a vertex as zeros). */
        static const GeSceneVertex zero;
        GeSceneRecord past = *rec;
        past.vertex_addr = 0x0BFFFFFFu;
        expect(!ge_scene_vertex(&past, 0, &junk) && memcmp(&junk, &zero, sizeof zero) == 0,
               "a vertex past guest memory is refused and zeroed");
        past = *rec;
        past.index_addr = 0x0BFFFFFFu;
        expect(!ge_scene_vertex(&past, 0, &junk) && memcmp(&junk, &zero, sizeof zero) == 0,
               "indices past guest memory are refused and zeroed");
    }
}

/* ---- Checks ---- */

static void check_identities(void) {
    expect(s_nseen == s_nexpect, "one record per PRIM command");
    for (unsigned k = 0; k < s_nseen && k < s_nexpect; k++) {
        const GeSceneRecord *r = &s_seen[k].rec;
        const ExpectPrim *e = &s_expect[k];
        char what[96];
        snprintf(what, sizeof what, "record %u identity", k);
        expect(r->version == GE_SCENE_RECORD_VERSION && r->size == sizeof(GeSceneRecord), what);
        expect(r->list_addr == LIST_MAIN && r->cmd_addr == e->cmd_addr, what);
        expect(k == 0 || r->prim_index == s_seen[k - 1].rec.prim_index + 1u, what);
        expect(r->type == e->type && r->count == e->count && r->vtype == e->vtype, what);
        expect(r->through == e->through && r->weights == e->weights && r->morphs == e->morphs, what);
        expect(r->index_format == e->index_format && r->vertex_addr == e->vertex_addr, what);
        expect(r->vertex_stride == e->vertex_stride && r->vertex_span == e->vertex_span, what);
        expect(r->index_addr == e->index_addr && r->index_bytes == e->index_bytes, what);
        for (uint32_t i = 0; i < r->count && i < MAX_VERTS; i++) expect(s_seen[k].vok[i], what);
    }
    if (s_nseen < 7) return;
    /* Stored values: the static list's first vertex, the index applied, skin weights before
     * skinning, the morph blend, a second target, the through-mode sprite's screen corner. */
    expect(s_seen[0].v[0].pos[0] == -0.4f && s_seen[0].v[0].pos[2] == FRONT &&
           s_seen[0].v[0].rgba == 0xFF80C040u && s_seen[0].v[0].nrm[2] == 1.0f, "stored vertex");
    expect(s_seen[1].v[3].pos[0] == 0.2f && s_seen[1].v[4].pos[0] == -0.3f, "indices applied");
    expect(s_seen[2].v[0].pos[0] == -0.3f, "skinned vertex is stored before skinning");
    for (int i = 0; i < 3; i++)
        expect(memcmp(s_seen[2].v[i].weight, s_skin_w[i], sizeof s_skin_w[i]) == 0, "skin weights");
    expect(s_seen[3].v[0].pos[0] == -0.5f && s_seen[3].v[2].pos[1] == 0.5f, "morph targets blended");
    expect(s_seen[4].lit && !s_seen[0].lit, "the lit draw's state");
    expect(s_seen[5].fbp != s_seen[0].fbp, "the second target's state");
    expect(s_seen[6].rec.through &&s_seen[6].v[1].pos[0] == 40.0f && !s_seen[6].pok[0],
           "through-mode sprite: screen coordinates, no projection");
}

/* draw_prim's triangle order for one record: list, strip or fan. */
static int tri_refs(const GeSceneRecord *r, int t, int ref[3]) {
    int n = r->type == 3 ? (int)r->count / 3 : (int)r->count - 2;
    if (t >= n) return 0;
    if (r->type == 3) { ref[0] = 3 * t; ref[1] = 3 * t + 1; ref[2] = 3 * t + 2; }
    else if (r->type == 4) { ref[0] = t; ref[1] = t + 1; ref[2] = t + 2; }
    else { ref[0] = 0; ref[1] = t + 1; ref[2] = t + 2; }
    return 1;
}

static void check_draws_match(void) {
    unsigned sub = 0, matched = 0;
    for (unsigned k = 0; k < s_nseen; k++) {
        const Seen *s = &s_seen[k];
        if (s->rec.through) {
            expect(sub < s_nsubs && s_subs[sub].kind == 6, "the sprite reached the backend");
            sub++;
            continue;
        }
        int ref[3];
        for (int t = 0; tri_refs(&s->rec, t, ref); t++, sub++) {
            char what[96];
            snprintf(what, sizeof what, "record %u triangle %d matches the drawn triangle", k, t);
            if (sub >= s_nsubs || s_subs[sub].kind != 3) { expect(0, what); continue; }
            int ok = 1;
            for (int j = 0; j < 3; j++)
                ok &= s->pok[ref[j]] && memcmp(&s->p[ref[j]], &s_subs[sub].v[j], sizeof(GeVtx)) == 0;
            expect(ok, what);
            matched += (unsigned)ok;
        }
    }
    expect(sub == s_nsubs, "every submission is accounted for by a record");
    expect(matched == 2u + 4u + 1u + 1u + 1u + 1u, "every transform-mode triangle matched");
}

/* ---- Frame classification (#1330). The lists continue with build_list's matrices. ---- */

static GeSceneDraw draws[GE_SCENE_MAX_CAMERAS + 1];
static size_t ndraws;

static void collect(const GeSceneRecord *rec, void *user) {
    (void)user;
    if (ndraws == sizeof draws / sizeof *draws) { expect(0, "draw overflow"); return; }
    ge_scene_draw(rec, &draws[ndraws++]);
}

static void draw(uint32_t type, uint32_t count) {
    W(0x01, VERTS);
    W(0x04, (type << 16) | count);
}

static void collect_list(size_t count) {
    W(0x0C, 0);
    s_nsubs = ndraws = 0;
    ge_scene_set_consumer(collect, NULL);
    expect(ge_run_list(LIST_MAIN, 0) == 0 && ndraws == count, "collect one frame");
    ge_scene_set_consumer(NULL, NULL);
}

static void check_classes(void) {
    const uint32_t display = 0x04044000;
    s_pc = LIST_MAIN;
    W(0x12, VT_THROUGH); W(0x23, 1); W(0xE7, 0);
    draw(3, 6);                                     /* through */
    W(0x12, VT_PLAIN);
    W(0x3E, 11); W(0x3F, 0); W(0x3E, 15); W(0x3F, f24(1));
    draw(3, 6);                                     /* orthographic */
    W(0x9C, 0x088000); draw(4, 6);                   /* other target */
    collect_list(3);
    expect(ge_scene_classify(draws, ndraws, display) == GE_SCENE_NO_CAMERA &&
           draws[0].kind == GE_SCENE_UI && draws[1].kind == GE_SCENE_UI &&
           draws[2].kind == GE_SCENE_HELPER, "flat frame has no camera");

    s_pc = LIST_MAIN;
    W(0x3E, 11); W(0x3F, f24(-1)); W(0x3E, 15); W(0x3F, 0);
    draw(4, 6);                                     /* offscreen */
    W(0x9C, 0x044000); W(0x42, f24(120)); draw(3, 3);
    W(0x42, f24(240)); W(0x3E, 0); W(0x3F, f24(2)); draw(3, 3);
    W(0x3E, 0); W(0x3F, f24(1));
    W(0x23, 0); W(0xE7, 1); draw(3, 3);             /* sky */
    W(0x23, 1); W(0xE7, 0);
    W(0x24, 1); W(0xE9, 0); W(0xDC, 0xFFAB01); W(0xDD, 0x020000);
    draw(4, 5);                                     /* three triangles write AB */
    W(0x23, 0); W(0xE7, 1); W(0xDD, 0);
    W(0xDC, 0xF0A102); draw(3, 3);                   /* masked EQUAL */
    W(0xDC, 0xFFAC02); draw(3, 3);                   /* no such object */
    W(0xDC, 0x00AB02); draw(3, 3);                   /* mask selects no bits */
    W(0x24, 0); W(0x23, 1); W(0xE7, 0);
    W(0x3C, 9); W(0x3D, f24(1)); draw(3, 6);         /* two triangles, another view */
    collect_list(9);
    expect(ge_scene_classify(draws, ndraws, display) == GE_SCENE_OK, "main camera found");
    expect(draws[0].kind == GE_SCENE_HELPER && draws[1].kind == GE_SCENE_HELPER &&
           draws[2].kind == GE_SCENE_HELPER && draws[8].kind == GE_SCENE_HELPER, "target, viewport, projection, view");
    expect(draws[3].kind == GE_SCENE_SKY && draws[4].kind == GE_SCENE_WORLD &&
           draws[4].stencil_ref == 0xAB, "sky then stencil writer");
    expect(draws[5].kind == GE_SCENE_STICKER && draws[5].stencil_ref == 0xA1 &&
           draws[5].stencil_mask == 0xF0 && draws[5].has_object, "masked sticker match");
    expect(draws[6].kind == GE_SCENE_STICKER && !draws[6].has_object, "different reference cannot bind");
    expect(draws[7].kind == GE_SCENE_WORLD, "zero mask cannot select an object");

    s_pc = LIST_MAIN;
    draw(3, 6);                                     /* wins a tie, loses to the whole fan */
    W(0x3C, 9); W(0x3D, f24(2));
    W(0xD2, 2); W(0x24, 1); W(0xDC, 0xFFAB01); W(0xDD, 0x020000);
    draw(5, 3); draw(7, 2);                         /* fan, then two more triangles */
    W(0xE7, 1); W(0xDD, 0); W(0xDC, 0xFFAA02); draw(3, 3);
    W(0x24, 0); W(0xE7, 0);
    collect_list(4);
    expect(ge_scene_classify(draws, ndraws, display) == GE_SCENE_OK &&
           draws[2].triangles == 2 && draws[0].kind == GE_SCENE_HELPER, "continued fan votes with its camera");
    expect(draws[3].kind == GE_SCENE_STICKER && draws[3].has_object, "4444 stores AB as AA");

    s_pc = LIST_MAIN;
    W(0xD2, 3);
    for (unsigned i = 0; i <= GE_SCENE_MAX_CAMERAS; i++) {
        W(0x3C, 9); W(0x3D, f24((float)i));
        draw(3, 3);
    }
    collect_list(GE_SCENE_MAX_CAMERAS + 1);
    for (int i = 0; i < 2; i++)
        expect(ge_scene_classify(draws, 2, display) == GE_SCENE_OK && draws[0].kind == GE_SCENE_WORLD &&
               draws[1].kind == GE_SCENE_HELPER, "equal cameras always choose the first");
    expect(ge_scene_classify(draws, ndraws, display) == GE_SCENE_CAMERA_LIMIT, "camera limit reported");
    for (size_t i = 0; i < ndraws; i++) expect(draws[i].kind == GE_SCENE_UNKNOWN, "no partial classification");
}

/* ge_scene_draw on a made-up state. Each row changes a few registers of one base draw: depth tested,
 * perspective, 8888, and for the stencil rows a writer (ALWAYS, REPLACE) or an overlay (EQUAL, KEEP). */
static GeSceneDraw draw_of(GeState *g) {
    GeSceneRecord rec;
    GeSceneDraw d;
    memset(&rec, 0, sizeof rec);
    memset(&d, 0xAA, sizeof d);
    rec.ge = g;
    rec.triangles = 1;
    ge_scene_draw(&rec, &d);
    expect(d.kind == GE_SCENE_UNKNOWN && !d.has_object, "a new draw has no class yet");
    return d;
}

static GeState base_state(void) {
    GeState g;
    memset(&g, 0, sizeof g);
    g.proj[11] = -1.0f;
    g.ztest_enable = 1;
    g.ztest = 7;                                /* GEQUAL */
    g.fbp = 0x044000;
    g.fbfmt = 3;
    return g;
}

static void check_draw_rules(void) {
    GeState g = base_state();
    g.offsetx = 111; g.offsety = 222; g.fbp = 0x44044000u; g.view[9] = -0.0f; g.proj[1] = -0.0f;
    GeSceneDraw d = draw_of(&g);
    expect(d.camera.offsetx == 111 && d.camera.offsety == 222, "the screen offset is part of the camera");
    expect(d.fbp == 0x04044000u, "the target's address is normalised");
    g.view[9] = g.proj[1] = 0.0f;
    GeSceneDraw zero = draw_of(&g);
    for (int i = 0; i < 12; i++) g.view[i] = (float)(i + 1);
    for (int i = 0; i < 16; i++) g.proj[i] = (float)(i + 20);
    GeSceneDraw full = draw_of(&g);
    expect(!memcmp(full.camera.view, g.view, sizeof g.view) && !memcmp(full.camera.proj, g.proj, sizeof g.proj),
           "both matrices are copied whole");
    expect(!memcmp(&d.camera, &zero.camera, sizeof d.camera), "-0 and 0 are the same camera");

    static const struct { float p3, p7, p11, p15; int clear, flat; const char *what; } flat[] = {
        { 0, 0, -1, 0, 0, 0, "perspective is not flat" },     { 0, 0, -1, 0, 1, 1, "a clear is flat" },
        { 0, 0, 0, 1, 0, 1, "constant w is flat" },           { 0, 0, 0, 0, 0, 1, "w of 0 is flat" },
        { 1, 0, 0, 0, 0, 0, "w from x is not flat" },         { 0, 1, 0, 0, 0, 0, "w from y is not flat" },
    };
    for (size_t i = 0; i < sizeof flat / sizeof *flat; i++) {
        g = base_state();
        g.proj[3] = flat[i].p3; g.proj[7] = flat[i].p7; g.proj[11] = flat[i].p11; g.proj[15] = flat[i].p15;
        g.clear = flat[i].clear;
        expect(draw_of(&g).flat == flat[i].flat, flat[i].what);
    }
    for (int test = 0; test < 2; test++)
        for (int mask = 0; mask < 2; mask++)
            for (uint32_t func = 0; func < 8; func++) {
                g = base_state(); g.ztest_enable = test; g.zwrite_disable = mask; g.ztest = func;
                expect(draw_of(&g).background == (!test || (func == 1 && mask)),
                       "background: no depth test whatever the write mask says, or ALWAYS without writes");
            }

    static const struct { uint32_t fmt, ref, stored; } stored[] = {
        { 1, 0xAB, 255 }, { 1, 0x2B, 0 }, { 2, 0xAB, 0xAA }, { 3, 0xAB, 0xAB },
    };
    for (size_t i = 0; i < sizeof stored / sizeof *stored; i++) {
        g = base_state(); g.fbfmt = stored[i].fmt; g.stencil_test = 0xFF0001 | stored[i].ref << 8;
        expect(draw_of(&g).stored_ref == stored[i].stored, "the reference as the target stores it");
    }

    static const struct {
        int enable; uint32_t fmt, test, op, mask_alpha; int ztest, zmask, writes, tests; const char *what;
    } stencil[] = {
        { 1, 3, 0xFFAB01, 0x020000, 0, 1, 0, 1, 0, "ALWAYS with REPLACE writes" },
        { 1, 3, 0xFFAB02, 0x020000, 0, 1, 0, 1, 0, "EQUAL with REPLACE writes" },
        { 0, 3, 0xFFAB01, 0x020000, 0, 1, 0, 0, 0, "writer: stencil off" },
        { 1, 0, 0xFFAB01, 0x020000, 0, 1, 0, 0, 0, "writer: 5650 has no stencil" },
        { 1, 3, 0xFFAB00, 0x020000, 0, 1, 0, 0, 0, "writer: NEVER" },
        { 1, 3, 0xFFAB01, 0x000000, 0, 1, 0, 0, 0, "writer: KEEP" },
        { 1, 3, 0xFFAB01, 0x030000, 0, 1, 0, 0, 0, "writer: INVERT" },
        { 1, 3, 0xFFAB01, 0x020000, 0x01, 1, 0, 0, 0, "writer: one stencil bit masked" },
        { 1, 3, 0xFFAB01, 0x020000, 0xFF, 1, 0, 0, 0, "writer: stencil masked" },
        { 1, 1, 0xFFAB01, 0x020000, 0x7F, 1, 0, 1, 0, "writer: 5551 stores none of the masked bits" },
        { 1, 1, 0xFFAB01, 0x020000, 0x80, 1, 0, 0, 0, "writer: the one bit of 5551 is masked" },
        { 1, 2, 0xFFAB01, 0x020000, 0x0F, 1, 0, 1, 0, "writer: 4444 stores none of the masked bits" },
        { 1, 2, 0xFFAB01, 0x020000, 0x10, 1, 0, 0, 0, "writer: one of the four bits of 4444 is masked" },
        { 1, 3, 0xFFAB02, 0x000000, 0, 0, 0, 0, 1, "EQUAL with KEEP tests" },
        { 0, 3, 0xFFAB02, 0x000000, 0, 0, 0, 0, 0, "overlay: stencil off" },
        { 1, 0, 0xFFAB02, 0x000000, 0, 0, 0, 0, 0, "overlay: 5650 has no stencil" },
        { 1, 3, 0xFFAB01, 0x000000, 0, 0, 0, 0, 0, "overlay: ALWAYS" },
        { 1, 3, 0xFFAB03, 0x000000, 0, 0, 0, 0, 0, "overlay: NOTEQUAL" },
        { 1, 3, 0x00AB02, 0x000000, 0, 0, 0, 0, 0, "overlay: empty mask" },
        { 1, 3, 0xFFAB02, 0x030000, 0, 0, 0, 0, 0, "overlay: writes on pass" },
        { 1, 3, 0xFFAB02, 0x000003, 0, 0, 0, 0, 0, "overlay: writes on stencil fail" },
        { 1, 3, 0xFFAB02, 0x000004, 0, 0, 0, 0, 0, "overlay: increments on stencil fail" },
        { 1, 3, 0xFFAB02, 0x040000, 0, 0, 0, 0, 0, "overlay: increments on pass" },
        { 1, 3, 0xFFAB02, 0x000400, 0, 1, 1, 0, 0, "overlay: increments on depth fail" },
        { 1, 3, 0xFFAB02, 0x030303, 0xFF, 1, 1, 0, 1, "overlay: writes, but the stencil is masked" },
        { 1, 3, 0xFFAB02, 0x030303, 0xFF, 1, 0, 0, 0, "overlay: the stencil is masked, depth is written" },
        { 1, 3, 0xFFAB02, 0x000003, 0xFE, 0, 0, 0, 0, "overlay: one stencil bit is open" },
        { 1, 1, 0xFFAB02, 0x030303, 0x80, 0, 0, 0, 1, "overlay: the one bit of 5551 is masked" },
        { 1, 1, 0xFFAB02, 0x030303, 0x7F, 0, 0, 0, 0, "overlay: the one bit of 5551 is open" },
        { 1, 2, 0xFFAB02, 0x030303, 0xF0, 0, 0, 0, 1, "overlay: the four bits of 4444 are masked" },
        { 1, 2, 0xFFAB02, 0x030303, 0xE0, 0, 0, 0, 0, "overlay: one of the four bits of 4444 is open" },
        { 1, 3, 0xFFAB02, 0x000300, 0, 0, 0, 0, 1, "overlay: depth fail is out of reach without a depth test" },
        { 1, 3, 0xFFAB02, 0x000300, 0, 1, 1, 0, 0, "overlay: writes on depth fail" },
        { 1, 3, 0xFFAB02, 0x000000, 0, 1, 1, 0, 1, "overlay: depth tested, not written" },
        { 1, 3, 0xFFAB02, 0x000000, 0, 1, 0, 0, 0, "overlay: writes depth" },
    };
    for (size_t i = 0; i < sizeof stencil / sizeof *stencil; i++) {
        g = base_state();
        g.stencil_enable = stencil[i].enable; g.fbfmt = stencil[i].fmt; g.stencil_test = stencil[i].test;
        g.stencil_op = stencil[i].op; g.mask_alpha = stencil[i].mask_alpha;
        g.ztest_enable = stencil[i].ztest; g.zwrite_disable = stencil[i].zmask;
        d = draw_of(&g);
        expect(d.writes_ref == stencil[i].writes && d.tests_ref == stencil[i].tests, stencil[i].what);
    }
    g = base_state();
    g.stencil_enable = 1; g.stencil_test = 0xFFAB02; g.stencil_op = 0x000300; g.zwrite_disable = 1; g.ztest = 1;
    expect(draw_of(&g).tests_ref, "overlay: depth fail is out of reach with ALWAYS");

    /* Triangles by PRIM type, also through and in clear mode. */
    s_pc = LIST_MAIN;
    W(0x12, VT_THROUGH); draw(3, 6);
    W(0x12, VT_PLAIN); W(0xD3, 0x701); draw(3, 6); W(0xD3, 0);
    for (uint32_t type = 0; type < 7; type++) draw(type, 6);
    collect_list(9);
    static const uint32_t triangles[9] = { 2, 2, 0, 0, 0, 2, 4, 4, 0 };
    for (int i = 0; i < 9; i++) expect(draws[i].triangles == triangles[i], "triangles of each PRIM type");
}

/* ge_scene_classify on made-up draws. A row is one picture, a letter and a number for each draw:
 * the letter is the draw, the number its camera. The kinds it must get stand below it. */
static void classes_of(const char *picture, const char *kinds, GeSceneStatus status, const char *what) {
    static const char names[] = "?uhswt";       /* in GeSceneClass order; t is a sticker */
    size_t n = 0;
    for (const char *p = picture; *p; p += p[2] ? 3 : 2) {
        GeSceneDraw *d = &draws[n++];
        memset(d, 0, sizeof *d);
        d->camera.view[0] = (float)(p[1] - '0');
        d->fbp = 0x04044000u;
        d->triangles = 1;
        d->kind = GE_SCENE_WORLD;
        d->has_object = 1;                      /* both must be reset */
        switch (p[0]) {
            case 'w': break;                                                /* a scene draw */
            case 'W': d->triangles = 4; break;                              /* a large one */
            case 'o': d->camera.offsetx = 16; d->triangles = 2; break;      /* another screen offset */
            case 'p': d->triangles = 0; break;                              /* points */
            case 'f': d->flat = 1; d->triangles = 9; break;
            case 'F': d->flat = 1; d->fbp = 0x04088000u; break;             /* flat on another target */
            case 'h': d->fbp = 0x04088000u; d->triangles = 9; break;        /* another target */
            case 'b': d->background = 1; d->triangles = 9; break;
            case 'e': d->tests_ref = 1; d->stencil_mask = 0xFF; d->triangles = 9; break;
            default: expect(0, "unknown letter");
        }
    }
    expect(ge_scene_classify(draws, n, 0x00044000u) == status, what);      /* a raw display address */
    for (size_t i = 0; i < n; i++) {
        char kind = names[draws[i].kind];
        if (kind != kinds[i] || draws[i].has_object) {
            fprintf(stderr, "draw %u is '%c'\n", (unsigned)i, kind);
            expect(0, what);
        }
    }
}

static void check_class_rules(void) {
    classes_of("w1 W2", "hw", GE_SCENE_OK, "most triangles win");
    classes_of("w1 w1 W2", "hhw", GE_SCENE_OK, "triangles count, not draws");
    classes_of("w1 w1 w1 w1 w1 W2", "wwwwwh", GE_SCENE_OK, "the triangles of one camera add up");
    classes_of("w1 o1", "hw", GE_SCENE_OK, "the screen offset makes another camera");
    classes_of("w1 h2", "wh", GE_SCENE_OK, "another target does not vote");
    classes_of("w1 f2", "wu", GE_SCENE_OK, "a flat draw does not vote");
    classes_of("w1 b2", "wh", GE_SCENE_OK, "a background does not vote");
    classes_of("w1 e2", "wh", GE_SCENE_OK, "an overlay does not vote, and needs the scene's camera");
    classes_of("p1", "h", GE_SCENE_NO_CAMERA, "a draw without triangles is no scene");
    classes_of("b1", "h", GE_SCENE_NO_CAMERA, "a background alone is no scene");
    classes_of("F1 w1", "hw", GE_SCENE_OK, "another target comes before flat");
    classes_of("b1 b1 w1 b1", "ssww", GE_SCENE_OK, "backgrounds are sky up to the scene");
    classes_of("p1 b1 w1", "wsw", GE_SCENE_OK, "points before the sky do not start the scene");
    classes_of("e1 b1 w1 e1", "wswt", GE_SCENE_OK, "an overlay is a sticker only after the scene starts");

    /* Which reference an overlay finds. */
    static const struct { uint8_t writes, background, stored, ref, mask, found; const char *what; } object[] = {
        { 1, 0, 0x55, 0x55, 0xFF, 1, "the writer's reference" }, { 1, 0, 0x55, 0x54, 0xFF, 0, "another reference" },
        { 1, 0, 0x55, 0x5F, 0xF0, 1, "equal under the mask" },   { 0, 0, 0x55, 0x55, 0xFF, 0, "nobody wrote it" },
        { 1, 1, 0x55, 0x55, 0xFF, 0, "the sky is no object" },   { 1, 0, 0, 0, 0xFF, 1, "reference 0" },
        { 1, 0, 255, 255, 0xFF, 1, "reference 255" },
    };
    for (size_t i = 0; i < sizeof object / sizeof *object; i++) {
        GeSceneDraw a[3];
        memset(a, 0, sizeof a);
        for (int k = 0; k < 3; k++) { a[k].fbp = 0x04044000u; a[k].triangles = 1; }
        a[0].writes_ref = object[i].writes; a[0].background = object[i].background; a[0].stored_ref = object[i].stored;
        a[1].stored_ref = object[i].stored;
        a[2].tests_ref = 1; a[2].stencil_ref = object[i].ref; a[2].stencil_mask = object[i].mask;
        expect(ge_scene_classify(a, 3, 0x04044000u) == GE_SCENE_OK && a[2].kind == GE_SCENE_STICKER &&
               a[2].has_object == object[i].found, object[i].what);
    }

    memset(draws, 0, sizeof draws);
    for (int i = 0; i <= GE_SCENE_MAX_CAMERAS; i++) {
        draws[i].fbp = 0x04044000u; draws[i].triangles = 1;
        draws[i].camera.view[0] = (float)(i % GE_SCENE_MAX_CAMERAS);
    }
    expect(ge_scene_classify(draws, GE_SCENE_MAX_CAMERAS + 1, 0x04044000u) == GE_SCENE_OK &&
           draws[0].kind == GE_SCENE_WORLD, "the limit itself is allowed, and a known camera after it");
}

/* ---- The dump, read back ---- */

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static int file_exists(const char *dir, const char *name) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    if (f) fclose(f);
    return f != NULL;
}

/* Re-arm the dump, set the two variables, run the list once at the current GE frame, and return
 * the dump's state. */
static int probe_run(const char *frame, const char *dir) {
    ge_scene_dump_rearm_for_test();
    env_set("SR_GESCENE", frame);
    env_set("SR_GESCENE_DIR", dir);
    s_nsubs = 0;
    expect(ge_run_list(LIST_MAIN, 0) == 0, "probe run reaches END");
    return ge_scene_dump_state_for_test();
}

/* 4. Settings the dump refuses, and the ways it ends without the whole frame. Runs at GE frame 1. */
static void check_dump_outcomes(const char *dir) {
    static const char *const bad[] = { "-1", "+1", " 1", "1x", "0x1", "4294967296",
                                       "99999999999999999999999" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char what[96];
        snprintf(what, sizeof what, "SR_GESCENE=\"%s\" is CONFIG_FAIL", bad[i]);
        expect(probe_run(bad[i], dir) == GE_SCENE_DUMP_CONFIG_FAIL, what);
    }
    expect(!file_exists(dir, "gescene_f4294967295.bin"), "a refused frame number writes nothing");
    expect(probe_run("1", "") == GE_SCENE_DUMP_CONFIG_FAIL, "an empty SR_GESCENE_DIR is CONFIG_FAIL");

    char missing[1024];
    snprintf(missing, sizeof missing, "%s/no-such-folder", dir);
    expect(probe_run("1", missing) == GE_SCENE_DUMP_WRITE_FAIL, "a folder that does not exist is WRITE_FAIL");

    /* The frame never comes: NOT_CAPTURED when the run ends, and no file. */
    expect(probe_run("99", dir) == GE_SCENE_DUMP_WAITING, "a later frame waits");
    ge_scene_dump_end_for_test();
    expect(ge_scene_dump_state_for_test() == GE_SCENE_DUMP_NOT_CAPTURED, "a frame that never came is NOT_CAPTURED");
    expect(!file_exists(dir, "gescene_f99.bin"), "a frame that never came writes no file");

    /* The frame passes with no PRIM drawn while the dump waits. */
    expect(probe_run("2", dir) == GE_SCENE_DUMP_WAITING, "frame 2 waits");
    ge_set_frame(2);                            /* the target frame begins: the dump still waits */
    expect(ge_scene_dump_state_for_test() == GE_SCENE_DUMP_WAITING, "the dump waits as its frame begins");
    ge_set_frame(3);
    expect(ge_scene_dump_state_for_test() == GE_SCENE_DUMP_NOT_CAPTURED, "a frame that drew nothing is NOT_CAPTURED");

    /* The run ends during the frame: NOT_CAPTURED, the records so far kept. Runs at frame 3. */
    expect(probe_run("3", dir) == GE_SCENE_DUMP_WRITING, "the current frame is written");
    ge_scene_dump_end_for_test();
    expect(ge_scene_dump_state_for_test() == GE_SCENE_DUMP_NOT_CAPTURED, "a frame the run cut short is NOT_CAPTURED");
    expect(file_exists(dir, "gescene_f3.bin"), "a cut-short frame keeps its file");

    ge_scene_dump_rearm_for_test();
    env_set("SR_GESCENE", NULL);
    env_set("SR_GESCENE_DIR", NULL);
}

/* pspautotests c7536502 primitives/{bezier,spline}. Count VAP submissions as in ge_imm_vertex. */
static void check_omissions(const char *dir) {
    s_pc = LIST_MAIN;
    W(0x12, VT_THROUGH); W(0x36, 0x0101);
    uint32_t grid = s_vtx;
    for (int i = 0; i < 16; i++) vtx(i % 4, i / 4, 0);
    W(0x01, grid); W(0x05, 0x0404);
    W(0x01, grid); W(0x06, 0x0404);
    for (unsigned cmd = 0xF0; cmd <= 0xF9; cmd++) W(cmd, 0);
    W(0xF7, 0x700); W(0x0C, 0);
    expect(probe_run("3", dir) == GE_SCENE_DUMP_WAITING, "patches alone open no file");
    ge_set_frame(4);
    GeSceneDumpCounts o = ge_scene_dump_counts_for_test();
    expect(ge_scene_dump_state_for_test() == GE_SCENE_DUMP_NOT_CAPTURED &&
           o.prim == 0 && o.bezier == 1 && o.spline == 1 && o.immediate == 2, "omissions without a PRIM");
    expect(probe_run("5", dir) == GE_SCENE_DUMP_WAITING, "ignore earlier frame");
    ge_set_frame(5);
    s_pc -= 4;
    draw(3, 3); W(0x01, grid); W(0x06, 0x0404); W(0x0C, 0);
    expect(ge_run_list(LIST_MAIN, 0) == 0, "mixed list reaches END");
    ge_set_frame(6);
    o = ge_scene_dump_counts_for_test();
    expect(ge_scene_dump_state_for_test() == GE_SCENE_DUMP_DONE &&
           o.prim == 1 && o.bezier == 1 && o.spline == 2 && o.immediate == 2, "only the dump frame, before and after PRIM");
}

/* What one step prints on stderr. */
static const char *printed(const char *dir, void (*step)(void)) {
    static char text[4096];
    char path[1024];
    snprintf(path, sizeof path, "%s/printed.txt", dir);
    text[0] = '\0';
    fflush(stderr);
    int saved = dup(2);
    FILE *f = fopen(path, "wb");
    if (!f || saved < 0) { expect(0, "stderr can be read back"); return text; }
    dup2(fileno(f), 2);
    step();
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    fclose(f);
    if ((f = fopen(path, "rb")) != NULL) {
        text[fread(text, 1, sizeof text - 1, f)] = '\0';
        fclose(f);
    }
    remove(path);
    return text;
}

static uint32_t s_frame;
static void frame(uint32_t n) { ge_set_frame(s_frame = n); }
static void next_frame(void) { frame(s_frame + 1); }

/* The three ways a dump's frame ends, by what they print. The list has 4 PRIMs or none, 1 Bezier,
 * 2 spline patches and 3 VAPs, so no number can stand for another. */
static void omission_list(uint32_t grid, int prims) {
    s_pc = LIST_MAIN;
    W(0x12, VT_THROUGH); W(0x36, 0x0101);
    for (int i = 0; i < 3; i++) { W(0x01, grid); W(i ? 0x06 : 0x05, 0x0404); }
    for (int i = 0; i < 3; i++) W(0xF7, 0x700);
    for (int i = 0; i < prims; i++) draw(3, 3);
    W(0x0C, 0);
}

static void check_messages(const char *dir) {
    const char *counts = "(omitted: 1 Bezier, 2 spline, 3 immediate vertices)", *text;
    uint32_t grid = s_vtx;
    for (int i = 0; i < 16; i++) vtx(i % 4, i / 4, 0);

    frame(7); omission_list(grid, 4);
    expect(probe_run("7", dir) == GE_SCENE_DUMP_WRITING, "frame 7 is written");
    text = printed(dir, next_frame);
    expect(strstr(text, "GESCENE: frame 7: 4 records -> ") && strstr(text, counts), "a whole frame's message");

    frame(9);
    expect(probe_run("9", dir) == GE_SCENE_DUMP_WRITING, "frame 9 is written");
    text = printed(dir, ge_scene_dump_end_for_test);
    expect(strstr(text, "its first 4 records are in ") && strstr(text, counts), "a cut-short frame's message");
    ge_scene_set_consumer(collect, NULL);
    ndraws = 0;
    expect(ge_run_list(LIST_MAIN, 0) == 0, "another consumer's run reaches END");
    ge_scene_set_consumer(NULL, NULL);
    expect(ge_scene_dump_counts_for_test().bezier == 1, "another consumer's patches are not the dump's");

    frame(10); omission_list(grid, 0);
    expect(probe_run("10", dir) == GE_SCENE_DUMP_WAITING, "frame 10 has no PRIM");
    text = printed(dir, next_frame);
    expect(strstr(text, "frame 10 drew no PRIM") && strstr(text, counts), "the message of a frame without a PRIM");

    frame(12);
    expect(probe_run("11", dir) == GE_SCENE_DUMP_WAITING, "frame 11 is over");
    GeSceneDumpCounts o = ge_scene_dump_counts_for_test();
    expect(!o.bezier && !o.spline && !o.immediate, "a later frame's commands are not counted");
    ge_scene_dump_rearm_for_test();
    env_set("SR_GESCENE", NULL);
    env_set("SR_GESCENE_DIR", NULL);
}

/* A v1 reader knows only the prefix, vertex stride and record_bytes. */
static int read_v1(const uint8_t *buf, size_t n) {
    if (n < 16 || memcmp(buf, "NKGESCN1", 8) || rd32(buf + 8) != 1) return 0;
    size_t at = 16;
    for (unsigned k = 0; k < s_nexpect; k++) {
        const uint8_t *r = buf + at;
        if (n - at < 1260 || rd32(r) != 0x4D495250u || rd32(r + 16) != s_expect[k].cmd_addr) return 0;
        size_t bytes = rd32(r + 4);
        uint32_t count = rd32(r + 1256);
        if (count != s_expect[k].count || bytes < 1260 + count * 68 || bytes > n - at) return 0;
        if (rd32(r + 1260 + 32) != s_seen[k].v[0].rgba) return 0;
        at += bytes;
    }
    return at == n;
}

static void check_dump(const char *dir) {
    char path[1024];
    snprintf(path, sizeof path, "%s/gescene_f0.bin", dir);
    FILE *f = fopen(path, "rb");
    expect(f != NULL, "the dump file exists");
    if (!f) return;
    static uint8_t buf[1 << 20];
    size_t n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    expect(n >= 16 && memcmp(buf, "NKGESCN1", 8) == 0 && rd32(buf + 8) == 1u && rd32(buf + 12) == 0u,
           "dump header");
    size_t at = 16;
    unsigned k = 0;
    expect(read_v1(buf, n), "v1 reader skips the extension");
    size_t legacy = 16;
    const uint32_t triangles[] = { 2, 4, 1, 1, 1, 1, 0 };
    const uint32_t tail[] = { 0xF07B02, 0x020401, 3, 0x456789, 0xFEDCBA, 6 };
    const uint32_t zero[6] = { 0 };
    /* Offsets in a record: magic 0, bytes 4, frame 8, list 12, cmd 16, prim_index 20, type 28,
     * count 32, vtype 36. The fixed part (header, identity and state, ge_scene.h) is DUMP_FIXED
     * bytes; the targets block starts at byte 724 (fbp), lighting at 924 (lighting_enable). The
     * vertex block follows the fixed part (17 words a vertex). */
    while (at + 8 <= n && k < MAX_PRIMS) {
        const uint8_t *r = buf + at;
        uint32_t bytes = rd32(r + 4);
        char what[96];
        snprintf(what, sizeof what, "dump record %u", k);
        if (rd32(r) != 0x4D495250u || bytes < 40u || at + bytes > n) { expect(0, what); return; }
        const Seen *s = &s_seen[k];
        uint64_t prim_index;
        memcpy(&prim_index, r + 20, 8);
        expect(rd32(r + 8) == 0u && prim_index == s->rec.prim_index, what);
        size_t end = DUMP_FIXED + 4u + s->rec.count * DUMP_VERTEX;
        if (bytes != end + sizeof tail + 4) { expect(0, "fragment extension length"); return; }
        expect(memcmp(r + end, k >= 5 ? tail : zero, sizeof tail) == 0, "fragment words after vertices");
        expect(k < sizeof triangles / sizeof *triangles && rd32(r + end + sizeof tail) == triangles[k],
               "triangle count after fragment words");
        if (k == 5)
            expect(rd32(r + 832) == 0x123456 && rd32(r + 836) == 0x654321 && rd32(r + 844) == 0xAB3405 &&
                   rd32(r + 916) == 0x102030 && rd32(r + 920) == 0x45, "v1 blend, alpha and masks");
        expect(rd32(r + 724) == s->fbp && rd32(r + 924) == (uint32_t)s->lit, what);
        /* Every other field of the fixed part (identity, transforms, targets, texture, output
         * and lighting) at its documented offset. record_bytes and the frame were checked
         * above: the dump ran in frame 0, the consumer in frame 1. */
        for (size_t off = 12; bytes >= DUMP_FIXED && off < DUMP_FIXED; off += 4) {
            if (memcmp(r + off, s->image.b + off, 4) != 0) {
                char field[160];
                snprintf(field, sizeof field, "%s: the fixed part differs at byte %u", what,
                         (unsigned)off);
                expect(0, field);
                break;
            }
        }
        expect(rd32(r + 12) == s->rec.list_addr && rd32(r + 16) == s->rec.cmd_addr, what);
        expect(rd32(r + 28) == s->rec.type && rd32(r + 32) == s->rec.count &&
               rd32(r + 36) == s->rec.vtype, what);
        uint32_t nv = s->rec.count;
        expect(rd32(r + DUMP_FIXED) == nv, what);
        for (uint32_t i = 0; i < nv && i < MAX_VERTS; i++) {
            const uint8_t *v = r + DUMP_FIXED + 4u + (size_t)i * DUMP_VERTEX;
            uint8_t want[DUMP_VERTEX];
            dump_vertex(&s->v[i], want);
            expect(memcmp(v, want, DUMP_VERTEX) == 0, what);
        }
        /* Rebuild the original v1 stream in place, without extension words. */
        memmove(buf + legacy, r, end);
        uint32_t old_bytes = (uint32_t)end;
        memcpy(buf + legacy + 4, &old_bytes, 4);
        legacy += end;
        at += bytes;
        k++;
    }
    expect(read_v1(buf, legacy), "v1 reader reads an original v1 stream");
    expect(at == n && k == s_nexpect, "the dump holds every record of the frame and nothing else");
}

/* ---- 5. The fixed-function plan of the fragment colour stage (#3494) ---- */

/* The feature map: each row's verdict, and its approximations or its software reason. Texture-
 * function rows are <function>[_rgba][_dbl]: GU_TCC_RGBA takes alpha from the texture, dbl
 * doubles the colour. */
typedef struct {
    const char *row;
    uint8_t verdict;
    uint32_t approx;
    const char *reason;
} FfExpect;

#define FF_MOD GE_FF_APPROX_MODULATE
#define FF_DEC GE_FF_APPROX_DECAL_RGBA
#define FF_BLD GE_FF_APPROX_BLEND
#define FF_AMD GE_FF_APPROX_ALPHA_MODULATE
#define FF_DBL GE_FF_APPROX_DOUBLED

static const FfExpect k_ff_map[] = {
    { "untextured", GE_FF_EXACT, 0u, NULL },
    { "clear", GE_FF_EXACT, 0u, NULL },
    { "modulate", GE_FF_APPROX, FF_MOD, NULL },
    { "modulate_dbl", GE_FF_APPROX, FF_MOD | FF_DBL, NULL },
    { "modulate_rgba", GE_FF_APPROX, FF_MOD | FF_AMD, NULL },
    { "modulate_rgba_dbl", GE_FF_APPROX, FF_MOD | FF_AMD | FF_DBL, NULL },
    { "decal", GE_FF_EXACT, 0u, NULL },
    { "decal_dbl", GE_FF_EXACT, 0u, NULL },
    { "decal_rgba", GE_FF_APPROX, FF_DEC, NULL },
    { "decal_rgba_dbl", GE_FF_APPROX, FF_DEC | FF_DBL, NULL },
    { "blend", GE_FF_APPROX, FF_BLD, NULL },
    { "blend_dbl", GE_FF_APPROX, FF_BLD | FF_DBL, NULL },
    { "blend_rgba", GE_FF_APPROX, FF_BLD | FF_AMD, NULL },
    { "blend_rgba_dbl", GE_FF_APPROX, FF_BLD | FF_AMD | FF_DBL, NULL },
    { "replace", GE_FF_EXACT, 0u, NULL },
    { "replace_dbl", GE_FF_EXACT, 0u, NULL },
    { "replace_rgba", GE_FF_EXACT, 0u, NULL },
    { "replace_rgba_dbl", GE_FF_EXACT, 0u, NULL },
    { "add", GE_FF_EXACT, 0u, NULL },
    { "add_dbl", GE_FF_EXACT, 0u, NULL },
    { "add_rgba", GE_FF_APPROX, FF_AMD, NULL },
    { "add_rgba_dbl", GE_FF_APPROX, FF_AMD, NULL },
    /* TEXFUNC 5 to 7 are add as well (ge.c). */
    { "add5", GE_FF_EXACT, 0u, NULL },
    { "add6", GE_FF_EXACT, 0u, NULL },
    { "add7", GE_FF_EXACT, 0u, NULL },
    /* The state the public PSPSDK gu/cube sample sets: sceGuTexFunc(GU_TFX_ADD, GU_TCC_RGB). */
    { "gu_cube", GE_FF_EXACT, 0u, NULL },
    { "fog", GE_FF_APPROX, GE_FF_APPROX_FOG, NULL },
    { "alpha_test", GE_FF_EXACT, 0u, NULL },
    { "alpha_test_always_masked", GE_FF_EXACT, 0u, NULL },
    { "alpha_test_mask", GE_FF_SOFTWARE, 0u, "alpha_test_mask" },
    { "color_test", GE_FF_SOFTWARE, 0u, "color_test" },
    { "doubling_without_scale", GE_FF_SOFTWARE, 0u, "color_doubling" },
    { "fog_without_second_unit", GE_FF_SOFTWARE, 0u, "fog" },
    { "fog_without_second_stage", GE_FF_SOFTWARE, 0u, "combiner_stages" },
    /* A textured fragment whose alpha the plan passes exactly (GU_TCC_RGBA replace), tested. */
    { "alpha_test_replace_rgba", GE_FF_EXACT, 0u, NULL },
    /* A GPU whose alpha test takes a mask, as the GE's does: a partial mask, every function. */
    { "alpha_test_mask_capable", GE_FF_EXACT, 0u, NULL },
    /* A test that reads the texel-times-vertex alpha would see its one-code difference. */
    { "alpha_test_approx_alpha", GE_FF_SOFTWARE, 0u, "alpha_test_approx_alpha" },
    { "texture_without_unit", GE_FF_SOFTWARE, 0u, "texture_units" },
};
#define FF_ROWS (sizeof k_ff_map / sizeof k_ff_map[0])
static unsigned s_ff_ran[FF_ROWS];

static void ff_fail(const char *row, const char *what, const GeFfPlan *p, const int measured[GE_FF_ROUNDINGS]) {
    char msg[256];
    snprintf(msg, sizeof msg, "fixed-function row %s: %s (verdict %d, bound %d, stages %d, approx 0x%02X, "
             "reason %s, measured %d,%d,%d)", row, what, p->verdict, p->bound, p->n_stages,
             (unsigned)p->approx, p->reason ? p->reason : "-", measured[0], measured[1], measured[2]);
    expect(0, msg);
}

/* Checks one row's plan and its measured differences against the feature map. */
static void ff_row_done(const char *row, const GeFfPlan *p, const int measured[GE_FF_ROUNDINGS]) {
    int worst = 0;
    for (int r = 0; r < GE_FF_ROUNDINGS; r++) if (measured[r] > worst) worst = measured[r];
    for (size_t i = 0; i < FF_ROWS; i++) {
        const FfExpect *e = &k_ff_map[i];
        if (strcmp(e->row, row) != 0) continue;
        s_ff_ran[i]++;
        if (p->verdict != e->verdict) { ff_fail(row, "the verdict is not the feature map's", p, measured); return; }
        if (e->verdict == GE_FF_SOFTWARE) {
            if (!p->reason || strcmp(p->reason, e->reason) != 0) ff_fail(row, "the software reason is not the feature map's", p, measured);
        } else if (e->verdict == GE_FF_APPROX) {
            if (p->approx != e->approx) ff_fail(row, "the approximations are not the feature map's", p, measured);
            if (worst > p->bound) ff_fail(row, "the plan differs from the GE by more than its bound", p, measured);
            else if (worst < p->bound) ff_fail(row, "the plan's bound is looser than the measurement", p, measured);
        } else if (p->approx != 0u || p->bound != 0u || worst != 0) {
            ff_fail(row, "an exact plan differs from the GE", p, measured);
        }
        return;
    }
    ff_fail(row, "the row is not in the feature map", p, measured);
}

static int ff_diff4(const int g[4], const uint8_t m[4]) {
    int worst = 0;
    for (int c = 0; c < 4; c++) {
        int d = abs(g[c] - (int)m[c]);
        if (d > worst) worst = d;
    }
    return worst;
}

/* A fixed sequence of bytes for the distinct-channel points below. */
static uint32_t s_ff_lcg = 1u;
static int ff_byte(void) {
    s_ff_lcg = s_ff_lcg * 1664525u + 1013904223u;
    return (int)(s_ff_lcg >> 24);
}
static uint32_t ff_bgr(void) {
    const uint32_t r = (uint32_t)ff_byte(), g = (uint32_t)ff_byte(), b = (uint32_t)ff_byte();
    return r | (g << 8) | (b << 16);
}
#define FF_DISTINCT_POINTS 4096

/* A model result that is not a drawn fragment (-1: no plan; 0: rejected) counts as 256. */
static void ff_measure(const GeFfPlan *p, const GeFfInputs *in, const int g[4], int measured[GE_FF_ROUNDINGS]) {
    for (int r = 0; r < GE_FF_ROUNDINGS; r++) {
        uint8_t m[4];
        if (ge_ff_model_eval(p, in, (GeFfRounding)r, m) != 1) { measured[r] = 256; continue; }
        int d = ff_diff4(g, m);
        if (d > measured[r]) measured[r] = d;
    }
}

/* One texture-function row. x feeds what the colour reads besides v and t: texel alpha for
 * decal over alpha, the environment colour for blend; for any other row it only feeds alpha
 * (texel alpha), and v and t sweeping together with x = t cover each channel's two inputs. */
static void ff_texfunc_row(const char *row, uint32_t tex_func) {
    const uint32_t f = tex_func & 7u;
    const int three = (f == 1u && (tex_func & 0x100u)) || f == 2u;
    GeFfFragment fr;
    memset(&fr, 0, sizeof fr);
    fr.textured = 1;
    fr.tex_func = tex_func;
    int measured[GE_FF_ROUNDINGS] = { 0, 0, 0 };
    GeFfPlan p;
    for (int x = 0; x < 256; x++) {
        fr.tex_env = (uint32_t)x * 0x010101u;
        ge_ff_plan_fragment(&fr, &GE_FF_CAPS_PICA200, &p);
        if (p.verdict == GE_FF_SOFTWARE) break;
        for (int v = 0; v < 256; v++) for (int t = 0; t < 256; t++) {
            const int ta = three ? x : t;
            int vc[4] = { v, v, v, v }, tc[4] = { t, t, t, ta }, g[4];
            ge_tex_func_apply(tex_func, fr.tex_env, vc, tc, g);
            GeFfInputs in = { { (uint8_t)v, (uint8_t)v, (uint8_t)v, (uint8_t)v },
                              { (uint8_t)t, (uint8_t)t, (uint8_t)t, (uint8_t)ta }, 255u };
            ff_measure(&p, &in, g, measured);
        }
        if (!three) break;
    }
    /* The sweeps give every channel one value, so a plan that mixed up channels (of the
     * environment colour, say) would pass them: these points give each channel its own. */
    for (int k = 0; k < FF_DISTINCT_POINTS; k++) {
        fr.tex_env = ff_bgr();
        ge_ff_plan_fragment(&fr, &GE_FF_CAPS_PICA200, &p);
        if (p.verdict == GE_FF_SOFTWARE) break;
        int vc[4], tc[4], g[4];
        GeFfInputs in;
        for (int c = 0; c < 4; c++) {
            vc[c] = ff_byte();
            tc[c] = ff_byte();
            in.primary[c] = (uint8_t)vc[c];
            in.texture0[c] = (uint8_t)tc[c];
        }
        in.fog_factor = 255u;
        ge_tex_func_apply(tex_func, fr.tex_env, vc, tc, g);
        ff_measure(&p, &in, g, measured);
    }
    fr.tex_env = 0u;
    ge_ff_plan_fragment(&fr, &GE_FF_CAPS_PICA200, &p);
    ff_row_done(row, &p, measured);
    if (strcmp(row, "gu_cube") == 0 && p.n_stages != 1u) ff_fail(row, "the public gu/cube state is not one stage", &p, measured);
}

/* Fog on an untextured fragment: colour c, fog colour fc and factor f each over 0..255. */
static void ff_fog_row(void) {
    GeFfFragment fr;
    memset(&fr, 0, sizeof fr);
    fr.fog = 1;
    int measured[GE_FF_ROUNDINGS] = { 0, 0, 0 };
    GeFfPlan p;
    for (int fc = 0; fc < 256; fc++) {
        fr.fog_color = (uint32_t)fc * 0x010101u;
        ge_ff_plan_fragment(&fr, &GE_FF_CAPS_PICA200, &p);
        for (int c = 0; c < 256; c++) for (int f = 0; f < 256; f++) {
            const int mix = ge_fog_mix(c, fc, f);
            int g[4] = { mix, mix, mix, 200 };
            GeFfInputs in = { { (uint8_t)c, (uint8_t)c, (uint8_t)c, 200u }, { 0u, 0u, 0u, 0u }, (uint8_t)f };
            ff_measure(&p, &in, g, measured);
        }
    }
    /* Each channel its own colour and fog colour, split from FOGCOLOR as ge.c splits it. */
    for (int k = 0; k < FF_DISTINCT_POINTS; k++) {
        fr.fog_color = ff_bgr();
        ge_ff_plan_fragment(&fr, &GE_FF_CAPS_PICA200, &p);
        const int f = ff_byte();
        GeFfInputs in = { { 0u, 0u, 0u, 200u }, { 0u, 0u, 0u, 0u }, (uint8_t)f };
        int g[4] = { 0, 0, 0, 200 };
        for (int c = 0; c < 3; c++) {
            in.primary[c] = (uint8_t)ff_byte();
            g[c] = ge_fog_mix(in.primary[c], (int)((fr.fog_color >> (8 * c)) & 0xFFu), f);
        }
        ff_measure(&p, &in, g, measured);
    }
    ff_row_done("fog", &p, measured);
}

/* The alpha test: every function, reference and alpha, on an untextured fragment, or with
 * `textured` on a GU_TCC_RGBA replace, whose alpha is the texel's. A pass that differs from the
 * GE's counts as a difference of 256. */
static void ff_alpha_row(const char *row, uint32_t mask, uint32_t only_func, int textured, const GeFfCaps *caps) {
    GeFfFragment fr;
    memset(&fr, 0, sizeof fr);
    fr.alpha_test = 1;
    fr.textured = (uint8_t)textured;
    fr.tex_func = textured ? 3u | 0x100u : 0u;
    int measured[GE_FF_ROUNDINGS] = { 0, 0, 0 };
    GeFfPlan p;
    for (uint32_t func = 0; func < 8u; func++) {
        if (only_func < 8u && func != only_func) continue;
        for (uint32_t ref = 0; ref < 256u; ref++) {
            fr.atest = func | (ref << 8) | (mask << 16);
            ge_ff_plan_fragment(&fr, caps, &p);
            if (p.verdict == GE_FF_SOFTWARE) { ff_row_done(row, &p, measured); return; }
            for (int a = 0; a < 256; a++) {
                GeFfInputs in = { { 9u, 9u, 9u, (uint8_t)(textured ? 77 : a) }, { 0u, 0u, 0u, (uint8_t)a }, 255u };
                for (int r = 0; r < GE_FF_ROUNDINGS; r++) {
                    uint8_t m[4];
                    if (ge_ff_model_eval(&p, &in, (GeFfRounding)r, m) != ge_alpha_test_compare(fr.atest, a))
                        measured[r] = 256;
                }
            }
        }
    }
    ff_row_done(row, &p, measured);
}

static void ff_plan_row(const char *row, const GeFfFragment *fr, const GeFfCaps *caps) {
    GeFfPlan p;
    const int none[GE_FF_ROUNDINGS] = { 0, 0, 0 };
    ge_ff_plan_fragment(fr, caps, &p);
    ff_row_done(row, &p, none);
}

/* Two stages: a texture function then fog, the fog colour channels (r, g, b) and the grid step
 * as given. The colour and alpha bounds are each a sum over the stages that touch that channel,
 * and the plan's bound is the larger; `tight` also requires the bound to equal the measurement. */
static void ff_combined_row(const char *row, uint32_t tex_func, uint32_t fog_color, int step,
                            uint32_t approx, int tight) {
    GeFfFragment fr;
    memset(&fr, 0, sizeof fr);
    fr.textured = 1;
    fr.fog = 1;
    fr.tex_func = tex_func;
    fr.fog_color = fog_color;
    int measured[GE_FF_ROUNDINGS] = { 0, 0, 0 };
    GeFfPlan p;
    ge_ff_plan_fragment(&fr, &GE_FF_CAPS_PICA200, &p);
    for (int v = 0; v < 256; v += step) for (int t = 0; t < 256; t += step) for (int f = 0; f < 256; f += 5) {
        int vc[4] = { v, v, v, v }, tc[4] = { t, t, t, t }, g[4];
        ge_tex_func_apply(tex_func, 0u, vc, tc, g);
        for (int c = 0; c < 3; c++) g[c] = ge_fog_mix(g[c], (int)((fog_color >> (8 * c)) & 0xFFu), f);
        GeFfInputs in = { { (uint8_t)v, (uint8_t)v, (uint8_t)v, (uint8_t)v },
                          { (uint8_t)t, (uint8_t)t, (uint8_t)t, (uint8_t)t }, (uint8_t)f };
        ff_measure(&p, &in, g, measured);
    }
    int worst = 0;
    for (int r = 0; r < GE_FF_ROUNDINGS; r++) if (measured[r] > worst) worst = measured[r];
    if (p.verdict != GE_FF_APPROX || p.n_stages != 2u || p.approx != approx || worst > p.bound)
        ff_fail(row, "a two-stage plan is not its texture function then fog within its bound", &p, measured);
    else if (tight && worst != p.bound)
        ff_fail(row, "a two-stage plan's bound is looser than the measurement", &p, measured);
}

/* The evaluator refuses a plan whose combiner names a source outside GeFfSource, and one with
 * more stages than it holds, and writes nothing. */
static void ff_check_malformed_plans(void) {
    GeFfFragment fr;
    memset(&fr, 0, sizeof fr);
    GeFfPlan p;
    ge_ff_plan_fragment(&fr, &GE_FF_CAPS_PICA200, &p);
    const GeFfInputs in = { { 1u, 2u, 3u, 4u }, { 5u, 6u, 7u, 8u }, 255u };
    uint8_t out[4] = { 0xA5u, 0xA5u, 0xA5u, 0xA5u };
    GeFfPlan bad = p;
    bad.stage[0].rgb.src[1] = 5u; /* an operand REPLACE does not use */
    expect(ge_ff_model_eval(&bad, &in, GE_FF_ROUND_NEAREST_255, out) == -1, "a plan with a source past GeFfSource is refused");
    bad = p;
    bad.stage[0].alpha.src[0] = 0xFFu;
    expect(ge_ff_model_eval(&bad, &in, GE_FF_ROUND_NEAREST_255, out) == -1, "an alpha combiner with a source past GeFfSource is refused");
    bad = p;
    bad.n_stages = GE_FF_MAX_STAGES + 1u;
    expect(ge_ff_model_eval(&bad, &in, GE_FF_ROUND_NEAREST_255, out) == -1, "a plan with too many stages is refused");
    expect(out[0] == 0xA5u && out[1] == 0xA5u && out[2] == 0xA5u && out[3] == 0xA5u, "a refused plan writes no output");
}

static void check_fixed_function_plan(void) {
    static const struct { uint32_t bit; const char *name; } names[] = {
        { GE_FF_APPROX_MODULATE, "modulate" }, { GE_FF_APPROX_DECAL_RGBA, "decal_rgba" },
        { GE_FF_APPROX_BLEND, "blend" }, { GE_FF_APPROX_ALPHA_MODULATE, "alpha_modulate" },
        { GE_FF_APPROX_FOG, "fog" }, { GE_FF_APPROX_DOUBLED, "doubled" },
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        const char *n = ge_ff_approx_name(names[i].bit);
        expect(n && strcmp(n, names[i].name) == 0, "each approximation bit has its name");
    }
    expect(ge_ff_approx_name(0u) == NULL && ge_ff_approx_name(1u << 6) == NULL, "no other value has a name");

    static const char *const fn[8] = { "modulate", "decal", "blend", "replace", "add", "add5", "add6", "add7" };
    for (uint32_t f = 0; f < 8u; f++)
        for (uint32_t rgba = 0; rgba < 2u; rgba++)
            for (uint32_t dbl = 0; dbl < 2u; dbl++) {
                if (f >= 5u && (rgba || dbl)) continue;
                char row[64];
                snprintf(row, sizeof row, "%s%s%s", fn[f], rgba ? "_rgba" : "", dbl ? "_dbl" : "");
                ff_texfunc_row(row, f | (rgba << 8) | (dbl << 16));
            }
    ff_texfunc_row("gu_cube", 4u | (0u << 8)); /* GU_TFX_ADD, GU_TCC_RGB */

    GeFfFragment fr;
    memset(&fr, 0, sizeof fr);
    {
        GeFfPlan p;
        int measured[GE_FF_ROUNDINGS] = { 0, 0, 0 };
        ge_ff_plan_fragment(&fr, &GE_FF_CAPS_PICA200, &p);
        for (int v = 0; v < 256; v++) {
            GeFfInputs in = { { (uint8_t)v, (uint8_t)(255 - v), (uint8_t)v, (uint8_t)(v ^ 0x55) }, { 1u, 2u, 3u, 4u }, 255u };
            int g[4] = { v, 255 - v, v, v ^ 0x55 };
            ff_measure(&p, &in, g, measured);
        }
        ff_row_done("untextured", &p, measured);
    }
    {
        GeFfFragment c = fr;
        c.clear = 1; c.textured = 1; c.tex_func = 0u; c.alpha_test = 1; c.atest = 0u; c.fog = 1;
        GeFfPlan p;
        int measured[GE_FF_ROUNDINGS] = { 0, 0, 0 };
        ge_ff_plan_fragment(&c, &GE_FF_CAPS_PICA200, &p);
        for (int v = 0; v < 256; v++) {
            GeFfInputs in = { { (uint8_t)v, 7u, 9u, (uint8_t)(255 - v) }, { 0u, 0u, 0u, 0u }, 0u };
            int g[4] = { v, 7, 9, 255 - v };
            ff_measure(&p, &in, g, measured);
        }
        ff_row_done("clear", &p, measured);
    }
    ff_fog_row();
    ff_combined_row("modulate_fog", 0u, 0xA04010u, 3, FF_MOD | GE_FF_APPROX_FOG, 0);
    /* Add over the texel-times-vertex alpha, then fog: the alpha's one code and fog's one code are
     * in different channels, so the bound is 1, not their sum. */
    ff_combined_row("add_rgba_fog", 4u | 0x100u, 0xA04010u, 1, FF_AMD | GE_FF_APPROX_FOG, 1);
    ff_alpha_row("alpha_test", 0xFFu, 8u, 0, &GE_FF_CAPS_PICA200);
    ff_alpha_row("alpha_test_always_masked", 0x0Fu, 1u, 0, &GE_FF_CAPS_PICA200);
    ff_alpha_row("alpha_test_mask", 0x0Fu, 2u, 0, &GE_FF_CAPS_PICA200);
    ff_alpha_row("alpha_test_replace_rgba", 0xFFu, 8u, 1, &GE_FF_CAPS_PICA200);
    {
        GeFfCaps caps = GE_FF_CAPS_PICA200;
        caps.alpha_test_mask = 1u;
        ff_alpha_row("alpha_test_mask_capable", 0x0Fu, 8u, 0, &caps);
    }
    {
        GeFfFragment c = fr;
        c.textured = 1; c.tex_func = 4u | 0x100u; c.alpha_test = 1;
        c.atest = 2u | (255u << 8) | (0xFFu << 16); /* EQUAL 255 */
        ff_plan_row("alpha_test_approx_alpha", &c, &GE_FF_CAPS_PICA200);
    }
    {
        GeFfFragment c = fr;
        c.textured = 1; c.tex_func = 3u;
        GeFfCaps caps = GE_FF_CAPS_PICA200;
        caps.texture_units = 0u;
        ff_plan_row("texture_without_unit", &c, &caps);
    }
    ff_check_malformed_plans();
    {
        GeFfFragment c = fr;
        c.color_test = 1;
        ff_plan_row("color_test", &c, &GE_FF_CAPS_PICA200);
    }
    {
        GeFfFragment c = fr;
        c.textured = 1; c.tex_func = 3u | 0x10000u;
        GeFfCaps caps = GE_FF_CAPS_PICA200;
        caps.max_scale = 1u;
        ff_plan_row("doubling_without_scale", &c, &caps);
    }
    {
        GeFfFragment c = fr;
        c.fog = 1;
        GeFfCaps caps = GE_FF_CAPS_PICA200;
        caps.texture_units = 1u;
        ff_plan_row("fog_without_second_unit", &c, &caps);
    }
    {
        GeFfFragment c = fr;
        c.fog = 1;
        GeFfCaps caps = GE_FF_CAPS_PICA200;
        caps.stages = 1u;
        ff_plan_row("fog_without_second_stage", &c, &caps);
    }
    for (size_t i = 0; i < FF_ROWS; i++) {
        if (s_ff_ran[i] != 1u) {
            char msg[128];
            snprintf(msg, sizeof msg, "fixed-function row %s ran %u times, not once", k_ff_map[i].row, s_ff_ran[i]);
            expect(0, msg);
        }
    }
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s <existing output directory for the dump>\n", argv[0]);
        return 2;
    }
    uint8_t *arena = (uint8_t *)calloc(0x0c000000u, 1);
    if (!arena) {
        fprintf(stderr, "ge_scene_selftest: no guest arena\n");
        return 2;
    }
    g_mem = arena + 0x08000000u;
    build_list();
    hooks_on();
    /* Every run starts from the same GE state, so the dump (frame 0) and the consumer (frame 1)
     * see the same state at each PRIM and the dump is compared field by field. */
    (void)ge_get_cmd(0);                        /* ge.c's power-on state */
    static GeState start;
    static uint16_t start_zbuf[272u * 512u];
    start = *ge_state_ptr();

    /* 1. The dump, registered by ge.c from the environment at the first PRIM. */
    env_set("SR_GESCENE", "0");
    env_set("SR_GESCENE_DIR", argv[1]);
    expect(ge_run_list(LIST_MAIN, 0) == 0, "dump run reaches END");
    expect(ge_scene_dump_state_for_test() == GE_SCENE_DUMP_WRITING, "the dump is writing frame 0");
    ge_set_frame(1);                            /* a later frame: the dump is complete */
    expect(ge_scene_dump_state_for_test() == GE_SCENE_DUMP_DONE, "the dump ends DONE when frame 1 begins");
    ge_scene_set_consumer(NULL, NULL);

    /* 2. The consumer, and the draws it must agree with. */
    ge_replay_restore(&start, start_zbuf);
    s_nsubs = 0;
    ge_scene_set_consumer(consumer, &s_seen);
    expect(ge_run_list(LIST_MAIN, 0) == 0, "consumer run reaches END");
    ge_scene_set_consumer(NULL, NULL);
    unsigned with_n = s_nsubs;
    static Sub with[MAX_SUBS];
    memcpy(with, s_subs, sizeof with);
    check_identities();
    check_draws_match();
    check_dump(argv[1]);

    /* 3. No consumer: the same submissions, byte for byte. */
    ge_replay_restore(&start, start_zbuf);
    s_nsubs = 0;
    expect(ge_run_list(LIST_MAIN, 0) == 0, "plain run reaches END");
    expect(s_nsubs == with_n && memcmp(s_subs, with, sizeof(Sub) * with_n) == 0,
           "a consumer changes nothing ge.c submits");

    check_dump_outcomes(argv[1]);

    /* 5. The fixed-function plan of the fragment colour stage. */
    check_fixed_function_plan();

    check_classes();
    check_draw_rules();
    check_class_rules();
    check_omissions(argv[1]);
    check_messages(argv[1]);
    ge_set_gpu_hooks(NULL);
    if (s_failures) {
        fprintf(stderr, "ge_scene_selftest: %d failure(s)\n", s_failures);
        return 1;
    }
    printf("ge-scene-selftest: PASS (%u records, %u submissions, %u fixed-function rows)\n", s_nseen, with_n,
           (unsigned)FF_ROWS);
    return 0;
}
