// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors

#include "sr_h264.h"
#include "psmf_producer.h"
#include "perf.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SR_H264_MAX_INSTANCES 8
#define SR_H264_MAX_AU_METADATA (1u << 20)

typedef struct {
    uint64_t ps_offset;
    int64_t pts, dts;
    uint32_t size;
    int has_pts;
    int pictureless;   /* the decoder can give no picture for it, so it was not given the unit */
} SrH264AuMetadata;

#define SR_H264_PARAM_SET_MAX 1024u   /* the largest SPS or PPS kept for sr_h264_reopen */
#define SR_H264_SPS_IDS 32u           /* seq_parameter_set_id is 0..31 */
#define SR_H264_PPS_IDS 256u          /* pic_parameter_set_id is 0..255 */

typedef struct {
    uint8_t *bytes;   /* the NAL unit from its start code, as the stream gave it; NULL when none */
    uint32_t len;
} SrH264ParamSet;

typedef struct {
    int used;
    const SrH264Backend *backend;
    int backend_id;
    SrPsmfProducer *ps_demux;
    SrH264AuMetadata *au_metadata;
    uint32_t au_metadata_head, au_metadata_count, au_metadata_capacity;
    int ps_failed, ps_eos, ps_failure_reported;
    /* The last SPS and PPS the stream gave for each id, for sr_h264_reopen; whether the decoder
     * was asked to drain since it was created or reset; and whether the next unit takes the
     * parameter sets after a reopen. */
    SrH264ParamSet sps[SR_H264_SPS_IDS], pps[SR_H264_PPS_IDS];
    int drain_requested, resend_param_sets;
    SrH264AuMetadata taken;   /* the unit sr_h264_au_take gave last */
} SrH264Instance;

static SrH264Instance s_instances[SR_H264_MAX_INSTANCES];
static int s_selection = -1;
static int s_unavailable_reported;

#if defined(_WIN32)
extern const SrH264Backend sr_h264_mf_backend;
#endif
#if defined(SR_H264_FFMPEG)
extern const SrH264Backend sr_h264_ffmpeg_backend;
#endif

/* The real decoder this build defaults to: Media Foundation on Windows, FFmpeg where the build
 * enabled it (H264_FFMPEG=1), otherwise none and every movie fails closed. */
static const SrH264Backend *platform_backend(void) {
#if defined(_WIN32)
    return &sr_h264_mf_backend;
#elif defined(SR_H264_FFMPEG)
    return &sr_h264_ffmpeg_backend;
#else
    return NULL;
#endif
}

static int null_create(void) { return -1; }
static void null_destroy(int id) { (void)id; }
static int null_reset(int id) { (void)id; return -1; }
static int null_submit_au(int id, const SrH264AccessUnit *au) {
    (void)id; (void)au;
    return -1;
}
static int null_frame(int id, int eos, const SrH264FrameTarget *target,
                      SrH264FrameInfo *info) {
    (void)id; (void)eos; (void)target; (void)info;
    return -1;
}

static const SrH264Backend s_null_backend = {
    "null",
    null_create,
    null_destroy,
    null_reset,
    null_submit_au,
    null_frame
};

static const SrH264Backend *named_backend(const char *name) {
    if (!name) return NULL;
    if (strcmp(name, "null") == 0) return &s_null_backend;
#if defined(_WIN32)
    if (strcmp(name, "mf") == 0 || strcmp(name, "media-foundation") == 0 ||
        strcmp(name, "media_foundation") == 0)
        return &sr_h264_mf_backend;
#endif
#if defined(SR_H264_FFMPEG)
    if (strcmp(name, "ffmpeg") == 0 || strcmp(name, "libavcodec") == 0)
        return &sr_h264_ffmpeg_backend;
#endif
    return NULL;
}

static const SrH264Backend *s_selected_named;   /* backend chosen by name, if any */

static const SrH264Backend *selected_backend(void) {
    if (s_selection >= 0) {
        if (s_selection == 0) return &s_null_backend;
        if (s_selected_named) return s_selected_named;
        return platform_backend() ? platform_backend() : &s_null_backend;
    }
    s_selection = (platform_backend() && !getenv("SR_NOH264")) ? 1 : 0;
    return selected_backend();
}

int sr_h264_select_backend(const char *name) {
    if (!name || !*name || strcmp(name, "auto") == 0) {
        s_selection = -1;
        s_selected_named = NULL;
        return 1;
    }
    const SrH264Backend *backend = named_backend(name);
    if (!backend) return 0;
    s_selection = backend == &s_null_backend ? 0 : 1;
    s_selected_named = backend == &s_null_backend ? NULL : backend;
    return 1;
}

/* Test seam (#279): select a backend object the build does not carry, so a fixture can give the
 * player a decoder with a chosen output order and per-picture times.  NULL restores automatic
 * selection.  Production code never calls it. */
int sr_h264_select_backend_object(const SrH264Backend *backend) {
    if (!backend) return sr_h264_select_backend("auto");
    s_selection = 1;
    s_selected_named = backend;
    return 1;
}

const char *sr_h264_selected_backend(void) {
    const SrH264Backend *backend = selected_backend();
    return backend ? backend->name : "unavailable";
}

int sr_h264_backend_available(void) {
    const SrH264Backend *backend = selected_backend();
    return backend && backend != &s_null_backend;
}

const char *sr_h264_backend_unavailable_reason(void) {
    return SR_H264_UNAVAILABLE_BOUNDARY;
}

static void report_unavailable(void) {
    if (s_unavailable_reported) return;
    s_unavailable_reported = 1;
    fprintf(stderr, "%s\n", SR_H264_UNAVAILABLE_BOUNDARY);
}

static SrH264Instance *instance_for(int id) {
    if (id < 0 || id >= SR_H264_MAX_INSTANCES || !s_instances[id].used) return NULL;
    return &s_instances[id];
}

static void report_ps_failure(SrH264Instance *instance) {
    if (!instance || instance->ps_failure_reported) return;
    instance->ps_failure_reported = 1;
    SrPsmfProducerStats stats;
    sr_psmf_producer_stats(instance->ps_demux, &stats);
    fprintf(stderr, "h264: program-stream demux rejected input at byte %llu: %s\n",
            (unsigned long long)stats.fail_offset,
            sr_psmf_producer_fail_reason(instance->ps_demux) ?
                sr_psmf_producer_fail_reason(instance->ps_demux) : "unknown parser failure");
}

static int au_metadata_reserve_one(SrH264Instance *instance) {
    if (instance->au_metadata_count >= SR_H264_MAX_AU_METADATA) return 0;
    if (instance->au_metadata_head &&
        instance->au_metadata_head + instance->au_metadata_count >=
            instance->au_metadata_capacity) {
        memmove(instance->au_metadata,
                instance->au_metadata + instance->au_metadata_head,
                (size_t)instance->au_metadata_count * sizeof(*instance->au_metadata));
        instance->au_metadata_head = 0;
    }
    if (instance->au_metadata_head + instance->au_metadata_count <
        instance->au_metadata_capacity) return 1;
    uint32_t capacity = instance->au_metadata_capacity ?
                        instance->au_metadata_capacity : 64u;
    if (capacity > SR_H264_MAX_AU_METADATA / 2u) capacity = SR_H264_MAX_AU_METADATA;
    else capacity *= 2u;
    if (capacity <= instance->au_metadata_capacity) return 0;
    SrH264AuMetadata *grown = (SrH264AuMetadata *)realloc(
        instance->au_metadata, (size_t)capacity * sizeof(*instance->au_metadata));
    if (!grown) return 0;
    instance->au_metadata = grown;
    instance->au_metadata_capacity = capacity;
    return 1;
}

/* The offset of the next start code prefix (00 00 01) at or after `at`, or `len`. */
static uint32_t next_start_code(const uint8_t *d, uint32_t len, uint32_t at) {
    for (; at + 3u <= len; at++)
        if (d[at] == 0 && d[at + 1] == 0 && d[at + 2] == 1) return at;
    return len;
}

/* Where the NAL unit whose start code prefix is at `sc` begins and ends in `d`, each start code
 * taken whole (with the zero byte that makes it four bytes long): [*from, *to), and the next
 * start code prefix at *next. */
static void nal_span(const uint8_t *d, uint32_t len, uint32_t sc, uint32_t *from, uint32_t *to,
                     uint32_t *next) {
    *from = sc && d[sc - 1u] == 0 ? sc - 1u : sc;
    *next = next_start_code(d, len, sc + 3u);
    *to = *next < len && d[*next - 1u] == 0 ? *next - 1u : *next;
}

/* The Exp-Golomb value (ue(v)) that comes after `skip` bytes and `before` other such values in a NAL
 * unit's payload (the byte after the NAL header on), read past emulation prevention bytes (00 00 03).
 * -1 when the bytes end first or the value does not fit. */
static int nal_ue(const uint8_t *nal, uint32_t len, uint32_t skip, int before) {
    uint8_t rbsp[16];
    uint32_t n = 0, zeros = 0;
    for (uint32_t i = 1; i < len && n < sizeof(rbsp); i++) {
        if (zeros >= 2u && nal[i] == 3u) { zeros = 0; continue; }
        zeros = nal[i] == 0 ? zeros + 1u : 0u;
        rbsp[n++] = nal[i];
    }
    uint32_t bit = skip * 8u, value = 0;
    for (; before >= 0; before--) {
        uint32_t lead = 0;
        while (bit < n * 8u && !(rbsp[bit / 8u] & (0x80u >> (bit % 8u)))) { lead++; bit++; }
        if (bit >= n * 8u || lead > 16u || bit + 1u + lead > n * 8u) return -1;
        bit++;
        value = 0;
        for (uint32_t i = 0; i < lead; i++, bit++)
            value = (value << 1) | ((rbsp[bit / 8u] >> (7u - bit % 8u)) & 1u);
        value += (1u << lead) - 1u;
    }
    return (int)value;
}

/* ---- the order of a stream's pictures (SrH264Order) ---- */

#define SPS_RBSP_MAX 256u
typedef struct { const uint8_t *d; uint32_t bits, at; int over; } NalBits;

static uint32_t bits_u(NalBits *b, uint32_t n) {
    uint32_t v = 0;
    for (; n; n--, b->at++) {
        if (b->at >= b->bits) { b->over = 1; return 0; }
        v = v << 1 | ((uint32_t)(b->d[b->at / 8u] >> (7u - b->at % 8u)) & 1u);
    }
    return v;
}

static uint32_t bits_ue(NalBits *b) {
    uint32_t zeros = 0;
    while (!b->over && !bits_u(b, 1u)) zeros++;
    if (b->over || zeros > 31u) { b->over = 1; return 0; }
    return (uint32_t)((UINT64_C(1) << zeros) - 1u) + bits_u(b, zeros);
}

/* The payload after the NAL header without its emulation prevention bytes, at most `cap` bytes of it. */
static uint32_t nal_rbsp(const uint8_t *nal, uint32_t len, uint8_t *rbsp, uint32_t cap) {
    uint32_t n = 0, zeros = 0;
    for (uint32_t i = 1; i < len && n < cap; i++) {
        if (zeros >= 2u && nal[i] == 3u) { zeros = 0; continue; }
        zeros = nal[i] == 0 ? zeros + 1u : 0u;
        rbsp[n++] = nal[i];
    }
    return n;
}

typedef struct {
    uint32_t id, order_type, frame_num_bits, lsb_bits, refs;
    int no_b, frames_only, named;
    uint32_t vui_flag, restriction_flag;   /* bit offsets; restriction_flag 0 without a VUI */
} SpsFacts;

static void hrd_skip(NalBits *b) {
    const uint32_t count = bits_ue(b) + 1u;
    (void)bits_u(b, 8u);
    for (uint32_t i = 0; i < count && !b->over; i++) { (void)bits_ue(b); (void)bits_ue(b); (void)bits_u(b, 1u); }
    (void)bits_u(b, 20u);
}

/* An SPS of the baseline or main profile (7.3.2.1.1, E.1.1), the PSP's two. 0 for any other, or when its bytes end first. */
static int sps_read(const uint8_t *rbsp, uint32_t n, SpsFacts *f) {
    NalBits b = {rbsp, n * 8u, 0, 0};
    memset(f, 0, sizeof(*f));
    const uint32_t profile = bits_u(&b, 8u), flags = bits_u(&b, 8u);
    (void)bits_u(&b, 8u);
    if (profile != 66u && profile != 77u) return 0;
    f->no_b = profile == 66u || (flags & 0x80u) != 0;   /* constraint_set0_flag: it keeps to the baseline profile */
    f->id = bits_ue(&b);
    f->frame_num_bits = bits_ue(&b) + 4u;
    f->order_type = bits_ue(&b);
    if (f->order_type == 0u) f->lsb_bits = bits_ue(&b) + 4u;
    if (f->order_type == 1u) {
        (void)bits_u(&b, 1u); (void)bits_ue(&b); (void)bits_ue(&b);
        for (uint32_t i = bits_ue(&b); i && !b.over; i--) (void)bits_ue(&b);
    }
    f->refs = bits_ue(&b);
    (void)bits_u(&b, 1u); (void)bits_ue(&b); (void)bits_ue(&b);
    f->frames_only = (int)bits_u(&b, 1u);
    if (!f->frames_only) (void)bits_u(&b, 1u);
    (void)bits_u(&b, 1u);
    if (bits_u(&b, 1u)) for (int i = 0; i < 4; i++) (void)bits_ue(&b);
    f->vui_flag = b.at;
    if (bits_u(&b, 1u)) {
        if (bits_u(&b, 1u) && bits_u(&b, 8u) == 255u) (void)bits_u(&b, 32u);   /* the sample's shape */
        if (bits_u(&b, 1u)) (void)bits_u(&b, 1u);
        if (bits_u(&b, 1u)) { (void)bits_u(&b, 4u); if (bits_u(&b, 1u)) (void)bits_u(&b, 24u); }
        if (bits_u(&b, 1u)) { (void)bits_ue(&b); (void)bits_ue(&b); }
        if (bits_u(&b, 1u)) { (void)bits_u(&b, 32u); (void)bits_u(&b, 32u); (void)bits_u(&b, 1u); }
        const uint32_t nal = bits_u(&b, 1u);
        if (nal) hrd_skip(&b);
        const uint32_t vcl = bits_u(&b, 1u);
        if (vcl) hrd_skip(&b);
        if (nal || vcl) (void)bits_u(&b, 1u);
        (void)bits_u(&b, 1u);
        f->restriction_flag = b.at;
        f->named = (int)bits_u(&b, 1u);
    }
    return !b.over && f->id < SR_H264_SPS_IDS && f->order_type <= 2u && f->refs <= 16u &&
           f->frame_num_bits <= 16u && f->lsb_bits <= 16u;
}

static void order_note_sps(SrH264Order *o, const uint8_t *nal, uint32_t len) {
    uint8_t rbsp[SPS_RBSP_MAX];
    SpsFacts f;
    if (!sps_read(rbsp, nal_rbsp(nal, len, rbsp, sizeof(rbsp)), &f)) { o->unsure = 1; return; }
    if (!f.frames_only && f.order_type != 2u) o->unsure = 1;
    if (o->sps_seen && (o->sps_id != f.id || o->order_type != f.order_type || o->frame_num_bits != f.frame_num_bits ||
                        o->lsb_bits != f.lsb_bits || o->named != f.named || o->no_b != f.no_b)) o->unsure = 1;
    o->sps_seen = 1;
    o->sps_id = f.id;
    o->order_type = f.order_type;
    o->frame_num_bits = f.frame_num_bits;
    o->lsb_bits = f.lsb_bits;
    o->named = f.named;
    o->no_b = f.no_b;
}

static void order_note_slice(SrH264Order *o, const uint8_t *nal, uint32_t len) {
    uint8_t rbsp[32];
    NalBits b = {rbsp, nal_rbsp(nal, len, rbsp, sizeof(rbsp)) * 8u, 0, 0};
    const int idr = (nal[0] & 0x1fu) == 5u;
    const int first = bits_ue(&b) == 0u;
    const uint32_t type = bits_ue(&b) % 5u;
    if (b.over) return;                    /* cut off within its first bytes */
    if (idr && first) {
        if (o->pictures >= 3u) o->whole_group = 1;
        o->pictures = 0;
        o->highest = INT32_MIN;
        o->ref_msb = o->ref_lsb = 0;
    }
    if (first) o->pictures++;
    if (type == 1u) o->reorders = 1;
    if (!o->sps_seen || o->unsure || o->order_type != 0u) return;
    (void)bits_ue(&b);                     /* pic_parameter_set_id */
    (void)bits_u(&b, o->frame_num_bits);
    if (idr) (void)bits_ue(&b);
    const int32_t lsb = (int32_t)bits_u(&b, o->lsb_bits), range = (int32_t)1 << o->lsb_bits;
    if (b.over) return;
    int32_t msb = o->ref_msb;              /* 8.2.1.1 */
    if (msb > INT32_MAX / 2 || msb < INT32_MIN / 2) { o->unsure = 1; return; }   /* no real movie gets there */
    if (lsb < o->ref_lsb && o->ref_lsb - lsb >= range / 2) msb += range;
    else if (lsb > o->ref_lsb && lsb - o->ref_lsb > range / 2) msb -= range;
    if (msb + lsb < o->highest) o->reorders = 1;
    else o->highest = msb + lsb;
    if (nal[0] & 0x60u) { o->ref_msb = msb; o->ref_lsb = lsb; }
}

void sr_h264_order_note(SrH264Order *order, const uint8_t *unit, uint32_t size) {
    for (uint32_t sc = next_start_code(unit, size, 0); sc + 3u < size;) {
        uint32_t from, to, next;
        nal_span(unit, size, sc, &from, &to, &next);
        const unsigned type = unit[sc + 3u] & 0x1fu;
        if (type == 7u) order_note_sps(order, unit + sc + 3u, to - (sc + 3u));
        else if (type == 1u || type == 5u) order_note_slice(order, unit + sc + 3u, to - (sc + 3u));
        else if (type == 2u) order->unsure = 1;
        sc = next;
    }
}

int sr_h264_order_can_name(const SrH264Order *order) {
    if (!order->sps_seen || order->unsure || order->named || order->order_type == 1u) return 0;
    return order->order_type == 2u || (!order->reorders && (order->no_b || order->whole_group));
}

int sr_h264_unit_kinds(const uint8_t *unit, uint32_t size) {
    int kinds = 0;
    for (uint32_t sc = next_start_code(unit, size, 0); sc + 3u < size; sc = next_start_code(unit, size, sc + 3u)) {
        const unsigned type = unit[sc + 3u] & 0x1fu;
        kinds |= type == 7u ? SR_H264_UNIT_SPS : type == 5u ? SR_H264_UNIT_IDR : 0;
    }
    return kinds;
}

typedef struct { uint8_t d[SPS_RBSP_MAX + 32u]; uint32_t at; } SpsOut;
static void out_u(SpsOut *o, uint32_t v, uint32_t n) {
    for (; n; n--, o->at++) o->d[o->at / 8u] |= (uint8_t)(((v >> (n - 1u)) & 1u) << (7u - o->at % 8u));
}
static void out_ue(SpsOut *o, uint32_t v) {
    uint32_t bits = 0;
    while (((v + 1u) >> bits) > 1u) bits++;
    out_u(o, 0u, bits);
    out_u(o, v + 1u, bits + 1u);
}

/* One SPS NAL with a bitstream restriction behind what it has, into `out`; its size, or 0 when it can't be changed. */
static uint32_t sps_name_no_reorder(const uint8_t *nal, uint32_t len, uint8_t *out) {
    uint8_t rbsp[SPS_RBSP_MAX];
    SpsFacts f;
    SpsOut s;
    const uint32_t n = nal_rbsp(nal, len, rbsp, sizeof(rbsp));
    if (!sps_read(rbsp, n, &f) || f.named) return 0;
    memset(&s, 0, sizeof(s));
    NalBits b = {rbsp, n * 8u, 0, 0};
    for (uint32_t keep = f.restriction_flag ? f.restriction_flag : f.vui_flag; b.at < keep;) out_u(&s, bits_u(&b, 1u), 1u);
    if (!f.restriction_flag) out_u(&s, 0x100u, 9u);   /* a VUI, and nothing in it before the restriction */
    out_u(&s, 3u, 2u);                                /* the restriction; vectors may cross the picture's edge */
    out_ue(&s, 0u); out_ue(&s, 0u);                   /* no limit on the bytes of a picture or a macroblock */
    out_ue(&s, 15u); out_ue(&s, 15u);                 /* nor on the vectors, beyond the level's */
    out_ue(&s, 0u);                                   /* max_num_reorder_frames */
    out_ue(&s, f.refs ? f.refs : 1u);                 /* max_dec_frame_buffering */
    out_u(&s, 1u, 1u);                                /* the stop bit */
    uint32_t put = 0, zeros = 0;
    out[put++] = nal[0];
    for (uint32_t i = 0; i < (s.at + 7u) / 8u; i++) {
        if (zeros >= 2u && s.d[i] <= 3u) { out[put++] = 3u; zeros = 0; }
        zeros = s.d[i] == 0 ? zeros + 1u : 0u;
        out[put++] = s.d[i];
    }
    return put;
}

uint8_t *sr_h264_name_no_reorder(const uint8_t *unit, uint32_t size, uint32_t *size_out) {
    uint32_t sets = 0, put = 0;
    for (uint32_t sc = next_start_code(unit, size, 0); sc + 3u < size; sc = next_start_code(unit, size, sc + 3u))
        sets += (unit[sc + 3u] & 0x1fu) == 7u;
    const uint32_t most = 2u * (SPS_RBSP_MAX + 32u);
    if (!sets || sets > (UINT32_MAX - size) / most) return NULL;
    uint8_t *out = (uint8_t *)malloc((size_t)size + (size_t)sets * most);
    if (!out) return NULL;
    uint32_t done = 0;
    for (uint32_t sc = next_start_code(unit, size, 0); sc + 3u < size;) {
        uint32_t from, to, next;
        nal_span(unit, size, sc, &from, &to, &next);
        if ((unit[sc + 3u] & 0x1fu) == 7u) {
            memcpy(out + put, unit + done, sc + 3u - done);
            put += sc + 3u - done;
            const uint32_t n = sps_name_no_reorder(unit + sc + 3u, to - (sc + 3u), out + put);
            if (!n) { free(out); return NULL; }
            put += n;
            done = to;
        }
        sc = next;
    }
    memcpy(out + put, unit + done, size - done);
    *size_out = put + (size - done);
    return out;
}

/* Whether an access unit's picture needs no other: every slice of it is an IDR or an I slice. */
static int unit_stands_alone(const uint8_t *d, uint32_t len) {
    int slices = 0;
    for (uint32_t sc = next_start_code(d, len, 0); sc + 3u < len; sc = next_start_code(d, len, sc + 3u)) {
        const unsigned type = d[sc + 3u] & 0x1fu;
        if (type < 1u || type > 5u) continue;
        slices++;
        /* slice_type follows first_mb_in_slice; I is 2 and 7 */
        if (type != 5u && (type != 1u || nal_ue(d + sc + 3u, len - (sc + 3u), 0u, 1) % 5 != 2)) return 0;
    }
    return slices != 0;
}

/* Keep the access unit's SPS and PPS (NAL types 7 and 8) for sr_h264_reopen, the last of each
 * id, as the stream gave them. An access unit carries its parameter sets ahead of its first
 * slice, so the scan stops at the first slice. A set larger than SR_H264_PARAM_SET_MAX, or one
 * whose id cannot be read, is not kept. */
static void keep_param_sets(SrH264Instance *instance, const uint8_t *d, uint32_t len) {
    uint32_t sc = next_start_code(d, len, 0);
    while (sc + 3u < len) {
        const unsigned type = d[sc + 3u] & 0x1fu;
        if (type >= 1u && type <= 5u) return;
        uint32_t from, to, next;
        nal_span(d, len, sc, &from, &to, &next);
        SrH264ParamSet *set = NULL;
        if (type == 7u) {   /* seq_parameter_set_id follows profile, flags and level */
            const int id = nal_ue(d + sc + 3u, to - (sc + 3u), 3u, 0);
            if (id >= 0 && (uint32_t)id < SR_H264_SPS_IDS) set = &instance->sps[id];
        } else if (type == 8u) {
            const int id = nal_ue(d + sc + 3u, to - (sc + 3u), 0u, 0);
            if (id >= 0 && (uint32_t)id < SR_H264_PPS_IDS) set = &instance->pps[id];
        }
        if (set && to - from <= SR_H264_PARAM_SET_MAX) {
            uint8_t *bytes = set->len == to - from ? set->bytes
                                                   : (uint8_t *)realloc(set->bytes, to - from);
            if (bytes) {
                memcpy(bytes, d + from, to - from);
                set->bytes = bytes;
                set->len = to - from;
            }
        }
        sc = next;
    }
}

static void free_param_sets(SrH264Instance *instance) {
    for (uint32_t i = 0; i < SR_H264_SPS_IDS; i++) free(instance->sps[i].bytes);
    for (uint32_t i = 0; i < SR_H264_PPS_IDS; i++) free(instance->pps[i].bytes);
}

/* Whether the stream has given at least one SPS and one PPS to send again. */
static int has_param_sets(const SrH264Instance *instance) {
    int sps = 0, pps = 0;
    for (uint32_t i = 0; i < SR_H264_SPS_IDS; i++) sps |= instance->sps[i].len != 0;
    for (uint32_t i = 0; i < SR_H264_PPS_IDS; i++) pps |= instance->pps[i].len != 0;
    return sps && pps;
}

/* A copy of the access unit with every kept SPS and then every kept PPS, each in id order, after
 * its access unit delimiter (ahead of everything when it begins with none), or NULL when it
 * cannot be allocated. */
static uint8_t *with_param_sets(const SrH264Instance *instance, const uint8_t *d, uint32_t len,
                                uint32_t *len_out) {
    uint32_t at = 0;
    const uint32_t sc = next_start_code(d, len, 0);
    if (sc + 3u < len && (d[sc + 3u] & 0x1fu) == 9u) {
        uint32_t from, next;
        nal_span(d, len, sc, &from, &at, &next);
    }
    uint64_t sets = 0;
    for (uint32_t i = 0; i < SR_H264_SPS_IDS; i++) sets += instance->sps[i].len;
    for (uint32_t i = 0; i < SR_H264_PPS_IDS; i++) sets += instance->pps[i].len;
    if (sets > UINT32_MAX - (uint64_t)len) return NULL;
    uint8_t *out = (uint8_t *)malloc((size_t)len + (size_t)sets);
    if (!out) return NULL;
    uint32_t put = at;
    memcpy(out, d, at);
    for (uint32_t i = 0; i < SR_H264_SPS_IDS; i++) {
        if (instance->sps[i].len) memcpy(out + put, instance->sps[i].bytes, instance->sps[i].len);
        put += instance->sps[i].len;
    }
    for (uint32_t i = 0; i < SR_H264_PPS_IDS; i++) {
        if (instance->pps[i].len) memcpy(out + put, instance->pps[i].bytes, instance->pps[i].len);
        put += instance->pps[i].len;
    }
    memcpy(out + put, d + at, len - at);
    *len_out = (uint32_t)(len + sets);
    return out;
}

static int pump_program_stream(SrH264Instance *instance) {
    if (!instance || !instance->ps_demux || instance->ps_failed) return -1;
    for (;;) {
        uint64_t cursor_before = sr_psmf_producer_stream_cursor(instance->ps_demux);
        int produced = sr_psmf_producer_pump(instance->ps_demux, 4096u);
        if (sr_psmf_producer_failed(instance->ps_demux)) {
            instance->ps_failed = 1;
            report_ps_failure(instance);
            return -1;
        }
        SrPsmfAu au;
        while (sr_psmf_producer_pop(instance->ps_demux, SR_PSMF_AU_VIDEO, &au)) {
            if (!au_metadata_reserve_one(instance) || !instance->backend ||
                !instance->backend->submit_au) {
                sr_psmf_au_release(&au);
                instance->ps_failed = 1;
                return -1;
            }
            const uint32_t at = instance->au_metadata_head + instance->au_metadata_count;
            instance->au_metadata[at].ps_offset = au.ps_offset;
            instance->au_metadata[at].pts = au.pts;
            instance->au_metadata[at].dts = au.has_dts ? au.dts : -1;
            instance->au_metadata[at].size = au.size;
            instance->au_metadata[at].has_pts = au.has_pts != 0;
            /* A decoder that started over has none of the pictures a unit refers to, so it gives no
             * picture for one: such units are handed out without being decoded. */
            instance->au_metadata[at].pictureless =
                instance->resend_param_sets && !unit_stands_alone(au.data, au.size);
            instance->au_metadata_count++;
            if (instance->au_metadata[at].pictureless) {
                keep_param_sets(instance, au.data, au.size);
                sr_psmf_au_release(&au);
                continue;
            }
            SrH264AccessUnit backend_au;
            backend_au.data = au.data;
            backend_au.size = au.size;
            backend_au.pts = au.pts;
            backend_au.has_pts = au.has_pts != 0;
            backend_au.closed_by_end = instance->ps_eos;
            /* The first unit decoded after sr_h264_reopen takes the stream's SPS and PPS of every id. */
            uint8_t *with_sets = NULL;
            if (instance->resend_param_sets) {
                uint32_t size = 0;
                with_sets = with_param_sets(instance, au.data, au.size, &size);
                if (!with_sets) {
                    sr_psmf_au_release(&au);
                    instance->ps_failed = 1;
                    return -1;
                }
                backend_au.data = with_sets;
                backend_au.size = size;
            }
            const int submitted = instance->backend->submit_au(instance->backend_id, &backend_au);
            free(with_sets);
            if (submitted < 0) {
                sr_psmf_au_release(&au);
                instance->ps_failed = 1;
                return -1;
            }
            instance->resend_param_sets = 0;
            keep_param_sets(instance, au.data, au.size);
            sr_psmf_au_release(&au);
        }
        uint64_t cursor_after = sr_psmf_producer_stream_cursor(instance->ps_demux);
        if (!produced && cursor_after == cursor_before) break;
    }
    if (sr_psmf_producer_failed(instance->ps_demux)) {
        instance->ps_failed = 1;
        report_ps_failure(instance);
        return -1;
    }
    return 0;
}

int sr_h264_create(void) {
    const SrH264Backend *backend = selected_backend();
    if (!backend || backend == &s_null_backend) {
        report_unavailable();
        return -1;
    }
    for (int i = 0; i < SR_H264_MAX_INSTANCES; i++) {
        if (s_instances[i].used) continue;
        int backend_id = backend->create();
        if (backend_id < 0) {
            report_unavailable();
            return -1;
        }
        SrPsmfProducer *demux = sr_psmf_producer_open_stream(0);
        if (!demux) {
            if (backend->destroy) backend->destroy(backend_id);
            report_unavailable();
            return -1;
        }
        s_instances[i].used = 1;
        s_instances[i].backend = backend;
        s_instances[i].backend_id = backend_id;
        s_instances[i].ps_demux = demux;
        return i;
    }
    report_unavailable();
    return -1;
}

void sr_h264_destroy(int id) {
    SrH264Instance *instance = instance_for(id);
    if (!instance) return;
    if (instance->backend && instance->backend->destroy)
        instance->backend->destroy(instance->backend_id);
    sr_psmf_producer_close(instance->ps_demux);
    free(instance->au_metadata);
    free_param_sets(instance);
    memset(instance, 0, sizeof(*instance));
}

int sr_h264_reset(int id) {
    SrH264Instance *instance = instance_for(id);
    if (!instance || !instance->backend || !instance->backend->reset || !instance->ps_demux)
        return -1;
    int result = instance->backend->reset(instance->backend_id);
    if (result < 0) {
        /* A backend whose reopen fails may already have released its decoder slot (Media
         * Foundation and FFmpeg do), and the next create can hand that slot to another
         * instance.  The caller still owns this instance id until sr_h264_destroy (mpeg.c keeps
         * it after a failed flush), so detach it from the backend now: release the slot (a
         * no-op on one already released) and drop the backend, so no later submit, frame,
         * reset or destroy through this id can reach a decoder that belongs to someone else. */
        if (instance->backend->destroy) instance->backend->destroy(instance->backend_id);
        instance->backend = NULL;
        instance->backend_id = -1;
        instance->ps_failed = 1;
        report_unavailable();
        return result;
    }
    sr_psmf_producer_reset(instance->ps_demux);
    instance->au_metadata_head = 0;
    instance->au_metadata_count = 0;
    instance->ps_failed = instance->ps_eos = instance->ps_failure_reported = 0;
    instance->drain_requested = instance->resend_param_sets = 0;
    return 0;
}

int sr_h264_can_reopen(int id) {
    const SrH264Instance *instance = instance_for(id);
    return instance && instance->backend && instance->ps_demux && !instance->ps_failed &&
           (!instance->drain_requested || has_param_sets(instance));
}

int sr_h264_drain_requested(int id) {
    const SrH264Instance *instance = instance_for(id);
    return instance && instance->drain_requested;
}

int sr_h264_reopen(int id) {
    SrH264Instance *instance = instance_for(id);
    if (!sr_h264_can_reopen(id)) return -1;
    if (instance->drain_requested) {
        if (sr_h264_reset(id) < 0) return -1;
        sr_psmf_producer_restart(instance->ps_demux);
        instance->resend_param_sets = 1;
        return 1;
    }
    sr_psmf_producer_restart(instance->ps_demux);
    instance->au_metadata_head = 0;
    instance->au_metadata_count = 0;
    instance->ps_eos = 0;
    return 0;
}

int sr_h264_feed(int id, const uint8_t *data, uint32_t len) {
    SrH264Instance *instance = instance_for(id);
    if (!instance || !instance->ps_demux || !data || !len ||
        instance->ps_failed || instance->ps_eos) return -1;
    if (sr_psmf_producer_feed_stream(instance->ps_demux, data, len, 0) < 0) {
        instance->ps_failed = 1;
        report_ps_failure(instance);
        return -1;
    }
    return pump_program_stream(instance);
}
int sr_h264_submit_au(int id, const uint8_t *au, uint32_t len) {
    return sr_h264_submit_au_timed(id, au, len, -1, 0);
}

int sr_h264_submit_au_timed(int id, const uint8_t *au, uint32_t len,
                            int64_t pts, int has_pts) {
    SrH264Instance *instance = instance_for(id);
    if (!instance || !instance->backend || !instance->backend->submit_au ||
        !au || !len || (has_pts != 0 && has_pts != 1)) return -1;
    SrH264AccessUnit access_unit;
    access_unit.data = au;
    access_unit.size = len;
    access_unit.pts = has_pts ? pts : -1;
    access_unit.has_pts = has_pts;
    access_unit.closed_by_end = 0;
    return instance->backend->submit_au(instance->backend_id, &access_unit);
}

int sr_h264_frame_ex(int id, int eos, const SrH264FrameTarget *target,
                     SrH264FrameInfo *info) {
    SrH264Instance *instance = instance_for(id);
    if (!instance || !instance->backend || !instance->backend->frame || !target) return -1;
    if (info) {
        memset(info, 0, sizeof(*info));
        info->pts = -1;
    }
    if (eos) instance->drain_requested = 1;
    uint64_t perf_started = sr_perf_now_ns();
    int result = instance->backend->frame(instance->backend_id, eos, target, info);
    if (perf_started) sr_perf_h264(perf_started, result);
    return result;
}

int sr_h264_drain(int id, const SrH264FrameTarget *target,
                  SrH264FrameInfo *info) {
    return sr_h264_frame_ex(id, 1, target, info);
}

#if !defined(_WIN32)
int sr_h264_frame(int id, int eos, uint32_t buffer, int frameWidth, int pixelMode) {
    SrH264FrameTarget target;
    memset(&target, 0, sizeof(target));
    target.kind = SR_H264_TARGET_GUEST;
    target.guest_buffer = buffer;
    target.frame_width = frameWidth;
    target.pixel_mode = pixelMode;
    return sr_h264_frame_ex(id, eos, &target, NULL);
}
#endif

int sr_h264_au_take(int id, int eos, uint64_t *psConsumed, int64_t *pts) {
    SrH264Instance *instance = instance_for(id);
    if (!instance || !instance->ps_demux || instance->ps_failed) return -1;
    if (eos && !instance->ps_eos) {
        if (sr_psmf_producer_feed_stream(instance->ps_demux, NULL, 0, 1) < 0) {
            instance->ps_failed = 1;
            report_ps_failure(instance);
            return -1;
        }
        instance->ps_eos = 1;
        if (pump_program_stream(instance) < 0) return -1;
    }
    if (!instance->au_metadata_count) return 0;
    SrH264AuMetadata current = instance->au_metadata[instance->au_metadata_head++];
    instance->au_metadata_count--;
    if (!instance->au_metadata_count) instance->au_metadata_head = 0;
    if (psConsumed) {
        *psConsumed = instance->au_metadata_count ?
            instance->au_metadata[instance->au_metadata_head].ps_offset :
            sr_psmf_producer_unit_offset(instance->ps_demux, SR_PSMF_AU_VIDEO);
    }
    if (pts) *pts = current.has_pts ? current.pts : -1;
    instance->taken = current;
    return 1;
}

int sr_h264_taken_unit_has_picture(int id) {
    const SrH264Instance *instance = instance_for(id);
    return instance && !instance->taken.pictureless;
}

uint32_t sr_h264_taken_unit_size(int id, int64_t *dts) {
    const SrH264Instance *instance = instance_for(id);
    if (dts) *dts = instance ? instance->taken.dts : -1;
    return instance ? instance->taken.size : 0u;
}

SrPsmfOpenUnit sr_h264_open_unit(int id) {
    SrH264Instance *instance = instance_for(id);
    if (!instance || !instance->ps_demux || instance->ps_failed || instance->ps_eos) return SR_PSMF_UNIT_UNKNOWN;
    return sr_psmf_producer_open_unit(instance->ps_demux);
}

int sr_h264_au_take_whole(int id, uint64_t *psConsumed, int64_t *pts) {
    SrH264Instance *instance = instance_for(id);
    if (!instance || !instance->ps_demux || instance->ps_failed || instance->ps_eos) return -1;
    if (sr_psmf_producer_close_whole_unit(instance->ps_demux) && pump_program_stream(instance) < 0) return -1;
    return sr_h264_au_take(id, 0, psConsumed, pts);
}

int sr_h264_au_peek_pts(int id, int64_t *pts) {
    SrH264Instance *instance = instance_for(id);
    if (!instance || !instance->ps_demux || instance->ps_failed || !instance->au_metadata_count) return 0;
    const SrH264AuMetadata *next = &instance->au_metadata[instance->au_metadata_head];
    if (pts) *pts = next->has_pts ? next->pts : -1;
    return 1;
}

uint64_t sr_h264_ps_partial_packet_bytes(int id) {
    SrH264Instance *instance = instance_for(id);
    if (!instance || !instance->ps_demux || instance->ps_failed) return 0;
    const uint64_t fed = sr_psmf_producer_stream_bytes(instance->ps_demux);
    const uint64_t parsed = sr_psmf_producer_stream_cursor(instance->ps_demux);
    return fed > parsed ? fed - parsed : 0u;
}

int64_t sr_h264_first_audio_pts(int id) {
    SrH264Instance *instance = instance_for(id);
    return instance && instance->ps_demux ?
           sr_psmf_producer_first_audio_pts(instance->ps_demux) : -1;
}
