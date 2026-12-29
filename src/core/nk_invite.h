/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
#ifndef NK_INVITE_H
#define NK_INVITE_H

#include "nk_adhoc_relay.h"
#include "nk_nickname.h"

/* One fixed message. Even with every name and group byte escaped, v1 fits
 * in 512 bytes including the terminator. Android checks this before JNI. */
#define NK_INVITE_CAP 512
typedef struct {
    char disc[NK_RELAY_PRODUCT_LEN + 1];
    char build[2 * NK_ROOM_TAG_BUILD_LEN + 1];
    char server[NK_ADHOC_SERVER_MAX_LEN + 1];
    char room[NK_RELAY_GROUP_LEN + 1];
    char sender[NK_NICKNAME_MAX_BYTES + 1];
    bool home;
} NkInvite;

/* NULL on success, otherwise one reason. No lookup or connection. */
const char *nk_invite_parse(const char *link, NkInvite *out);
const char *nk_invite_write(const NkInvite *in, char out[NK_INVITE_CAP]);

#endif
