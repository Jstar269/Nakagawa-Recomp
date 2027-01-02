/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026-2027 the Nakagawa Recomp authors */
/*
 * contact_gpu.inc - contact shadows on the Vulkan GE renderer (contact_pass.h, #6388, Enhanced contact=on).
 * Included by ge_gpu.c after submit_list, whose statics it shares.
 *
 * The pass runs inside the frame, not on the finished one: the surfaces of a 3D scene are darkened before
 * the first draw that goes over them (text, a menu, smoke, glass), which then blends onto the darkened
 * picture as the game blends it. So no draw but a surface ever changes, and no mask of the screen is
 * needed. What each draw is comes from the state the game draws it with (contact_tag):
 *   - through mode, or a projection with no perspective: a 2D draw, which smooth motion's HUD mask also
 *     reads from through mode (ace_hud_draw);
 *   - no depth write, or a blend that shows what is behind: a transparent draw;
 *   - the rest of a perspective camera's draws: a surface.
 *
 * A scene begins where the game clears most of the screen's depth, and lasts until the next such clear. A
 * game that never clears depth has no scene, and nothing is darkened. Each camera's surfaces are shaded with
 * the camera they were drawn with. There is one scene at a time: a clear that big of another target ends it.
 *
 * A scene gets CONTACT_SHADES passes that darken, the last kept for a 2D draw or the scene's end. A game that
 * goes back and forth between surfaces and transparent draws more often has its new surfaces only noted
 * (CONTACT_SEEN) there, which the last pass shades where nothing was drawn over them. After CONTACT_NOTES of
 * those the scene gets no more shading.
 *
 * It changes the image the presenter shows: the host twin where there is one, else the target itself, whose
 * frame then reaches guest VRAM darkened (ENHANCEMENT_CONTRACT.md 11.3.17).
 */
#include "contact_pass.h"

#define CONTACT_SHADES 4
#define CONTACT_NOTES 16
#define CONTACT_FRAME_SHADES 12   /* of all of a frame's scenes */

/* Batch.contact: what the draw is, above its camera's number (1 to CONTACT_CAMERAS). 0: it changes nothing
 * here, as a draw that multiplies what is there, whose order with the pass does not matter. */
enum { CT_SURFACE = 0x100, CT_OVER = 0x200, CT_DEPTH = 0x400, CT_FLAT = 0x800, CT_CLEAR = 0x1000, CT_CAMERA = 0x7F };

static ContactPass *s_contact_pass;
static int s_ct_scale;                     /* the pass's */
static int s_ray_light;                    /* gegpu_note_ray_light */
static ContactCamera s_ct_cam[CONTACT_CAMERAS];
static uint32_t s_ct_cam_n;
static struct { uint32_t serial; int valid; uint32_t id; } s_ct_state;   /* the camera of the GE state `serial` */

/* The running scene. */
static struct {
    int open, fresh;                       /* fresh: the pass still remembers the scene before */
    Target *t;
    uint64_t born;
    DepthEnt *dep;
    uint32_t fba, zba;
    uint64_t zgen;                         /* dep->wgen after the scene's last draw */
    SnapRect area;                         /* what its depth clear covered */
    float clear_depth;
    int shades, notes;
    uint32_t cam, noted_cam;               /* whose surfaces wait for a pass; whose were only noted */
    SnapRect box, noted_box, veil_box;     /* veil: transparent draws that wrote depth and wait to be noted */
} s_ct;
/* The clear being drawn, over how many batches it takes. */
static struct { Target *t; SnapRect box; float z; } s_ct_clear;

static struct {
    unsigned long long scenes, shades, notes, no_scene, no_camera, cut_short, depth_lost, twin_behind, ray_light;
    float near_w, far_w;
} s_ct_stats;
static int s_ct_reported, s_ct_frame_shades;

/* A GE register's 24-bit float. */
static float ct_f24(uint32_t word) {
    const uint32_t bits = word << 8;
    float f;
    memcpy(&f, &bits, sizeof f);
    return f;
}

/* The number of the current state's camera, 0 without a perspective. */
static uint32_t contact_camera_now(void) {
    if (s_ct_state.valid && s_ct_state.serial == ge_state_serial()) return s_ct_state.id;
    ContactCamera c;
    uint32_t id = 0;
    const uint32_t *vp = s_ge->viewport_raw;
    if (contact_camera(s_ge->proj, ct_f24(vp[0]), ct_f24(vp[1]), ct_f24(vp[2]), ct_f24(vp[5]), &c)) {
        while (id < s_ct_cam_n && !contact_camera_same(&s_ct_cam[id], &c)) id++;
        if (id < CONTACT_CAMERAS) {
            if (id == s_ct_cam_n) {
                s_ct_cam[s_ct_cam_n++] = c;
                s_ct_stats.near_w = c.near_w;
                s_ct_stats.far_w = c.far_w;
            }
            id++;
        } else {
            id = 0;                        /* more cameras than a frame can number: not shaded */
        }
    }
    s_ct_state.valid = 1;
    s_ct_state.serial = ge_state_serial();
    s_ct_state.id = id;
    return id;
}

/* What the state's blend does: 0 covers what is there, 1 may show it, 2 only multiplies it. `by_alpha`: it
 * covers only where the source alpha is full. */
static int contact_blend(int *by_alpha) {
    const GeState *g = s_ge;
    *by_alpha = 0;
    if (!g->blend_enable) return 0;
    const uint32_t src = g->blend_mode & 15u, dst = (g->blend_mode >> 4) & 15u, eq = (g->blend_mode >> 8) & 7u;
    const uint32_t a = g->blend_fixa & 0xFFFFFFu, b = g->blend_fixb & 0xFFFFFFu;
    if (eq != 0u) return 1;
    if (src >= 10u && dst >= 10u && a == 0xFFFFFFu && b == 0u) return 0;
    if ((src == 0u && dst >= 10u && b == 0u) || (src >= 10u && a == 0u && dst == 0u)) return 2;
    if (src == 2u && (dst == 3u || (dst >= 10u && b == 0u))) { *by_alpha = 1; return 0; }
    return 1;
}

/* Whether the source alpha takes the vertex's: not where a texture's own alpha replaces it. */
static int contact_vertex_alpha(void) {
    return !s_ge->tex_enable || (s_ge->tex_func & 7u) != 3u || !(s_ge->tex_func & 0x100u);
}

/* Whether a depth-writing draw of this state is a surface only if its vertices are opaque. ge.c transforms
 * those, so that they can be read (hook_tnl_prim). */
static int contact_reads_alpha(void) {
    int by_alpha;
    return !s_ge->clear && !s_ge->zwrite_disable && contact_blend(&by_alpha) == 0 && by_alpha && contact_vertex_alpha();
}

/* What batch `b` of the primitives [first, first + count) is (append). */
static void contact_tag(Batch *b, uint32_t first, uint32_t count) {
    const int depth = b->key.zwrite && b->key.zfunc != VK_COMPARE_OP_NEVER;
    const int color = (b->key.cmask & (VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT)) != 0;
    const int through = (s_ge->vtype & (1u << 23)) != 0;
    b->contact = 0;
    if (!depth && !color) return;
    if (depth && (s_ge->clear || (through && b->key.zfunc == VK_COMPARE_OP_ALWAYS)) && !b->key.tnl) {
        b->contact = CT_CLEAR;
        return;
    }
    const uint32_t cam = through || s_ge->clear ? 0u : contact_camera_now();
    int by_alpha, blend = s_ge->clear ? 0 : contact_blend(&by_alpha);
    if (!depth && blend == 2) return;
    if (!s_ge->clear && blend == 0 && by_alpha && contact_vertex_alpha() && !b->key.tnl) {
        uint32_t most = 0;
        for (uint32_t i = first; i < first + count; i++)
            if (s_vcpu[i].rgba >> 24 > most) most = s_vcpu[i].rgba >> 24;
        if (most < 255u) blend = 1;
    }
    if (!through && !s_ge->clear && !cam) s_ct_stats.no_camera++;
    if (cam && depth && color && blend == 0) b->contact = (uint16_t)(CT_SURFACE | cam);
    else b->contact = (uint16_t)(CT_OVER | (depth ? CT_DEPTH : 0) | (cam ? 0 : CT_FLAT));
}

static void contact_end(void) { s_ct.open = 0; }

/* Every scene and every clear is forgotten: the images they name may go. */
static void contact_drop(void) {
    contact_end();
    s_ct_clear.t = NULL;
}

/* The running scene is still in the images it was drawn into, and nothing else wrote its depth. */
static int contact_scene_holds(void) {
    if (!s_ct.open) return 0;
    const Target *t = s_ct.t;
    if (t->used && t->born == s_ct.born && t->fba == s_ct.fba && t->img && t->dep == s_ct.dep && s_ct.dep->used &&
        s_ct.dep->img && s_ct.dep->zba == s_ct.zba && s_ct.dep->wgen == s_ct.zgen && !s_ct.dep->cpu_dirty)
        return 1;
    s_ct_stats.depth_lost++;
    contact_end();
    return 0;
}

/* One pass over the running scene. Returns 0 when the recording failed. */
static int contact_run(ContactMode mode, uint32_t cam, const SnapRect *box) {
    Target *t = s_ct.t;
    DepthEnt *d = s_ct.dep;
    if (!contact_scene_holds() || snap_rect_empty(box)) return 1;
    const int twin = s_twin && t->timg;
    if (s_ct_scale != (twin ? s_tscale : s_scale)) { contact_end(); return 1; }   /* the twin is gone */
    if (twin && (t->tgen != t->wgen || !d->timg || d->tgen != d->wgen)) {
        s_ct_stats.twin_behind++;          /* the next draw copies the target into it anew */
        contact_end();
        return 1;
    }
    if (!cmd_batch_begin(0)) return 0;
    VkImage img = twin ? t->timg : t->img, zimg = twin ? d->timg : d->img;
    VkImageLayout *layout = twin ? &t->tlayout : &t->layout, *zlayout = twin ? &d->tlayout : &d->layout;
    to_layout(s_cmd, img, VK_IMAGE_ASPECT_COLOR_BIT, layout, VK_IMAGE_LAYOUT_GENERAL);
    to_layout(s_cmd, zimg, VK_IMAGE_ASPECT_DEPTH_BIT, zlayout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (s_ct.fresh) contact_forget(s_contact_pass, s_cmd);
    s_ct.fresh = 0;
    ContactWork w;
    memset(&w, 0, sizeof w);
    w.mode = mode;
    if (cam) w.camera = s_ct_cam[cam - 1u];
    w.camera_id = cam;
    w.box = (ContactBox){ box->x0, box->y0, box->x1, box->y1 };
    w.scene = (ContactBox){ s_ct.area.x0, s_ct.area.y0, s_ct.area.x1, s_ct.area.y1 };
    w.clear_depth = s_ct.clear_depth;
    w.quantum = s_depth32 ? 0.0625f : 1.0f;
    contact_record(s_contact_pass, s_cmd, (uint32_t)(s_cmd_slot - s_submit) * SUBMIT_BATCH_MAX + s_cmd_slot->recorded_ops,
                   twin ? t->tview : t->view, twin ? d->tview : d->view, &w);
    to_layout(s_cmd, img, VK_IMAGE_ASPECT_COLOR_BIT, layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    to_layout(s_cmd, zimg, VK_IMAGE_ASPECT_DEPTH_BIT, zlayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    if (mode != CONTACT_SHADE) {
        s_ct_stats.notes++;
        return cmd_batch_record(SR_PERF_GE_RENDER_BATCH);
    }
    s_ct_stats.shades++;
    s_ct_frame_shades++;
    ace_confirm(ACE_FEATURE_CONTACT);
    /* As a render op's draw (submit_list_ops, submit_range): the target is newer than guest VRAM, and the
     * destination snapshot no longer holds the box. */
    const int tracked = s_snap_src == t && s_snap_tracked && s_snap_dirty_gen == t->render_gen;
    if (!twin) {
        t->render_gen++;
        t->cseq = ++s_write_seq;
        twin_note_write(&t->wgen, &t->tgen, 0, "contact shadows");
        sr_vram_mark_renderer_pending();
    }
    if (tracked) {
        const SnapRect r = { box->x0 - CONTACT_RADIUS - 1, box->y0 - CONTACT_RADIUS - 1,
                             box->x1 + CONTACT_RADIUS + 1, box->y1 + CONTACT_RADIUS + 1 };
        snap_rect_union(&s_snap_dirty, &r);
        s_snap_dirty_gen = t->render_gen;
    }
    if (s_snap_src == t) s_snap_srcgen = 0;
    return cmd_batch_record(SR_PERF_GE_RENDER_BATCH);
}

/* Whether the scene may still note something. If not it is over, and the rest of it stays as it is. */
static int contact_note(void) {
    if (s_ct.notes++ < CONTACT_NOTES) return 1;
    s_ct_stats.cut_short++;
    contact_end();
    return 0;
}

/* Shade what waits, or only note it where the scene's passes are spent. `last`: a 2D draw or the scene's end. */
static int contact_settle(int last) {
    int ok = 1;
    if (!s_ct.cam && last) {               /* surfaces that were only noted */
        s_ct.cam = s_ct.noted_cam;
        s_ct.box = s_ct.noted_box;
        s_ct.noted_cam = 0;
    }
    if (!s_ct.cam) return 1;
    if (s_ct.shades < (last ? CONTACT_SHADES : CONTACT_SHADES - 1) && s_ct_frame_shades < CONTACT_FRAME_SHADES) {
        if (s_ct.noted_cam == s_ct.cam) {
            snap_rect_union(&s_ct.box, &s_ct.noted_box);
            s_ct.noted_cam = 0;
        }
        s_ct.shades++;
        ok = contact_run(CONTACT_SHADE, s_ct.cam, &s_ct.box);
    } else if (contact_note()) {
        if (s_ct.noted_cam != s_ct.cam) s_ct.noted_box = k_snap_rect_empty;
        s_ct.noted_cam = s_ct.cam;
        snap_rect_union(&s_ct.noted_box, &s_ct.box);
        ok = contact_run(CONTACT_SEEN, s_ct.cam, &s_ct.box);
    }
    s_ct.cam = 0;
    s_ct.box = k_snap_rect_empty;
    return ok;
}

/* The clear drawn last is over: if it covered three quarters of the screen each way, a scene begins. A game
 * that clears a target and draws into another first still has its scene when it comes back. */
static void contact_clear_done(void) {
    Target *t = s_ct_clear.t;
    const SnapRect r = s_ct_clear.box;
    if (!t) return;
    s_ct_clear.t = NULL;
    if (!t->used || !t->dep || r.x1 - r.x0 < 360 || r.y1 - r.y0 < 204) {
        if (s_ct.open && s_ct.t == t) snap_rect_union(&s_ct.veil_box, &r);   /* a window's: no surface */
        return;
    }
    memset(&s_ct, 0, sizeof s_ct);
    s_ct.box = s_ct.noted_box = s_ct.veil_box = k_snap_rect_empty;
    if (s_ray_light) { s_ct_stats.ray_light++; return; }
    s_ct.open = s_ct.fresh = 1;
    s_ct.t = t;
    s_ct.born = t->born;
    s_ct.fba = t->fba;
    s_ct.dep = t->dep;
    s_ct.zba = t->dep->zba;
    s_ct.zgen = t->dep->wgen;
    s_ct.area = r;
    s_ct.clear_depth = s_depth32 ? s_ct_clear.z : floorf(s_ct_clear.z + 0.5f);   /* as the image holds it */
    s_ct_stats.scenes++;
}

/* Whether something must be recorded before batch `b`, whose box is `box`. */
static int contact_due(const Batch *b, const SnapRect *box) {
    const uint32_t k = b->contact;
    if (!s_ct.open) return 0;
    if (k & CT_SURFACE) return snap_rect_overlap(box, &s_ct.veil_box) || (s_ct.cam && s_ct.cam != (k & CT_CAMERA));
    if (k & CT_CLEAR) return s_ct.cam || s_ct.noted_cam;
    if (!(k & CT_OVER)) return 0;
    return (s_ct.cam && snap_rect_overlap(box, &s_ct.box)) ||
           ((k & CT_FLAT) && s_ct.noted_cam && snap_rect_overlap(box, &s_ct.noted_box));
}

static int contact_before(const Batch *b) {
    if (!contact_scene_holds()) return 1;
    if (b->contact & CT_SURFACE) {
        /* Nothing waits under the veil: a surface drawn there came before it, and was settled. */
        if (s_ct.cam != (b->contact & CT_CAMERA) && !contact_settle(0)) return 0;
        const SnapRect veil = s_ct.veil_box;
        s_ct.veil_box = k_snap_rect_empty;
        if (snap_rect_empty(&veil) || contact_note()) return contact_run(CONTACT_NEVER, 0u, &veil);
        return 1;
    }
    return contact_settle((b->contact & (CT_FLAT | CT_CLEAR)) != 0);
}

/* submit_list with the passes its batches need between them (contact=on only). */
static int contact_submit_list(Target *t, const Batch *arr, uint32_t n) {
    int ok = 1;
    uint32_t from = 0, writes_depth = 0;
    if (s_ct_clear.t != t) contact_clear_done();
    const int held = s_ct.open && (s_ct.t == t || s_ct.dep == t->dep) && contact_scene_holds();
    for (uint32_t i = 0; ok && i < n; i++) {
        const Batch *b = &arr[i];
        const SnapRect box = b->contact ? batch_rect(b) : k_snap_rect_empty;
        writes_depth |= b->key.zwrite;
        if (!(b->contact & CT_CLEAR)) contact_clear_done();
        if (s_ct.open && s_ct.t == t && contact_due(b, &box)) {
            if (i > from) ok = submit_list(t, arr + from, i - from);
            from = i;
            s_ct.zgen = s_ct.dep->wgen;
            ok = ok && contact_before(b);
        }
        if (b->contact & CT_CLEAR) {
            if (!s_ct_clear.t) s_ct_clear.box = k_snap_rect_empty;
            s_ct_clear.t = t;
            s_ct_clear.z = s_vcpu[b->first].z;
            snap_rect_union(&s_ct_clear.box, &box);
        } else if (s_ct.open && s_ct.t == t) {
            if (b->contact & CT_SURFACE) {
                s_ct.cam = b->contact & CT_CAMERA;
                snap_rect_union(&s_ct.box, &box);
            } else if (b->contact & CT_DEPTH) {
                snap_rect_union(&s_ct.veil_box, &box);
            }
        } else if (b->contact & CT_SURFACE) {
            s_ct_stats.no_scene++;
        }
    }
    if (from < n && ok) ok = submit_list(t, arr + from, n - from);
    /* Another target's draws may share the depth buffer, and leave it as it is. */
    if (s_ct.open && (s_ct.t == t || (held && !writes_depth))) s_ct.zgen = s_ct.dep->wgen;
    return ok;
}

/* Shade what waits in `t` before it is shown, read as a texture or left for another target; NULL: whichever
 * target the scene is in. Its queued batches are recorded already. */
static int contact_finish(const Target *t) {
    if (!s_ct.open || (t && t != s_ct.t) || !(s_ct.cam || s_ct.noted_cam) || !contact_scene_holds()) return 1;
    return contact_settle(1);
}

/* A frame was shown. Cameras are numbered anew once half the numbers are used. */
static void contact_frame(void) {
    s_ct_frame_shades = 0;
    if (s_ct_cam_n <= CONTACT_CAMERAS / 2 || s_nbatch) return;
    contact_drop();
    s_ct_cam_n = 0;
    s_ct_state.valid = 0;
}

void gegpu_note_ray_light(int on) {
    s_ray_light = on != 0;
    if (s_ray_light) contact_end();
}

static void contact_report(void) {
    if (!s_contact || s_ct_reported) return;
    s_ct_reported = 1;
    fprintf(stderr, "CONTACT: exit (scenes=%llu, shaded=%llu, noted=%llu, surfaces_without_scene=%llu, "
                    "draws_without_perspective=%llu, cut_short=%llu, depth_lost=%llu, twin_behind=%llu, "
                    "ray_light=%llu, near=%g, far=%g)\n",
            s_ct_stats.scenes, s_ct_stats.shades, s_ct_stats.notes, s_ct_stats.no_scene, s_ct_stats.no_camera,
            s_ct_stats.cut_short, s_ct_stats.depth_lost, s_ct_stats.twin_behind, s_ct_stats.ray_light,
            (double)s_ct_stats.near_w, (double)s_ct_stats.far_w);
}

/* Whether this run has the part: read before the first image is made, which needs its usages. */
static void contact_choose(void) {
    s_contact = g_ace_on && ace_effective()->contact;
    s_ct_reported = 0;
    s_ray_light = 0;
    contact_drop();
    memset(&s_ct_stats, 0, sizeof s_ct_stats);
    memset(&s_ct_state, 0, sizeof s_ct_state);
    s_ct_cam_n = 0;
    s_ct_frame_shades = 0;
}

static void contact_off(const char *why) {
    fprintf(stderr, "CONTACT: off for the rest of the run (%s)\n", why);
    ace_feature_unavailable(ACE_FEATURE_CONTACT, why);
    s_contact = 0;
}

/* The pass for the current scale. No submission may still use the one before. */
static void contact_make(void) {
    if (!s_contact) return;
    char why[96];
    contact_drop();
    contact_destroy(s_contact_pass);
    s_ct_scale = s_twin ? s_tscale : s_scale;
    s_contact_pass = contact_create(s_pdev, s_dev, FB_W, FB_H, s_ct_scale,
                                    SUBMIT_FRAMES * SUBMIT_BATCH_MAX, why, sizeof why);
    if (!s_contact_pass) { contact_off(why); return; }
    ace_set_exit_report(ACE_FEATURE_CONTACT, contact_report);
    fprintf(stderr, "CONTACT: on (radius=%d guest pixels; picture at %dx)\n", CONTACT_RADIUS, s_ct_scale);
    if (!s_twin)
        fprintf(stderr, "CONTACT: guest-visible: every present commits the darkened frame to guest VRAM "
                        "(ENHANCEMENT_CONTRACT.md 11.3.17)\n");
}

static void contact_shutdown(void) {
    contact_report();
    if (s_contact) ace_set_exit_report(ACE_FEATURE_CONTACT, NULL);
    contact_destroy(s_contact_pass);
    s_contact_pass = NULL;
    contact_drop();
    s_contact = 0;
}
