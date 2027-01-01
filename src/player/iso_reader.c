/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#include "iso_reader.h"
#include "nk_iso.h"
#include "nk_psp_npumdimg.h"
#include "../ui/nk_ui_text.h"
#include "nk_platform.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

bool iso_inspect_file(const char *iso_path, IsoInspectResult *out_result) {
    if (!iso_path || !out_result) return false;
    memset(out_result, 0, sizeof(*out_result));

    NkIsoMetadata meta;
    NkResult res = nk_iso_inspect(iso_path, &meta);

    if (res != NK_OK) {
        snprintf(out_result->error_message, sizeof(out_result->error_message), "%s", meta.error_message);
        snprintf(out_result->boundary_code, sizeof(out_result->boundary_code), "%s", meta.boundary_code);
        out_result->success = false;
        return false;
    }

    /* A readable ISO9660 image with no PSP_GAME folder is a disc image of
       something else (a PC or video disc): say that plainly here, before the
       player calls it an unknown PSP title. */
    if (!meta.has_psp_game_folder) {
        snprintf(out_result->boundary_code, sizeof(out_result->boundary_code),
                 "DISC_NOT_PSP");
        snprintf(out_result->error_message, sizeof(out_result->error_message),
                 "This disc image isn't a PSP game: it has no PSP_GAME folder. "
                 "Choose the disc image of a PSP game.");
        out_result->success = false;
        return false;
    }

    snprintf(out_result->disc_id, sizeof(out_result->disc_id), "%s", meta.disc_id);
    snprintf(out_result->title_name, sizeof(out_result->title_name), "%s", meta.title_name);
    snprintf(out_result->disc_version, sizeof(out_result->disc_version), "%s", meta.disc_version);
    out_result->file_size = (uint64_t)meta.file_size_bytes;
    out_result->disc_number = meta.disc_number;
    out_result->is_supported = meta.is_supported;
    out_result->param_sfo_parsed = meta.param_sfo_parsed;
    out_result->executables = meta.executables;
    snprintf(out_result->matched_title_id,
             sizeof(out_result->matched_title_id), "%s",
             meta.matched_title_id);
    out_result->status = (GameSupportStatus)meta.status;
    out_result->disc_key_version = meta.disc_key_version;
    snprintf(out_result->legacy_disc_id, sizeof(out_result->legacy_disc_id), "%s",
             meta.legacy_disc_id);
    out_result->success = true;

    return true;
}

uint32_t iso_inspect_result_for_library(IsoInspectResult *result, const NkGameEntry *entries,
                                        int entry_count) {
    if (!result) return 0u;
    char key[MAX_DISC_ID_LEN];
    uint32_t version = nk_iso_library_key_for_image(
        entries, entry_count, result->disc_id, result->disc_key_version,
        result->legacy_disc_id, key, sizeof(key));
    if (strcmp(key, result->disc_id) == 0) return version;
    /* Re-keyed under the v1 key an entry made before v2 holds: the catalog is
       searched again under that key, and a name made from the v2 key is made
       again from the v1 key, as nk_iso_inspect makes both. */
    char image_key[sizeof(result->disc_id)];
    char display_name[sizeof(result->title_name)];
    snprintf(image_key, sizeof(image_key), "%s", result->disc_id);
    snprintf(result->disc_id, sizeof(result->disc_id), "%s", key);
    result->disc_key_version = version;
    result->legacy_disc_id[0] = '\0';
    result->is_supported = nk_iso_catalog_match(key, result->matched_title_id,
                                                sizeof(result->matched_title_id),
                                                display_name, sizeof(display_name));
    result->status = (GameSupportStatus)(result->is_supported ? NK_STATUS_VERIFIED
                                                              : NK_STATUS_IDENTIFIED);
    nk_iso_title_for_key(result->title_name, sizeof(result->title_name), image_key, key,
                         result->is_supported ? display_name : NULL);
    return version;
}

NkIconStatus nk_iso_validate_png_header(const uint8_t *data, size_t size, uint32_t *out_w, uint32_t *out_h) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (!data || size < 33) {
        return NK_ICON_ERR_CORRUPT;
    }

    /* PNG 8-byte signature: 0x89 0x50 0x4E 0x47 0x0D 0x0A 0x1A 0x0A */
    static const uint8_t kPngMagic[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    if (memcmp(data, kPngMagic, 8) != 0) {
        return NK_ICON_ERR_CORRUPT;
    }

    /* First chunk must be IHDR: chunk data length must be 13 */
    uint32_t chunk_len = ((uint32_t)data[8] << 24) |
                         ((uint32_t)data[9] << 16) |
                         ((uint32_t)data[10] << 8) |
                         (uint32_t)data[11];
    if (chunk_len != 13) {
        return NK_ICON_ERR_CORRUPT;
    }

    /* Chunk type must be "IHDR" */
    if (memcmp(data + 12, "IHDR", 4) != 0) {
        return NK_ICON_ERR_CORRUPT;
    }

    /* Extract width & height (big-endian 32-bit uint) */
    uint32_t w = ((uint32_t)data[16] << 24) |
                 ((uint32_t)data[17] << 16) |
                 ((uint32_t)data[18] << 8) |
                 (uint32_t)data[19];
    uint32_t h = ((uint32_t)data[20] << 24) |
                 ((uint32_t)data[21] << 16) |
                 ((uint32_t)data[22] << 8) |
                 (uint32_t)data[23];

    /* Bound and validate dimensions: reasonable bounds for PSP icons and wallpapers */
    if (w == 0 || h == 0) {
        return NK_ICON_ERR_CORRUPT;
    }
    if (w > 2048 || h > 2048) {
        return NK_ICON_ERR_OVERSIZED;
    }

    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return NK_ICON_OK;
}

static NkIconStatus nk_iso_read_image_with_reader(
    NkIsoReader *reader, const char *rel_path, uint8_t **out_data,
    size_t *out_size, uint32_t *out_w, uint32_t *out_h) {
    if (out_data) *out_data = NULL;
    if (out_size) *out_size = 0;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;

    if (!reader || !rel_path || !rel_path[0] || !out_data || !out_size) {
        return NK_ICON_ERR_INVALID_PARAM;
    }

    uint32_t lba = 0;
    uint32_t size = 0;
    bool is_dir = false;
    int rc = nk_iso_reader_lookup(reader, rel_path, &lba, &size, &is_dir);
    if (rc != 0 || is_dir) return NK_ICON_ERR_MISSING;

    if (size == 0) return NK_ICON_ERR_CORRUPT;

    if (size > NK_ICON_MAX_BYTES) return NK_ICON_ERR_OVERSIZED;

    uint8_t *buf = (uint8_t *)malloc(size);
    if (!buf) return NK_ICON_ERR_CORRUPT;

    int bytes_read = nk_iso_reader_read(reader, lba, 0, buf, size);
    if (bytes_read != (int)size) {
        free(buf);
        return NK_ICON_ERR_CORRUPT;
    }

    NkIconStatus val_res = nk_iso_validate_png_header(buf, size, out_w, out_h);
    if (val_res != NK_ICON_OK) {
        free(buf);
        return val_res;
    }

    *out_data = buf;
    *out_size = size;
    return NK_ICON_OK;
}

NkIconStatus nk_iso_read_image_entry(const char *iso_path, const char *rel_path,
                                     uint8_t **out_data, size_t *out_size,
                                     uint32_t *out_w, uint32_t *out_h) {
    if (out_data) *out_data = NULL;
    if (out_size) *out_size = 0;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (!iso_path || !iso_path[0] || !rel_path || !rel_path[0] ||
        !out_data || !out_size) return NK_ICON_ERR_INVALID_PARAM;
    /* Named before the open, which refuses it too (#3337). */
    if (nk_platform_path_is_device(iso_path)) return NK_ICON_ERR_DEVICE_PATH;

    NkIsoReader *reader = nk_iso_reader_open(iso_path);
    if (!reader) return NK_ICON_ERR_MISSING;
    NkIconStatus status = nk_iso_read_image_with_reader(
        reader, rel_path, out_data, out_size, out_w, out_h);
    nk_iso_reader_close(reader);
    return status;
}

NkIconStatus nk_iso_read_bounded_entry(const char *iso_path, const char *rel_path,
                                       size_t max_bytes, uint8_t **out_data, size_t *out_size,
                                       bool (*cancel)(void *), void *cancel_user) {
    if (out_data) *out_data = NULL;
    if (out_size) *out_size = 0;
    if (!iso_path || !iso_path[0] || !rel_path || !rel_path[0] || !out_data || !out_size ||
        max_bytes == 0 || max_bytes > (size_t)INT_MAX) {
        return NK_ICON_ERR_INVALID_PARAM;
    }
    if (cancel && cancel(cancel_user)) return NK_ICON_ERR_CANCELLED;
    if (nk_platform_path_is_device(iso_path)) return NK_ICON_ERR_DEVICE_PATH;
    NkIsoReader *reader = nk_iso_reader_open(iso_path);
    if (!reader) return NK_ICON_ERR_MISSING;
    uint32_t lba = 0;
    uint32_t size = 0;
    bool is_dir = false;
    NkIconStatus status = NK_ICON_OK;
    uint8_t *buf = NULL;
    int lookup = nk_iso_reader_lookup(reader, rel_path, &lba, &size, &is_dir);
    if (cancel && cancel(cancel_user)) {
        status = NK_ICON_ERR_CANCELLED;
    } else if (lookup != 0 || is_dir) {
        status = NK_ICON_ERR_MISSING;
    } else if (size == 0) {
        status = NK_ICON_ERR_CORRUPT;
    } else if ((size_t)size > max_bytes) {
        status = NK_ICON_ERR_OVERSIZED;
    } else if ((buf = (uint8_t *)malloc(size)) == NULL) {
        status = NK_ICON_ERR_CORRUPT;
    } else {
        const uint32_t chunk_limit = 64u * 1024u;
        for (uint32_t offset = 0; offset < size;) {
            if (cancel && cancel(cancel_user)) {
                status = NK_ICON_ERR_CANCELLED;
                break;
            }
            uint32_t chunk = size - offset;
            if (chunk > chunk_limit) chunk = chunk_limit;
            if (nk_iso_reader_read(reader, lba, offset, buf + offset, chunk) != (int)chunk) {
                status = NK_ICON_ERR_CORRUPT;
                break;
            }
            offset += chunk;
        }
    }
    nk_iso_reader_close(reader);
    if (status == NK_ICON_OK && cancel && cancel(cancel_user)) status = NK_ICON_ERR_CANCELLED;
    if (status == NK_ICON_OK) {
        *out_data = buf;
        *out_size = size;
    } else {
        free(buf);
    }
    return status;
}

bool iso_populate_game(GameRecord *game, const char *iso_path, const char *source_image_path,
                       const IsoInspectResult *result, const char *profile_root, bool profile_refused,
                       char *error, size_t error_len) {
    nk_shared_text_copy(game->disc_id, sizeof(game->disc_id), result->disc_id,
                        NK_SHARED_TEXT_COPY_TRUNCATE);
    const char *title_id_end = memchr(result->matched_title_id, '\0',
                                      sizeof(result->matched_title_id));
    if (!title_id_end ||
        (size_t)(title_id_end - result->matched_title_id) >= sizeof(game->title_id)) {
        if (error && error_len) {
            snprintf(error, error_len,
                     "Inspected catalog title ID exceeds the player identity limit.");
        }
        return false;
    }
    nk_shared_text_copy(game->title_name, sizeof(game->title_name), result->title_name,
                        NK_SHARED_TEXT_COPY_TRUNCATE);
    game->disc_number = result->disc_number;
    nk_shared_text_copy(game->disc_version, sizeof(game->disc_version), result->disc_version,
                        NK_SHARED_TEXT_COPY_TRUNCATE);
    snprintf(game->iso_path, sizeof(game->iso_path), "%s", iso_path);
    /* A compressed image keeps its own path for the user; every later step
       reads the expanded .iso in iso_path. */
    snprintf(game->source_image_path, sizeof(game->source_image_path), "%s",
             source_image_path ? source_image_path : "");
    memcpy(game->title_id, result->matched_title_id,
           (size_t)(title_id_end - result->matched_title_id) + 1);
    game->iso_size_bytes = result->file_size;
    game->status = (NkGameSupportStatus)result->status;
    game->executable_eboot_kind = (uint32_t)result->executables.eboot.kind;
    game->executable_boot_kind = (uint32_t)result->executables.boot.kind;
    game->executable_selection = (uint32_t)result->executables.selected;
    game->executable_boot_fallback = result->executables.boot_fallback;
    nk_shared_text_copy(game->selected_executable, sizeof(game->selected_executable),
                        result->executables.selected_path, NK_SHARED_TEXT_COPY_TRUNCATE);

    if (!result->is_supported && result->param_sfo_parsed && !profile_refused) {
        /* The runtime root owns experimental profiles: the build's preflight, the
           package build and the manifest load at start all read them there. */
        char profile_id[64];
        if (!profile_root || !profile_root[0] ||
            !nk_title_manifest_write_experimental_profile(
                iso_path, result->param_sfo_parsed, game->disc_id,
                result->title_name, result->executables.selected_path,
                profile_root, profile_id, sizeof(profile_id), error, error_len)) {
            if (error && error_len && !error[0]) {
                snprintf(error, error_len, "Could not create the local experimental title profile.");
            }
            return false;
        }
        snprintf(game->title_id, sizeof(game->title_id), "%s", profile_id);
        game->is_experimental = true;
        game->status = NK_STATUS_IDENTIFIED;
    }
    return true;
}

static bool preview_title(NkIsoReader *reader, void *ctx) {
    GameRecord *game = ctx;
    uint32_t lba, size;
    bool dir;
    if (nk_iso_reader_lookup(reader, "PSP_GAME/PARAM.SFO", &lba, &size, &dir) ||
        dir || size < 20 || size > NK_ISO_MAX_SFO_BYTES) return false;
    NkIsoMetadata meta = {0};
    uint8_t *sfo = malloc(size);
    bool ok = sfo && nk_iso_reader_read(reader, lba, 0, sfo, size) == (int)size &&
              nk_iso_parse_sfo_buffer(sfo, size, &meta) && meta.sfo_disc_id[0];
    free(sfo);
    if (!ok) return false;
    memcpy(game->disc_id, meta.disc_id, sizeof(game->disc_id));
    memcpy(game->disc_version, meta.disc_version, sizeof(game->disc_version));
    game->disc_number = meta.disc_number;
    memcpy(game->title_name, meta.title_name, sizeof(game->title_name));
    game->iso_size_bytes = nk_iso_reader_file_size(reader);
    return true;
}

static bool preview_image(const char *path, const uint8_t header[40], NkDiscPreviewFn visit, void *ctx) {
    NkDiscFormat format = nk_disc_format_from_magic(header, 40);
    if (format != NK_DISC_FORMAT_NONE) return nk_disc_preview(path, format, visit, ctx);
    NkIsoReader *reader = nk_iso_reader_open(path);
    bool ok = reader && visit(reader, ctx);
    nk_iso_reader_close(reader);
    return ok;
}

static bool image_header(const char *path, uint8_t header[40]) {
    FILE *file = nk_platform_open_regular_file_shared(path);
    if (!file) return false;
    bool ok = fread(header, 1, 40, file) == 40;
    fclose(file);
    return ok;
}

const char *iso_preview_game(GameRecord *game) {
    const char *path = game->iso_path;
    uint8_t header[40];
    if (nk_platform_path_is_device(path)) return NK_UI_STR(COLLECTION_UNREAD);
    if (!image_header(path, header)) return NK_UI_STR(COLLECTION_UNREAD);
    if (!memcmp(header, "\0PBP", 4)) {
        NkPspCtx ctx;
        NkPbpInfo info;
        nk_psp_ctx_init(&ctx, NULL);
        int result = nk_pbp_identify_file(&ctx, path, &info);
        if (result == NK_PSP_ERR_UNSUPPORTED && info.payload == NK_PBP_PAYLOAD_OTHER)
            return NK_UI_STR(COLLECTION_SINGLE);
        if (result != NK_PSP_OK) return NK_UI_STR(COLLECTION_UNREAD);
        snprintf(game->disc_id, sizeof(game->disc_id), "%s", info.disc_id);
        snprintf(game->disc_version, sizeof(game->disc_version), "%s", info.disc_version);
        snprintf(game->title_name, sizeof(game->title_name), "%s", info.title);
    } else if (!preview_image(path, header, preview_title, game)) {
        return NK_UI_STR(COLLECTION_UNREAD);
    }
    if (!nk_disc_id_keyed_as_is(game->disc_id)) return NK_UI_STR(COLLECTION_SINGLE);
    char display[NK_MAX_TITLE_LEN] = {0};
    game->is_experimental = !nk_iso_catalog_match(game->disc_id, game->title_id,
                                                   sizeof(game->title_id), display, sizeof(display));
    if (!game->title_name[0])
        snprintf(game->title_name, sizeof(game->title_name), "%s", *display ? display : game->disc_id);
    game->status = NK_STATUS_IDENTIFIED;
    game->needs_disc_setup = true;
    return NULL;
}

typedef struct {
    NkIsoImageData *icon, *background;
    unsigned wanted;
} Art;

static bool preview_art(NkIsoReader *reader, void *ctx) {
    Art *art = ctx;
    NkIsoImageData *icon = art->icon, *background = art->background;
    if (art->wanted & NK_ISO_ART_ICON) {
        icon->status = nk_iso_read_image_with_reader(
            reader, "PSP_GAME/ICON0.PNG", &icon->data, &icon->size,
            &icon->width, &icon->height);
    }
    if (art->wanted & NK_ISO_ART_PICTURE) {
        background->status = nk_iso_read_image_with_reader(
            reader, "PSP_GAME/PIC1.PNG", &background->data,
            &background->size, &background->width, &background->height);
    }
    return true;
}

static uint32_t section_offset(const uint8_t *p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

void nk_iso_read_game_art(const char *iso_path, unsigned wanted,
                          NkIsoImageData *icon, NkIsoImageData *background) {
    if (icon) {
        memset(icon, 0, sizeof(*icon));
        icon->status = NK_ICON_ERR_INVALID_PARAM;
    }
    if (background) {
        memset(background, 0, sizeof(*background));
        background->status = NK_ICON_ERR_INVALID_PARAM;
    }
    if (!iso_path || !iso_path[0] || !icon || !background) return;
    bool want_icon = (wanted & NK_ISO_ART_ICON) != 0;
    bool want_background = (wanted & NK_ISO_ART_PICTURE) != 0;
    if (!want_icon && !want_background) return;

    if (nk_platform_path_is_device(iso_path)) {
        if (want_icon) icon->status = NK_ICON_ERR_DEVICE_PATH;
        if (want_background) background->status = NK_ICON_ERR_DEVICE_PATH;
        return;
    }
    Art art = {icon, background, wanted};
    uint8_t header[40];
    if (!image_header(iso_path, header)) {
        if (want_icon) icon->status = NK_ICON_ERR_MISSING;
        if (want_background) background->status = NK_ICON_ERR_MISSING;
    } else if (!memcmp(header, "\0PBP", 4)) {
        uint32_t start = section_offset(header + 12), end = section_offset(header + 16);
        if (!want_icon || start < 40 || end <= start || end - start > NK_ICON_MAX_BYTES) return;
        FILE *f = nk_fopen_utf8(iso_path, "rb");
        if (!f) return;
        uint8_t *data = malloc(end - start);
        if (data && !nk_fseek64(f, start, SEEK_SET) &&
            fread(data, 1, end - start, f) == end - start &&
            nk_iso_validate_png_header(data, end - start, &icon->width, &icon->height) == NK_ICON_OK) {
            icon->data = data;
            icon->size = end - start;
            icon->status = NK_ICON_OK;
        } else free(data);
        fclose(f);
    } else if (!preview_image(iso_path, header, preview_art, &art)) {
        if (want_icon) icon->status = NK_ICON_ERR_MISSING;
        if (want_background) background->status = NK_ICON_ERR_MISSING;
    }
}
