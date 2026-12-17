// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

/* The OpenGL presenter (gl_present.h). Written from the OpenGL ES 3.0.6 and OpenGL 3.3 core
 * specifications; the declarations below are the subset this file calls. */
#include "gl_present.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- the GL subset: types, enums and entry points ---- */

typedef unsigned int GLenum;
typedef unsigned int GLuint;
typedef int GLint;
typedef int GLsizei;
typedef unsigned char GLubyte;
typedef char GLchar;
typedef float GLfloat;
typedef unsigned int GLbitfield;
typedef unsigned char GLboolean;

#define GLP_NO_ERROR 0x0000u
#define GLP_TRIANGLE_STRIP 0x0005u
#define GLP_DEPTH_TEST 0x0B71u
#define GLP_STENCIL_TEST 0x0B90u
#define GLP_DITHER 0x0BD0u
#define GLP_BLEND 0x0BE2u
#define GLP_SCISSOR_TEST 0x0C11u
#define GLP_CULL_FACE 0x0B44u
#define GLP_UNPACK_ROW_LENGTH 0x0CF2u
#define GLP_UNPACK_SKIP_ROWS 0x0CF3u
#define GLP_UNPACK_SKIP_PIXELS 0x0CF4u
#define GLP_UNPACK_ALIGNMENT 0x0CF5u
#define GLP_PACK_ROW_LENGTH 0x0D02u
#define GLP_PACK_SKIP_ROWS 0x0D03u
#define GLP_PACK_SKIP_PIXELS 0x0D04u
#define GLP_PACK_ALIGNMENT 0x0D05u
#define GLP_TEXTURE_2D 0x0DE1u
#define GLP_UNSIGNED_BYTE 0x1401u
#define GLP_RGBA 0x1908u
#define GLP_VERSION 0x1F02u
#define GLP_RENDERER 0x1F01u
#define GLP_NEAREST 0x2600u
#define GLP_LINEAR 0x2601u
#define GLP_TEXTURE_MAG_FILTER 0x2800u
#define GLP_TEXTURE_MIN_FILTER 0x2801u
#define GLP_TEXTURE_WRAP_S 0x2802u
#define GLP_TEXTURE_WRAP_T 0x2803u
#define GLP_CLAMP_TO_EDGE 0x812Fu
#define GLP_RGBA8 0x8058u
#define GLP_TEXTURE0 0x84C0u
#define GLP_PIXEL_PACK_BUFFER 0x88EBu
#define GLP_PIXEL_UNPACK_BUFFER 0x88ECu
#define GLP_FRAGMENT_SHADER 0x8B30u
#define GLP_VERTEX_SHADER 0x8B31u
#define GLP_COMPILE_STATUS 0x8B81u
#define GLP_LINK_STATUS 0x8B82u
#define GLP_RASTERIZER_DISCARD 0x8C89u
#define GLP_FRAMEBUFFER 0x8D40u
#define GLP_FRAMEBUFFER_SRGB 0x8DB9u
#define GLP_MAJOR_VERSION 0x821Bu
#define GLP_MINOR_VERSION 0x821Cu
#define GLP_COLOR_BUFFER_BIT 0x00004000u

#define GLP_FUNCS(X) \
    X(const GLubyte *, glGetString, (GLenum name)) \
    X(void, glGetIntegerv, (GLenum pname, GLint *data)) \
    X(GLenum, glGetError, (void)) \
    X(void, glEnable, (GLenum cap)) \
    X(void, glDisable, (GLenum cap)) \
    X(void, glViewport, (GLint x, GLint y, GLsizei w, GLsizei h)) \
    X(void, glClearColor, (GLfloat r, GLfloat g, GLfloat b, GLfloat a)) \
    X(void, glClear, (GLbitfield mask)) \
    X(void, glColorMask, (GLboolean r, GLboolean g, GLboolean b, GLboolean a)) \
    X(void, glPixelStorei, (GLenum pname, GLint param)) \
    X(void, glGenTextures, (GLsizei n, GLuint *textures)) \
    X(void, glDeleteTextures, (GLsizei n, const GLuint *textures)) \
    X(void, glBindTexture, (GLenum target, GLuint texture)) \
    X(void, glActiveTexture, (GLenum texture)) \
    X(void, glTexImage2D, (GLenum target, GLint level, GLint internalformat, GLsizei w, GLsizei h, \
                           GLint border, GLenum format, GLenum type, const void *pixels)) \
    X(void, glTexParameteri, (GLenum target, GLenum pname, GLint param)) \
    X(GLuint, glCreateShader, (GLenum type)) \
    X(void, glShaderSource, (GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length)) \
    X(void, glCompileShader, (GLuint shader)) \
    X(void, glGetShaderiv, (GLuint shader, GLenum pname, GLint *params)) \
    X(void, glGetShaderInfoLog, (GLuint shader, GLsizei max, GLsizei *length, GLchar *log)) \
    X(void, glDeleteShader, (GLuint shader)) \
    X(GLuint, glCreateProgram, (void)) \
    X(void, glAttachShader, (GLuint program, GLuint shader)) \
    X(void, glLinkProgram, (GLuint program)) \
    X(void, glGetProgramiv, (GLuint program, GLenum pname, GLint *params)) \
    X(void, glGetProgramInfoLog, (GLuint program, GLsizei max, GLsizei *length, GLchar *log)) \
    X(void, glUseProgram, (GLuint program)) \
    X(void, glDeleteProgram, (GLuint program)) \
    X(GLint, glGetUniformLocation, (GLuint program, const GLchar *name)) \
    X(void, glUniform1i, (GLint location, GLint v0)) \
    X(void, glGenVertexArrays, (GLsizei n, GLuint *arrays)) \
    X(void, glBindVertexArray, (GLuint array)) \
    X(void, glDeleteVertexArrays, (GLsizei n, const GLuint *arrays)) \
    X(void, glBindFramebuffer, (GLenum target, GLuint framebuffer)) \
    X(void, glBindBuffer, (GLenum target, GLuint buffer)) \
    X(void, glBindSampler, (GLuint unit, GLuint sampler)) \
    X(void, glDrawArrays, (GLenum mode, GLint first, GLsizei count)) \
    X(void, glReadPixels, (GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, void *pixels))

/* GL entry points use the platform's APIENTRY convention: __stdcall on 32-bit x86 Windows, the
 * default calling convention everywhere else. */
#if defined(_WIN32) && !defined(_WIN64)
#define GLP_APIENTRY __stdcall
#else
#define GLP_APIENTRY
#endif

#define GLP_DECLARE(ret, name, args) typedef ret (GLP_APIENTRY *Pfn_##name) args;
GLP_FUNCS(GLP_DECLARE)
#undef GLP_DECLARE

static struct {
#define GLP_FIELD(ret, name, args) Pfn_##name name;
    GLP_FUNCS(GLP_FIELD)
#undef GLP_FIELD
} s_gl;

static GLuint s_program, s_vao, s_texture;
static GlPresentApi s_api;
static int s_tex_w, s_tex_h;
static char s_version[128], s_renderer[128];

/* ---- shaders ---- */

/* Four vertices make the destination rectangle, which the viewport places: vertex i is the
 * corner (i & 1, i >> 1) of the unit square. The texture's row 0 is the frame's top row, and
 * the window's y grows upward, so the vertical texture coordinate is flipped here, once. */
static const char k_vertex_body[] =
    "out vec2 uv;\n"
    "void main() {\n"
    "    vec2 corner = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));\n"
    "    uv = vec2(corner.x, 1.0 - corner.y);\n"
    "    gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

static const char k_fragment_body[] =
    "in vec2 uv;\n"
    "uniform sampler2D frame;\n"
    "out vec4 colour;\n"
    "void main() { colour = vec4(texture(frame, uv).rgb, 1.0); }\n";

static void why_set(char *why, size_t cap, const char *fmt, const char *a, const char *b) {
    if (why && cap) snprintf(why, cap, fmt, a ? a : "", b ? b : "");
}

static GLuint glp_shader(GLenum type, const char *preamble, const char *body, char *why, size_t cap) {
    GLuint shader = s_gl.glCreateShader(type);
    if (!shader) { why_set(why, cap, "the driver made no %s shader%s", type == GLP_VERTEX_SHADER ? "vertex" : "fragment", ""); return 0; }
    const GLchar *parts[2] = { preamble, body };
    s_gl.glShaderSource(shader, 2, parts, NULL);
    s_gl.glCompileShader(shader);
    GLint ok = 0;
    s_gl.glGetShaderiv(shader, GLP_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[256] = "";
        s_gl.glGetShaderInfoLog(shader, (GLsizei)sizeof log, NULL, log);
        why_set(why, cap, "the driver refused the %s shader: %s",
                type == GLP_VERTEX_SHADER ? "vertex" : "fragment", log);
        s_gl.glDeleteShader(shader);
        return 0;
    }
    return shader;
}

void gl_present_shutdown(void) {
    if (s_gl.glDeleteProgram && s_program) s_gl.glDeleteProgram(s_program);
    if (s_gl.glDeleteVertexArrays && s_vao) s_gl.glDeleteVertexArrays(1, &s_vao);
    if (s_gl.glDeleteTextures && s_texture) s_gl.glDeleteTextures(1, &s_texture);
    s_program = s_vao = s_texture = 0u;
    s_tex_w = s_tex_h = 0;
    s_version[0] = s_renderer[0] = '\0';
    memset(&s_gl, 0, sizeof s_gl);
}

int gl_present_init(GlPresentApi api, GlPresentLoader load, char *why, size_t why_cap) {
    gl_present_shutdown();
    if (!load) { why_set(why, why_cap, "no function loader%s%s", NULL, NULL); return 0; }
    /* GL_VERSION is NULL when no context is current on this thread. Asking first names that
     * cause, where a loader would otherwise report the first function it cannot find. */
    s_gl.glGetString = (Pfn_glGetString)load("glGetString");
    /* A WGL loader finds nothing while no context is current, so this names both causes. */
    if (!s_gl.glGetString) {
        why_set(why, why_cap, "the loader has no %s: no OpenGL context is current on this thread, or the driver has none%s",
                "glGetString", NULL);
        return 0;
    }
    if (!s_gl.glGetString(GLP_VERSION)) {
        why_set(why, why_cap, "no OpenGL context is current on this thread%s%s", NULL, NULL);
        memset(&s_gl, 0, sizeof s_gl);
        return 0;
    }
#define GLP_LOAD(ret, name, args) \
    s_gl.name = (Pfn_##name)load(#name); \
    if (!s_gl.name) { why_set(why, why_cap, "the context has no %s%s", #name, NULL); memset(&s_gl, 0, sizeof s_gl); return 0; }
    GLP_FUNCS(GLP_LOAD)
#undef GLP_LOAD
    const GLubyte *version = s_gl.glGetString(GLP_VERSION);
    const GLubyte *renderer = s_gl.glGetString(GLP_RENDERER);
    snprintf(s_version, sizeof s_version, "%s", version ? (const char *)version : "");
    snprintf(s_renderer, sizeof s_renderer, "%s", renderer ? (const char *)renderer : "");
    /* An ES context's version string starts "OpenGL ES"; a desktop one does not. */
    const int is_es = strncmp(s_version, "OpenGL ES", 9) == 0;
    GLint major = 0, minor = 0;
    s_gl.glGetIntegerv(GLP_MAJOR_VERSION, &major);
    s_gl.glGetIntegerv(GLP_MINOR_VERSION, &minor);
    const int want_major = 3, want_minor = api == GL_PRESENT_ES_30 ? 0 : 3;
    if (is_es != (api == GL_PRESENT_ES_30) || major < want_major ||
        (major == want_major && minor < want_minor)) {
        why_set(why, why_cap, "the context is %s, not the asked %s", s_version,
                api == GL_PRESENT_ES_30 ? "OpenGL ES 3.0" : "OpenGL 3.3 core");
        gl_present_shutdown();
        return 0;
    }
    const char *preamble = api == GL_PRESENT_ES_30 ? "#version 300 es\nprecision highp float;\n"
                                                   : "#version 330 core\n";
    GLuint vs = glp_shader(GLP_VERTEX_SHADER, preamble, k_vertex_body, why, why_cap);
    GLuint fs = vs ? glp_shader(GLP_FRAGMENT_SHADER, preamble, k_fragment_body, why, why_cap) : 0u;
    if (!vs || !fs) {
        if (vs) s_gl.glDeleteShader(vs);
        gl_present_shutdown();
        return 0;
    }
    s_program = s_gl.glCreateProgram();
    s_gl.glAttachShader(s_program, vs);
    s_gl.glAttachShader(s_program, fs);
    s_gl.glLinkProgram(s_program);
    s_gl.glDeleteShader(vs);
    s_gl.glDeleteShader(fs);
    GLint linked = 0;
    s_gl.glGetProgramiv(s_program, GLP_LINK_STATUS, &linked);
    if (!linked) {
        char log[256] = "";
        s_gl.glGetProgramInfoLog(s_program, (GLsizei)sizeof log, NULL, log);
        why_set(why, why_cap, "the driver did not link the program: %s%s", log, NULL);
        gl_present_shutdown();
        return 0;
    }
    s_gl.glUseProgram(s_program);
    s_gl.glUniform1i(s_gl.glGetUniformLocation(s_program, "frame"), 0);
    /* A core profile draws nothing without a vertex array object, even one with no attributes. */
    s_gl.glGenVertexArrays(1, &s_vao);
    s_gl.glGenTextures(1, &s_texture);
    if (s_gl.glGetError() != GLP_NO_ERROR) {
        why_set(why, why_cap, "GL reported an error while the presenter was set up%s%s", NULL, NULL);
        gl_present_shutdown();
        return 0;
    }
    s_api = api;
    return 1;
}

const char *gl_present_version(void) { return s_version; }
const char *gl_present_renderer(void) { return s_renderer; }

int gl_present_frame(const uint8_t *rgba, int srcw, int srch, size_t pitch,
                     const GlPresentRect *dst, int dw, int dh) {
    if (!s_program || !rgba || !dst || srcw <= 0 || srch <= 0 || dw <= 0 || dh <= 0) return 0;
    if (pitch < (size_t)srcw * 4u || pitch % 4u != 0u) return 0;
    if (dst->w < 0 || dst->h < 0 || dst->x < 0 || dst->y < 0 ||
        dst->x > dw - dst->w || dst->y > dh - dst->h)
        return 0;
    s_gl.glBindFramebuffer(GLP_FRAMEBUFFER, 0u);
    /* The host's own dithering would change the frame's bytes; the GE has dithered already. The
     * rest is state another user of the context may have left set, each of which would drop or
     * change pixels (gl_present.h lists what the presenter does not reset). */
    s_gl.glDisable(GLP_DITHER);
    s_gl.glDisable(GLP_BLEND);
    s_gl.glDisable(GLP_DEPTH_TEST);
    s_gl.glDisable(GLP_STENCIL_TEST);
    s_gl.glDisable(GLP_SCISSOR_TEST);
    s_gl.glDisable(GLP_CULL_FACE);
    s_gl.glDisable(GLP_RASTERIZER_DISCARD);
    /* OpenGL ES 3.0 has no switch for sRGB writes (gl_present.h). */
    if (s_api == GL_PRESENT_DESKTOP_33) s_gl.glDisable(GLP_FRAMEBUFFER_SRGB);
    s_gl.glColorMask(1u, 1u, 1u, 1u);
    s_gl.glViewport(0, 0, dw, dh);
    s_gl.glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    s_gl.glClear(GLP_COLOR_BUFFER_BIT);
    if (dst->w > 0 && dst->h > 0) {
        s_gl.glActiveTexture(GLP_TEXTURE0);
        s_gl.glBindTexture(GLP_TEXTURE_2D, s_texture);
        /* A sampler object on unit 0 would override the filter set below; a bound unpack
         * buffer would turn `rgba` into an offset into it. */
        s_gl.glBindSampler(0u, 0u);
        s_gl.glBindBuffer(GLP_PIXEL_UNPACK_BUFFER, 0u);
        s_gl.glPixelStorei(GLP_UNPACK_SKIP_ROWS, 0);
        s_gl.glPixelStorei(GLP_UNPACK_SKIP_PIXELS, 0);
        s_gl.glPixelStorei(GLP_UNPACK_ALIGNMENT, 4);
        s_gl.glPixelStorei(GLP_UNPACK_ROW_LENGTH, (GLint)(pitch / 4u));
        if (srcw != s_tex_w || srch != s_tex_h) {
            s_gl.glTexImage2D(GLP_TEXTURE_2D, 0, (GLint)GLP_RGBA8, srcw, srch, 0, GLP_RGBA,
                              GLP_UNSIGNED_BYTE, NULL);
            s_tex_w = srcw;
            s_tex_h = srch;
        }
        /* glTexSubImage2D is not in the subset: a full upload through glTexImage2D replaces it,
         * and keeps one entry point for the first and every later frame. */
        s_gl.glTexImage2D(GLP_TEXTURE_2D, 0, (GLint)GLP_RGBA8, srcw, srch, 0, GLP_RGBA,
                          GLP_UNSIGNED_BYTE, rgba);
        s_gl.glPixelStorei(GLP_UNPACK_ROW_LENGTH, 0);
        const GLint filter = dst->nearest ? (GLint)GLP_NEAREST : (GLint)GLP_LINEAR;
        s_gl.glTexParameteri(GLP_TEXTURE_2D, GLP_TEXTURE_MIN_FILTER, filter);
        s_gl.glTexParameteri(GLP_TEXTURE_2D, GLP_TEXTURE_MAG_FILTER, filter);
        s_gl.glTexParameteri(GLP_TEXTURE_2D, GLP_TEXTURE_WRAP_S, (GLint)GLP_CLAMP_TO_EDGE);
        s_gl.glTexParameteri(GLP_TEXTURE_2D, GLP_TEXTURE_WRAP_T, (GLint)GLP_CLAMP_TO_EDGE);
        /* The rectangle is given from the top-left; GL's viewport counts from the bottom-left. */
        s_gl.glViewport(dst->x, dh - dst->y - dst->h, dst->w, dst->h);
        s_gl.glUseProgram(s_program);
        s_gl.glBindVertexArray(s_vao);
        s_gl.glDrawArrays(GLP_TRIANGLE_STRIP, 0, 4);
        s_gl.glBindVertexArray(0u);
    }
    return s_gl.glGetError() == GLP_NO_ERROR;
}

int gl_present_read(uint8_t *rgba, int w, int h) {
    if (!s_program || !rgba || w <= 0 || h <= 0) return 0;
    const size_t row = (size_t)w * 4u;
    uint8_t *tmp = (uint8_t *)malloc(row);
    if (!tmp) return 0;
    s_gl.glBindFramebuffer(GLP_FRAMEBUFFER, 0u);
    /* Tightly packed rows into `rgba` itself, whatever pack state another user left set. */
    s_gl.glBindBuffer(GLP_PIXEL_PACK_BUFFER, 0u);
    s_gl.glPixelStorei(GLP_PACK_ROW_LENGTH, 0);
    s_gl.glPixelStorei(GLP_PACK_SKIP_ROWS, 0);
    s_gl.glPixelStorei(GLP_PACK_SKIP_PIXELS, 0);
    s_gl.glPixelStorei(GLP_PACK_ALIGNMENT, 4);
    s_gl.glReadPixels(0, 0, w, h, GLP_RGBA, GLP_UNSIGNED_BYTE, rgba);
    /* glReadPixels returns the bottom row first; the frame's row 0 is its top. */
    for (int y = 0; y < h / 2; y++) {
        uint8_t *a = rgba + (size_t)y * row, *b = rgba + (size_t)(h - 1 - y) * row;
        memcpy(tmp, a, row);
        memcpy(a, b, row);
        memcpy(b, tmp, row);
    }
    free(tmp);
    return s_gl.glGetError() == GLP_NO_ERROR;
}
