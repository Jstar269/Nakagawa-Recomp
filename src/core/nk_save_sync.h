/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NK_SAVE_SYNC_H
#define NK_SAVE_SYNC_H

#include "nk_memstick_layout.h"
#include "nk_shared_helpers.h"

#define NK_SYNC_DEFAULT "Device 1"
#define NK_SYNC_LABEL 33 /* the launcher's name editor, including NUL */
#define NK_SYNC_KEEP 5   /* as many as the default Before play history */
#define NK_SYNC_SAVES NK_MEMSTICK_CLAIMS_MAX_SAVE_FOLDERS

typedef char NkSyncName[NK_SAVEDATA_EVENT_NAME_MAX];
typedef char NkSyncId[65]; /* SHA-256 in hex */
typedef struct {
    NkSyncName names[NK_SYNC_SAVES];
    size_t count;
} NkSyncList;

typedef struct {
    NkSyncId content, id, parent, other;
    char device[NK_SYNC_LABEL], title[128], detail[128]; /* two lines from PARAM.SFO */
    int64_t date;
} NkSyncVersion;

typedef enum {
    NK_SYNC_SAME, NK_SYNC_SEND, NK_SYNC_FETCH, NK_SYNC_MISSING, NK_SYNC_CONFLICT
} NkSyncAction;

typedef struct {
    NkSyncAction action;
    bool folder_pair; /* two folder versions and no local save yet */
    NkSyncName game, save;
    NkSyncVersion here, there;
    NkSyncId base, history;
} NkSyncPlan;

/* The caller supplies the shared stick lock and a private staging area.
   install checks the live and staged copies again under the stick lock. */
typedef struct {
    const char *folder, *device, *game, *state, *lock, *stage;
    void *context;
    bool (*stop)(void *);
    bool (*install)(void *, const NkSyncPlan *, const char *, const char *);
} NkSync;

bool nk_sync_device(const char *word);
const char *nk_sync_check_folder(const char *folder);
bool nk_sync_include(NkSyncList *list, const char *save);
const char *nk_sync_list(const NkSync *sync, NkSyncList *list);
const char *nk_sync_plan(const NkSync *sync, const char *save, const char *local, NkSyncPlan *plan);
/* NULL means success. Only an explicit choice resolves a conflict. */
const char *nk_sync_apply(const NkSync *sync, const char *local, const NkSyncPlan *plan,
                          NkSyncAction choice);
bool nk_sync_matches(const char *folder, const char *content);

#ifdef NK_SAVES_TEST_SEAMS
extern int nk_sync_interrupt;
#endif
#endif
