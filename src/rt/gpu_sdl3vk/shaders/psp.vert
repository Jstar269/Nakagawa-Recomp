#version 450
// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)


/* PSP GE vertex stage, Phase 1. Vertices arrive ALREADY transformed and projected by the
 * (reference-correct) CPU T&L in ge.c: x/y are screen pixels snapped to the PSP's 28.4
 * subpixel grid, z is the 16-bit PSP depth (0..65535), rw is 1/clipw (1.0 in through
 * mode). At 1x the first vertex supplies the three texture planes to psp.frag.
 * The floating-point coordinates still give the derivatives and level of detail.
 * The render target is the full 512x272 PSP framebuffer stride. */
layout(location = 0) in vec4 in_pos;    /* x px, y px, z 0..65535, rw */
layout(location = 1) in vec2 in_uv;     /* u*rw, v*rw texel coords (raw u,v in through mode) */
layout(location = 2) in float in_fog;   /* per-vertex fog factor, 1 = no fog */
layout(location = 3) in vec4 in_color;  /* UNORM8 RGBA */
layout(location = 4) in uvec4 in_box;   /* raw bits: the edge clamp range (u0, v0, u1, v1), floats, u0 > u1 or
                                           v0 > v1: free; or a triangle's level of detail (ge_gpu.c tri_lod_box) */
layout(location = 5) in vec4 in_highlight;   /* UNORM8 RGB: added after the texture function */
/* The texture planes of a triangle, one from each of its vertices (ge_gpu.c tri_uvq). GLSL ES 3.00 takes no array here. */
layout(location = 6) in uvec4 in_plane_u;
layout(location = 7) in uvec4 in_plane_v;
layout(location = 8) in uvec4 in_plane_q;
#ifdef SR_PIXEL_LIGHT
/* Light for every pixel (ge_gpu.c, psp_light_vert.inc): what psp.frag needs to work out the corner's light anew. */
layout(location = 9) in vec3 in_lpos;    /* GeLightVtx: the corner in the world, */
layout(location = 10) in vec3 in_lnrm;   /* its unit normal there, */
layout(location = 11) in vec4 in_lcol;   /* UNORM8 RGBA: its colour before the light, */
layout(location = 12) in vec4 in_lface;  /* UNORM8: 1 for each lamp it faces */
layout(location = 13) in uint in_lamps;  /* the draw's record in psp.frag's u_lamps, or none */
layout(location = 14) in float in_lrw;   /* its 1/w. A projected texture puts q there in in_pos.w (ge_gpu.c tri_project) */
#endif

layout(location = 0) noperspective out vec2  v_uv;
layout(location = 1) noperspective out float v_rw;
layout(location = 2) noperspective out float v_fog;
layout(location = 3) noperspective out vec4  v_color;
layout(location = 4) flat out uvec4 v_uvbox;
layout(location = 6) flat out vec2 v_vtxa;  /* the provoking vertex's position, vertex A of tri_lod_box */
layout(location = 5) noperspective out vec3 v_highlight;
layout(location = 7) flat out uvec4 v_plane[3];
#ifdef SR_PIXEL_LIGHT
layout(location = 10) noperspective out vec4 v_lpos;   /* over w, and 1/w itself */
layout(location = 11) noperspective out vec3 v_lnrm;   /* over w */
layout(location = 12) noperspective out vec3 v_lcol;
layout(location = 13) noperspective out vec4 v_lface;
layout(location = 14) flat out uint v_lamps;
#endif

/* No contraction of y * (1/136) - 1 into a fused multiply-add: psp_tnl.vert computes the same
 * position and has to round it the same way on every driver (#318). */
precise gl_Position;

void main() {
    gl_Position = vec4(in_pos.x * (1.0 / 256.0) - 1.0,
                       in_pos.y * (1.0 / 136.0) - 1.0,
                       in_pos.z * (1.0 / 65535.0),
                       1.0);
    v_uv    = in_uv;
    v_rw    = in_pos.w;
    v_fog   = in_fog;
    v_color = in_color;
    v_uvbox = in_box;
    v_vtxa  = in_pos.xy;
    v_highlight = in_highlight.rgb;
    v_plane[0] = in_plane_u;
    v_plane[1] = in_plane_v;
    v_plane[2] = in_plane_q;
#ifdef SR_PIXEL_LIGHT
    v_lpos  = vec4(in_lpos, 1.0) * in_lrw;
    v_lnrm  = in_lnrm * in_lrw;
    v_lcol  = in_lcol.rgb;
    v_lface = in_lface;
    /* The draw's firstInstance is where its batch's records start. 0xFFFFFFFF: the corners' own light stays. */
    v_lamps = in_lamps == 0xFFFFFFFFu ? in_lamps : in_lamps + uint(gl_InstanceIndex);
#endif
}
