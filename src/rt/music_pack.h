/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef SR_MUSIC_PACK_H
#define SR_MUSIC_PACK_H

#include <stddef.h>
#include <stdint.h>

#if !defined(__3DS__) && !defined(SR_LITE_PROFILE)
int sr_music_enabled(void);
void sr_music_release(unsigned id);
void sr_music_track(unsigned id, uint32_t codec, int length, int start, int end,
                    uint32_t address, uint32_t bytes);
const int16_t *sr_music_samples(unsigned id, int position, int frames, int channels);
#ifdef SR_HLE_THREAD_SELFTEST
/* Zero on refusal, otherwise one plus the loop end. */
int sr_music_test_load(const char *key);
unsigned sr_music_test_wait(int pause);
void sr_music_test_budget(size_t bytes);
#endif
#endif
#endif
