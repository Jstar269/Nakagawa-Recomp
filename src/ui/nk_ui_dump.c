/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#include "nk_ui_draw.h"

#include "nk_ui_waves.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static size_t nk_ui_dump_append(char *out, size_t cap, size_t used,
                                const char *format, ...) {
    va_list args;
    int needed;
    size_t available = used < cap ? cap - used : 0u;
    char *destination = out != NULL && available > 0u ? out + used : NULL;
    va_start(args, format);
    needed = vsnprintf(destination, available, format, args);
    va_end(args);
    if (needed < 0) {
        return used;
    }
    return used + (size_t)needed;
}

static size_t nk_ui_dump_append_text(char *out, size_t cap, size_t used,
                                     const char *text, size_t length) {
    size_t i;
    for (i = 0; i < length; ++i) {
        unsigned char value = (unsigned char)text[i];
        if (value == '\\' || value == '"') {
            used = nk_ui_dump_append(out, cap, used, "\\%c", (int)value);
        } else if (value == '\n') {
            used = nk_ui_dump_append(out, cap, used, "\\n");
        } else if (value == '\r') {
            used = nk_ui_dump_append(out, cap, used, "\\r");
        } else if (value == '\t') {
            used = nk_ui_dump_append(out, cap, used, "\\t");
        } else if (value < 0x20u || value == 0x7Fu) {
            used = nk_ui_dump_append(out, cap, used, "\\x%02X", (unsigned)value);
        } else {
            used = nk_ui_dump_append(out, cap, used, "%c", (int)value);
        }
    }
    return used;
}

static const char *nk_ui_dump_kind(int kind, uint32_t custom_kind) {
    switch (kind) {
    case NK_UI_DRAW_RECTANGLE: return "RECT";
    case NK_UI_DRAW_BORDER: return "BORDER";
    case NK_UI_DRAW_TEXT: return "TEXT";
    case NK_UI_DRAW_SCISSOR_START: return "CLIP+";
    case NK_UI_DRAW_SCISSOR_END: return "CLIP-";
    case NK_UI_DRAW_CUSTOM:
        return custom_kind == NK_UI_CUSTOM_WAVES ? "WAVES"
             : custom_kind == NK_UI_CUSTOM_IMAGE ? "IMAGE" : "CUSTOM";
    default: return "NONE";
    }
}

size_t nk_ui_dump_draw_list(const NkUiDrawList *list, char *out, size_t cap) {
    size_t used = 0u;
    uint32_t i;
    if (cap > 0u && out != NULL) {
        out[0] = '\0';
    }
    if (list == NULL) {
        return 0u;
    }
    for (i = 0; i < list->ncmd; ++i) {
        const NkUiDrawCmd *command = &list->cmd[i];
        const char *text = "";
        size_t text_length = 0u;
        char image_size[32];
        if (command->kind == NK_UI_DRAW_CUSTOM && command->custom_kind == NK_UI_CUSTOM_IMAGE &&
            command->custom != NULL) {
            /* The image's size stands in for its pixels, which are not dumped. */
            const NkUiImage *image = (const NkUiImage *)command->custom;
            int n = snprintf(image_size, sizeof(image_size), "%ux%u",
                             (unsigned)image->width, (unsigned)image->height);
            text = image_size;
            text_length = n > 0 && (size_t)n < sizeof(image_size) ? (size_t)n : 0u;
        }
        if (command->kind == NK_UI_DRAW_TEXT && command->custom != NULL) {
            const NkUiTextRun *run = (const NkUiTextRun *)command->custom;
            text = run->text != NULL ? run->text : "";
            text_length = run->length;
        }
        used = nk_ui_dump_append(out, cap, used,
            "%08X %s %d %d %d %d %08X \"",
            command->element_id, nk_ui_dump_kind(command->kind, command->custom_kind),
            command->bounds[0], command->bounds[1], command->bounds[2],
            command->bounds[3], command->rgba_pm);
        used = nk_ui_dump_append_text(out, cap, used, text, text_length);
        used = nk_ui_dump_append(out, cap, used, "\"\n");
    }
    if (out != NULL && cap > 0u) {
        size_t end = used < cap ? used : cap - 1u;
        out[end] = '\0';
    }
    return used;
}

/* FNV-1a over 32-bit words: a list is hashed every frame the launcher wakes, so a word
   at a time, not a byte. */
#define NK_UI_DIGEST_BASIS UINT64_C(1469598103934665603)
#define NK_UI_DIGEST_PRIME UINT64_C(1099511628211)

static uint64_t nk_ui_digest_u32(uint64_t hash, uint32_t value) {
    return (hash ^ value) * NK_UI_DIGEST_PRIME;
}

static uint64_t nk_ui_digest_float(uint64_t hash, float value) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    return nk_ui_digest_u32(hash, bits);
}

static uint64_t nk_ui_digest_u64(uint64_t hash, uint64_t value) {
    hash = nk_ui_digest_u32(hash, (uint32_t)value);
    return nk_ui_digest_u32(hash, (uint32_t)(value >> 32));
}

static uint64_t nk_ui_digest_double(uint64_t hash, double value) {
    uint64_t bits;
    memcpy(&bits, &value, sizeof(bits));
    return nk_ui_digest_u64(hash, bits);
}

static uint64_t nk_ui_digest_bytes(uint64_t hash, const char *bytes, size_t length) {
    size_t i;
    hash = nk_ui_digest_u64(hash, (uint64_t)length);
    for (i = 0u; i < length; ++i) {
        hash = nk_ui_digest_u32(hash, (unsigned char)bytes[i]);
    }
    return hash;
}

/* What a custom command draws, field by field (a struct's padding is not hashed). */
static uint64_t nk_ui_digest_custom(uint64_t hash, const NkUiDrawCmd *command) {
    if (command->custom == NULL) return nk_ui_digest_u32(hash, 0u);
    if (command->kind == NK_UI_DRAW_TEXT) {
        const NkUiTextRun *run = (const NkUiTextRun *)command->custom;
        hash = nk_ui_digest_float(hash, run->bounds.x);
        hash = nk_ui_digest_float(hash, run->bounds.y);
        hash = nk_ui_digest_float(hash, run->bounds.w);
        hash = nk_ui_digest_float(hash, run->bounds.h);
        hash = nk_ui_digest_bytes(hash, run->text != NULL ? run->text : "",
                                  run->text != NULL ? run->length : 0u);
        hash = nk_ui_digest_u32(hash, (uint32_t)run->font);
        hash = nk_ui_digest_u32(hash, (uint32_t)run->size_px);
        hash = nk_ui_digest_float(hash, run->letter_spacing);
        return nk_ui_digest_u32(hash, run->center ? 1u : 0u);
    }
    if (command->kind != NK_UI_DRAW_CUSTOM) return hash;
    if (command->custom_kind == NK_UI_CUSTOM_IMAGE) {
        /* A new serial is taken whenever an image's pixels change (nk_ui_image.h). */
        const NkUiImage *image = (const NkUiImage *)command->custom;
        hash = nk_ui_digest_u64(hash, image->serial);
        hash = nk_ui_digest_u32(hash, image->width);
        return nk_ui_digest_u32(hash, image->height);
    }
    if (command->custom_kind == NK_UI_CUSTOM_WAVES) {
        const NkUiWavesCommand *waves = (const NkUiWavesCommand *)command->custom;
        size_t r;
        size_t k;
        for (r = 0u; r < NK_UI_WAVES_RIBBON_COUNT; ++r) {
            for (k = 0u; k < 3u; ++k) hash = nk_ui_digest_double(hash, waves->phase[r][k]);
            hash = nk_ui_digest_double(hash, waves->width_phase[r]);
            for (k = 0u; k < 4u; ++k) hash = nk_ui_digest_float(hash, waves->color_rgba[r][k]);
        }
        hash = nk_ui_digest_float(hash, waves->cap);
        hash = nk_ui_digest_float(hash, waves->width_px);
        return nk_ui_digest_float(hash, waves->height_px);
    }
    /* Another custom kind: no backend draws it (NkUiSdlrStats.custom_skipped), so only
       its place in the list counts. */
    return hash;
}

static uint64_t nk_ui_digest_vertex(uint64_t hash, const NkUiVertex *vertex) {
    hash = nk_ui_digest_float(hash, vertex->x);
    hash = nk_ui_digest_float(hash, vertex->y);
    hash = nk_ui_digest_float(hash, vertex->u);
    hash = nk_ui_digest_float(hash, vertex->v);
    return nk_ui_digest_u32(hash, vertex->rgba_pm);
}

uint64_t nk_ui_draw_command_digest(const NkUiDrawList *list, uint32_t index) {
    const NkUiDrawCmd *command = &list->cmd[index];
    uint64_t hash = NK_UI_DIGEST_BASIS;
    uint32_t i;
    hash = nk_ui_digest_u32(hash, (uint32_t)command->kind);
    hash = nk_ui_digest_u32(hash, command->texture);
    for (i = 0u; i < 4u; ++i) hash = nk_ui_digest_u32(hash, (uint32_t)command->clip[i]);
    hash = nk_ui_digest_u32(hash, command->custom_kind);
    for (i = 0u; i < 4u; ++i) hash = nk_ui_digest_u32(hash, (uint32_t)command->bounds[i]);
    hash = nk_ui_digest_u32(hash, command->rgba_pm);
    if (command->kind == NK_UI_DRAW_RECTANGLE || command->kind == NK_UI_DRAW_BORDER) {
        hash = nk_ui_digest_u32(hash, command->count);
        for (i = 0u; i < command->count; ++i) {
            hash = nk_ui_digest_vertex(hash, &list->v[list->idx[command->first + i]]);
        }
    }
    return nk_ui_digest_custom(hash, command);
}

uint64_t nk_ui_draw_list_digest(const NkUiDrawList *list) {
    uint64_t hash = NK_UI_DIGEST_BASIS;
    uint32_t i;
    if (list == NULL) return 0u;
    hash = nk_ui_digest_u32(hash, list->ncmd);
    hash = nk_ui_digest_u32(hash, list->nv);
    hash = nk_ui_digest_u32(hash, list->ni);
    for (i = 0u; i < list->ncmd; ++i) {
        const NkUiDrawCmd *command = &list->cmd[i];
        size_t k;
        hash = nk_ui_digest_u32(hash, (uint32_t)command->kind);
        hash = nk_ui_digest_u32(hash, command->texture);
        for (k = 0u; k < 4u; ++k) hash = nk_ui_digest_u32(hash, (uint32_t)command->clip[k]);
        hash = nk_ui_digest_u32(hash, command->first);
        hash = nk_ui_digest_u32(hash, command->count);
        hash = nk_ui_digest_u32(hash, command->custom_kind);
        hash = nk_ui_digest_u32(hash, command->element_id);
        for (k = 0u; k < 4u; ++k) hash = nk_ui_digest_u32(hash, (uint32_t)command->bounds[k]);
        hash = nk_ui_digest_u32(hash, command->rgba_pm);
        hash = nk_ui_digest_custom(hash, command);
    }
    for (i = 0u; i < list->nv; ++i) {
        hash = nk_ui_digest_vertex(hash, &list->v[i]);
    }
    for (i = 0u; i < list->ni; ++i) hash = nk_ui_digest_u32(hash, list->idx[i]);
    return hash;
}
