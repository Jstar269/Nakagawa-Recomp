/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#include "experimental_package.h"
#include "../core/nk_json.h"
#include "../core/nk_shared_helpers.h"
#include "vfpu_tables.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NK_EXPERIMENTAL_DECLARATION_MAX (256u * 1024u)
/* The PSP RAM a declaration may name (docs/ENHANCEMENT_CONTRACT.md section 5.2): the first
   32 MiB from SR_RAM_BASE, no extended RAM and no mirror. An indirect field must lie in it. */
#define NK_EXPERIMENTAL_RAM_SIZE 0x02000000u

static bool text_field(const NkJsonNode *obj, const char *key, const char **out) {
    const NkJsonNode *node = nk_json_obj_get(obj, key);
    if (!nk_json_is_string(node)) return false;
    *out = nk_json_get_string(node);
    return true;
}

static bool parse_hex32(const char *text, uint32_t *out) {
    uint32_t value = 0;
    if (!text || text[0] != '0' || text[1] != 'x' || !text[2]) return false;
    for (size_t i = 2; i < 10; ++i) {
        const char c = text[i];
        unsigned digit;
        if (c >= '0' && c <= '9') digit = (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') digit = (unsigned)(c - 'a') + 10u;
        else return false;
        value = (value << 4) | digit;
    }
    if (text[10]) return false;
    *out = value;
    return true;
}

static bool valid_symbol_name(const char *name) {
    if (!name || !*name || strlen(name) >= NK_EXPERIMENTAL_SYMBOL_MAX) return false;
    if (!((name[0] >= 'A' && name[0] <= 'Z') ||
          (name[0] >= 'a' && name[0] <= 'z') || name[0] == '_')) return false;
    for (size_t i = 1; name[i]; ++i) {
        const char c = name[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_')) return false;
    }
    return true;
}

static bool take_access(NkExperimentalPackage *out, const char *address_text,
                        const NkJsonNode *width_node, const char *access_text) {
    uint32_t address = 0, width = 0;
    if (out->access_count >= NK_EXPERIMENTAL_REQUIRED_READ_MAX +
                             NK_EXPERIMENTAL_REQUIRED_WRITE_MAX ||
        !parse_hex32(address_text, &address) ||
        !nk_json_get_uint32(width_node, &width) ||
        (width != 1u && width != 2u && width != 4u) ||
        (address & (width - 1u)) != 0u ||
        (strcmp(access_text, "read") != 0 && strcmp(access_text, "write") != 0)) {
        return false;
    }
    NkExperimentalGuestAccess *access = &out->accesses[out->access_count++];
    access->address = address;
    access->width = width;
    access->writable = strcmp(access_text, "write") == 0;
    return true;
}

static bool read_access_list(NkExperimentalPackage *out, const NkJsonNode *list,
                             bool writes_only) {
    if (!nk_json_is_array(list)) return false;
    for (size_t i = 0; i < nk_json_array_count(list); ++i) {
        const NkJsonNode *item = nk_json_array_get(list, i);
        const char *address = NULL, *access = NULL;
        if (!nk_json_is_object(item) ||
            !text_field(item, "address", &address) ||
            !text_field(item, "access", &access) ||
            (writes_only && strcmp(access, "write") != 0) ||
            !take_access(out, address, nk_json_obj_get(item, "width"), access)) {
            return false;
        }
    }
    return true;
}

static bool read_symbols(NkExperimentalPackage *out, const NkJsonNode *map) {
    if (!nk_json_is_object(map)) return false;
    for (size_t i = 0; i < map->u.obj.count; ++i) {
        const char *name = map->u.obj.members[i].key;
        const char *address_text = NULL;
        if (out->symbol_count >= NK_EXPERIMENTAL_SYMBOL_COUNT_MAX ||
            !valid_symbol_name(name) ||
            !text_field(map, name, &address_text)) {
            return false;
        }
        NkExperimentalGuestSymbol *symbol = &out->symbols[out->symbol_count++];
        snprintf(symbol->name, sizeof(symbol->name), "%s", name);
        if (!parse_hex32(address_text, &symbol->address)) return false;
    }
    return true;
}

static bool read_fields(NkExperimentalPackage *out, const NkJsonNode *map) {
    if (!nk_json_is_object(map)) return false;
    for (size_t i = 0; i < map->u.obj.count; ++i) {
        const char *name = map->u.obj.members[i].key;
        const NkJsonNode *item = nk_json_obj_get(map, name);
        const char *base = NULL, *access = NULL;
        uint32_t offset = 0, width = 0;
        bool indirect = false;
        if (out->field_count >= NK_EXPERIMENTAL_VALUE_COUNT_MAX ||
            !valid_symbol_name(name) || !nk_json_is_object(item) ||
            !text_field(item, "base", &base) || !valid_symbol_name(base) ||
            !nk_json_get_uint32(nk_json_obj_get(item, "offset"), &offset) ||
            !nk_json_get_uint32(nk_json_obj_get(item, "width"), &width) ||
            !text_field(item, "access", &access) ||
            !nk_json_get_bool(nk_json_obj_get(item, "indirect"), &indirect) ||
            (width != 1u && width != 2u && width != 4u) ||
            (offset & (width - 1u)) != 0u ||
            (strcmp(access, "read") != 0 && strcmp(access, "write") != 0)) {
            return false;
        }
        NkExperimentalGuestField *field = &out->fields[out->field_count++];
        snprintf(field->name, sizeof(field->name), "%s", name);
        snprintf(field->base, sizeof(field->base), "%s", base);
        field->offset = offset;
        field->width = width;
        field->writable = strcmp(access, "write") == 0;
        field->indirect = indirect;
    }
    return true;
}

static bool read_capabilities(NkExperimentalPackage *out, const NkJsonNode *list) {
    if (!nk_json_is_array(list)) return false;
    for (size_t i = 0; i < nk_json_array_count(list); ++i) {
        const char *name = nk_json_get_string(nk_json_array_get(list, i));
        if (!name || !valid_symbol_name(name) ||
            out->capability_count >= sizeof(out->capabilities) / sizeof(out->capabilities[0])) {
            return false;
        }
        snprintf(out->capabilities[out->capability_count++],
                 sizeof(out->capabilities[0]), "%s", name);
    }
    return true;
}

static bool read_values(NkExperimentalPackage *out, const NkJsonNode *map) {
    if (!nk_json_is_object(map)) return false;
    for (size_t i = 0; i < map->u.obj.count; ++i) {
        const char *name = map->u.obj.members[i].key;
        uint32_t value = 0;
        if (out->value_count >= NK_EXPERIMENTAL_VALUE_COUNT_MAX ||
            !valid_symbol_name(name) ||
            !nk_json_get_uint32(nk_json_obj_get(map, name), &value)) {
            return false;
        }
        NkExperimentalGuestValue *entry = &out->values[out->value_count++];
        snprintf(entry->name, sizeof(entry->name), "%s", name);
        entry->value = value;
    }
    return true;
}

static void hex_digest(const uint8_t hash[32], char out[65]) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; ++i) {
        out[i * 2] = hex[hash[i] >> 4];
        out[i * 2 + 1] = hex[hash[i] & 15u];
    }
    out[64] = '\0';
}

static bool valid_digest(const char *text) {
    if (!text || strlen(text) != 64) return false;
    for (size_t i = 0; i < 64; ++i) {
        const char c = text[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

static const NkExperimentalGuestAccess *declared_access(const NkExperimentalPackage *pkg,
                                                        uint32_t address, uint32_t width,
                                                        bool write) {
    for (uint32_t i = 0; i < pkg->access_count; ++i) {
        const NkExperimentalGuestAccess *access = &pkg->accesses[i];
        if (access->address == address && access->width == width && access->writable == write)
            return access;
    }
    return NULL;
}

static const NkExperimentalGuestSymbol *find_symbol(const NkExperimentalPackage *pkg,
                                                    const char *name) {
    for (uint32_t i = 0; i < pkg->symbol_count; ++i)
        if (strcmp(pkg->symbols[i].name, name) == 0) return &pkg->symbols[i];
    return NULL;
}

/* Each name a field or the code reads must be backed by the access list: the access list is
   what review reads, so nothing reaches guest memory that it does not name. */
static const char *check_declared(const NkExperimentalPackage *pkg) {
    for (uint32_t i = 0; i < pkg->symbol_count; ++i) {
        bool access_declared = false;
        for (uint32_t j = 0; j < pkg->access_count; ++j) {
            if (pkg->symbols[i].address == pkg->accesses[j].address) {
                access_declared = true;
                break;
            }
        }
        if (!access_declared) return "a guest symbol is not declared in the access list";
    }
    for (uint32_t i = 0; i < pkg->field_count; ++i) {
        const NkExperimentalGuestField *field = &pkg->fields[i];
        const NkExperimentalGuestSymbol *base = find_symbol(pkg, field->base);
        if (!base) return "a guest field names an undeclared base symbol";
        if (field->indirect) {
            if (!declared_access(pkg, base->address, 4u, false))
                return "an indirect guest field's pointer is not a declared 4-byte read";
        } else if (base->address > UINT32_MAX - field->offset ||
                   !declared_access(pkg, base->address + field->offset, field->width,
                                    field->writable)) {
            return "a direct guest field is not a declared access of its width and direction";
        }
    }
    return NULL;
}

bool nk_experimental_package_load(const char *path, const char *executable_sha256,
                                  const char *declaration_sha256, bool ace,
                                  NkExperimentalPackage *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    out->why = "not loaded";
    if (!ace) {
        out->why = "the Experimental package requires an Ace launch";
        return false;
    }
    if (!valid_digest(executable_sha256) || !valid_digest(declaration_sha256)) {
        out->why = "this build carries no Experimental package";
        return false;
    }
    if (!path || !path[0]) {
        out->why = "no Experimental package declaration was named";
        return false;
    }
    unsigned char *bytes = NULL;
    size_t size = 0;
    if (nk_read_file_bounded(path, NK_EXPERIMENTAL_DECLARATION_MAX, &bytes, &size) != NK_READ_FILE_OK) {
        out->why = "the declaration is unreadable";
        return false;
    }
    uint8_t hash[32];
    char actual[65];
    sr_vfpu_sha256(bytes, size, hash);
    hex_digest(hash, actual);
    if (strcmp(actual, declaration_sha256) != 0) {
        free(bytes);
        out->why = "the declaration is not the one this build was made with";
        return false;
    }
    char error[160] = "";
    NkJsonNode *root = nk_json_parse((const char *)bytes, size, error, sizeof(error));
    free(bytes);
    if (!root) {
        out->why = "the declaration is not valid JSON";
        return false;
    }
    const char *status = NULL, *category = NULL, *digest = NULL;
    if (!text_field(root, "status", &status) ||
        strcmp(status, "experimental") != 0 ||
        !text_field(root, "category", &category) ||
        strcmp(category, "guest_memory_code_hook") != 0 ||
        !text_field(root, "executable_sha256", &digest)) {
        out->why = "the declaration has no Experimental guest-memory category";
        nk_json_free(root);
        return false;
    }
    if (strcmp(executable_sha256, digest) != 0) {
        out->why = "the declaration names another executable";
        nk_json_free(root);
        return false;
    }
    const NkJsonNode *addresses = nk_json_obj_get(root, "guest_addresses");
    const NkJsonNode *writes = nk_json_obj_get(root, "frame_input_writes");
    const NkJsonNode *symbols = nk_json_obj_get(root, "guest_symbols");
    const NkJsonNode *fields = nk_json_obj_get(root, "guest_fields");
    const NkJsonNode *values = nk_json_obj_get(root, "guest_values");
    const NkJsonNode *capabilities = nk_json_obj_get(root, "capabilities");
    if ((addresses && !read_access_list(out, addresses, false)) ||
        (writes && !read_access_list(out, writes, true)) ||
        (symbols && !read_symbols(out, symbols)) ||
        (fields && !read_fields(out, fields)) ||
        (values && !read_values(out, values)) ||
        !read_capabilities(out, capabilities) ||
        out->access_count == 0 || out->symbol_count == 0) {
        out->why = "the declaration has malformed guest access or symbol data";
        nk_json_free(root);
        return false;
    }
    const char *undeclared = check_declared(out);
    if (undeclared) {
        out->why = undeclared;
        nk_json_free(root);
        return false;
    }
    out->loaded = true;
    out->why = "";
    snprintf(out->digest, sizeof(out->digest), "%s", digest);
    nk_json_free(root);
    return true;
}

bool nk_experimental_package_symbol(const NkExperimentalPackage *pkg, const char *name,
                                    uint32_t *out_address) {
    if (!pkg || !pkg->loaded || !name || !out_address) return false;
    const NkExperimentalGuestSymbol *symbol = find_symbol(pkg, name);
    if (!symbol) return false;
    *out_address = symbol->address;
    return true;
}

bool nk_experimental_package_value(const NkExperimentalPackage *pkg, const char *name,
                                   uint32_t *out_value) {
    if (!pkg || !pkg->loaded || !name || !out_value) return false;
    for (uint32_t i = 0; i < pkg->value_count; ++i) {
        if (strcmp(pkg->values[i].name, name) == 0) {
            *out_value = pkg->values[i].value;
            return true;
        }
    }
    return false;
}

bool nk_experimental_package_capability(const NkExperimentalPackage *pkg, const char *name) {
    if (!pkg || !pkg->loaded || !name) return false;
    for (uint32_t i = 0; i < pkg->capability_count; ++i)
        if (strcmp(pkg->capabilities[i], name) == 0) return true;
    return false;
}

bool nk_experimental_package_access_ok(const NkExperimentalPackage *pkg,
                                       uint32_t address, uint32_t width, bool write) {
    if (!pkg || !pkg->loaded) return false;
    return declared_access(pkg, address, width, write) != NULL;
}

static bool io_ready(const NkExperimentalGuestIo *io) {
    return io && io->readable && io->writable && io->read && io->write;
}

bool nk_experimental_package_resolve(const NkExperimentalPackage *pkg, const char *name,
                                     uint32_t width, bool write,
                                     const NkExperimentalGuestIo *io, uint32_t *out_address) {
    if (!pkg || !pkg->loaded || !name || !out_address || !io_ready(io)) return false;
    for (uint32_t i = 0; i < pkg->field_count; ++i) {
        const NkExperimentalGuestField *field = &pkg->fields[i];
        if (strcmp(field->name, name) != 0 || field->width != width || field->writable != write)
            continue;
        const NkExperimentalGuestSymbol *base = find_symbol(pkg, field->base);
        if (!base) return false;
        uint32_t address = 0;
        if (field->indirect) {
            /* The object is what the declared pointer holds now; nothing else can name it. */
            if (!declared_access(pkg, base->address, 4u, false) ||
                !io->readable(io->user, base->address, 4u))
                return false;
            const uint32_t object = io->read(io->user, base->address, 4u);
            if (!object || (object & 3u) || object > UINT32_MAX - field->offset) return false;
            address = object + field->offset;
            if (address < SR_RAM_BASE || address - SR_RAM_BASE > NK_EXPERIMENTAL_RAM_SIZE - width)
                return false;
        } else {
            if (base->address > UINT32_MAX - field->offset) return false;
            address = base->address + field->offset;
            if (!declared_access(pkg, address, width, write)) return false;
        }
        if (write ? !io->writable(io->user, address, width)
                  : !io->readable(io->user, address, width))
            return false;
        *out_address = address;
        return true;
    }
    return false;
}

bool nk_experimental_package_read(const NkExperimentalPackage *pkg, const char *name,
                                  uint32_t width, const NkExperimentalGuestIo *io,
                                  uint32_t *out_value) {
    uint32_t address = 0;
    if (!out_value || !nk_experimental_package_resolve(pkg, name, width, false, io, &address))
        return false;
    *out_value = io->read(io->user, address, width);
    return true;
}

bool nk_experimental_package_write(const NkExperimentalPackage *pkg, const char *name,
                                   uint32_t width, const NkExperimentalGuestIo *io,
                                   uint32_t value) {
    uint32_t address = 0;
    if (!nk_experimental_package_resolve(pkg, name, width, true, io, &address)) return false;
    io->write(io->user, address, width, value);
    return true;
}

uint32_t nk_experimental_package_camera(const NkExperimentalPackage *pkg,
                                        const NkExperimentalGuestIo *io) {
    uint32_t active = 0, menu = 0, excluded_mode = 0, marker_value = 0, tag_value = 0;
    uint32_t state = 0, mode = 0, camera = 0, marker = 0, tag = 0;
    if (!nk_experimental_package_value(pkg, "gameplay_active", &active) ||
        !nk_experimental_package_value(pkg, "gameplay_menu", &menu) ||
        !nk_experimental_package_value(pkg, "camera_mode_excluded", &excluded_mode) ||
        !nk_experimental_package_value(pkg, "camera_marker_value", &marker_value) ||
        !nk_experimental_package_value(pkg, "camera_tag_value", &tag_value) ||
        !nk_experimental_package_read(pkg, "gameplay_state_value", 2u, io, &state) ||
        !nk_experimental_package_read(pkg, "camera_state_value", 4u, io, &mode))
        return 0;
    if ((state != (uint16_t)active && state != (uint16_t)menu) || mode == excluded_mode) return 0;
    if (!nk_experimental_package_read(pkg, "camera_pointer_value", 4u, io, &camera) ||
        !camera || (camera & 3u) ||
        !nk_experimental_package_read(pkg, "camera_marker", 4u, io, &marker) ||
        !nk_experimental_package_read(pkg, "camera_tag", 4u, io, &tag) ||
        marker != marker_value || tag != tag_value)
        return 0;
    return camera;
}

static float bits_float(uint32_t bits) {
    float value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

static uint32_t float_bits(float value) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof bits);
    return bits;
}

/* The stock lens: a 55 degree vertical field of view on the 480x272 screen. */
static float stock_horizontal_tan(void) {
    return tanf(0.95993109f * 0.5f) * (480.0f / 272.0f);
}

bool nk_experimental_package_mouse_look(const NkExperimentalPackage *pkg,
                                        const NkExperimentalGuestIo *io, uint32_t target,
                                        float x, float y, int sensitivity,
                                        bool invert_x, bool invert_y) {
    uint32_t zoom_bits = 0, yaw_bits = 0, pitch_bits = 0;
    if (!nk_experimental_package_capability(pkg, "native_aiming") || !target ||
        !isfinite(x) || !isfinite(y) || (x == 0.0f && y == 0.0f) ||
        nk_experimental_package_camera(pkg, io) != target ||
        !nk_experimental_package_read(pkg, "zoom_value", 4u, io, &zoom_bits) ||
        !nk_experimental_package_read(pkg, "camera_yaw", 4u, io, &yaw_bits) ||
        !nk_experimental_package_read(pkg, "camera_pitch", 4u, io, &pitch_bits))
        return false;
    const float yaw = bits_float(yaw_bits), pitch = bits_float(pitch_bits);
    const float zoom = bits_float(zoom_bits);
    if (!isfinite(yaw) || !isfinite(pitch)) return false;
    const float base = 1.0f / stock_horizontal_tan();
    const float zoom_scale = zoom >= base && zoom <= 128.0f ? base / zoom : 1.0f;
    const float gain = (float)sensitivity * zoom_scale / 60000.0f;
    const float next_yaw = remainderf(yaw + (invert_x ? x : -x) * gain, 6.28318531f);
    const float next_pitch = fmaxf(-1.30899694f, fminf(1.30899694f,
                                                       pitch + (invert_y ? -y : y) * gain));
    if (!isfinite(next_yaw)) return false;
    /* Both writes resolve before either happens, so a camera is never left half turned. */
    uint32_t yaw_address = 0, pitch_address = 0;
    if (!nk_experimental_package_resolve(pkg, "camera_yaw_write", 4u, true, io, &yaw_address) ||
        !nk_experimental_package_resolve(pkg, "camera_pitch_write", 4u, true, io, &pitch_address))
        return false;
    io->write(io->user, yaw_address, 4u, float_bits(next_yaw));
    io->write(io->user, pitch_address, 4u, float_bits(next_pitch));
    return next_yaw != yaw || next_pitch != pitch;
}

uint32_t nk_experimental_package_host_value(const NkExperimentalPackage *pkg,
                                            const char *handler, uint32_t value,
                                            uint32_t object,
                                            const NkExperimentalSwitches *switches,
                                            const NkExperimentalGuestIo *io) {
    if (!handler || !switches || !switches->ace ||
        !nk_experimental_package_capability(pkg, "host_value"))
        return value;
    if (strcmp(handler, "aim_lock") == 0)
        return switches->disable_lock_on ? 0u : value;
    if (strcmp(handler, "shot_spread") == 0) {
        if (!switches->reduce_recoil || switches->recoil_reduction > 100u || !object ||
            object != nk_experimental_package_camera(pkg, io))
            return value;
        float spread = bits_float(value);
        if (!isfinite(spread) || spread <= 0.0f) return value;
        spread *= (100.0f - (float)switches->recoil_reduction) / 100.0f;
        return float_bits(spread);
    }
    return value;
}

bool nk_experimental_package_menu_key_names(const NkExperimentalPackage *pkg,
                                            char back[2], char confirm[2]) {
    uint32_t back_key = 0, confirm_key = 0;
    if (!back || !confirm || !nk_experimental_package_capability(pkg, "menu_shortcuts") ||
        !nk_experimental_package_value(pkg, "menu_back_key", &back_key) ||
        !nk_experimental_package_value(pkg, "menu_confirm_key", &confirm_key) ||
        back_key < 'a' || back_key > 'z' || confirm_key < 'a' || confirm_key > 'z' ||
        back_key == confirm_key)
        return false;
    back[0] = (char)back_key;
    back[1] = '\0';
    confirm[0] = (char)confirm_key;
    confirm[1] = '\0';
    return true;
}

void nk_experimental_projection_widen(float proj[16], unsigned fov) {
    if (!proj || fov < NK_EXPERIMENTAL_FOV_MIN || fov > NK_EXPERIMENTAL_FOV_MAX) return;
    const float ratio = stock_horizontal_tan() / tanf((float)fov * 0.00872664626f);
    if (!(ratio < 1.0f) || !isfinite(ratio)) return;
    proj[0] *= ratio;
    proj[4] *= ratio;
    proj[8] *= ratio;
    proj[12] *= ratio;
}
