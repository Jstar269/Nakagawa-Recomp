/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-License-Identifier: MIT */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * Copyright (c) 2026 PSPRecomp contributors
 * Copyright (c) 2026 Yakumo contributors
 *
 * Reading a save that a PSP encrypted (#2577): the three encryption modes a data file can have, and
 * the hashes that go with them.
 *
 * The mode logic is translated from Yakumo (https://github.com/TeamGDB/Yakumo), revision
 * 0a506b81af44f4c70a3a197e81795891f5567968, profiles/mhp3rd/host/save_data/savedata_crypto.cpp and
 * savedata_crypto.hpp, under the MIT License, whose text is in nk_psp_savecrypt.c.
 *
 * Modified for this project: C, on this project's KIRK passes; every key comes from the KeyStore by
 * name and none is in these files; it only reads, and has no direction that encrypts or signs; each
 * length is checked first; it wipes its own copies of what it derives from keys.
 *
 * A file that ends inside a block follows PPSSPP (v2.0, 30ac244e064748164c2ea4a135a597761aa1ab63,
 * Core/Dialog/SavedataParam.cpp, EncryptData and DecryptData, GPL-2.0-or-later, Copyright (c) 2012-
 * PPSSPP Project): PPSSPP writes the header and as many bytes as the data has, and hashes the rest of
 * the last block as zeros.
 *
 * UNMEASURED on a PSP: which mode it picks for a save, and whether these three modes give back a save
 * that a PSP wrote. Both need a PSP and a save made on it; nothing here stands for that.
 */
#ifndef NK_PSP_SAVECRYPT_H
#define NK_PSP_SAVECRYPT_H

#include "nk_psp_crypto.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NK_SAVECRYPT_BLOCK 16u
/* A PSP puts this many bytes in front of the data of an encrypted file. */
#define NK_SAVECRYPT_HEADER 16u
/* PARAM.SFO's SAVEDATA_PARAMS entry, and what is where in it. */
#define NK_SAVECRYPT_PARAMS 128u
#define NK_SAVECRYPT_PARAMS_FLAG 0x00u
#define NK_SAVECRYPT_PARAMS_HASH_1 0x10u        /* mode 1's hash of the whole PARAM.SFO */
#define NK_SAVECRYPT_PARAMS_HASH_CONSOLE 0x20u  /* bound to one PSP: never checked here */
#define NK_SAVECRYPT_PARAMS_HASH_MODE 0x70u     /* mode 3's or 5's hash, made before the one at 0x10 */
/* No save comes near this: a PSP has 64 MiB of memory to load one into. */
#define NK_SAVECRYPT_FILE_MAX (64u * 1024u * 1024u)

/* The mode SAVEDATA_PARAMS's first byte names: 1, 3 or 5, or 0 for a byte that names none (0 itself is
 * a save that is not encrypted). */
int nk_savecrypt_mode(uint8_t flag);

/* Decrypt a whole data file, its header included, into out. *written is the file's size less the
 * header. Yakumo fills a file up to whole blocks with zeros and takes a PSP to do the same: then how long
 * the data was is not in it. PPSSPP's file ends where the data does.
 * game_key is the game's 16 bytes; mode 1 uses none and ignores it, modes 3 and 5 refuse NULL.
 * The size must be the header or more, at most NK_SAVECRYPT_FILE_MAX.
 * out may be file + NK_SAVECRYPT_HEADER, to decrypt in place, and must not overlap file otherwise.
 * Returns NK_PSP_OK or an NK_PSP_ERR_* code with ctx's message; then *written is 0 and out holds
 * nothing that was decrypted. A wrong key is not noticed here: check nk_savecrypt_check_file first. */
int nk_savecrypt_decrypt(NkPspCtx *ctx, int mode, const uint8_t *game_key, const uint8_t *file,
                         size_t file_size, uint8_t *out, size_t out_size, size_t *written);

/* Check a data file, still encrypted, against the hash PARAM.SFO's SAVEDATA_FILE_LIST keeps for it.
 * Returns NK_PSP_OK, NK_PSP_ERR_INTEGRITY when they differ (a changed file or a wrong game key), or
 * another NK_PSP_ERR_* code. */
int nk_savecrypt_check_file(NkPspCtx *ctx, int mode, const uint8_t *game_key, const uint8_t *file,
                            size_t file_size, const uint8_t hash[16]);

/* Check a whole PARAM.SFO, whose SAVEDATA_PARAMS value starts at params, against its own hashes. It
 * needs no game key. The hash bound to one PSP is part of what is hashed and is not checked itself.
 * The size must be whole blocks, at most NK_SAVECRYPT_FILE_MAX: how a PSP hashes another is not measured.
 * Returns as nk_savecrypt_check_file; NK_PSP_ERR_UNSUPPORTED for a flag that names no mode. */
int nk_savecrypt_check_sfo(NkPspCtx *ctx, const uint8_t *sfo, size_t sfo_size, size_t params);

#ifdef __cplusplus
}
#endif

#endif /* NK_PSP_SAVECRYPT_H */
