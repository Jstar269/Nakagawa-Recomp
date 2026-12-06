/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef EXPERIMENTAL_PACKAGE_H
#define EXPERIMENTAL_PACKAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "recomp.h"

#define NK_EXPERIMENTAL_SYMBOL_MAX 64
#define NK_EXPERIMENTAL_SYMBOL_COUNT_MAX 32
#define NK_EXPERIMENTAL_VALUE_COUNT_MAX 32
#define NK_EXPERIMENTAL_REQUIRED_READ_MAX 32
#define NK_EXPERIMENTAL_REQUIRED_WRITE_MAX 32

typedef struct {
    char name[NK_EXPERIMENTAL_SYMBOL_MAX];
    uint32_t address;
} NkExperimentalGuestSymbol;

typedef struct {
    char name[NK_EXPERIMENTAL_SYMBOL_MAX];
    char base[NK_EXPERIMENTAL_SYMBOL_MAX];
    uint32_t offset;
    uint32_t width;
    bool writable;
    bool indirect;
} NkExperimentalGuestField;

typedef struct {
    char name[NK_EXPERIMENTAL_SYMBOL_MAX];
    uint32_t value;
} NkExperimentalGuestValue;

typedef struct {
    uint32_t address;
    uint32_t width;
    bool writable;
} NkExperimentalGuestAccess;

typedef struct {
    bool loaded;
    const char *why;
    char digest[65];
    uint32_t symbol_count;
    NkExperimentalGuestSymbol symbols[NK_EXPERIMENTAL_SYMBOL_COUNT_MAX];
    uint32_t field_count;
    NkExperimentalGuestField fields[NK_EXPERIMENTAL_VALUE_COUNT_MAX];
    uint32_t value_count;
    NkExperimentalGuestValue values[NK_EXPERIMENTAL_VALUE_COUNT_MAX];
    uint32_t capability_count;
    char capabilities[16][NK_EXPERIMENTAL_SYMBOL_MAX];
    uint32_t access_count;
    NkExperimentalGuestAccess accesses[NK_EXPERIMENTAL_REQUIRED_READ_MAX +
                                       NK_EXPERIMENTAL_REQUIRED_WRITE_MAX];
} NkExperimentalPackage;

/* Reads and validates the Experimental package's executable pin and declared
   guest accesses against the loaded image. False leaves a reason in why. */
bool nk_experimental_package_load(const char *path, uint32_t image_base,
                                  const uint8_t *image, size_t image_size,
                                  NkExperimentalPackage *out);
bool nk_experimental_package_load_pin_digest(const char *path, uint32_t image_base,
                                             const char *expected_digest,
                                             NkExperimentalPackage *out);
bool nk_experimental_package_symbol(const NkExperimentalPackage *pkg, const char *name,
                                    uint32_t *out_address);
bool nk_experimental_package_value(const NkExperimentalPackage *pkg, const char *name,
                                   uint32_t *out_value);
/* Resolves a declared field. An indirect field is at an offset from the object a
   declared pointer names; a direct field is at an offset from the symbol itself.
   Every field access still has to pass access_ok. */
bool nk_experimental_package_field(const NkExperimentalPackage *pkg, const char *name,
                                   uint32_t object, uint32_t *out_address,
                                   uint32_t *out_width, bool write);
/* The field's base symbol, for a caller that must read the object a pointer names. */
bool nk_experimental_package_field_base(const NkExperimentalPackage *pkg, const char *name,
                                        const char **out_base, bool *out_indirect);
/* Checks a field by name and the object the caller resolved, so a pointer-based field
   is authorized only at that object's address. */
bool nk_experimental_package_field_access_ok(const NkExperimentalPackage *pkg,
                                             const char *name, uint32_t object,
                                             uint32_t width, bool write);
bool nk_experimental_package_capability(const NkExperimentalPackage *pkg, const char *name);
bool nk_experimental_package_access_ok(const NkExperimentalPackage *pkg,
                                       uint32_t address, uint32_t width, bool write);
#endif
