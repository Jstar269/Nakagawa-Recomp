/* SPDX-License-Identifier: GPL-3.0-or-later */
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

/* The projection override's bounds in degrees of horizontal field of view; 0 is off. */
#define NK_EXPERIMENTAL_FOV_MIN 85u
#define NK_EXPERIMENTAL_FOV_MAX 120u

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

/* Guest memory as the caller sees it. The runtime passes span checks and MEM_R/MEM_W; a test
   passes a synthetic memory. Every read and write below goes through these, after the span check. */
typedef struct {
    bool (*readable)(void *user, uint32_t address, uint32_t width);
    bool (*writable)(void *user, uint32_t address, uint32_t width);
    uint32_t (*read)(void *user, uint32_t address, uint32_t width);
    void (*write)(void *user, uint32_t address, uint32_t width, uint32_t value);
    void *user;
} NkExperimentalGuestIo;

/* The player's switches for the package's items. Each is off unless the profile turns it on,
   and none applies unless ace is true (an Ace launch). */
typedef struct {
    bool ace;
    bool disable_lock_on;
    bool reduce_recoil;
    uint8_t recoil_reduction; /* percent, 0..100 */
} NkExperimentalSwitches;

/* Reads the declaration at path. It loads only when ace is true and the build recorded an
   Experimental package (sr_experimental_package_expect): the file's SHA-256 must be the
   declaration the build was made with, and its executable_sha256 the executable codegen
   translated. Every guest_symbols address must be a declared access, every direct field a
   declared access of its width and direction, and every indirect field's base a declared
   4-byte read. False leaves a reason in why. */
bool nk_experimental_package_load(const char *path, const char *executable_sha256,
                                  const char *declaration_sha256, bool ace,
                                  NkExperimentalPackage *out);
bool nk_experimental_package_symbol(const NkExperimentalPackage *pkg, const char *name,
                                    uint32_t *out_address);
bool nk_experimental_package_value(const NkExperimentalPackage *pkg, const char *name,
                                   uint32_t *out_value);
bool nk_experimental_package_capability(const NkExperimentalPackage *pkg, const char *name);
/* True only for an address, width and direction the package declares in guest_addresses or
   frame_input_writes. */
bool nk_experimental_package_access_ok(const NkExperimentalPackage *pkg,
                                       uint32_t address, uint32_t width, bool write);
/* Resolves a declared field for one access of its own width and direction. A direct field is
   at its declared address. An indirect field is at its offset from the object its base pointer
   names now: the pointer is read through io, and the field must lie wholly in PSP RAM. The
   resolved span must also be readable (or writable) through io. */
bool nk_experimental_package_resolve(const NkExperimentalPackage *pkg, const char *name,
                                     uint32_t width, bool write,
                                     const NkExperimentalGuestIo *io, uint32_t *out_address);
bool nk_experimental_package_read(const NkExperimentalPackage *pkg, const char *name,
                                  uint32_t width, const NkExperimentalGuestIo *io,
                                  uint32_t *out_value);
bool nk_experimental_package_write(const NkExperimentalPackage *pkg, const char *name,
                                   uint32_t width, const NkExperimentalGuestIo *io,
                                   uint32_t value);
/* The camera object the package's camera fields name, or 0 when the guest is not in a state
   that takes camera input. */
uint32_t nk_experimental_package_camera(const NkExperimentalPackage *pkg,
                                        const NkExperimentalGuestIo *io);
/* Turns the camera named target by a mouse movement (native_aiming). False when nothing changed. */
bool nk_experimental_package_mouse_look(const NkExperimentalPackage *pkg,
                                        const NkExperimentalGuestIo *io, uint32_t target,
                                        float x, float y, int sensitivity,
                                        bool invert_x, bool invert_y);
/* The value a host_value site's load gives the game. It is value unchanged unless the package
   is loaded, the run is an Ace launch and the handler's own switch is on. */
uint32_t nk_experimental_package_host_value(const NkExperimentalPackage *pkg,
                                            const char *handler, uint32_t value,
                                            uint32_t object,
                                            const NkExperimentalSwitches *switches,
                                            const NkExperimentalGuestIo *io);
/* The menu keys the package names (menu_shortcuts) as host key names, "a" to "z". */
bool nk_experimental_package_menu_key_names(const NkExperimentalPackage *pkg,
                                            char back[2], char confirm[2]);
/* Scales the x row (elements 0, 4, 8, 12) of a perspective projection so the horizontal field
   of view is fov degrees. fov 0, or outside NK_EXPERIMENTAL_FOV_MIN..MAX, or not wider than
   stock, changes nothing. */
void nk_experimental_projection_widen(float proj[16], unsigned fov);
#endif
