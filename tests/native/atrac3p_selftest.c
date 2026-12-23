// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
//
// atrac3p_selftest.c — regression suite for the standalone ATRAC3+ decoder
// (src/rt/atrac3p/, PR-A).
//
// Public, source-owned tests (no game inputs, no copyrighted fixtures):
//   - create() validation (channel set {1,2,3,4,6,7,8}, block_align > 0,
//     NULL out),
//   - decode() NULL-argument and oversized-frame rejection,
//   - garbage-frame rejection with the *samples_out = 0 contract,
//   - a deterministic positive decode through the PRODUCTION entry point:
//     a frame whose first byte is 0x60 (start bit 0, then the
//     CH_UNIT_TERMINATOR channel-unit id) exits the unit loop immediately,
//     which drives init_get_bits8 + start-bit check + terminator detection +
//     the nb_samples contract + FFMIN(block_align, buf_size) return and
//     yields exactly ATRAC3P_FRAME_SAMPLES all-zero samples per channel
//     (the zeroed output buffer is never written when no unit is decoded),
//   - determinism: the same frame decodes to byte-identical PCM across
//     instances, after reset, and after flush,
//   - no stale PCM: a frame that ends before its channel blocks have units
//     (the terminator frame) after a loud frame decodes to silence, not to
//     the previous frame's planes,
//   - destroy(NULL) no-op,
//   - out-of-range float samples saturate to int16 (NaN gives 0) on both the
//     ATRAC3+ and the plain AT3 conversion,
//   - decoder diagnostics: debug lines are dropped, and a missing-feature
//     report is one complete "atrac3p: "-prefixed line,
//   - transform-path canary: a deterministic MONO channel-unit frame drives a
//     real unit through decode_residual_spectrum() + reconstruct_frame()
//     (IMDCT/IPQF) and must decode with the nb_samples=2048 contract and
//     byte-identical PCM across instances/reset/flush (fails-before/after the
//     CONFIG_MDCT configuration fix; see PROVENANCE.md); its coded spectrum is
//     empty, so its PCM is asserted all-zero,
//   - transform-output pin: a second synthetic MONO frame whose coded spectrum
//     is not empty decodes to non-silent PCM whose SHA-256 is pinned from this
//     decoder (a regression pin for the IMDCT/IPQF output, not a PSP
//     measurement), so a deterministic but wrong transform change fails,
//   - known answers from a second decoder: full-size stereo frames made here
//     that use every coding mode, compared with what FFmpeg's own ATRAC3+
//     decoder made of the same frames,
//   - the same gain curves written in every way the format has: each way must
//     give the sound FFmpeg's decoder made of them,
//   - a known answer worked out by hand: coded tones must come out as steady
//     sine waves of the coded frequency, level and phase,
//   - the private fixture's meta.txt parser, fed a synthetic meta.txt with a
//     64-hex digest, so the fixture route cannot reject every real fixture.
//
// Private fixture hook (optional, never required for the public suite):
// if the environment variable ATRAC3P_FIXTURE points to a directory
// containing stream.bin (concatenated ATRAC3+ frames, each exactly
// block_align bytes) and meta.txt (lines: channels=N, block_align=N,
// frames=N, pcm_sha256=<64 hex> of the full interleaved s16 PCM produced by
// atrac3p_decode()), the whole stream is decoded and hashed with the same
// SHA-256 used by the VFPU table loader (sr_vfpu_sha256). Mismatch or a
// malformed fixture is a hard failure; when the variable is unset the
// fixture portion prints a SKIP line and is not counted. The fixture must
// be sourced from license-compatible material (e.g. samples.ffmpeg.org
// ATRAC3+ files or PSP rips) and must never be committed to this
// repository.
//
// Exit code 0 = all public checks passed (fixture portion SKIP or passed).

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The decoder's own types and code tables, to write codes with (put_code). Upstream's headers are
 * not clean under this file's warnings, and most of the tables stay unused here. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-const-variable"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-variable"
#include "atrac3p/libavcodec/atrac3plus.h"
#include "atrac3p/libavcodec/atrac3plus_data.h"
#pragma GCC diagnostic pop
#include "atrac3p/atrac3p_api.h"
#include "atrac3p/libavutil/log.h"
#include "vfpu_tables.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, name)                                                      \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_failures++;                                                      \
            fprintf(stderr, "FAIL: %s (line %d)\n", name, __LINE__);           \
        }                                                                      \
    } while (0)

/* Terminator-only frame: start bit 0, then channel-unit id 3
 * (CH_UNIT_TERMINATOR) in MSB-first order -> 0b01100000 = 0x60. */
static const uint8_t TERMINATOR_FRAME[] = { 0x60 };

/* Deterministic MONO channel-unit frame (start bit 0, unit id 0). This exact
 * byte pattern passes the decoder's structural checks for 1 channel and
 * drives a real unit through decode_residual_spectrum() + reconstruct_frame()
 * (i.e. the IMDCT/IPQF transform pipeline). It decodes to deterministic
 * all-zero PCM (no coded spectral data in the garbage). It is the canary for
 * the transform path: without CONFIG_MDCT the imdct_calc/imdct_half function
 * pointers are never assigned (fft_template.c assigns them under
 * #if CONFIG_MDCT) and this decode crashes with a NULL indirect call, so this
 * test fails-before/passes-after that configuration fix. */
static const uint8_t MONO_UNIT_FRAME[] = { 0x16, 0x0c, 0xf6, 0x86, 0x87, 0x35, 0xd3, 0x1c, 0xb8 };

/* Synthetic MONO channel-unit frame (start bit 0, unit id 0) whose coded
 * spectrum is not empty: the first decode after create or reset yields
 * non-silent, unsaturated PCM. The pinned SHA-256 was taken from this decoder
 * and agrees across the MinGW and Linux gcc builds at -O0, -O1 and -O2; it is
 * a regression pin for the transform output, not PSP-measured evidence. */
static const uint8_t SPECTRUM_UNIT_FRAME[] = { 0x10, 0x5b, 0x7f, 0xcf, 0xf6, 0x7f, 0x67, 0xcb, 0x40 };
static const char SPECTRUM_UNIT_PCM_SHA256[] =
    "9d18bf04b08e57e2f40710cc650dc1fe9787839ff84e0a015c93b86dd2017794";

static int pcm_sha256_hex(const int16_t *pcm, size_t samples, char out[65])
{
    uint8_t digest[32];
    size_t i;

    sr_vfpu_sha256((const uint8_t *)pcm, samples * sizeof(int16_t), digest);
    for (i = 0; i < 32; i++)
        snprintf(out + i * 2, 3, "%02x", digest[i]);
    out[64] = '\0';
    return 0;
}

/* Positive-path check: the terminator-only frame must decode successfully
 * through the production entry with nb_samples = ATRAC3P_FRAME_SAMPLES and
 * byte-identical all-zero PCM. Runs twice plus after reset and flush to
 * prove determinism and state restoration. */
static void test_terminator_decode(void)
{
    Atrac3pHandle *h1 = NULL, *h2 = NULL;
    int16_t pcm1[2 * ATRAC3P_FRAME_SAMPLES];
    int16_t pcm2[2 * ATRAC3P_FRAME_SAMPLES];
    char sha1[65], sha2[65];
    int ret, samples = -1, i;
    const size_t n = 2 * (size_t)ATRAC3P_FRAME_SAMPLES;

    CHECK(atrac3p_create(2, 1536, &h1) == 0, "create h1");
    CHECK(atrac3p_create(2, 1536, &h2) == 0, "create h2");
    if (!h1 || !h2)
        return;

    ret = atrac3p_decode(h1, TERMINATOR_FRAME, sizeof(TERMINATOR_FRAME),
                         pcm1, &samples);
    CHECK(ret == (int)sizeof(TERMINATOR_FRAME), "terminator frame consumed");
    CHECK(samples == ATRAC3P_FRAME_SAMPLES, "nb_samples = 2048 on success");
    for (i = 0; i < (int)n; i++)
        CHECK(pcm1[i] == 0, "terminator frame PCM is all-zero");

    /* determinism: a second fresh instance produces identical PCM */
    ret = atrac3p_decode(h2, TERMINATOR_FRAME, sizeof(TERMINATOR_FRAME),
                         pcm2, &samples);
    CHECK(ret == (int)sizeof(TERMINATOR_FRAME), "h2 terminator consumed");
    pcm_sha256_hex(pcm1, n, sha1);
    pcm_sha256_hex(pcm2, n, sha2);
    CHECK(strcmp(sha1, sha2) == 0, "deterministic PCM across instances");

    /* reset restores post-create state */
    CHECK(atrac3p_reset(h1) == 0, "reset h1");
    ret = atrac3p_decode(h1, TERMINATOR_FRAME, sizeof(TERMINATOR_FRAME),
                         pcm1, &samples);
    CHECK(ret == (int)sizeof(TERMINATOR_FRAME), "decode after reset");
    CHECK(samples == ATRAC3P_FRAME_SAMPLES, "nb_samples after reset");
    pcm_sha256_hex(pcm1, n, sha1);
    CHECK(strcmp(sha1, sha2) == 0, "PCM after reset identical");

    /* flush is the same primitive */
    CHECK(atrac3p_flush(h1) == 0, "flush h1");
    ret = atrac3p_decode(h1, TERMINATOR_FRAME, sizeof(TERMINATOR_FRAME),
                         pcm1, &samples);
    CHECK(ret == (int)sizeof(TERMINATOR_FRAME), "decode after flush");
    pcm_sha256_hex(pcm1, n, sha1);
    CHECK(strcmp(sha1, sha2) == 0, "PCM after flush identical");

    atrac3p_destroy(h1);
    atrac3p_destroy(h2);
}

/* A 16-byte mono body that a fresh decoder turns into a block that is not
 * silence: the first xorshift32 candidate from a fixed seed, with the first
 * byte kept to the mono channel-unit form (start bit 0, unit id 0), that
 * decodes without error to a non-zero sample. Same search as
 * tests/native/videocodec_selftest.c; deterministic every run. */
static int find_loud_mono_body(uint8_t body[16])
{
    static int16_t pcm[ATRAC3P_FRAME_SAMPLES];
    uint32_t state = 0x2545F491u;
    unsigned candidate;
    int i;

    for (candidate = 0; candidate < 20000u; candidate++) {
        Atrac3pHandle *h = NULL;
        int samples = 0, ok;

        for (i = 0; i < 16; i++) {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            body[i] = (uint8_t)state;
        }
        body[0] = (uint8_t)(body[0] & 0x1Fu);
        if (atrac3p_create(1, 16, &h) != 0 || !h)
            return 0;
        ok = atrac3p_decode(h, body, 16, pcm, &samples) == 16 &&
             samples == ATRAC3P_FRAME_SAMPLES;
        atrac3p_destroy(h);
        if (!ok)
            continue;
        for (i = 0; i < ATRAC3P_FRAME_SAMPLES; i++)
            if (pcm[i] != 0)
                return 1;
    }
    return 0;
}

/* No stale PCM: the unit loop writes only the planes of the channel units a
 * frame carries, and the API converts every plane. A frame that ends at
 * CH_UNIT_TERMINATOR before every channel block has a unit must report
 * silence for the planes no unit wrote, not the previous frame's PCM, and
 * reset must not bring the old PCM back. MUTANT: without the plane clear in
 * atrac3p_decode_frame() the terminator frame repeats the loud block. */
static void test_short_frame_does_not_repeat_pcm(void)
{
    static int16_t pcm[ATRAC3P_FRAME_SAMPLES];
    uint8_t body[16];
    Atrac3pHandle *h = NULL;
    int ret, samples = -1, i, nonzero;

    CHECK(find_loud_mono_body(body), "a loud mono body exists");
    CHECK(atrac3p_create(1, 16, &h) == 0 && h != NULL, "create for stale-PCM check");
    if (!h)
        return;

    ret = atrac3p_decode(h, body, 16, pcm, &samples);
    CHECK(ret == 16 && samples == ATRAC3P_FRAME_SAMPLES, "loud body decodes");
    for (i = 0, nonzero = 0; i < ATRAC3P_FRAME_SAMPLES; i++)
        nonzero += pcm[i] != 0;
    CHECK(nonzero > 0, "loud body is not silence");

    ret = atrac3p_decode(h, TERMINATOR_FRAME, sizeof(TERMINATOR_FRAME), pcm, &samples);
    CHECK(ret == (int)sizeof(TERMINATOR_FRAME) && samples == ATRAC3P_FRAME_SAMPLES,
          "terminator frame after a loud frame decodes");
    for (i = 0, nonzero = 0; i < ATRAC3P_FRAME_SAMPLES; i++)
        nonzero += pcm[i] != 0;
    CHECK(nonzero == 0, "terminator frame after a loud frame is silence, not stale PCM");

    ret = atrac3p_decode(h, body, 16, pcm, &samples);
    CHECK(ret == 16, "loud body decodes again");
    CHECK(atrac3p_reset(h) == 0, "reset after loud body");
    ret = atrac3p_decode(h, TERMINATOR_FRAME, sizeof(TERMINATOR_FRAME), pcm, &samples);
    for (i = 0, nonzero = 0; i < ATRAC3P_FRAME_SAMPLES; i++)
        nonzero += pcm[i] != 0;
    CHECK(ret == (int)sizeof(TERMINATOR_FRAME) && nonzero == 0,
          "terminator frame after reset is silence, not stale PCM");

    atrac3p_destroy(h);
}

/* Transform-path canary: the MONO unit frame must decode through the
 * production entry point (ret = frame length, samples = ATRAC3P_FRAME_SAMPLES)
 * and produce byte-identical PCM across instances, reset and flush. The
 * decode reaches reconstruct_frame(), so a broken transform configuration
 * (missing CONFIG_MDCT) crashes here instead of passing silently. */
static void test_imdct_path_decode(void)
{
    Atrac3pHandle *h1 = NULL, *h2 = NULL;
    int16_t pcm1[ATRAC3P_FRAME_SAMPLES];
    int16_t pcm2[ATRAC3P_FRAME_SAMPLES];
    char sha1[65], sha2[65];
    int ret, samples = -1;

    CHECK(atrac3p_create(1, 3071, &h1) == 0, "create h1 (mono unit)");
    CHECK(atrac3p_create(1, 3071, &h2) == 0, "create h2 (mono unit)");
    if (!h1 || !h2)
        return;

    ret = atrac3p_decode(h1, MONO_UNIT_FRAME, sizeof(MONO_UNIT_FRAME),
                         pcm1, &samples);
    CHECK(ret == (int)sizeof(MONO_UNIT_FRAME), "mono unit frame consumed");
    CHECK(samples == ATRAC3P_FRAME_SAMPLES, "mono unit nb_samples");

    ret = atrac3p_decode(h2, MONO_UNIT_FRAME, sizeof(MONO_UNIT_FRAME),
                         pcm2, &samples);
    CHECK(ret == (int)sizeof(MONO_UNIT_FRAME), "h2 mono unit consumed");
    pcm_sha256_hex(pcm1, ATRAC3P_FRAME_SAMPLES, sha1);
    pcm_sha256_hex(pcm2, ATRAC3P_FRAME_SAMPLES, sha2);
    CHECK(strcmp(sha1, sha2) == 0, "mono unit PCM deterministic across instances");
    {
        int i, nonzero = 0;
        for (i = 0; i < ATRAC3P_FRAME_SAMPLES; i++)
            nonzero += pcm1[i] != 0;
        CHECK(nonzero == 0, "mono unit canary (empty coded spectrum) decodes to all-zero PCM");
    }

    CHECK(atrac3p_reset(h1) == 0, "reset h1 (mono unit)");
    ret = atrac3p_decode(h1, MONO_UNIT_FRAME, sizeof(MONO_UNIT_FRAME),
                         pcm1, &samples);
    CHECK(ret == (int)sizeof(MONO_UNIT_FRAME), "mono unit decode after reset");
    pcm_sha256_hex(pcm1, ATRAC3P_FRAME_SAMPLES, sha1);
    CHECK(strcmp(sha1, sha2) == 0, "mono unit PCM deterministic after reset");

    CHECK(atrac3p_flush(h1) == 0, "flush h1 (mono unit)");
    ret = atrac3p_decode(h1, MONO_UNIT_FRAME, sizeof(MONO_UNIT_FRAME),
                         pcm1, &samples);
    CHECK(ret == (int)sizeof(MONO_UNIT_FRAME), "mono unit decode after flush");
    pcm_sha256_hex(pcm1, ATRAC3P_FRAME_SAMPLES, sha1);
    CHECK(strcmp(sha1, sha2) == 0, "mono unit PCM deterministic after flush");

    atrac3p_destroy(h1);
    atrac3p_destroy(h2);
}

/* Transform-output pin: a frame with coded spectral data must decode to
 * non-silent PCM with the pinned hash, on a fresh instance and after reset. A
 * transform that is deterministic but wrong (scale, sign, window) changes the
 * hash, which the determinism-only canary above cannot see. */
static void test_transform_output_pinned(void)
{
    Atrac3pHandle *h = NULL;
    int16_t pcm[ATRAC3P_FRAME_SAMPLES];
    char sha[65];
    int ret, samples = -1, i, nonzero = 0;

    CHECK(atrac3p_create(1, 3071, &h) == 0 && h != NULL, "create (spectrum unit)");
    if (!h)
        return;
    memset(pcm, 0, sizeof(pcm));
    ret = atrac3p_decode(h, SPECTRUM_UNIT_FRAME, sizeof(SPECTRUM_UNIT_FRAME), pcm, &samples);
    CHECK(ret == (int)sizeof(SPECTRUM_UNIT_FRAME), "spectrum unit frame consumed");
    CHECK(samples == ATRAC3P_FRAME_SAMPLES, "spectrum unit nb_samples");
    for (i = 0; i < ATRAC3P_FRAME_SAMPLES; i++)
        nonzero += pcm[i] != 0;
    CHECK(nonzero > ATRAC3P_FRAME_SAMPLES / 2, "spectrum unit frame decodes to non-silent PCM");
    pcm_sha256_hex(pcm, ATRAC3P_FRAME_SAMPLES, sha);
    if (strcmp(sha, SPECTRUM_UNIT_PCM_SHA256) != 0)
        fprintf(stderr, "spectrum unit PCM sha256: %s\n", sha);
    CHECK(strcmp(sha, SPECTRUM_UNIT_PCM_SHA256) == 0, "spectrum unit PCM matches the pinned transform output");

    CHECK(atrac3p_reset(h) == 0, "reset (spectrum unit)");
    memset(pcm, 0, sizeof(pcm));
    ret = atrac3p_decode(h, SPECTRUM_UNIT_FRAME, sizeof(SPECTRUM_UNIT_FRAME), pcm, &samples);
    CHECK(ret == (int)sizeof(SPECTRUM_UNIT_FRAME), "spectrum unit decode after reset");
    pcm_sha256_hex(pcm, ATRAC3P_FRAME_SAMPLES, sha);
    CHECK(strcmp(sha, SPECTRUM_UNIT_PCM_SHA256) == 0, "spectrum unit PCM after reset matches the pin");
    atrac3p_destroy(h);
}

/* ---- Coded audio with a known answer (#5736) ---------------------------------------- */

#define CODED_FRAME_BYTES 2048

static uint32_t xorshift32(uint32_t *state)
{
    *state ^= *state << 13;
    *state ^= *state >> 17;
    *state ^= *state << 5;
    return *state;
}

/* A stereo frame: the start bit, the stereo unit id, then coded data that is the seed's own
 * xorshift32 sequence. The format's code tables have no unused codes, so such data is a dense
 * mix of its coding modes, tables, gain curves and tones; a seed is listed below only if the unit
 * it makes is valid and ends inside the frame. */
static void coded_frame(uint32_t seed, uint8_t frame[CODED_FRAME_BYTES])
{
    uint32_t state = (seed * 2654435761u) | 1u;
    int i;

    for (i = 0; i < CODED_FRAME_BYTES; i++)
        frame[i] = (uint8_t)(xorshift32(&state) >> 16);
    frame[0] = (uint8_t)(0x20 | (frame[0] & 0x1F));
}

/* What FFmpeg 6.1.1's own atrac3plus decoder made of these frames, one after the other, from a WAV
 * file that wraps them (ffmpeg -cpuflags 0, rounded to 16 bits): the frame's 4096 samples summed with
 * the signs of coded_sum(). The two decoders share their origin (../../src/rt/atrac3p/PROVENANCE.md)
 * but not their transform, bit reader or table builder, and agreed on every sample when this was
 * recorded. The seeds were picked, out of 4 million, for the codes, shapes and branches each one adds. */
static const struct { uint32_t seed; int32_t sum; } CODED_FRAMES[] = {
    {5000486u, 5832}, {5020958u, -43226}, {5037633u, 41009}, {5061542u, 1046}, {5067149u, -66877},
    {5070754u, 74513}, {5098321u, -27845}, {5108349u, 14507}, {5120040u, -65788},
    {5140384u, -92022}, {5156425u, -309905}, {5167750u, -63889}, {5185212u, 6161},
    {5189654u, 1936}, {5190348u, -22883}, {5211791u, 55454}, {5211888u, 192363},
    {5212411u, -80291}, {5215475u, 35635}, {5216698u, -94036}, {5221471u, -97871},
    {5225259u, 173670}, {5250619u, -168468}, {5261690u, -106706}, {5264638u, -145607},
    {5270415u, 143326}, {5271765u, -38452}, {5273974u, 9791}, {5283167u, -35754},
    {5292083u, -56552}, {5313998u, -61418}, {5327872u, -117767}, {5329019u, -115773},
    {5335981u, -234620}, {5346753u, -364257}, {5346776u, 2041}, {5348011u, -92055},
    {5362117u, 58341}, {5367286u, 35382}, {5376558u, 0}, {5380603u, -38022}, {5384996u, 128719},
    {5388442u, 17169}, {5396303u, 59675}, {5398765u, 41472}, {5403192u, 22051}, {5411352u, 72653},
    {5418338u, -61342}, {5419645u, -16905}, {5432722u, -39732}, {5444773u, -34328},
    {5447773u, -11339}, {5448541u, 29742}, {5449243u, 12168}, {5455015u, 2365},
    {5459292u, -82194}, {5480632u, -30327}, {5496817u, 62426}, {5498086u, 6416},
    {5513346u, -41482}, {5513360u, 2628}, {5514071u, 46823}, {5516163u, 133809},
    {5519506u, -55585}, {5519811u, 25133}, {5527361u, 10389}, {5535009u, -58725},
    {5535781u, 148698}, {5540262u, 14880}, {5550091u, -16498}, {5556465u, -10408},
    {5569565u, 62620}, {5577006u, -30469}, {5580327u, 12298}, {5580791u, -2428}, {5587319u, 323},
    {5589721u, -8940}, {5601607u, 50209}, {5603203u, -260536}, {5604046u, -173832},
    {5604656u, 69401}, {5605061u, 97819}, {5631459u, 315543}, {5632076u, -19977},
    {5636406u, 23981}, {5643188u, 172166}, {5654341u, 118630}, {5655279u, 504000},
    {5655736u, 357076}, {5659850u, 97174}, {5663145u, -9132}, {5664267u, -60191},
    {5667136u, -152328}, {5668601u, -103550}, {5673049u, -72269}, {5683345u, 73547},
    {5701465u, 1676}, {5702231u, -3076}, {5706898u, -61447}, {5707201u, 70625},
    {5715007u, -72286}, {5723433u, -146001}, {5723890u, -15957}, {5728673u, -57746},
    {5729595u, -123376}, {5745492u, -46703}, {5749342u, -124425}, {5760139u, -449},
    {5769726u, -72201}, {5776897u, 4315}, {5780094u, 11965}, {5784154u, 94190},
    {5787107u, -16327}, {5796203u, -6010}, {5799133u, -329728}, {5800120u, 4952},
    {5801597u, 60267}, {5812685u, -102573}, {5821888u, 61104}, {5826522u, 348366},
    {5846663u, 87209}, {5847439u, 58061}, {5855239u, 49779}, {5857015u, -70895},
    {5860750u, -64177}, {5860950u, 93278}, {5863694u, 29534}, {5867116u, 41407},
    {5868072u, -523929}, {5871843u, -80785}, {5873837u, -6590}, {5886060u, 31446},
    {5894785u, 22016}, {5895133u, 7285}, {5903275u, 32916}, {5904219u, 63997}, {5915577u, -56535},
    {5920545u, 103227}, {5933626u, -51689}, {5938076u, -73950}, {5940093u, -13493},
    {5951912u, 2834}, {5956293u, -41950}, {5958203u, -398}, {5966608u, -63894}, {5971555u, 85464},
    {5983587u, 332171}, {5986953u, -54145}, {5988349u, 303571}, {5995827u, 25064},
    {5997581u, -21091}, {5998024u, -13927}, {5998301u, -24151}, {6001918u, -102139},
    {6010988u, -1402}, {6013360u, -4291}, {6019666u, 14340}, {6027011u, -26352},
    {6028216u, 304490}, {6032702u, 77359}, {6042922u, 27036}, {6055157u, 37014}, {6058520u, 1523},
    {6065321u, -17879}, {6091176u, -20862}, {6095110u, 18503}, {6097172u, -30803},
    {6100590u, -69071}, {6101897u, 96910}, {6108410u, -114674}, {6112514u, -86575},
    {6123591u, -68661}, {6138843u, 15254}, {6140017u, 59935}, {6145946u, 22987},
    {6148878u, -4081}, {6166855u, 29919}, {6167225u, -136982}, {6171727u, -372516},
    {6172504u, 11252}, {6172860u, -12372}, {6181405u, 75597}, {6183906u, 83822},
    {6190468u, -221591}, {6200771u, -22564}, {6201005u, 146482}, {6215572u, -95316},
    {6226473u, 4872}, {6235783u, -26222}, {6236754u, 78255}, {6237785u, -132564},
    {6238421u, -428}, {6241011u, -43065}, {6241944u, -84273}, {6248504u, -80135},
    {6254418u, 79494}, {6268462u, -69506}, {6268997u, 306033}, {6276132u, -215807},
    {6276911u, 125146},
};

/* One number for a frame of samples that moves with any change of value, sign, order or channel. */
static int32_t coded_sum(const int16_t *pcm)
{
    uint32_t state = 0x1505u;
    int32_t sum = 0;
    int i;

    for (i = 0; i < 2 * ATRAC3P_FRAME_SAMPLES; i++)
        sum += (xorshift32(&state) & 0x10000u) ? pcm[i] : -pcm[i];
    return sum;
}

/* MUTANT: a changed scale factor, phase step, window or tone envelope, or a dropped channel swap,
 * moves some frame's sum by far more than the 32 allowed for float rounding on another compiler or
 * CPU. So do most single changed table entries; atrac3plus_data.h itself is pinned byte for byte
 * (PROVENANCE.md). */
static void test_coded_frames_match_a_second_decoder(void)
{
    static uint8_t frame[CODED_FRAME_BYTES];
    static int16_t pcm[2 * ATRAC3P_FRAME_SAMPLES];
    Atrac3pHandle *h = NULL;
    size_t i;

    CHECK(atrac3p_create(2, CODED_FRAME_BYTES, &h) == 0 && h != NULL, "create (coded frames)");
    if (!h)
        return;
    for (i = 0; i < sizeof(CODED_FRAMES) / sizeof(CODED_FRAMES[0]); i++) {
        int samples = 0, ret;
        int32_t off;

        coded_frame(CODED_FRAMES[i].seed, frame);
        ret = atrac3p_decode(h, frame, CODED_FRAME_BYTES, pcm, &samples);
        CHECK(ret == CODED_FRAME_BYTES && samples == ATRAC3P_FRAME_SAMPLES, "coded frame decodes");
        off = coded_sum(pcm) - CODED_FRAMES[i].sum;
        if (abs(off) > 32)
            fprintf(stderr, "coded frame %u (seed %u): sum off by %d\n", (unsigned)i,
                    (unsigned)CODED_FRAMES[i].seed, (int)off);
        CHECK(abs(off) <= 32, "coded frame matches the second decoder");
    }
    atrac3p_destroy(h);
}

/* MSB-first bit writer for the frames written field by field below. */
static void put_bits_msb(uint8_t *buf, int *pos, unsigned value, int nbits)
{
    int i;
    for (i = nbits - 1; i >= 0; i--) {
        if ((value >> i) & 1u)
            buf[*pos >> 3] |= (uint8_t)(0x80u >> (*pos & 7));
        (*pos)++;
    }
}

#define GAIN_FRAME_BYTES 4096
#define GAIN_UNITS 28
#define GAIN_BANDS 12
#define GAIN_ROUNDS 48

/* A code number of a canonical table (atrac3plus_data.h): cbs[n] codes of n + 1 bits, in order. */
static void put_code(uint8_t *frame, int *pos, const uint8_t cbs[12], int index)
{
    unsigned code = 0;
    int bits;

    for (bits = 1; index >= cbs[bits - 1]; bits++) {
        code  = (code + cbs[bits - 1]) << 1;
        index -= cbs[bits - 1];
    }
    put_bits_msb(frame, pos, code + (unsigned)index, bits);
}

static int code_count(const uint8_t cbs[12])
{
    int i, count = 0;

    for (i = 0; i < 12; i++)
        count += cbs[i];
    return count;
}

/* Every line of a unit as random codes of one table, with the signs that are coded apart. */
static void put_spectrum(uint8_t *frame, int *pos, uint32_t *random, int table, int lines)
{
    const Atrac3pSpecCodeTab *tab = &atrac3p_spectra_tabs[table];
    const uint8_t *symbols = atrac3p_spectra_xlats, *cbs;
    int i, j, n;

    if (atrac3p_spectra_cbs[table][0] < 0)
        table = -atrac3p_spectra_cbs[table][0];
    for (i = 0; i < table; i++)
        if (atrac3p_spectra_cbs[i][0] >= 0)
            symbols += code_count((const uint8_t *)atrac3p_spectra_cbs[i]);
    cbs = (const uint8_t *)atrac3p_spectra_cbs[table];
    for (n = 0; n < lines; n += tab->group_size * tab->num_coeffs) {
        if (tab->group_size > 1)
            put_bits_msb(frame, pos, 1, 1);        /* the group is not skipped */
        for (j = 0; j < tab->group_size; j++) {
            const int index = (int)(xorshift32(random) >> 8) % code_count(cbs);

            put_code(frame, pos, cbs, index);
            for (i = 0; i < tab->num_coeffs && !tab->is_signed; i++)
                if ((symbols[index] >> (i * tab->bits)) & ((1 << tab->bits) - 1))
                    put_bits_msb(frame, pos, xorshift32(random) >> 31, 1);
        }
    }
}

/* One of the gain tables' codes, by its value; false if the table has no code for it. */
static int put_gain_code(uint8_t *frame, int *pos, int table, int value)
{
    const uint8_t *symbols = atrac3p_gain_xlats;
    int i;

    for (i = 0; i < table; i++)
        symbols += code_count(atrac3p_gain_cbs[i]);
    for (i = 0; i < code_count(atrac3p_gain_cbs[table]); i++)
        if (symbols[i] == value) {
            put_code(frame, pos, atrac3p_gain_cbs[table], i);
            return 1;
        }
    return 0;
}

/* Rounds go through three kinds of curve: any curves, curves that stay in a narrow range, and a
 * second channel that repeats the first. Each kind is what some way of writing them needs. */
static void gain_curves(uint32_t *random, int kind, AtracGainInfo gain[2][GAIN_BANDS])
{
    int ch, sb, i;

    memset(gain, 0, 2 * sizeof(gain[0]));
    for (ch = 0; ch < 2; ch++)
        for (sb = 0; sb < GAIN_BANDS; sb++) {
            AtracGainInfo *g = &gain[ch][sb];
            const int count = (int)(xorshift32(random) >> 8) % 8;
            int next = (int)(xorshift32(random) >> 8) % (kind == 1 ? 8 : 25);

            if (ch && kind == 2) {
                *g = gain[0][sb];
                continue;
            }
            for (i = 0; i < count && next < 32; i++) {
                g->loc_code[i] = next;
                do
                    g->lev_code[i] = kind == 1 ? 3 + (int)(xorshift32(random) >> 29)
                                               : (int)(xorshift32(random) >> 28);
                while (i && g->lev_code[i] == g->lev_code[i - 1]);
                next += 1 + (int)(xorshift32(random) >> 8) % (kind == 1 ? 2 : 1 + (sb & 7));
            }
            g->num_points = i;
        }
}

static int log2_floor(unsigned value)
{
    int bits = 0;

    while (value >>= 1)
        bits++;
    return bits;
}

/* A place written directly: five bits, or from place 15 on as many as the rest of the places need. */
static int put_place(uint8_t *frame, int *pos, const AtracGainInfo *g, int i)
{
    if (!i || g->loc_code[i - 1] < 15)
        put_bits_msb(frame, pos, (unsigned)g->loc_code[i], 5);
    else if (g->loc_code[i - 1] < 30)
        put_bits_msb(frame, pos, (unsigned)(g->loc_code[i] - g->loc_code[i - 1] - 1),
                     log2_floor((unsigned)(30 - g->loc_code[i - 1])) + 1);
    return 1;
}

/* The levels or places of one band as steps from one point to the next. */
static int put_level_steps(uint8_t *frame, int *pos, const AtracGainInfo *g)
{
    int i, ok = 1;

    for (i = 0; i < g->num_points; i++)
        ok &= put_gain_code(frame, pos, i ? 3 : 2,
                            i ? (g->lev_code[i] - g->lev_code[i - 1]) & 15 : g->lev_code[0]);
    return ok;
}

static int put_place_steps(uint8_t *frame, int *pos, const AtracGainInfo *g)
{
    int i, ok = 1;

    for (i = 0; i < g->num_points; i++)
        if (i)
            ok &= put_gain_code(frame, pos, g->lev_code[i] <= g->lev_code[i - 1] ? 7 : 9,
                                g->loc_code[i] - g->loc_code[i - 1]);
        else
            put_bits_msb(frame, pos, (unsigned)g->loc_code[0], 5);
    return ok;
}

/* One channel's gain curves with how many points there are, their levels and their places each
 * written in one of four ways. `ref` is the first channel's curves, for the second one. Returns 0
 * when these curves cannot be written in one of those ways. */
static int put_gain(uint8_t *frame, int *pos, const AtracGainInfo *gain, const AtracGainInfo *ref,
                    const int way[3])
{
    static const AtracGainInfo none;
    int sb, i, low = 99, high = 0, ok = 1;

    put_bits_msb(frame, pos, 1, 1);                 /* gain curves present */
    put_bits_msb(frame, pos, GAIN_BANDS - 1, 4);
    put_bits_msb(frame, pos, 0, 1);                 /* none repeated for higher bands */

    put_bits_msb(frame, pos, (unsigned)way[0], 2);
    if (way[0] == 3 && !ref)
        put_bits_msb(frame, pos, 3u << 3, 5);       /* three bits above a lowest count of 0 */
    for (sb = 0; sb < GAIN_BANDS; sb++) {
        const int count = gain[sb].num_points;

        if (way[0] == 0 || (way[0] == 3 && !ref))
            put_bits_msb(frame, pos, (unsigned)count, 3);
        else if (way[0] == 1 || (way[0] == 2 && !ref && !sb))
            ok &= put_gain_code(frame, pos, 0, count);
        else if (way[0] == 2)
            ok &= put_gain_code(frame, pos, 1,
                                (count - (ref ? ref[sb] : gain[sb - 1]).num_points) & 7);
        else
            ok &= count == ref[sb].num_points;
    }

    put_bits_msb(frame, pos, (unsigned)way[1], 2);
    if (way[1] == 3 && !ref) {
        for (sb = 0; sb < GAIN_BANDS; sb++)
            for (i = 0; i < gain[sb].num_points; i++) {
                low  = FFMIN(low, gain[sb].lev_code[i]);
                high = FFMAX(high, gain[sb].lev_code[i]);
            }
        ok &= low > high || high - low < 8;
        put_bits_msb(frame, pos, 3, 2);
        put_bits_msb(frame, pos, low > high ? 0 : (unsigned)low, 4);
    }
    for (sb = 0; sb < GAIN_BANDS; sb++) {
        const AtracGainInfo *g = &gain[sb];
        const AtracGainInfo *prior = ref ? &ref[sb] : sb ? &gain[sb - 1] : &none;
        int same = 1;

        if (way[1] == 1 && !ref) {
            ok &= put_level_steps(frame, pos, g);
            continue;
        }
        for (i = 0; i < g->num_points; i++)
            same &= g->lev_code[i] == (i < prior->num_points ? prior->lev_code[i] : 7);
        if (way[1] == 3 && ref)
            ok &= same;
        else if (way[1] == 2 && ref) {
            if (g->num_points)
                put_bits_msb(frame, pos, !same, 1);
            if (!same)
                ok &= put_level_steps(frame, pos, g);
        } else if (way[1] == 2 && !sb)
            ok &= put_level_steps(frame, pos, g);
        else
            for (i = 0; i < g->num_points; i++) {
                const int from = i < prior->num_points ? prior->lev_code[i] : 7;

                if (way[1] == 0)
                    put_bits_msb(frame, pos, (unsigned)g->lev_code[i], 4);
                else if (way[1] == 3)
                    put_bits_msb(frame, pos, (unsigned)(g->lev_code[i] - low) & 7u, 3);
                else
                    ok &= put_gain_code(frame, pos, ref ? 5 : 4, (g->lev_code[i] - from) & 15);
            }
    }

    put_bits_msb(frame, pos, (unsigned)way[2], 2);
    if (way[2] == 3 && !ref) {
        for (sb = 0, low = 99, high = 0; sb < GAIN_BANDS; sb++)
            for (i = 0; i < gain[sb].num_points; i++) {
                low  = FFMIN(low, gain[sb].loc_code[i] - i);
                high = FFMAX(high, gain[sb].loc_code[i] - i);
            }
        ok &= low > high || high - low < 16;
        put_bits_msb(frame, pos, 3, 2);
        put_bits_msb(frame, pos, low > high ? 0 : (unsigned)low, 5);
    }
    for (sb = 0; sb < GAIN_BANDS; sb++) {
        const AtracGainInfo *g = &gain[sb];
        const AtracGainInfo *prior = ref ? &ref[sb] : sb ? &gain[sb - 1] : &none;
        int same = 1;

        for (i = 0; i < g->num_points; i++)
            same &= i < prior->num_points && g->loc_code[i] == prior->loc_code[i];
        if (way[2] == 1 && !ref) {
            ok &= put_place_steps(frame, pos, g);
            continue;
        }
        if (way[2] == 2 && ref) {
            if (g->num_points && g->num_points <= prior->num_points)
                put_bits_msb(frame, pos, !same, 1);
            if (!same)
                ok &= put_place_steps(frame, pos, g);
            continue;
        }
        for (i = 0; i < g->num_points; i++) {
            const int known  = i < prior->num_points;
            const int rising = i && g->lev_code[i] > g->lev_code[i - 1];
            const int step   = known ? (g->loc_code[i] - prior->loc_code[i]) & 31
                                     : g->loc_code[i] - (i ? g->loc_code[i - 1] : 0);

            if (way[2] == 0 || (way[2] == 2 && !sb) || (way[2] == 3 && ref && !known))
                ok &= put_place(frame, pos, g, i);
            else if (way[2] == 3 && ref)
                ok &= g->loc_code[i] == prior->loc_code[i];
            else if (way[2] == 3)
                put_bits_msb(frame, pos, (unsigned)(g->loc_code[i] - i - low) & 15u, 4);
            else if (way[2] == 2)
                ok &= put_gain_code(frame, pos, i ? 6 + 2 * rising + !known : 6, step);
            else if (rising && known) {
                put_bits_msb(frame, pos, step != 0, 1);
                if (step)
                    ok &= put_place(frame, pos, g, i);
            } else
                ok &= put_gain_code(frame, pos, i && !known ? rising ? 9 : 7 : 10, step);
        }
    }
    return ok;
}

/* A stereo frame with a random spectrum in random code tables and, unless `gain` is NULL, those
 * gain curves; `way` holds put_gain's three choices for each channel. Every other field is written
 * the plainest way. */
static int gain_frame(uint32_t seed, AtracGainInfo gain[2][GAIN_BANDS], const int way[2][3],
                      uint8_t frame[GAIN_FRAME_BYTES])
{
    uint32_t random = seed;
    int length[2][GAIN_UNITS], table[2][GAIN_UNITS], set[2];
    int ch, qu, i, ok = 1, pos = 0;

    memset(frame, 0, GAIN_FRAME_BYTES);
    put_bits_msb(frame, &pos, 1, 3);                /* start bit, a stereo unit */
    put_bits_msb(frame, &pos, GAIN_UNITS - 1, 5);
    put_bits_msb(frame, &pos, 0, 1);                /* not muted */
    for (ch = 0; ch < 2; ch++) {
        put_bits_msb(frame, &pos, 0, 2);
        for (qu = 0; qu < GAIN_UNITS; qu++) {
            length[ch][qu] = 1 + (int)(xorshift32(&random) >> 8) % 7;
            put_bits_msb(frame, &pos, (unsigned)length[ch][qu], 3);
        }
    }
    for (ch = 0; ch < 2; ch++) {
        put_bits_msb(frame, &pos, 0, 2);
        for (qu = 0; qu < GAIN_UNITS; qu++)
            put_bits_msb(frame, &pos, 26 + (xorshift32(&random) >> 29), 6);
    }
    put_bits_msb(frame, &pos, 1, 1);                /* all eight code tables in use */
    for (ch = 0; ch < 2; ch++) {
        set[ch] = (int)(xorshift32(&random) >> 31);
        put_bits_msb(frame, &pos, (unsigned)set[ch], 1);
        put_bits_msb(frame, &pos, 0, 2 + 1);        /* written directly, for every unit */
        for (qu = 0; qu < GAIN_UNITS; qu++) {
            table[ch][qu] = (int)(xorshift32(&random) >> 29);
            put_bits_msb(frame, &pos, (unsigned)table[ch][qu], 3);
        }
    }
    for (ch = 0; ch < 2; ch++) {
        for (qu = 0; qu < GAIN_UNITS; qu++)
            put_spectrum(frame, &pos, &random,
                         (set[ch] * 8 + table[ch][qu]) * 7 + length[ch][qu] - 1,
                         ff_atrac3p_qu_to_spec_pos[qu + 1] - ff_atrac3p_qu_to_spec_pos[qu]);
        for (i = 0; i < atrac3p_subband_to_num_powgrps[GAIN_BANDS - 1]; i++)
            put_bits_msb(frame, &pos, ATRAC3P_POWER_COMP_OFF, 4);
    }
    put_bits_msb(frame, &pos, 0, 2 + 2);            /* no swapped, no negated band; sine windows */
    for (ch = 0; ch < 2; ch++)
        if (gain)
            ok &= put_gain(frame, &pos, gain[ch], ch ? gain[0] : NULL, way[ch]);
        else
            put_bits_msb(frame, &pos, 0, 1);
    put_bits_msb(frame, &pos, 0, 2);                /* no tones, no noise */
    put_bits_msb(frame, &pos, 3, 2);                /* end of the units */
    CHECK(pos <= 8 * GAIN_FRAME_BYTES, "gain frame has room");
    return ok;
}

/* What FFmpeg 6.1.1 made of each round's gain frame and of the plain frame after it, as above. It
 * was given every frame the test writes; their SHA-256 pins them, because the writer takes its
 * codes from the decoder's own tables and would follow a wrong one. */
static const int32_t GAIN_SUMS[GAIN_ROUNDS][2] = {
    {33371, 81713}, {-20475, 62046}, {-569432, -324375}, {-165502, 74999}, {25193, -71804},
    {-72989, 233975}, {-129451, 330520}, {-39310, 6428}, {2779, -26414}, {-94242, 4},
    {46825, -27970}, {466985, -56153}, {-877145, 459890}, {-295667, -132420}, {-15219, 43309},
    {610386, 185591}, {136053, -27822}, {-306169, 56351}, {-31275, 201661}, {68028, 5547},
    {122604, 115857}, {-216623, 5231}, {58792, -13767}, {25041, -580712}, {-650198, 446652},
    {-67930, 31491}, {-33687, -880074}, {441798, 634779}, {26199, -65706}, {256201, 13788},
    {-167502, -967995}, {65169, 8127}, {-30154, 12122}, {-1169205, 13053}, {120767, -77638},
    {26041, 106328}, {-393339, 428391}, {34057, -66975}, {-1413545, 14619}, {-492784, -984272},
    {154766, -93399}, {424587, -1232570}, {-868111, 115492}, {-26866, -23064}, {530528, 429641},
    {82096, -344659}, {-34880, 41071}, {188574, 360200},
};
static const char GAIN_FRAMES_SHA256[] =
    "411238a396a4ecc8afcf71ab85f34289d7ae6d42460296fb8abbc70d28bd6030";

/* Each round's curves go through the 18 ways to write one of the three fields of one channel, the
 * others written directly, next to the frame that writes all of them directly. A curve is in force
 * from its own frame into the next one, so a plain frame follows. */
static void test_gain_curves_written_in_every_way(void)
{
    static uint8_t frame[GAIN_FRAME_BYTES], plain[GAIN_FRAME_BYTES];
    static int16_t pcm[2 * ATRAC3P_FRAME_SAMPLES];
    static uint8_t digests[GAIN_ROUNDS * 20 * 32];
    AtracGainInfo gain[2][GAIN_BANDS];
    uint32_t random = 5736u;
    uint8_t digest[32];
    char sha[65];
    int used[19] = { 0 };
    int round, n, i, count = 0;

    for (round = 0; round < GAIN_ROUNDS; round++) {
        const uint32_t seed = xorshift32(&random);

        gain_curves(&random, round % 3, gain);
        gain_frame(~seed, NULL, NULL, plain);
        sr_vfpu_sha256(plain, sizeof(plain), &digests[32 * count++]);
        for (n = 0; n < 19; n++) {
            int way[2][3] = { { 0 } };
            Atrac3pHandle *h = NULL;
            int got = 0;
            int32_t off[2];

            if (n < 18)
                way[n / 9][n / 3 % 3] = 1 + n % 3;
            if (!gain_frame(seed, gain, (const int (*)[3])way, frame))
                continue;
            used[n]++;
            sr_vfpu_sha256(frame, sizeof(frame), &digests[32 * count++]);
            CHECK(atrac3p_create(2, GAIN_FRAME_BYTES, &h) == 0 && h != NULL, "create (gain)");
            if (!h)
                return;
            CHECK(atrac3p_decode(h, frame, GAIN_FRAME_BYTES, pcm, &got) == GAIN_FRAME_BYTES,
                  "gain frame decodes");
            off[0] = coded_sum(pcm) - GAIN_SUMS[round][0];
            CHECK(atrac3p_decode(h, plain, GAIN_FRAME_BYTES, pcm, &got) == GAIN_FRAME_BYTES,
                  "plain frame after a gain frame decodes");
            off[1] = coded_sum(pcm) - GAIN_SUMS[round][1];
            atrac3p_destroy(h);
            if (abs(off[0]) > 32 || abs(off[1]) > 32)
                fprintf(stderr, "gain round %d, way %d: sums off by %d and %d\n", round, n,
                        (int)off[0], (int)off[1]);
            CHECK(abs(off[0]) <= 32 && abs(off[1]) <= 32, "gain curves give the second decoder's sound");
        }
    }
    for (n = 0; n < 19; n++)
        CHECK(used[n] >= GAIN_ROUNDS / 3, "every way to write a gain curve is used");
    sr_vfpu_sha256(digests, 32 * (size_t)count, digest);
    for (i = 0; i < 32; i++)
        snprintf(sha + 2 * i, 3, "%02x", digest[i]);
    CHECK(strcmp(sha, GAIN_FRAMES_SHA256) == 0, "the gain frames are the ones the second decoder had");
}

#define TONE_COUNT 3
#define TONE_FRAMES 6

/* Mono frames that carry nothing but three tones, written field by field. A tone's wave has 2048
 * steps, its frequency is steps per sample of the lowest of 16 subbands, its level is 2^(n/4) and
 * its phase counts 64 steps. The wave moves on 128 samples a frame, so the phase does too. */
static void tone_frame(int index, const int frequency[TONE_COUNT], const int level[TONE_COUNT],
                       uint8_t frame[64])
{
    int i, pos = 0;

    memset(frame, 0, 64);
    put_bits_msb(frame, &pos, 0, 1);              /* start bit */
    put_bits_msb(frame, &pos, 0, 2);              /* a mono unit */
    put_bits_msb(frame, &pos, 0, 5);              /* one quantization unit, so one subband */
    put_bits_msb(frame, &pos, 0, 1);              /* not muted */
    put_bits_msb(frame, &pos, 0, 2 + 3);          /* word lengths, coded directly: no spectrum */
    put_bits_msb(frame, &pos, 0, 1);              /* window shape: sine */
    put_bits_msb(frame, &pos, 0, 1);              /* no gain curve */
    put_bits_msb(frame, &pos, 3, 2);              /* tones, of amplitude mode 1 */
    put_bits_msb(frame, &pos, 0, 1);              /* in one subband */
    put_bits_msb(frame, &pos, 0, 2);              /* no start and no stop point */
    put_bits_msb(frame, &pos, 0, 1);              /* tone count, coded directly */
    put_bits_msb(frame, &pos, TONE_COUNT, 4);
    put_bits_msb(frame, &pos, 0, 1);              /* ascending frequencies, all below 512 */
    for (i = 0; i < TONE_COUNT; i++)
        put_bits_msb(frame, &pos, (unsigned)frequency[i], 10);
    put_bits_msb(frame, &pos, 0, 1);              /* levels, coded directly */
    for (i = 0; i < TONE_COUNT; i++)
        put_bits_msb(frame, &pos, (unsigned)level[i], 6);
    for (i = 0; i < TONE_COUNT; i++)
        put_bits_msb(frame, &pos, (unsigned)(index * 2 * frequency[i]) & 31u, 5);
    put_bits_msb(frame, &pos, 0, 1);              /* no noise */
    put_bits_msb(frame, &pos, 3, 2);              /* end of the units */
}

/* The part of `count` samples from `first` on that is a wave of `frequency`, taken out of them;
 * returns its level. */
static double take_tone(double *samples, int first, int count, int frequency)
{
    const double step = 2.0 * 3.14159265358979323846 * frequency / (2048.0 * 16.0);
    double re = 0.0, im = 0.0;
    int i;

    for (i = first; i < first + count; i++) {
        re += samples[i] * cos(step * i);
        im += samples[i] * sin(step * i);
    }
    re *= 2.0 / count;
    im *= 2.0 / count;
    for (i = first; i < first + count; i++)
        samples[i] -= re * cos(step * i) + im * sin(step * i);
    return sqrt(re * re + im * im);
}

/* The tones come out at the coded frequencies and at levels 2^(difference / 4) apart, with nothing
 * else in the sound. 8192 samples hold a whole number of periods of every multiple of 4, so the
 * tones do not leak into one another. MUTANT: a changed phase step, window half or level table
 * leaves a remainder; a dropped or moved tone leaves the tone itself. */
static void test_coded_tones_are_the_coded_waves(void)
{
    static const int frequency[TONE_COUNT] = { 40, 156, 404 };
    static const int level[TONE_COUNT] = { 38, 42, 33 };
    static double samples[TONE_FRAMES * ATRAC3P_FRAME_SAMPLES];
    static int16_t pcm[ATRAC3P_FRAME_SAMPLES];
    const int first = 2 * ATRAC3P_FRAME_SAMPLES, count = 4 * ATRAC3P_FRAME_SAMPLES;
    Atrac3pHandle *h = NULL;
    double found[TONE_COUNT], rest = 0.0;
    uint8_t frame[64];
    int i, n;

    CHECK(atrac3p_create(1, (int)sizeof(frame), &h) == 0 && h != NULL, "create (tones)");
    if (!h)
        return;
    for (n = 0; n < TONE_FRAMES; n++) {
        int got = 0;

        tone_frame(n, frequency, level, frame);
        CHECK(atrac3p_decode(h, frame, (int)sizeof(frame), pcm, &got) == (int)sizeof(frame) &&
              got == ATRAC3P_FRAME_SAMPLES, "tone frame decodes");
        for (i = 0; i < ATRAC3P_FRAME_SAMPLES; i++)
            samples[n * ATRAC3P_FRAME_SAMPLES + i] = pcm[i];
    }
    atrac3p_destroy(h);
    for (i = 0; i < TONE_COUNT; i++)
        found[i] = take_tone(samples, first, count, frequency[i]);
    for (i = first; i < first + count; i++)
        if (fabs(samples[i]) > rest)
            rest = fabs(samples[i]);
    for (i = 0; i < TONE_COUNT; i++) {
        const double expected = pow(2.0, (level[i] - 3) / 4.0);
        if (fabs(found[i] / expected - 1.0) >= 0.01)
            fprintf(stderr, "tone %d: level %.1f, not %.1f\n", frequency[i], found[i], expected);
        CHECK(fabs(found[i] / expected - 1.0) < 0.01, "tone has the coded level");
    }
    CHECK(rest < 4.0, "nothing but the coded tones");
}

/* Plain AT3 output polarity: the PSP decoder's sign (#1096), with the same scale and
 * saturation as ATRAC3+. MUTANT: the unnegated conversion fails all three sign checks. */
static void test_at3_pcm_polarity(void)
{
    CHECK(atrac3_pcm_sample(0.5f) == -16384, "AT3 sample +0.5 is -16384 (PSP polarity)");
    CHECK(atrac3_pcm_sample(-0.25f) == 8192, "AT3 sample -0.25 is +8192 (PSP polarity)");
    CHECK(atrac3_pcm_sample(-1.0f) == 32767, "AT3 sample -1.0 saturates to +32767");
    CHECK(atrac3_pcm_sample(2.0f) == -32768, "AT3 sample +2.0 saturates to -32768");
    CHECK(atrac3_pcm_sample(0.0f) == 0, "AT3 silence stays 0");
}

/* Out-of-range core output saturates. lrintf() alone is unspecified outside
 * the range of long (32 bits on Windows) and for inf/NaN; on MinGW
 * atrac3_pcm_sample(-70000) used to give 0 instead of +32767. MUTANT: removing
 * the clamp before lrintf() fails the 70000 and infinity checks. */
static void test_pcm_saturation(void)
{
    CHECK(atrac3_pcm_sample(-70000.0f) == 32767, "AT3 sample -70000 saturates to +32767");
    CHECK(atrac3_pcm_sample(-1.0e6f) == 32767, "AT3 sample -1e6 saturates to +32767");
    CHECK(atrac3_pcm_sample(70000.0f) == -32768, "AT3 sample +70000 saturates to -32768");
    CHECK(atrac3_pcm_sample(-INFINITY) == 32767, "AT3 sample -inf saturates to +32767");
    CHECK(atrac3_pcm_sample(INFINITY) == -32768, "AT3 sample +inf saturates to -32768");
    CHECK(atrac3_pcm_sample(NAN) == 0, "AT3 sample NaN is 0");

    CHECK(atrac3p_pcm_sample(0.5f) == 16384, "AT3+ sample +0.5 is +16384");
    CHECK(atrac3p_pcm_sample(-1.0f) == -32768, "AT3+ sample -1.0 is -32768");
    CHECK(atrac3p_pcm_sample(1.0f) == 32767, "AT3+ sample +1.0 saturates to +32767");
    CHECK(atrac3p_pcm_sample(70000.0f) == 32767, "AT3+ sample +70000 saturates to +32767");
    CHECK(atrac3p_pcm_sample(1.0e6f) == 32767, "AT3+ sample +1e6 saturates to +32767");
    CHECK(atrac3p_pcm_sample(-70000.0f) == -32768, "AT3+ sample -70000 saturates to -32768");
    CHECK(atrac3p_pcm_sample(INFINITY) == 32767, "AT3+ sample +inf saturates to +32767");
    CHECK(atrac3p_pcm_sample(-INFINITY) == -32768, "AT3+ sample -inf saturates to -32768");
    CHECK(atrac3p_pcm_sample(NAN) == 0, "AT3+ sample NaN is 0");
}

typedef struct {
    char text[1024];
    int lines;
} LogCapture;

static void capture_log_line(const char *line, void *opaque)
{
    LogCapture *cap = opaque;
    size_t used = strlen(cap->text);
    cap->lines++;
    if (used < sizeof(cap->text) - 1)
        snprintf(cap->text + used, sizeof(cap->text) - used, "%s", line);
}

/* Decoder diagnostics through the production paths. Creating a plain AT3
 * decoder runs FFmpeg's atrac3_decode_init(), which logs four AV_LOG_DEBUG
 * lines for a WAV stream; they used to reach stderr on every create and
 * reset. A frame whose first channel unit is CH_UNIT_EXTENSION (start bit 0,
 * unit id 2: 0x40) makes the decoder report the missing feature; that report
 * used to be written with no line ending, so the next stderr line was glued
 * onto it. The line ending is added in two places (internal.h's format ends
 * in a newline, and av_vlog() appends one when a format has none), so the
 * missing-feature check alone cannot see either one dropped; the direct
 * av_log() calls below cover av_vlog()'s own newline. MUTANT: ignoring the
 * level fails the debug check; dropping the prefix, or a two-call report,
 * fails the missing-feature line check; dropping av_vlog()'s newline append
 * fails the unterminated-format check. */
static void test_decoder_log_lines(void)
{
    static const uint8_t at3_wav_mono[14] = {
        1, 0, 0x00, 0x08, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0
    };
    static const uint8_t extension_frame[] = { 0x40 };
    LogCapture cap;
    Atrac3Handle *at3 = NULL;
    Atrac3pHandle *h = NULL;
    int16_t pcm[ATRAC3P_FRAME_SAMPLES];
    int samples = -1;

    memset(&cap, 0, sizeof(cap));
    atrac3p_set_log_sink(capture_log_line, &cap);

    CHECK(atrac3_create(1, 96, at3_wav_mono, &at3) == 0, "AT3 WAV mono create");
    CHECK(atrac3_reset(at3) == 0, "AT3 WAV mono reset");
    CHECK(cap.lines == 0, "AT3 create/reset debug lines are not logged");
    atrac3_destroy(at3);

    memset(&cap, 0, sizeof(cap));
    CHECK(atrac3p_create(1, 16, &h) == 0, "AT3+ mono create");
    if (h) {
        CHECK(atrac3p_decode(h, extension_frame, (int)sizeof(extension_frame),
                             pcm, &samples) < 0,
              "channel-unit extension frame is refused");
        CHECK(samples == 0, "refused extension frame reports 0 samples");
    }
    CHECK(cap.lines == 1, "missing-feature report is one log call");
    CHECK(strcmp(cap.text,
                 "atrac3p: Missing feature: Channel unit extension is not implemented.\n") == 0,
          "missing-feature report is one prefixed, terminated line");
    atrac3p_destroy(h);

    memset(&cap, 0, sizeof(cap));
    av_log(NULL, AV_LOG_ERROR, "x %d", 1);
    CHECK(cap.lines == 1, "unterminated av_log format is one log call");
    CHECK(strcmp(cap.text, "atrac3p: x 1\n") == 0,
          "unterminated av_log format becomes one prefixed, terminated line");

    memset(&cap, 0, sizeof(cap));
    av_log(NULL, AV_LOG_ERROR, "y %d\n", 2);
    CHECK(cap.lines == 1 && strcmp(cap.text, "atrac3p: y 2\n") == 0,
          "terminated av_log format keeps exactly one line ending");

    atrac3p_set_log_sink(NULL, NULL);
}

/* The last coded subband is reconstructed (FFmpeg commit
 * 0828a3b6366042a2d65188c89a1f5bf0ae52ec75, a LOCAL DELTA in atrac3.c).
 * decode_spectrum() codes subbands 0..num_subbands inclusive, so subband
 * num_subbands spans spectral lines subband_tab[num_subbands] to
 * subband_tab[num_subbands + 1]. n4.4 sized the inverse transform from
 * subband_tab[num_subbands], which leaves that last subband out when it is the
 * first one in a new 256-line band. The frame below is one WAV-format (not
 * scrambled) mono sound unit whose only coded subband is 18, lines 256-287,
 * the start of band 1: n4.4 counted band 0 only, zeroed band 1 and returned
 * silence; with the fix the coded lines reach the PCM. The other two
 * subbands that start a band, 26 (line 512) and 30 (line 768), take the same
 * path. MUTANT: restoring subband_tab[num_subbands] makes the PCM all-zero. */
static void test_at3_last_coded_subband_decoded(void)
{
    static const uint8_t at3_wav_mono[14] = {
        1, 0, 0x00, 0x08, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0
    };
    static const int last_subbands[3] = { 18, 26, 30 };
    static const int subband_sizes[3] = { 32, 64, 128 };
    int t;

    for (t = 0; t < 3; t++) {
        uint8_t frame[192]; /* a 192-byte mono block (frame factor 1) */
        int16_t pcm[ATRAC3_FRAME_SAMPLES];
        Atrac3Handle *at3 = NULL;
        int pos = 0, i, samples = -1, nonzero = 0, ret;
        const int ns = last_subbands[t];

        memset(frame, 0, sizeof(frame));
        put_bits_msb(frame, &pos, 0x28, 6);    /* sound unit id */
        put_bits_msb(frame, &pos, 3, 2);       /* bands_coded: QMF bands 0..3 */
        for (i = 0; i < 4; i++)
            put_bits_msb(frame, &pos, 0, 3);   /* no gain points */
        put_bits_msb(frame, &pos, 0, 5);       /* no tonal components */
        put_bits_msb(frame, &pos, (unsigned)ns, 5); /* subbands 0..ns */
        put_bits_msb(frame, &pos, 1, 1);       /* constant-length coding */
        for (i = 0; i <= ns; i++)
            put_bits_msb(frame, &pos, i == ns ? 2u : 0u, 3); /* only ns coded */
        put_bits_msb(frame, &pos, 45, 6);      /* scale factor 2^10 */
        for (i = 0; i < subband_sizes[t]; i++)
            put_bits_msb(frame, &pos, 3, 3);   /* mantissa +3 */

        CHECK(atrac3_create(1, (int)sizeof(frame), at3_wav_mono, &at3) == 0,
              "AT3 last-subband create");
        if (!at3)
            return;
        ret = atrac3_decode(at3, frame, (int)sizeof(frame), pcm, &samples);
        CHECK(ret == (int)sizeof(frame), "AT3 last-subband frame consumed");
        CHECK(samples == ATRAC3_FRAME_SAMPLES, "AT3 last-subband nb_samples");
        for (i = 0; i < ATRAC3_FRAME_SAMPLES; i++)
            nonzero += pcm[i] != 0;
        if (nonzero == 0)
            fprintf(stderr, "  last coded subband %d decoded to all-zero PCM\n", ns);
        CHECK(nonzero > 0, "AT3 last coded subband starting a band reaches the PCM");
        atrac3_destroy(at3);
    }
}

static void test_create_validation(void)
{
    Atrac3pHandle *h = NULL;

    CHECK(atrac3p_create(0, 1536, &h) < 0, "reject 0 channels");
    CHECK(atrac3p_create(5, 1536, &h) < 0, "reject 5 channels");
    CHECK(atrac3p_create(9, 1536, &h) < 0, "reject 9 channels");
    CHECK(atrac3p_create(2, 0, &h) < 0, "reject block_align 0");
    CHECK(atrac3p_create(2, -1, &h) < 0, "reject negative block_align");
    CHECK(atrac3p_create(2, 1536, NULL) < 0, "reject NULL out");
    CHECK(atrac3p_create(1, 1536, &h) == 0 && h != NULL, "accept 1 channel");
    if (h) { atrac3p_destroy(h); h = NULL; }
    CHECK(atrac3p_create(3, 1536, &h) == 0 && h != NULL, "accept 3 channels");
    if (h) { atrac3p_destroy(h); h = NULL; }
    CHECK(atrac3p_create(4, 1536, &h) == 0 && h != NULL, "accept 4 channels");
    if (h) { atrac3p_destroy(h); h = NULL; }
    CHECK(atrac3p_create(6, 1536, &h) == 0 && h != NULL, "accept 6 channels");
    if (h) { atrac3p_destroy(h); h = NULL; }
    CHECK(atrac3p_create(7, 1536, &h) == 0 && h != NULL, "accept 7 channels");
    if (h) { atrac3p_destroy(h); h = NULL; }
    CHECK(atrac3p_create(8, 1536, &h) == 0 && h != NULL, "accept 8 channels");
    if (h) { atrac3p_destroy(h); h = NULL; }
}

static void test_decode_rejection(void)
{
    Atrac3pHandle *h = NULL;
    int16_t pcm[2 * ATRAC3P_FRAME_SAMPLES];
    uint8_t garbage[1536];
    int ret, samples = -1, i;

    CHECK(atrac3p_create(2, 1536, &h) == 0 && h != NULL, "create for rejection");
    if (!h)
        return;

    for (i = 0; i < (int)sizeof(garbage); i++)
        garbage[i] = (uint8_t)(i * 7 + 13);

    ret = atrac3p_decode(h, garbage, sizeof(garbage), pcm, &samples);
    CHECK(ret < 0, "garbage frame rejected");
    CHECK(samples == 0, "nb_samples stays 0 on failure");

    CHECK(atrac3p_decode(h, garbage, (int)sizeof(garbage) + 1, pcm, &samples) < 0,
          "oversized frame rejected");
    CHECK(atrac3p_decode(NULL, garbage, (int)sizeof(garbage), pcm, &samples) < 0,
          "NULL handle rejected");
    CHECK(atrac3p_decode(h, NULL, (int)sizeof(garbage), pcm, &samples) < 0,
          "NULL frame rejected");
    CHECK(atrac3p_decode(h, garbage, (int)sizeof(garbage), NULL, &samples) < 0,
          "NULL pcm rejected");
    CHECK(atrac3p_decode(h, garbage, (int)sizeof(garbage), pcm, NULL) < 0,
          "NULL samples rejected");
    CHECK(atrac3p_reset(NULL) < 0, "NULL reset rejected");
    CHECK(atrac3p_flush(NULL) < 0, "NULL flush rejected");

    /* controlled recovery after failures */
    ret = atrac3p_decode(h, TERMINATOR_FRAME, sizeof(TERMINATOR_FRAME),
                         pcm, &samples);
    CHECK(ret == (int)sizeof(TERMINATOR_FRAME), "decode succeeds after rejections");

    atrac3p_destroy(h);
    atrac3p_destroy(NULL); /* must be a no-op */
}

/* ------------------------------------------------------------------ */
/* Optional private fixture hook                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    int channels, block_align, frames;
    char want[65];
} FixtureMeta;

/* One meta.txt line. pcm_sha256 holds 64 hex digits, so the conversion reads
 * up to 64 characters into the 65-byte field. */
static void fixture_meta_line(const char *line, FixtureMeta *m)
{
    if (sscanf(line, "channels=%d", &m->channels) == 1) return;
    if (sscanf(line, "block_align=%d", &m->block_align) == 1) return;
    if (sscanf(line, "frames=%d", &m->frames) == 1) return;
    (void)sscanf(line, "pcm_sha256=%64s", m->want);
}

/* Bound the fixture parameters: the decoder supports at most 8 channels and
 * the stream hash must stay below the 1 Mi frame sanity cap. */
static int fixture_meta_valid(const FixtureMeta *m)
{
    return m->channels >= 1 && m->channels <= ATRAC3P_MAX_CHANNELS &&
           m->block_align >= 1 && m->frames >= 1 && m->frames <= (1 << 20) &&
           strlen(m->want) == 64;
}

/* The private fixture route parses meta.txt with the same helpers: a synthetic
 * meta.txt in the documented form must be accepted with its full digest. */
static void test_fixture_meta_parse(void)
{
    static const char *const lines[] = {
        "channels=2\n", "block_align=1536\n", "frames=3\n",
        "pcm_sha256=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\n",
    };
    FixtureMeta m;
    size_t i;

    memset(&m, 0, sizeof(m));
    for (i = 0; i < sizeof(lines) / sizeof(lines[0]); i++)
        fixture_meta_line(lines[i], &m);
    CHECK(m.channels == 2 && m.block_align == 1536 && m.frames == 3,
          "fixture meta.txt numeric fields parse");
    CHECK(strcmp(m.want, "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef") == 0,
          "fixture meta.txt keeps all 64 digest characters");
    CHECK(fixture_meta_valid(&m), "documented fixture meta.txt form is accepted");
    m.want[63] = '\0';
    CHECK(!fixture_meta_valid(&m), "a 63-character digest is refused");
}

static int run_fixture(const char *dir)
{
    char path[1024];
    char meta[1024];
    FixtureMeta m;
    char got[65];
    FILE *f;
    int channels, block_align, frames;
    Atrac3pHandle *h = NULL;
    int16_t *stream = NULL;
    uint8_t *buf = NULL;
    size_t frame_pcm, stream_bytes;
    int frame, ret, samples = 0;
    int rc = 1;

    snprintf(path, sizeof(path), "%s/meta.txt", dir);
    f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "FAIL: fixture meta.txt not readable: %s\n", path);
        goto out;
    }
    memset(&m, 0, sizeof(m));
    while (fgets(meta, sizeof(meta), f))
        fixture_meta_line(meta, &m);
    fclose(f);

    if (!fixture_meta_valid(&m)) {
        fprintf(stderr, "FAIL: fixture meta.txt malformed (channels=%d block_align=%d frames=%d want='%s')\n",
                m.channels, m.block_align, m.frames, m.want);
        goto out;
    }
    channels = m.channels;
    block_align = m.block_align;
    frames = m.frames;

    if (atrac3p_create(channels, block_align, &h) != 0 || !h) {
        fprintf(stderr, "FAIL: fixture create failed (channels=%d block_align=%d)\n",
                channels, block_align);
        goto out;
    }

    frame_pcm = (size_t)channels * ATRAC3P_FRAME_SAMPLES;
    stream_bytes = frame_pcm * (size_t)frames * sizeof(int16_t);
    stream = (int16_t *)malloc(stream_bytes);
    buf = (uint8_t *)malloc((size_t)block_align);
    if (!stream || !buf) {
        fprintf(stderr, "FAIL: fixture allocation (stream %zu bytes, block %d bytes)\n",
                stream_bytes, block_align);
        goto out;
    }

    snprintf(path, sizeof(path), "%s/stream.bin", dir);
    f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "FAIL: fixture stream.bin not readable: %s\n", path);
        goto out;
    }

    for (frame = 0; frame < frames; frame++) {
        if (fread(buf, 1, (size_t)block_align, f) != (size_t)block_align) {
            fprintf(stderr, "FAIL: fixture stream truncated at frame %d\n", frame);
            fclose(f);
            goto out;
        }
        ret = atrac3p_decode(h, buf, block_align, stream + frame * frame_pcm, &samples);
        if (ret != block_align || samples != ATRAC3P_FRAME_SAMPLES) {
            fprintf(stderr, "FAIL: fixture frame %d decode ret=%d samples=%d\n",
                    frame, ret, samples);
            fclose(f);
            goto out;
        }
    }
    fclose(f);

    pcm_sha256_hex(stream, stream_bytes / sizeof(int16_t), got);
    rc = 0;
    if (strcmp(got, m.want) != 0) {
        fprintf(stderr, "FAIL: fixture PCM sha256 mismatch\n  want: %s\n  got:  %s\n",
                m.want, got);
        rc = 1;
    }

out:
    if (h) atrac3p_destroy(h);
    free(stream);
    free(buf);
    return rc;
}

int main(int argc, char **argv)
{
    const char *fixture = getenv("ATRAC3P_FIXTURE");
    (void)argc;
    (void)argv;

    test_at3_pcm_polarity();
    test_pcm_saturation();
    test_decoder_log_lines();
    test_at3_last_coded_subband_decoded();
    test_create_validation();
    test_decode_rejection();
    test_terminator_decode();
    test_imdct_path_decode();
    test_transform_output_pinned();
    test_coded_frames_match_a_second_decoder();
    test_gain_curves_written_in_every_way();
    test_coded_tones_are_the_coded_waves();
    test_fixture_meta_parse();
    test_short_frame_does_not_repeat_pcm();

    if (fixture && fixture[0]) {
        if (run_fixture(fixture) != 0) {
            fprintf(stderr, "ATRAC3P-FIXTURE: FAIL\n");
            g_failures++;
        } else {
            g_checks++;
            printf("ATRAC3P-FIXTURE: PASS\n");
        }
    } else {
        printf("ATRAC3P-FIXTURE: SKIP (set ATRAC3P_FIXTURE=<dir> with stream.bin + meta.txt)\n");
    }

    if (g_failures) {
        fprintf(stderr, "ATRAC3P-SELFTEST: %d of %d checks FAILED\n",
                g_failures, g_checks);
        return 1;
    }
    printf("ATRAC3P-SELFTEST: all %d public checks passed\n", g_checks);
    return 0;
}
