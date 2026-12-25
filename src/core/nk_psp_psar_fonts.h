/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 the Nakagawa Recomp authors */
#ifndef NK_PSP_PSAR_FONTS_H
#define NK_PSP_PSAR_FONTS_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The newest updater version the font reader takes (#5340). Refusals say it, and docs/SETUP.md and
 * docs/FAILURE_CODES.md must too (tools/lint_docs.py). Newer updaters are #5341. */
#define NK_PSAR_FONT_LAST_VERSION "3.52"

typedef struct {
    unsigned count;
    bool warning;
    const char *status;
    char message[256];
} NkPsarFontResult;

/* Experimental. Only on explicit request, from an added disc image or loose
 * updater PBP. A NULL root selects the platform data folder. Partial imports
 * are successful only when at least one validated font reached the cache.
 * False means zero committed fonts. On true, warning flags a problem after
 * cache publication (see message), even when all 18 fonts were installed. */
bool nk_psp_import_fonts(const char *input_path, bool disc, const char *data_root,
                         NkPsarFontResult *result);

#ifdef __cplusplus
}
#endif
#endif
