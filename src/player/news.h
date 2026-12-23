/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NK_NEWS_H
#define NK_NEWS_H

#include "package_builder.h"

/* Show news in Settings > Online and developer, off by default. Only on About
 * or Refresh, with no device, player or game information in the request. */
#define NK_NEWS_HOST "raw.githubusercontent.com"
#define NK_NEWS_URL "https://" NK_NEWS_HOST "/Jstar269/nakagawa-recomp/main/assets/news.json"
#define NK_NEWS_USER_AGENT "NakagawaRecomp/News"
#define NK_NEWS_MAX_BYTES (16u * 1024u)
#define NK_NEWS_MAX_ITEMS 5u

typedef struct {
    char date[11];
    char title[81];
    char text[281];
    char link[201];
} NkNewsItem;

typedef struct {
    size_t count;
    NkNewsItem items[NK_NEWS_MAX_ITEMS];
} NkNewsFeed;

typedef enum {
    NK_NEWS_IDLE, NK_NEWS_LOADING, NK_NEWS_READY, NK_NEWS_FAILED
} NkNewsState;

typedef enum {
    NK_NEWS_OK,
    NK_NEWS_INVALID,
    NK_NEWS_VERSION,
    NK_NEWS_TOO_LARGE,
    NK_NEWS_TRUNCATED,
    NK_NEWS_NOT_REACHED,
    NK_NEWS_REDIRECT_REFUSED,
    NK_NEWS_HTTP_STATUS
} NkNewsStatus;

const char *nk_news_status_name(NkNewsStatus status);
bool nk_news_link_allowed(const char *url);

/* Both leave out unchanged on failure. A NULL transport selects the native
 * GET with a fixed user agent. An injected transport receives ctx unchanged. */
NkNewsStatus nk_news_parse(const char *text, size_t size, NkNewsFeed *out,
                           char *error, size_t error_size);
NkNewsStatus nk_news_fetch(PackageHttpOpen transport, void *ctx, NkNewsFeed *out,
                           char *error, size_t error_size);

#endif
