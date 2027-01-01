// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#include "ge_capture.h"
#include "recomp.h"

/* Every production call below sits inside assert(): keep the checks in a build that defines
 * NDEBUG, as the other native tests do (#735). */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint8_t *g_mem;
volatile int g_sr_vram_read_pending;
void sr_ge_vram_read_prepare(uint32_t address, uint32_t bytes) {
    (void)address; (void)bytes;
}
void sr_ge_vram_write_prepare(uint32_t address, uint32_t bytes) {
    (void)address; (void)bytes;
}
void sr_ge_vram_write_commit(uint32_t address, uint32_t bytes) {
    (void)address; (void)bytes;
}

static uint16_t zbuf[GE_CAPTURE_ZBUF_WORDS];

/* A capture of one list at 0x00123000 with the reads `run` makes; returns end()'s result. */
static int capture_with(const char *path, const GeState *initial, const GeState *final,
                        void (*run)(void)) {
    if (!ge_capture_begin(path, 5, 0x00123000u, initial, zbuf)) return -1;
    run();
    if (!ge_capture_active()) return 0;
    return ge_capture_end(final);
}

/* A list the CPU streams past a stall: the GE reads the words before the stall, the CPU
 * writes the next commands in the same page, and a resumed run reads them. The fixture must
 * hold the words as the GE read them, not the page as it was at first touch. */
static void run_streamed_list(void) {
    SR_HOST(0x08300000u)[0] = 0x11;
    ge_capture_note_memory(0x08300000u, 4);       /* words before the stall */
    SR_HOST(0x08300000u)[8] = 0x22;               /* the CPU writes past the stall */
    ge_capture_note_memory(0x08300008u, 4);       /* the resumed run reads them */
}

/* The CPU rewrites a byte the GE already consumed this frame: one page copy cannot hold both
 * values, so the capture is dropped rather than written with either. */
static void run_rewritten_vertex(void) {
    SR_HOST(0x08310000u)[4] = 0x33;
    ge_capture_note_memory(0x08310004u, 1);
    SR_HOST(0x08310000u)[4] = 0x44;
    ge_capture_note_memory(0x08310004u, 1);
}

/* GE reads through the VRAM mirrors fold onto the eager VRAM copy: neither the swizzled
 * 0x04600000 view nor the linear 0x04400000 view saves a page or stops the capture. */
static void run_vram_mirror_reads(void) {
    ge_capture_note_memory(0x04600000u, 4);
    ge_capture_note_memory(0x04200040u, 4);
    SR_HOST(0x04000010u)[0] = 0x99;                /* a draw before the next read */
    ge_capture_note_memory(0x04400010u, 4);
}

/* The GE's own store (a block transfer into RAM) is replayed, so a later GE read of it is not
 * a CPU change; the saved page keeps the byte from before the store. */
static void run_ge_store_then_read(void) {
    SR_HOST(0x08330000u)[2] = 0x66;
    const uint8_t stored[2] = { 0x77, 0x78 };
    ge_capture_note_write(0x08330002u, stored, 2);
    memcpy(SR_HOST(0x08330002u), stored, 2);
    ge_capture_note_memory(0x08330002u, 2);
}

static void check_cached_reads(const char *path, const GeState *initial, const GeState *final) {
    const uint32_t base = 0x00010300u;
    const uint8_t resident[] = {0x12, 0x34};
    const uint8_t live[] = {0x56, 0x78};
    const uint8_t stored[] = {0xAB, 0xCD};
    memcpy(SR_HOST(base), live, sizeof(live));
    assert(ge_capture_begin(path, 5, 0x00123000u, initial, zbuf));
    assert(!ge_capture_note_observed_sparse(GE_CAPTURE_VRAM_BASE, resident, sizeof(resident)));
    assert(ge_capture_note_observed_sparse(base, resident, sizeof(resident)));
    assert(ge_capture_note_observed_sparse(base, resident, sizeof(resident)));
    assert(memcmp(SR_HOST(base), live, sizeof(live)) == 0);
    ge_capture_note_write(base, stored, sizeof(stored));
    memcpy(SR_HOST(base), stored, sizeof(stored));
    assert(ge_capture_note_observed_sparse(base, stored, sizeof(stored)));
    assert(ge_capture_end(final));
    GeCaptureFixture fixture;
    assert(ge_capture_load(path, &fixture));
    assert(fixture.page_count == 1 && fixture.pages[0].addr == (base & ~(GE_CAPTURE_PAGE_SIZE - 1u)) &&
           memcmp(fixture.pages[0].data + 0x300u, resident, sizeof(resident)) == 0);
    ge_capture_free(&fixture);
    remove(path);

    assert(ge_capture_begin(path, 5, 0x00123000u, initial, zbuf));
    assert(ge_capture_note_observed_sparse(base, resident, sizeof(resident)));
    ge_capture_note_memory(base, sizeof(resident));
    assert(!ge_capture_active());
    assert(!ge_capture_end(final));
}

/* A CPU store to VRAM after begin that no GE work follows does not reach the replay. */
static void run_late_cpu_vram_store(void) {
    ge_capture_note_memory(0x08340000u, 4);
    ge_capture_note_cpu_vram_store(0x04001000u, 4);
}

/* One the GE reads after is not in the VRAM copy: the capture is dropped. */
static void run_cpu_vram_store_then_ge_read(void) {
    ge_capture_note_cpu_vram_store(0x04001000u, 4);
    ge_capture_note_memory(0x08340000u, 4);
}

/* Before the next list the caller drops it and may begin again at that list. */
static void run_cpu_vram_store_then_list(void) {
    ge_capture_note_cpu_vram_store(0x04001000u, 4);
    assert(ge_capture_drop_after_cpu_vram_store());
    assert(!ge_capture_drop_after_cpu_vram_store());
}

static void run_nothing(void) {}

static long file_size(const char *path) {
    FILE *file = fopen(path, "rb");
    if (!file) return -1;
    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fclose(file);
    return size;
}

static void check_page_fixes(const char *path, const GeState *initial, const GeState *final) {
    GeCaptureFixture fixture;
    assert(capture_with(path, initial, final, run_streamed_list) == 1);
    assert(ge_capture_load(path, &fixture));
    assert(fixture.page_count == 1 && fixture.pages[0].addr == 0x08300000u);
    assert(fixture.pages[0].data[0] == 0x11 && fixture.pages[0].data[8] == 0x22);
    ge_capture_free(&fixture);
    remove(path);

    assert(capture_with(path, initial, final, run_rewritten_vertex) == 0);
    assert(!ge_capture_active() && file_size(path) < 0);

    SR_HOST(0x04000010u)[0] = 0x55;
    assert(capture_with(path, initial, final, run_vram_mirror_reads) == 1);
    assert(ge_capture_load(path, &fixture));
    assert(fixture.page_count == 0 && fixture.initial_vram[0x10] == 0x55);
    ge_capture_free(&fixture);

    assert(capture_with(path, initial, final, run_ge_store_then_read) == 1);
    assert(ge_capture_load(path, &fixture));
    assert(fixture.page_count == 1 && fixture.pages[0].data[2] == 0x66);
    ge_capture_free(&fixture);
    assert(capture_with(path, initial, final, run_late_cpu_vram_store) == 1);
    remove(path);
    assert(capture_with(path, initial, final, run_cpu_vram_store_then_ge_read) == 0);
    assert(file_size(path) < 0);
    assert(capture_with(path, initial, final, run_cpu_vram_store_then_list) == 0);
    assert(file_size(path) < 0);

    /* A fixture whose page lies in a VRAM mirror is refused: replay would write it over the
     * eager VRAM copy. The page record follows the header, both states, the list, its run
     * record, the depth buffer and the VRAM. */
    GeState state = *initial;
    assert(ge_capture_begin(path, 5, 0x00123000u, &state, zbuf));
    ge_capture_note_memory(0x08320000u, 4);
    assert(ge_capture_end(final));
    long page_record = 68L + 2L * (long)sizeof(GeState) + 4L + (long)sizeof(GeCaptureRun) +
                       (long)(GE_CAPTURE_ZBUF_WORDS * 2u) + (long)GE_CAPTURE_VRAM_SIZE;
    assert(file_size(path) == page_record + 4L + (long)GE_CAPTURE_PAGE_SIZE);
    FILE *file = fopen(path, "r+b");
    assert(file && fseek(file, page_record, SEEK_SET) == 0);
    const uint32_t mirror_page = 0x04400000u;
    assert(fwrite(&mirror_page, sizeof(mirror_page), 1, file) == 1);
    fclose(file);
    assert(!ge_capture_load(path, &fixture));
    remove(path);
}

/* The loader takes GeState from the file: a cursor or size the GE indexes or shifts by must
 * hold a value its command could have set, or the fixture is refused. */
static void check_state_validation(const char *path, const GeState *initial, const GeState *final) {
    GeCaptureFixture fixture;
    GeState bad = *initial;
    bad.bone_num = -100000;
    assert(capture_with(path, &bad, final, run_nothing) == 1);
    assert(!ge_capture_load(path, &fixture));
    bad = *final;
    bad.tex_mip_wlog2[0] = 31;
    assert(capture_with(path, initial, &bad, run_nothing) == 1);
    assert(!ge_capture_load(path, &fixture));
    bad = *initial;
    bad.tex_w = 3;
    assert(capture_with(path, &bad, final, run_nothing) == 1);
    assert(!ge_capture_load(path, &fixture));
    assert(capture_with(path, initial, final, run_nothing) == 1);
    assert(ge_capture_load(path, &fixture));
    ge_capture_free(&fixture);
    remove(path);
}

static uint8_t *read_file(const char *path, long *size) {
    *size = file_size(path);
    assert(*size > 0);
    uint8_t *bytes = (uint8_t *)malloc((size_t)*size);
    FILE *file = fopen(path, "rb");
    assert(bytes && file && fread(bytes, 1, (size_t)*size, file) == (size_t)*size);
    fclose(file);
    return bytes;
}

static void write_file(const char *path, const uint8_t *head, long head_size,
                       const uint8_t *rest, long rest_size) {
    FILE *file = fopen(path, "wb");
    assert(file && fwrite(head, 1, (size_t)head_size, file) == (size_t)head_size);
    assert(fwrite(rest, 1, (size_t)rest_size, file) == (size_t)rest_size);
    assert(fclose(file) == 0);
}

/* Whether the fixture loads with run record `index` replaced by `run`. */
static int loads_with_run(const char *path, const uint8_t *bytes, long size, long runs_at,
                          uint32_t index, const GeCaptureRun *run) {
    uint8_t *copy = (uint8_t *)malloc((size_t)size);
    assert(copy);
    memcpy(copy, bytes, (size_t)size);
    memcpy(copy + runs_at + (long)index * (long)sizeof(*run), run, sizeof(*run));
    write_file(path, copy, size, copy, 0);
    free(copy);
    GeCaptureFixture fixture;
    int loaded = ge_capture_load(path, &fixture);
    if (loaded) ge_capture_free(&fixture);
    return loaded;
}

/* #3476: the capture records each GE run of the frame with its stall address and where it
 * stopped, so a replay stops a stalled list where the live GE did. A version 2 fixture, which
 * has no run records, still loads: each of its lists is a run with nothing recorded. */
static void check_run_records(const char *path, const GeState *initial, const GeState *final) {
    const uint32_t list = 0x08350000u, first = list + 0x38u, second = list + 0x40u;
    /* The stall address may spell the word through the uncached mirror (ge.c compares 28 bits). */
    const uint32_t second_stall = second | 0x40000000u;
    assert(ge_capture_begin(path, 9, list, initial, zbuf));
    ge_capture_note_stall(first);
    ge_capture_note_run_end(first, 14u);            /* stalled part-way */
    ge_capture_note_run_end(0u, 99u);               /* a run ends once: this changes nothing */
    assert(ge_capture_add_resume(first));           /* the stall address moved: the list goes on */
    ge_capture_note_stall(second_stall);
    ge_capture_note_run_end(second, 2u);            /* and stalls again, for the rest of the frame */
    assert(ge_capture_add_list(0x08360000u));       /* a list that reaches its END */
    ge_capture_note_stall(0u);
    ge_capture_note_run_end(0u, 7u);
    assert(ge_capture_add_resume(0x08370010u));     /* no run of this capture stopped there */
    ge_capture_note_run_end(0u, (uint64_t)UINT32_MAX + 5u);
    assert(ge_capture_add_resume(second_stall));    /* the same word as `second`, other mirror */
    assert(ge_capture_add_list(0x08380000u));       /* no end noted */
    assert(ge_capture_end(final));

    GeCaptureFixture f;
    assert(ge_capture_load(path, &f));
    assert(f.list_count == 6 && f.runs);
    assert(f.list_addrs[0] == list && f.runs[0].stall_addr == first &&
           f.runs[0].end_addr == first && f.runs[0].commands == 14u &&
           f.runs[0].flags == GE_CAPTURE_RUN_ENDED);
    assert(f.list_addrs[1] == first && f.runs[1].stall_addr == second_stall &&
           f.runs[1].end_addr == second && f.runs[1].commands == 2u &&
           f.runs[1].flags == (GE_CAPTURE_RUN_RESUME | GE_CAPTURE_RUN_ENDED));
    assert(f.list_addrs[2] == 0x08360000u && f.runs[2].stall_addr == 0u &&
           f.runs[2].end_addr == 0u && f.runs[2].commands == 7u &&
           f.runs[2].flags == GE_CAPTURE_RUN_ENDED);
    /* A resume of a list that stopped before the capture began is a replay start. */
    assert(f.list_addrs[3] == 0x08370010u && f.runs[3].flags == GE_CAPTURE_RUN_ENDED &&
           f.runs[3].commands == UINT32_MAX);
    assert(f.list_addrs[4] == second_stall && f.runs[4].flags == GE_CAPTURE_RUN_RESUME);
    assert(f.list_addrs[5] == 0x08380000u && f.runs[5].flags == 0u &&
           f.runs[5].end_addr == 0u && f.runs[5].commands == 0u);
    ge_capture_free(&f);

    long size = 0;
    uint8_t *bytes = read_file(path, &size);
    const long lists_at = 68L + 2L * (long)sizeof(GeState);
    const long runs_at = lists_at + 6L * 4L, runs_size = 6L * (long)sizeof(GeCaptureRun);
    assert(memcmp(bytes, "NGEF0003", 8) == 0 && bytes[8] == 3);

    /* A run record the capture could not have written is refused. */
    GeCaptureRun run = { first, first, 14u, GE_CAPTURE_RUN_ENDED };
    assert(loads_with_run(path, bytes, size, runs_at, 0u, &run));
    run.flags = GE_CAPTURE_RUN_ENDED | 4u;                      /* a flag that does not exist */
    assert(!loads_with_run(path, bytes, size, runs_at, 0u, &run));
    run.flags = GE_CAPTURE_RUN_ENDED | GE_CAPTURE_RUN_RESUME;   /* the first run resumes nothing */
    assert(!loads_with_run(path, bytes, size, runs_at, 0u, &run));
    assert(loads_with_run(path, bytes, size, runs_at, 1u, &run));
    run.flags = GE_CAPTURE_RUN_ENDED;
    run.end_addr = first + 2u;                                  /* not a command word */
    assert(!loads_with_run(path, bytes, size, runs_at, 0u, &run));
    run.end_addr = SR_GUEST_RAM_END;                                 /* past the arena */
    assert(!loads_with_run(path, bytes, size, runs_at, 0u, &run));
    run.end_addr = first;
    run.flags = 0u;                                             /* an end with no end recorded */
    assert(!loads_with_run(path, bytes, size, runs_at, 0u, &run));
    run.end_addr = 0u;                                          /* a count with no end recorded */
    assert(!loads_with_run(path, bytes, size, runs_at, 0u, &run));

    uint8_t *old = (uint8_t *)malloc((size_t)size);
    assert(old);
    /* A capture made before #5717 has no region start at the end of either state, and one made before #5691 no
     * vertex inputs either. */
    for (int inputs = 0; inputs < 2; inputs++) {
        const uint32_t prefix = inputs ? offsetof(GeState, region_start) : offsetof(GeState, last_uv);
        memcpy(old, bytes, 68 + prefix);
        memcpy(old + 16, &prefix, sizeof prefix);
        memcpy(old + 68 + prefix, bytes + 68 + sizeof(GeState), prefix);
        write_file(path, old, 68 + 2 * prefix, bytes + lists_at, size - lists_at);
        assert(ge_capture_load(path, &f));
        assert(!memcmp(&f.initial_state, initial, prefix) && !memcmp(&f.final_state, final, prefix));
        assert(inputs || f.initial_state.last_normal[2] == 1);
        assert(!f.initial_state.region_start && !f.final_state.region_start);
        ge_capture_free(&f);
    }

    /* The same fixture without run records. */
    memcpy(old, bytes, (size_t)size);
    old[7] = '2';
    old[8] = 2;
    write_file(path, old, runs_at, old + runs_at + runs_size, size - runs_at - runs_size);
    assert(ge_capture_load(path, &f));
    assert(f.list_count == 6 && f.runs && f.list_addrs[1] == first && f.page_count == 0);
    for (uint32_t i = 0; i < f.list_count; i++)
        assert(f.runs[i].stall_addr == 0u && f.runs[i].end_addr == 0u &&
               f.runs[i].commands == 0u && f.runs[i].flags == 0u);
    assert(!memcmp(&f.final_state, final, sizeof(*final)));
    ge_capture_free(&f);
    /* Version 2 bytes with the run records left in do not load as version 2, and the magic
     * and the version must name the same layout. */
    write_file(path, old, size, old, 0);
    assert(!ge_capture_load(path, &f));
    old[7] = '3';
    write_file(path, old, size, old, 0);            /* magic 3, version 2 */
    assert(!ge_capture_load(path, &f));
    old[7] = '2';
    old[8] = 3;
    write_file(path, old, size, old, 0);            /* magic 2, version 3 */
    assert(!ge_capture_load(path, &f));
    old[7] = '3';
    old[8] = 4;
    write_file(path, old, size, old, 0);            /* a version this build does not know */
    assert(!ge_capture_load(path, &f));
    old[7] = '2';
    old[8] = 1;
    write_file(path, old, runs_at, old + runs_at + runs_size, size - runs_at - runs_size);
    assert(!ge_capture_load(path, &f));             /* version 2's layout under another version */
    free(old);
    free(bytes);

    /* A run that reached its END recorded no stop address: a later resume whose address spells
     * word 0 in some mirror goes on from no earlier run of this capture. */
    assert(ge_capture_begin(path, 10, list, initial, zbuf));
    ge_capture_note_run_end(0u, 3u);
    assert(ge_capture_add_resume(0x40000000u));
    assert(ge_capture_end(final));
    assert(ge_capture_load(path, &f));
    assert(f.list_count == 2 && f.runs[0].flags == GE_CAPTURE_RUN_ENDED && f.runs[1].flags == 0u);
    ge_capture_free(&f);
    remove(path);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    size_t arena_bytes;
    uint8_t *arena = ge_capture_new_arena(&arena_bytes);   /* as ge_replay makes its own */
    assert(arena);
    g_mem = arena + 0x08000000u;
    GeState initial, final;
    memset(&initial, 0, sizeof(initial));
    memset(&final, 0, sizeof(final));
    for (uint32_t i = 0; i < GE_CAPTURE_ZBUF_WORDS; i++) zbuf[i] = (uint16_t)(i ^ 0x5a5au);
    initial.fbp = GE_CAPTURE_VRAM_BASE + 0x4000u;
    initial.fbw = 512;
    initial.fbfmt = 2;
    initial.region_start = 0x2413u;
    final = initial;
    final.vaddr = 0x08123456u;
    final.iaddr = 0x08124560u;
    final.fbw = 256;
    SR_HOST(GE_CAPTURE_VRAM_BASE)[17] = 0x6d;
    SR_HOST(0x00123000u)[9] = 0xa1;
    SR_HOST(0x08145000u)[11] = 0xb2;

    /* The start address is seeded by begin(), including for a runtime capture
     * that begins on a resumed stall PC rather than a fresh list enqueue. */
    assert(ge_capture_begin(argv[1], 77, 0x00123008u, &initial, zbuf));
    assert(ge_capture_add_list(0x00124008u));
    ge_capture_note_memory(0x00123009u, 4);
    ge_capture_note_memory(0x0814500bu, 1);
    ge_capture_note_memory(0x08145fffu, 2);  /* crosses into a third sparse page */
    ge_capture_note_memory(GE_CAPTURE_VRAM_BASE + 17u, 1);  /* covered eagerly */
    SR_HOST(0x00123000u)[9] = 0xff;
    SR_HOST(GE_CAPTURE_VRAM_BASE)[17] = 0xee;
    assert(ge_capture_end(&final));

    GeCaptureFixture fixture;
    assert(ge_capture_load(argv[1], &fixture));
    assert(fixture.frame == 77 && fixture.list_count == 2);
    assert(fixture.list_addrs[0] == 0x00123008u && fixture.list_addrs[1] == 0x00124008u);
    /* Lists recorded with no run notes carry empty run records: a replay runs each to its END. */
    assert(fixture.runs && fixture.runs[0].flags == 0u && fixture.runs[1].flags == 0u);
    assert(fixture.page_count == 3);
    assert(!memcmp(&fixture.final_state, &final, sizeof(final)));   /* end()'s state, not begin()'s */
    memset(SR_HOST(GE_CAPTURE_VRAM_BASE), 0, GE_CAPTURE_VRAM_SIZE);
    memset(SR_HOST(0x00123000u), 0, GE_CAPTURE_PAGE_SIZE);
    memset(SR_HOST(0x08145000u), 0, GE_CAPTURE_PAGE_SIZE * 2u);
    memset(zbuf, 0, sizeof(zbuf));
    GeState restored;
    assert(ge_capture_apply(&fixture, &restored, zbuf));
    assert(!memcmp(&restored, &initial, sizeof(initial)));
    assert(SR_HOST(GE_CAPTURE_VRAM_BASE)[17] == 0x6d);
    assert(SR_HOST(0x00123000u)[9] == 0xa1);
    assert(SR_HOST(0x08145000u)[11] == 0xb2);
    assert(zbuf[12345] == (uint16_t)(12345u ^ 0x5a5au));
    ge_capture_free(&fixture);
    remove(argv[1]);
    /* #6282, the last byte of the selected arena must survive a sparse replay.
     * A zero profile in the old header describes only the original 64 MiB arena. */
    uint32_t last = SR_GAME_RAM_MIB == 76 ? 0x0cbfffffu : 0x0bffffffu;
    assert(arena_bytes == (size_t)last + 1u);
    arena[last] = 0x59;
    assert(ge_capture_begin(argv[1], 78, 0x08800000u, &initial, zbuf));
    ge_capture_note_memory(last, 1);
    assert(ge_capture_end(&final));
    arena[last] = 0;
    assert(ge_capture_load(argv[1], &fixture));
    assert(ge_capture_apply(&fixture, &restored, zbuf) && arena[last] == 0x59);
    ge_capture_free(&fixture);
    FILE *old = fopen(argv[1], "rb+");
    uint32_t profile = 0;
    assert(old && !fseek(old, 48, SEEK_SET) && fwrite(&profile, 4, 1, old) == 1 && !fclose(old));
    assert(ge_capture_load(argv[1], &fixture) == (SR_GAME_RAM_MIB != 76));
    ge_capture_free(&fixture);
    remove(argv[1]);
    check_page_fixes(argv[1], &initial, &final);
    check_cached_reads(argv[1], &initial, &final);
    check_state_validation(argv[1], &initial, &final);
    check_run_records(argv[1], &initial, &final);
    free(arena);
    puts("ge capture selftest: OK");
    return 0;
}
