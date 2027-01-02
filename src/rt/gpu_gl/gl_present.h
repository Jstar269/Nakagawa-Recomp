// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

/* The OpenGL presenter, stage 1 of the OpenGL ES renderer (#3493): it shows a finished frame.
 *
 * One source serves desktop OpenGL 3.3 core and OpenGL ES 3.0; only the shader preamble differs.
 * The unit includes no GL header and links no GL library. Every function it calls comes from the
 * loader the caller passes (SDL_GL_GetProcAddress, eglGetProcAddress, ...) for the context that is
 * current on the calling thread, so the presenter runs wherever that context does.
 *
 * gl_present_frame uploads an RGBA8 frame, row 0 at the top, and draws it into the current
 * context's default framebuffer at a destination rectangle given in window pixels from the
 * top-left, in one pass with one filter. Pixels outside the rectangle are cleared to black. The
 * caller swaps the buffers; gl_present_read reads the framebuffer back first, row 0 at the top,
 * for a test or a frame capture.
 *
 * The Vulkan presenter's plan (Sdl3VkPresentPlan, sdl3vk_present_plan) is honoured only in part:
 * GlPresentRect takes its x, y, w, h and nearest, but not its prescale or its halvings. So a plan
 * of the sharp scaling mode (SR_PRESENT_SCALING=sharp, the default), which blits the frame nearest
 * into an integer multiple and then filters linearly when the window is not an exact multiple, is
 * drawn here as one linear pass: plain bilinear. A frame more than twice the rectangle, which the
 * plan halves first, is also one linear pass here, and that pass skips pixels.
 *
 * A pixel the rectangle maps one to one keeps its bytes when the default framebuffer is linear.
 * The presenter turns off dithering, and on desktop OpenGL sRGB writes; OpenGL ES 3.0 has no such
 * switch, so there the surface must not be an sRGB one. Each call also sets the state it draws and
 * reads with: no blending, depth, stencil, scissor, culling or rasterizer discard; all colour
 * channels written; no sampler object on texture unit 0; no pixel pack or unpack buffer; zero
 * pack and unpack skips. Anything else a caller sharing the context changes (the draw and read
 * buffers, desktop polygon mode, sample coverage) must be at its default.
 *
 * Not here yet: the prescale and halving passes, drawing GE primitives (stage 2), the SDL window
 * and input host (R1), and any caller in the player. */
#ifndef GL_PRESENT_H
#define GL_PRESENT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum GlPresentApi {
    GL_PRESENT_DESKTOP_33 = 0,  /* desktop OpenGL 3.3 core profile */
    GL_PRESENT_ES_30 = 1,       /* OpenGL ES 3.0 */
} GlPresentApi;

/* Returns the named function of the current context, or NULL. */
typedef void *(*GlPresentLoader)(const char *name);

/* Where the frame goes, in window pixels from the top-left corner. w or h 0 draws nothing.
 * nearest 1 samples the nearest texel, 0 filters linearly. */
typedef struct GlPresentRect {
    int x, y, w, h;
    int nearest;
} GlPresentRect;

/* Loads the functions, checks the context is the asked API at the asked version or later, and
 * builds the program. Returns 1, or 0 with the reason in `why` (no loader, no current context, a
 * missing function, another API or an older version, a shader the driver refused). On 0 nothing is
 * held: gl_present_frame refuses every frame and the version and renderer strings are "". */
int gl_present_init(GlPresentApi api, GlPresentLoader load, char *why, size_t why_cap);
void gl_present_shutdown(void);

/* The context's GL_VERSION and GL_RENDERER strings, after a successful init; "" before. */
const char *gl_present_version(void);
const char *gl_present_renderer(void);

/* Draws a srcw x srch RGBA8 frame whose rows are `pitch` bytes apart into a dw x dh default
 * framebuffer at `dst`. Returns 1, or 0 when the arguments are invalid or GL reported an error. */
int gl_present_frame(const uint8_t *rgba, int srcw, int srch, size_t pitch,
                     const GlPresentRect *dst, int dw, int dh);

/* Reads the w x h default framebuffer into `rgba` (w * h * 4 bytes), row 0 at the top. Returns 1,
 * or 0 when GL reported an error. */
int gl_present_read(uint8_t *rgba, int w, int h);

#ifdef __cplusplus
}
#endif

#endif /* GL_PRESENT_H */
