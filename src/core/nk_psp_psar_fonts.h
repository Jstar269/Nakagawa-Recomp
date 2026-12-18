/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 the Nakagawa Recomp authors */
#ifndef NK_PSP_PSAR_FONTS_H
#define NK_PSP_PSAR_FONTS_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    unsigned count;
    const char *status;
    char message[256];
} NkPsarFontResult;

/* Experimental. Only on explicit request, from an added disc image or loose
 * updater PBP. A NULL root selects the platform data folder. Partial imports
 * are successful only when at least one validated font reached the cache. */
bool nk_psp_import_fonts(const char *input_path, bool disc, const char *data_root,
                         NkPsarFontResult *result);

#ifdef __cplusplus
}
#endif
#endif
