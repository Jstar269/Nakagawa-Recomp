/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Feature-test macro first: the per-run cache root uses POSIX setenv, mkdir,
 * open, fdopendir, and getpid on non-Windows hosts. */
#if !defined(_WIN32) && !defined(_WIN64)
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <errno.h>
#include <signal.h>
#if defined(_WIN32) || defined(_WIN64)
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <windows.h>
#include <wchar.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include "nk_types.h"
#include "nk_disc_verify.h"
#include "nk_iso.h"
#include "nk_json.h"
#include "nk_library.h"
#include "nk_pbp_homebrew.h"
#include "nk_platform.h"
#include "nk_psp_container.h"
#include "native_test_isolation.h"

static void write_test_file(const char *path, const void *data, size_t size) {
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    if (size > 0) {
        fwrite(data, 1, size, f);
    }
    fclose(f);
}

static void fill_dir_chain(uint8_t *sec, size_t target_off) {
    size_t cur = 0;
    while (cur < target_off) {
        size_t step = target_off - cur;
        if (step > 200) step = 200;
        sec[cur] = (uint8_t)step;
        sec[cur + 32] = 1;
        sec[cur + 33] = '_';
        cur += step;
    }
}

static void put_both32(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
    p[4] = (uint8_t)(value >> 24);
    p[5] = (uint8_t)(value >> 16);
    p[6] = (uint8_t)(value >> 8);
    p[7] = (uint8_t)value;
}

static void write_dir_record(uint8_t *sec, size_t offset, const char *name,
                             size_t name_len, uint32_t lba, uint32_t size,
                             bool directory) {
    size_t record_len = 33 + name_len;
    if ((record_len & 1u) != 0) record_len++;
    memset(sec + offset, 0, record_len);
    sec[offset] = (uint8_t)record_len;
    put_both32(sec + offset + 2, lba);
    put_both32(sec + offset + 10, size);
    sec[offset + 25] = directory ? 0x02 : 0x00;
    sec[offset + 32] = (uint8_t)name_len;
    memcpy(sec + offset + 33, name, name_len);
}


static void test_nk_json_validate_utf8_edge_cases(void) {
    printf("[HOSTILE_TEST] Testing nk_json_validate_utf8 boundary and edge cases...\n"); fflush(stdout);

    /* 1. Empty string & valid ASCII */
    assert(nk_json_validate_utf8((const uint8_t *)"", 0) == true);
    assert(nk_json_validate_utf8((const uint8_t *)"hello world", 11) == true);
    {
        uint8_t ascii_all[128];
        for (int i = 0; i <= 0x7F; i++) ascii_all[i] = (uint8_t)i;
        assert(nk_json_validate_utf8(ascii_all, sizeof(ascii_all)) == true);
    }

    /* 2. Valid multi-byte sequences */
    /* 2-byte: U+0080 to U+07FF (e.g. 0xC2 0x80, 0xDF 0xBF) */
    {
        static const uint8_t valid_2byte[] = { 0xC2, 0x80, 0xDF, 0xBF };
        assert(nk_json_validate_utf8(valid_2byte, sizeof(valid_2byte)) == true);
    }
    /* 3-byte: U+0800 to U+FFFF except surrogates */
    {
        static const uint8_t valid_3byte[] = {
            0xE0, 0xA0, 0x80,  /* U+0800 min 3-byte */
            0xED, 0x9F, 0xBF,  /* U+D7FF max before surrogates */
            0xEE, 0x80, 0x80,  /* U+E000 min after surrogates */
            0xEF, 0xBF, 0xBF   /* U+FFFF max 3-byte */
        };
        assert(nk_json_validate_utf8(valid_3byte, sizeof(valid_3byte)) == true);
    }
    /* 4-byte: U+10000 to U+10FFFF */
    {
        static const uint8_t valid_4byte[] = {
            0xF0, 0x90, 0x80, 0x80,  /* U+10000 min 4-byte */
            0xF4, 0x8F, 0xBF, 0xBF   /* U+10FFFF max valid Unicode */
        };
        assert(nk_json_validate_utf8(valid_4byte, sizeof(valid_4byte)) == true);
    }

    /* 3. Overlong sequences (must be rejected) */
    /* 2-byte overlong: lead bytes 0xC0, 0xC1 encoding U+0000..U+007F */
    {
        static const uint8_t overlong_c0[] = { 0xC0, 0xAF };
        static const uint8_t overlong_c1[] = { 0xC1, 0xBF };
        assert(nk_json_validate_utf8(overlong_c0, sizeof(overlong_c0)) == false);
        assert(nk_json_validate_utf8(overlong_c1, sizeof(overlong_c1)) == false);
    }
    /* 3-byte overlong: 0xE0 with c1 < 0xA0 */
    {
        static const uint8_t overlong_e0[] = { 0xE0, 0x80, 0x80 };
        static const uint8_t overlong_e0_2[] = { 0xE0, 0x9F, 0xBF };
        assert(nk_json_validate_utf8(overlong_e0, sizeof(overlong_e0)) == false);
        assert(nk_json_validate_utf8(overlong_e0_2, sizeof(overlong_e0_2)) == false);
    }
    /* 4-byte overlong: 0xF0 with c1 < 0x90 */
    {
        static const uint8_t overlong_f0[] = { 0xF0, 0x80, 0x80, 0x80 };
        static const uint8_t overlong_f0_2[] = { 0xF0, 0x8F, 0xBF, 0xBF };
        assert(nk_json_validate_utf8(overlong_f0, sizeof(overlong_f0)) == false);
        assert(nk_json_validate_utf8(overlong_f0_2, sizeof(overlong_f0_2)) == false);
    }

    /* 4. UTF-16 Surrogate halves U+D800..U+DFFF (0xED 0xA0 0x80 .. 0xED 0xBF 0xBF) */
    {
        static const uint8_t surrogate_min[] = { 0xED, 0xA0, 0x80 }; /* U+D800 */
        static const uint8_t surrogate_max[] = { 0xED, 0xBF, 0xBF }; /* U+DFFF */
        assert(nk_json_validate_utf8(surrogate_min, sizeof(surrogate_min)) == false);
        assert(nk_json_validate_utf8(surrogate_max, sizeof(surrogate_max)) == false);
    }

    /* 5. Values out of Unicode range (> U+10FFFF) */
    /* Lead byte 0xF4 with continuation > 0x8F */
    {
        static const uint8_t above_10ffff_f4[] = { 0xF4, 0x90, 0x80, 0x80 };
        assert(nk_json_validate_utf8(above_10ffff_f4, sizeof(above_10ffff_f4)) == false);
    }
    /* Lead bytes 0xF5..0xF7 (4-byte encodings > U+10FFFF) */
    {
        static const uint8_t lead_f5[] = { 0xF5, 0x80, 0x80, 0x80 };
        static const uint8_t lead_f6[] = { 0xF6, 0x80, 0x80, 0x80 };
        static const uint8_t lead_f7[] = { 0xF7, 0x80, 0x80, 0x80 };
        assert(nk_json_validate_utf8(lead_f5, sizeof(lead_f5)) == false);
        assert(nk_json_validate_utf8(lead_f6, sizeof(lead_f6)) == false);
        assert(nk_json_validate_utf8(lead_f7, sizeof(lead_f7)) == false);
    }
    /* Invalid lead bytes 0xF8..0xFF */
    {
        for (int c = 0xF8; c <= 0xFF; c++) {
            uint8_t bad_lead = (uint8_t)c;
            assert(nk_json_validate_utf8(&bad_lead, 1) == false);
        }
    }

    /* 6. Truncated sequences at end of input */
    {
        static const uint8_t trunc_2_a[] = { 0xC2 };
        static const uint8_t trunc_2_b[] = { 0xDF };
        static const uint8_t trunc_3_1_a[] = { 0xE0 };
        static const uint8_t trunc_3_2_a[] = { 0xE0, 0xA0 };
        static const uint8_t trunc_3_1_b[] = { 0xE1 };
        static const uint8_t trunc_3_2_b[] = { 0xE1, 0x80 };
        static const uint8_t trunc_3_1_c[] = { 0xED };
        static const uint8_t trunc_3_2_c[] = { 0xED, 0x80 };
        static const uint8_t trunc_3_1_d[] = { 0xEF };
        static const uint8_t trunc_3_2_d[] = { 0xEF, 0xBF };
        static const uint8_t trunc_4_1_a[] = { 0xF0 };
        static const uint8_t trunc_4_2_a[] = { 0xF0, 0x90 };
        static const uint8_t trunc_4_3_a[] = { 0xF0, 0x90, 0x80 };
        static const uint8_t trunc_4_1_b[] = { 0xF1 };
        static const uint8_t trunc_4_2_b[] = { 0xF1, 0x80 };
        static const uint8_t trunc_4_3_b[] = { 0xF1, 0x80, 0x80 };
        static const uint8_t trunc_4_1_c[] = { 0xF4 };
        static const uint8_t trunc_4_2_c[] = { 0xF4, 0x80 };
        static const uint8_t trunc_4_3_c[] = { 0xF4, 0x80, 0x80 };

        assert(nk_json_validate_utf8(trunc_2_a, sizeof(trunc_2_a)) == false);
        assert(nk_json_validate_utf8(trunc_2_b, sizeof(trunc_2_b)) == false);
        assert(nk_json_validate_utf8(trunc_3_1_a, sizeof(trunc_3_1_a)) == false);
        assert(nk_json_validate_utf8(trunc_3_2_a, sizeof(trunc_3_2_a)) == false);
        assert(nk_json_validate_utf8(trunc_3_1_b, sizeof(trunc_3_1_b)) == false);
        assert(nk_json_validate_utf8(trunc_3_2_b, sizeof(trunc_3_2_b)) == false);
        assert(nk_json_validate_utf8(trunc_3_1_c, sizeof(trunc_3_1_c)) == false);
        assert(nk_json_validate_utf8(trunc_3_2_c, sizeof(trunc_3_2_c)) == false);
        assert(nk_json_validate_utf8(trunc_3_1_d, sizeof(trunc_3_1_d)) == false);
        assert(nk_json_validate_utf8(trunc_3_2_d, sizeof(trunc_3_2_d)) == false);
        assert(nk_json_validate_utf8(trunc_4_1_a, sizeof(trunc_4_1_a)) == false);
        assert(nk_json_validate_utf8(trunc_4_2_a, sizeof(trunc_4_2_a)) == false);
        assert(nk_json_validate_utf8(trunc_4_3_a, sizeof(trunc_4_3_a)) == false);
        assert(nk_json_validate_utf8(trunc_4_1_b, sizeof(trunc_4_1_b)) == false);
        assert(nk_json_validate_utf8(trunc_4_2_b, sizeof(trunc_4_2_b)) == false);
        assert(nk_json_validate_utf8(trunc_4_3_b, sizeof(trunc_4_3_b)) == false);
        assert(nk_json_validate_utf8(trunc_4_1_c, sizeof(trunc_4_1_c)) == false);
        assert(nk_json_validate_utf8(trunc_4_2_c, sizeof(trunc_4_2_c)) == false);
        assert(nk_json_validate_utf8(trunc_4_3_c, sizeof(trunc_4_3_c)) == false);
    }

    /* 7. Invalid continuation bytes (not 0x80..0xBF) */
    {
        static const uint8_t bad_cont_2_low[] = { 0xC2, 0x7F };
        static const uint8_t bad_cont_2_high[] = { 0xC2, 0xC0 };
        static const uint8_t bad_cont_3_1[] = { 0xE0, 0xA0, 0x20 };
        static const uint8_t bad_cont_3_2[] = { 0xE1, 0x20, 0x80 };
        static const uint8_t bad_cont_3_2_high[] = { 0xE1, 0xC0, 0x80 };
        static const uint8_t bad_cont_3_3_high[] = { 0xE1, 0x80, 0xC0 };
        static const uint8_t bad_cont_4_1[] = { 0xF0, 0x90, 0x80, 0xC0 };
        static const uint8_t bad_cont_4_2[] = { 0xF0, 0x90, 0xC0, 0x80 };
        static const uint8_t bad_cont_4_3[] = { 0xF0, 0xC0, 0x80, 0x80 };
        static const uint8_t bad_cont_4_f1_c1_low[] = { 0xF1, 0x7F, 0x80, 0x80 };
        static const uint8_t bad_cont_4_f1_c1_high[] = { 0xF1, 0xC0, 0x80, 0x80 };
        static const uint8_t bad_cont_4_f1_c2_low[] = { 0xF1, 0x80, 0x7F, 0x80 };
        static const uint8_t bad_cont_4_f1_c2_high[] = { 0xF1, 0x80, 0xC0, 0x80 };
        static const uint8_t bad_cont_4_f1_c3_low[] = { 0xF1, 0x80, 0x80, 0x7F };
        static const uint8_t bad_cont_4_f1_c3_high[] = { 0xF1, 0x80, 0x80, 0xC0 };

        assert(nk_json_validate_utf8(bad_cont_2_low, sizeof(bad_cont_2_low)) == false);
        assert(nk_json_validate_utf8(bad_cont_2_high, sizeof(bad_cont_2_high)) == false);
        assert(nk_json_validate_utf8(bad_cont_3_1, sizeof(bad_cont_3_1)) == false);
        assert(nk_json_validate_utf8(bad_cont_3_2, sizeof(bad_cont_3_2)) == false);
        assert(nk_json_validate_utf8(bad_cont_3_2_high, sizeof(bad_cont_3_2_high)) == false);
        assert(nk_json_validate_utf8(bad_cont_3_3_high, sizeof(bad_cont_3_3_high)) == false);
        assert(nk_json_validate_utf8(bad_cont_4_1, sizeof(bad_cont_4_1)) == false);
        assert(nk_json_validate_utf8(bad_cont_4_2, sizeof(bad_cont_4_2)) == false);
        assert(nk_json_validate_utf8(bad_cont_4_3, sizeof(bad_cont_4_3)) == false);
        assert(nk_json_validate_utf8(bad_cont_4_f1_c1_low, sizeof(bad_cont_4_f1_c1_low)) == false);
        assert(nk_json_validate_utf8(bad_cont_4_f1_c1_high, sizeof(bad_cont_4_f1_c1_high)) == false);
        assert(nk_json_validate_utf8(bad_cont_4_f1_c2_low, sizeof(bad_cont_4_f1_c2_low)) == false);
        assert(nk_json_validate_utf8(bad_cont_4_f1_c2_high, sizeof(bad_cont_4_f1_c2_high)) == false);
        assert(nk_json_validate_utf8(bad_cont_4_f1_c3_low, sizeof(bad_cont_4_f1_c3_low)) == false);
        assert(nk_json_validate_utf8(bad_cont_4_f1_c3_high, sizeof(bad_cont_4_f1_c3_high)) == false);
    }

    /* 8. Stray continuation bytes (0x80..0xBF as lead byte) */
    {
        for (int c = 0x80; c <= 0xBF; c++) {
            uint8_t stray = (uint8_t)c;
            assert(nk_json_validate_utf8(&stray, 1) == false);
        }
    }

    /* 9. Detailed 3-byte and 4-byte scalar boundaries (0xE0, 0xED, 0xF0, 0xF1..0xF3, 0xF4) */
    {
        /* 0xED boundary: U+D000 (0xED 0x80 0x80) is valid */
        static const uint8_t ed_d000[] = { 0xED, 0x80, 0x80 };
        /* 0xED c1 < 0x80 is invalid */
        static const uint8_t ed_bad_c1_low[] = { 0xED, 0x7F, 0x80 };
        /* 0xED c1 = 0xC0 is not a continuation byte and invalid (surrogates: section 4) */
        static const uint8_t ed_bad_c1_high[] = { 0xED, 0xC0, 0x80 };

        /* 0xF1..0xF3 range: U+40000 (0xF1 0x80 0x80 0x80), U+90000 (0xF2 0x90 0x80 0x80), U+FFFFF (0xF3 0xBF 0xBF 0xBF) */
        static const uint8_t f1_valid[] = { 0xF1, 0x80, 0x80, 0x80 };
        static const uint8_t f2_valid[] = { 0xF2, 0x90, 0x80, 0x80 };
        static const uint8_t f3_valid[] = { 0xF3, 0xBF, 0xBF, 0xBF };

        /* 0xF4 boundary: U+100000 (0xF4 0x80 0x80 0x80) min 0xF4 is valid */
        static const uint8_t f4_u100000[] = { 0xF4, 0x80, 0x80, 0x80 };
        /* 0xF4 c1 < 0x80 is invalid */
        static const uint8_t f4_bad_c1_low[] = { 0xF4, 0x7F, 0x80, 0x80 };
        /* 0xF4 c1 = 0xC0 is not a continuation byte and invalid (above U+10FFFF: section 5) */
        static const uint8_t f4_bad_c1_high[] = { 0xF4, 0xC0, 0x80, 0x80 };

        assert(nk_json_validate_utf8(ed_d000, sizeof(ed_d000)) == true);
        assert(nk_json_validate_utf8(ed_bad_c1_low, sizeof(ed_bad_c1_low)) == false);
        assert(nk_json_validate_utf8(ed_bad_c1_high, sizeof(ed_bad_c1_high)) == false);

        assert(nk_json_validate_utf8(f1_valid, sizeof(f1_valid)) == true);
        assert(nk_json_validate_utf8(f2_valid, sizeof(f2_valid)) == true);
        assert(nk_json_validate_utf8(f3_valid, sizeof(f3_valid)) == true);

        assert(nk_json_validate_utf8(f4_u100000, sizeof(f4_u100000)) == true);
        assert(nk_json_validate_utf8(f4_bad_c1_low, sizeof(f4_bad_c1_low)) == false);
        assert(nk_json_validate_utf8(f4_bad_c1_high, sizeof(f4_bad_c1_high)) == false);
    }

    /* 10. Embedded NUL bytes, mixed sequences, and positional invalid sequence checks */
    {
        /* Embedded NUL byte in multi-byte string is valid UTF-8 ASCII byte */
        static const uint8_t embedded_nul[] = { 'h', 'e', 'l', 'l', 'o', 0x00, 'w', 'o', 'r', 'l', 'd' };
        assert(nk_json_validate_utf8(embedded_nul, sizeof(embedded_nul)) == true);

        /* Concatenation of valid 1, 2, 3, and 4-byte UTF-8 sequences */
        static const uint8_t mixed_valid[] = {
            'A',                       /* 1-byte */
            0xC2, 0xA0,                /* 2-byte: U+00A0 */
            0xE2, 0x82, 0xAC,          /* 3-byte: U+20AC Euro symbol */
            0xF0, 0x9F, 0x98, 0x80     /* 4-byte: U+1F600 Emoji */
        };
        assert(nk_json_validate_utf8(mixed_valid, sizeof(mixed_valid)) == true);

        /* Invalid byte at start */
        static const uint8_t bad_at_start[] = { 0xFF, 'h', 'e', 'l', 'l', 'o' };
        assert(nk_json_validate_utf8(bad_at_start, sizeof(bad_at_start)) == false);

        /* Invalid byte in middle */
        static const uint8_t bad_in_middle[] = { 'h', 'e', 0x80, 'l', 'o' };
        assert(nk_json_validate_utf8(bad_in_middle, sizeof(bad_in_middle)) == false);

        /* Invalid byte at end */
        static const uint8_t bad_at_end[] = { 'h', 'e', 'l', 'l', 'o', 0xFE };
        assert(nk_json_validate_utf8(bad_at_end, sizeof(bad_at_end)) == false);
    }

    printf("[HOSTILE_TEST] nk_json_validate_utf8 edge cases PASSED!\n"); fflush(stdout);
}

static void test_hostile_library_json(const char *test_dir) {
    char fpath[512];
    static NkLibrary lib;  /* too large for the stack (NK_MAX_GAMES) */

    printf("[HOSTILE_TEST] Testing library.json parser resilience...\n");
    fflush(stdout);

    /* 1. Missing schema_version */
    printf("[HOSTILE_TEST] Subtest 1: missing schema_version\n"); fflush(stdout);
    snprintf(fpath, sizeof(fpath), "%s%cbad_schema_missing.json", test_dir, nk_platform_path_separator());
    const char json_no_schema[] = "{\n  \"games\": []\n}";
    write_test_file(fpath, json_no_schema, strlen(json_no_schema));
    assert(nk_library_load(&lib, fpath) == NK_ERROR_GENERIC);

    /* 2. Unsupported schema_version: a newer one is refused by name (a later player
       wrote it), an impossible one as malformed. */
    printf("[HOSTILE_TEST] Subtest 2: unsupported schema_version\n"); fflush(stdout);
    snprintf(fpath, sizeof(fpath), "%s%cbad_schema_future.json", test_dir, nk_platform_path_separator());
    const char json_future_schema[] = "{\n  \"schema_version\": 999,\n  \"games\": []\n}";
    write_test_file(fpath, json_future_schema, strlen(json_future_schema));
    assert(nk_library_load(&lib, fpath) == NK_ERROR_NEWER_SCHEMA);
    assert(nk_library_count(&lib) == 0 && lib.newer_schema_version == 999);
    const char json_zero_schema[] = "{\n  \"schema_version\": 0,\n  \"games\": []\n}";
    write_test_file(fpath, json_zero_schema, strlen(json_zero_schema));
    assert(nk_library_load(&lib, fpath) == NK_ERROR_GENERIC);

    /* 3. Unterminated string literal */
    printf("[HOSTILE_TEST] Subtest 3: unterminated string literal\n"); fflush(stdout);
    snprintf(fpath, sizeof(fpath), "%s%cunterminated_str.json", test_dir, nk_platform_path_separator());
    const char json_unterminated[] = "{\n  \"schema_version\": 1,\n  \"games\": [\n    {\n      \"disc_id\": \"TEST00001,\n      \"title_name\": \"test\"\n    }\n  ]\n}";
    write_test_file(fpath, json_unterminated, strlen(json_unterminated));
    /* Malformed, so the load fails and its .bak recovery runs (subtest 4b): an NK_OK with no
       games would let the next save write the empty library over the user's. */
    assert(nk_library_load(&lib, fpath) == NK_ERROR_GENERIC);
    assert(nk_library_count(&lib) == 0);

    /* 4. String longer than destination buffer */
    printf("[HOSTILE_TEST] Subtest 4: long string\n"); fflush(stdout);
    snprintf(fpath, sizeof(fpath), "%s%clong_string.json", test_dir, nk_platform_path_separator());
    char long_buf[4096];
    memset(long_buf, 'A', sizeof(long_buf) - 1);
    long_buf[sizeof(long_buf) - 1] = '\0';
    char json_long[8192];
    snprintf(json_long, sizeof(json_long),
        "{\n  \"schema_version\": 1,\n  \"games\": [\n    {\n      \"disc_id\": \"TEST00001\",\n      \"title_name\": \"%s\",\n      \"disc_version\": \"1.00\"\n    }\n  ]\n}",
        long_buf);
    write_test_file(fpath, json_long, strlen(json_long));
    assert(nk_library_load(&lib, fpath) == NK_OK);
    assert(nk_library_count(&lib) == 1);
    const NkGameEntry *e = nk_library_get(&lib, 0);
    assert(e != NULL);
    assert(strcmp(e->disc_id, "TEST00001") == 0);
    assert(strcmp(e->disc_version, "1.00") == 0);
    assert(strlen(e->title_name) < sizeof(e->title_name));

    /* 4b. A malformed member must fail the WHOLE file, not just its entry.
     *
     * The parser used to scan to the entry's closing brace and carry on, so a
     * library whose second game had a garbage boolean loaded as NK_OK with that
     * game silently missing. nk_library_load therefore never reached its .bak
     * recovery, and the next save wrote the truncated library back -- making a
     * recoverable corruption permanent. */
    printf("[HOSTILE_TEST] Subtest 4b: malformed entry fails the whole file\n"); fflush(stdout);
    snprintf(fpath, sizeof(fpath), "%s%cmalformed_entry.json", test_dir, nk_platform_path_separator());
    const char json_bad_member[] =
        "{\n  \"schema_version\": 1,\n  \"games\": [\n"
        "    {\"disc_id\": \"TEST00001\", \"title_name\": \"first\"},\n"
        "    {\"disc_id\": \"TEST00002\", \"is_prepared\": maybe}\n"
        "  ]\n}";
    write_test_file(fpath, json_bad_member, strlen(json_bad_member));
    assert(nk_library_load(&lib, fpath) == NK_ERROR_GENERIC);
    assert(nk_library_count(&lib) == 0);

    /* 5. Trailing corrupted garbage */
    printf("[HOSTILE_TEST] Subtest 5: trailing garbage\n"); fflush(stdout);
    snprintf(fpath, sizeof(fpath), "%s%ctrailing_garbage.json", test_dir, nk_platform_path_separator());
    const char json_garbage[] = "{\n  \"schema_version\": 1,\n  \"games\": []\n} CORRUPT_TRAILING_GARBAGE!!!";
    write_test_file(fpath, json_garbage, strlen(json_garbage));
    assert(nk_library_load(&lib, fpath) == NK_ERROR_GENERIC);

    /* 5b. Truncated games array EOF without closing bracket (regression test for ASan heap-buffer-overflow) */
    printf("[HOSTILE_TEST] Subtest 5b: truncated games array EOF\n"); fflush(stdout);
    snprintf(fpath, sizeof(fpath), "%s%ctruncated_array_eof.json", test_dir, nk_platform_path_separator());
    const char json_truncated_eof[] = "{\n  \"schema_version\": 1,\n  \"games\": [";
    write_test_file(fpath, json_truncated_eof, strlen(json_truncated_eof));
    assert(nk_library_load(&lib, fpath) == NK_ERROR_GENERIC);
    assert(nk_library_count(&lib) == 0);

    /* 6. Valid library save & roundtrip */
    printf("[HOSTILE_TEST] Subtest 6: valid roundtrip\n"); fflush(stdout);
    snprintf(fpath, sizeof(fpath), "%s%cvalid_roundtrip.json", test_dir, nk_platform_path_separator());
    nk_library_init(&lib);
    NkGameEntry valid_entry;
    memset(&valid_entry, 0, sizeof(valid_entry));
    snprintf(valid_entry.disc_id, sizeof(valid_entry.disc_id), "TEST00005");
    snprintf(valid_entry.title_name, sizeof(valid_entry.title_name), "Phase 5 Valid Fixture");
    snprintf(valid_entry.disc_version, sizeof(valid_entry.disc_version), "1.00");
    valid_entry.is_prepared = true;
    valid_entry.status = NK_STATUS_VERIFIED;
    assert(nk_library_add_or_update(&lib, &valid_entry) == NK_OK);
    assert(nk_library_save(&lib, fpath) == NK_OK);

    static NkLibrary loaded_lib;  /* too large for the stack (NK_MAX_GAMES) */
    assert(nk_library_load(&loaded_lib, fpath) == NK_OK);
    assert(nk_library_count(&loaded_lib) == 1);
    assert(nk_library_find_by_disc_id(&loaded_lib, "TEST00005") != NULL);

    /* 7. Backup (.bak) automatic recovery when primary is corrupt */
    printf("[HOSTILE_TEST] Subtest 7: automatic .bak recovery on primary corruption\n"); fflush(stdout);
    NkGameEntry second_entry;
    memset(&second_entry, 0, sizeof(second_entry));
    snprintf(second_entry.disc_id, sizeof(second_entry.disc_id), "TEST00006");
    snprintf(second_entry.title_name, sizeof(second_entry.title_name), "Second Entry");
    assert(nk_library_add_or_update(&lib, &second_entry) == NK_OK);
    assert(nk_library_save(&lib, fpath) == NK_OK);

    char bak_path[600];
    snprintf(bak_path, sizeof(bak_path), "%s.bak", fpath);
    assert(nk_platform_file_exists(bak_path));

    const char corrupt_primary[] = "CORRUPT_INVALID_JSON_CONTENT_TRUNCATED";
    write_test_file(fpath, corrupt_primary, strlen(corrupt_primary));

    static NkLibrary recovered_lib;  /* too large for the stack (NK_MAX_GAMES) */
    assert(nk_library_load(&recovered_lib, fpath) == NK_OK);
    assert(nk_library_count(&recovered_lib) >= 1);
    assert(nk_library_find_by_disc_id(&recovered_lib, "TEST00005") != NULL);

    /* 8. Simulated write failure (uncreatable path) */
    printf("[HOSTILE_TEST] Subtest 8: simulated write failure\n"); fflush(stdout);
    char bad_write_path[600];
    snprintf(bad_write_path, sizeof(bad_write_path), "%s%cbad_dir_nonexistent%cuncreatable.json",
             test_dir, nk_platform_path_separator(), nk_platform_path_separator());
    assert(nk_library_save(&lib, bad_write_path) == NK_ERROR_IO);

    /* 9. Simulated replace failure (target is an existing directory) */
    printf("[HOSTILE_TEST] Subtest 9: simulated replace failure\n"); fflush(stdout);
    char dir_as_target[600];
    snprintf(dir_as_target, sizeof(dir_as_target), "%.500s%ctarget_is_a_dir", test_dir, nk_platform_path_separator());
    assert(nk_platform_mkdir_p(dir_as_target));
    assert(nk_library_save(&lib, dir_as_target) == NK_ERROR_IO);
    /* Verify that dir_as_target.tmp was cleaned up */
    char tmp_check[600];
    snprintf(tmp_check, sizeof(tmp_check), "%.500s.tmp", dir_as_target);
    assert(!nk_platform_file_exists(tmp_check));

    /* 10. Corrupt primary + corrupt backup: fails closed cleanly without crash */
    printf("[HOSTILE_TEST] Subtest 10: corrupt primary + corrupt backup clean reset\n"); fflush(stdout);
    char double_corrupt_path[600];
    snprintf(double_corrupt_path, sizeof(double_corrupt_path), "%.500s%cdouble_corrupt.json", test_dir, nk_platform_path_separator());
    char double_bak_path[600];
    snprintf(double_bak_path, sizeof(double_bak_path), "%.500s.bak", double_corrupt_path);
    write_test_file(double_corrupt_path, "BAD_PRIMARY", 11);
    write_test_file(double_bak_path, "BAD_BACKUP", 10);
    static NkLibrary double_corrupt_lib;  /* too large for the stack (NK_MAX_GAMES) */
    assert(nk_library_load(&double_corrupt_lib, double_corrupt_path) == NK_ERROR_GENERIC);
    assert(nk_library_count(&double_corrupt_lib) == 0);

    /* 11. Zero-byte library file */
    printf("[HOSTILE_TEST] Subtest 11: zero-byte library file\n"); fflush(stdout);
    snprintf(fpath, sizeof(fpath), "%s%czero_byte_lib.json", test_dir, nk_platform_path_separator());
    write_test_file(fpath, "", 0);
    assert(nk_library_load(&lib, fpath) == NK_ERROR_IO);

    /* 12. Oversized library file (over NK_LIBRARY_MAX_BYTES) */
    printf("[HOSTILE_TEST] Subtest 12: oversized library file\n"); fflush(stdout);
    snprintf(fpath, sizeof(fpath), "%s%coversized_lib.json", test_dir, nk_platform_path_separator());
    size_t big_sz = (size_t)NK_LIBRARY_MAX_BYTES + 16u;
    char *big_buf = (char *)malloc(big_sz);
    assert(big_buf != NULL);
    memset(big_buf, ' ', big_sz);
    write_test_file(fpath, big_buf, big_sz);
    free(big_buf);
    assert(nk_library_load(&lib, fpath) == NK_ERROR_IO);

    /* 13. Overlong boot_executable path */
    printf("[HOSTILE_TEST] Subtest 13: overlong boot_executable path\n"); fflush(stdout);
    snprintf(fpath, sizeof(fpath), "%s%coverlong_boot_exec.json", test_dir, nk_platform_path_separator());
    char overlong_exec[300];
    memset(overlong_exec, 'E', 256);
    overlong_exec[256] = '\0';
    char overlong_json[2048];
    snprintf(overlong_json, sizeof(overlong_json),
        "{\n  \"schema_version\": 1,\n  \"games\": [\n    {\n      \"disc_id\": \"TEST00001\",\n      \"boot_executable\": \"%s\"\n    }\n  ]\n}",
        overlong_exec);
    write_test_file(fpath, overlong_json, strlen(overlong_json));
    assert(nk_library_load(&lib, fpath) == NK_ERROR_INVALID_EXECUTABLE);

    /* 14. Out-of-bounds enum values */
    printf("[HOSTILE_TEST] Subtest 14: out-of-bounds enum values\n"); fflush(stdout);
    snprintf(fpath, sizeof(fpath), "%s%coob_enum.json", test_dir, nk_platform_path_separator());
    const char json_oob_kind[] =
        "{\n  \"schema_version\": 1,\n  \"games\": [\n    {\n      \"disc_id\": \"TEST00001\",\n      \"executable_eboot_kind\": 999\n    }\n  ]\n}";
    write_test_file(fpath, json_oob_kind, strlen(json_oob_kind));
    assert(nk_library_load(&lib, fpath) == NK_ERROR_GENERIC);

    /* 15. Missing closing brackets at EOF */
    printf("[HOSTILE_TEST] Subtest 15: missing closing array bracket ]\n"); fflush(stdout);
    snprintf(fpath, sizeof(fpath), "%s%cmissing_closing_array.json", test_dir, nk_platform_path_separator());
    const char json_no_closing_array[] = "{\n  \"schema_version\": 1,\n  \"games\": [\n    {\n      \"disc_id\": \"TEST00001\"\n    }\n}";
    write_test_file(fpath, json_no_closing_array, strlen(json_no_closing_array));
    assert(nk_library_load(&lib, fpath) == NK_ERROR_GENERIC);

    printf("[HOSTILE_TEST] Subtest 16: missing closing root object bracket }\n"); fflush(stdout);
    snprintf(fpath, sizeof(fpath), "%s%cmissing_closing_obj.json", test_dir, nk_platform_path_separator());
    const char json_no_closing_obj[] = "{\n  \"schema_version\": 1,\n  \"games\": [\n    {\n      \"disc_id\": \"TEST00001\"\n    }\n  ]";
    write_test_file(fpath, json_no_closing_obj, strlen(json_no_closing_obj));
    assert(nk_library_load(&lib, fpath) == NK_ERROR_GENERIC);

    printf("[HOSTILE_TEST] Library JSON tests PASSED!\n");
    fflush(stdout);
}

/* Writes one library record whose title_name is the raw JSON string body
 * `title_body` (escapes included, quotes excluded) and loads it. */
static NkResult load_library_with_title_body(const char *fpath, const char *title_body,
                                             NkLibrary *lib) {
    char json[4096];
    snprintf(json, sizeof(json),
             "{\n  \"schema_version\": 1,\n  \"games\": [\n"
             "    {\"disc_id\": \"TEST00011\", \"title_name\": \"%s\", \"disc_version\": \"1.00\"}\n"
             "  ]\n}\n",
             title_body);
    write_test_file(fpath, json, strlen(json));
    return nk_library_load(lib, fpath);
}

static void test_library_json_string_escapes(const char *test_dir) {
    char fpath[512];
    static NkLibrary lib;  /* too large for the stack (NK_MAX_GAMES) */

    printf("[HOSTILE_TEST] Testing library.json string escapes...\n"); fflush(stdout);

    /* 1. Every RFC 8259 escape decodes to its exact UTF-8 bytes. Metadata is
     *    synthetic: the trademark sign, a surrogate pair and the short escapes. */
    struct { const char *body; const char *expect; } good[] = {
        { "Synthetic \\u2122 fixture", "Synthetic \xE2\x84\xA2 fixture" },
        { "Pair \\ud83c\\udfae end", "Pair \xF0\x9F\x8E\xAE end" },
        { "\\\"\\\\\\/\\b\\f\\n\\r\\t", "\"\\/\b\f\n\r\t" },
        { "\\u00e9t\\u00E9", "\xC3\xA9t\xC3\xA9" },
        { "\\u0041\\u007f", "A\x7f" },
        /* A NUL escape is a NUL byte: the C-string value ends there. */
        { "a\\u0000b", "a" },
    };
    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        snprintf(fpath, sizeof(fpath), "%s%cescape_ok_%zu.json", test_dir,
                 nk_platform_path_separator(), i);
        nk_library_init(&lib);
        assert(load_library_with_title_body(fpath, good[i].body, &lib) == NK_OK);
        assert(nk_library_count(&lib) == 1);
        const NkGameEntry *e = nk_library_get(&lib, 0);
        assert(e != NULL);
        assert(strcmp(e->title_name, good[i].expect) == 0);
    }

    /* 2. Malformed escapes and raw control characters fail the whole file with
     *    no entry and no invented bytes. Each case gets a fresh file name, so no
     *    .bak recovery copy can mask the failure. */
    const char *bad[] = {
        "bad \\x41 escape",
        "bad \\u12G4 hex",
        "bad \\u12",
        "lone \\ud83c high surrogate",
        "lone \\udfae low surrogate",
        "pair \\ud83c\\u0041 not a low surrogate",
        "raw \t tab",
        "raw \x01 control",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        snprintf(fpath, sizeof(fpath), "%s%cescape_bad_%zu.json", test_dir,
                 nk_platform_path_separator(), i);
        nk_library_init(&lib);
        assert(load_library_with_title_body(fpath, bad[i], &lib) == NK_ERROR_GENERIC);
        assert(nk_library_count(&lib) == 0);
    }

    /* 3. A decoded code point that does not fit the field is dropped whole.
     *    The field keeps only complete characters, never a split sequence. */
    char long_body[NK_MAX_TITLE_LEN + 64];
    size_t fill = sizeof(((NkGameEntry *)0)->title_name) - 2;
    memset(long_body, 'A', fill);
    memcpy(long_body + fill, "\\u2122", 6);
    long_body[fill + 6] = '\0';
    snprintf(fpath, sizeof(fpath), "%s%cescape_truncated.json", test_dir,
             nk_platform_path_separator());
    nk_library_init(&lib);
    assert(load_library_with_title_body(fpath, long_body, &lib) == NK_OK);
    assert(nk_library_count(&lib) == 1);
    const NkGameEntry *long_entry = nk_library_get(&lib, 0);
    assert(strlen(long_entry->title_name) == fill);
    for (size_t i = 0; i < fill; i++) assert(long_entry->title_name[i] == 'A');

    /* 4. The shared JSON reader decodes the same escapes. */
    const char json_text[] = "{\"k\": \"\\u2122\\ud83c\\udfae\"}";
    char parse_err[128] = "";
    NkJsonNode *root = nk_json_parse(json_text, strlen(json_text), parse_err, sizeof(parse_err));
    assert(root != NULL);
    const char *value = nk_json_get_string(nk_json_obj_get(root, "k"));
    assert(value != NULL);
    assert(strlen(value) == 7);
    assert(memcmp(value, "\xE2\x84\xA2\xF0\x9F\x8E\xAE", 7) == 0);
    nk_json_free(root);

    /* 5. Numbers with leading zeroes -> REJECT per RFC 8259 */
    const char *bad_numbers[] = {
        "{\"k\": 01}",
        "{\"k\": -01}",
        "{\"k\": 00}"
    };
    for (size_t i = 0; i < sizeof(bad_numbers) / sizeof(bad_numbers[0]); i++) {
        char err_buf[128] = "";
        NkJsonNode *n = nk_json_parse(bad_numbers[i], strlen(bad_numbers[i]), err_buf, sizeof(err_buf));
        assert(n == NULL);
        assert(strstr(err_buf, "leading zeros") != NULL || strstr(err_buf, "Invalid number") != NULL);
    }

    printf("[HOSTILE_TEST] Library string escape tests PASSED!\n"); fflush(stdout);
}

static void test_hostile_iso_parser(const char *test_dir) {
    char fpath[512];
    NkIsoMetadata meta;

    printf("[HOSTILE_TEST] Testing ISO parser resilience...\n");

    /* 1. Zero-byte file */
    snprintf(fpath, sizeof(fpath), "%s%czero_byte.iso", test_dir, nk_platform_path_separator());
    write_test_file(fpath, "", 0);
    assert(nk_iso_inspect(fpath, &meta) == NK_ERROR_INVALID_ISO);

    /* 2. Truncated ISO (< 16 sectors) */
    snprintf(fpath, sizeof(fpath), "%s%ctruncated.iso", test_dir, nk_platform_path_separator());
    uint8_t small_buf[1024];
    memset(small_buf, 0, sizeof(small_buf));
    write_test_file(fpath, small_buf, sizeof(small_buf));
    assert(nk_iso_inspect(fpath, &meta) == NK_ERROR_INVALID_ISO);

    /* 3. Corrupt PVD magic (17 sectors of zeroes) */
    snprintf(fpath, sizeof(fpath), "%s%cbad_magic.iso", test_dir, nk_platform_path_separator());
    uint8_t pvd_zeroes[17 * 2048];
    memset(pvd_zeroes, 0, sizeof(pvd_zeroes));
    write_test_file(fpath, pvd_zeroes, sizeof(pvd_zeroes));
    assert(nk_iso_inspect(fpath, &meta) == NK_ERROR_INVALID_ISO);

    /* 4. Valid PVD but root directory LBA points outside file (LBA 10000) */
    snprintf(fpath, sizeof(fpath), "%s%chostile_offset.iso", test_dir, nk_platform_path_separator());
    uint8_t hostile_iso[18 * 2048];
    memset(hostile_iso, 0, sizeof(hostile_iso));
    /* Sector 16: PVD */
    uint8_t *pvd = &hostile_iso[16 * 2048];
    pvd[0] = 0x01;
    memcpy(&pvd[1], "CD001", 5);
    memcpy(&pvd[40], "TEST_VOL                        ", 32);
    /* Root extent LBA = 10000 (exceeds 18 sectors!) */
    pvd[158] = 0x10;
    pvd[181] = 0x02; /* the root record is a directory */
    pvd[159] = 0x27;
    pvd[160] = 0x00;
    pvd[161] = 0x00;
    /* Root size = 2048 */
    pvd[166] = 0x00;
    pvd[167] = 0x08;
    pvd[168] = 0x00;
    pvd[169] = 0x00;
    /* Big-endian copies agree, so only the out-of-file extent is wrong. */
    pvd[164] = 0x27; pvd[165] = 0x10;
    pvd[172] = 0x08;
    write_test_file(fpath, hostile_iso, sizeof(hostile_iso));
    assert(nk_iso_inspect(fpath, &meta) == NK_ERROR_INVALID_ISO);

    /* 5. Extraction from that image stops at its root, before any path component. */
    char out_file[512];
    snprintf(out_file, sizeof(out_file), "%s%cextracted.bin", test_dir, nk_platform_path_separator());
    assert(nk_iso_extract_file(fpath, "A", out_file) == NK_ERROR_INVALID_ISO);

    /* 5b. Extraction with hostile depth. The root's record A is the root itself, so every
     * component of A/A/.../A resolves, and its record F is a file whose extent is the root's
     * own sector. Only the depth limit (16) can refuse a path of 17 components; of 16, the
     * path A/.../A/F extracts the root's own sector. A path that ends at the directory A
     * names no file, at any depth (a directory is never extracted as a file). */
    printf("[HOSTILE_TEST] Subtest 5b: extraction path deeper than the limit\n"); fflush(stdout);
    snprintf(fpath, sizeof(fpath), "%s%cself_nested.iso", test_dir, nk_platform_path_separator());
    {
        uint8_t nest_iso[18 * 2048];
        char nest_path[64] = "A";
        memset(nest_iso, 0, sizeof(nest_iso));
        uint8_t *pvd_nest = &nest_iso[16 * 2048];
        pvd_nest[0] = 0x01;
        memcpy(&pvd_nest[1], "CD001", 5);
        write_dir_record(pvd_nest, 156, "\0", 1, 17, 2048, true);
        write_dir_record(&nest_iso[17 * 2048], 0, "A", 1, 17, 2048, true);
        write_dir_record(&nest_iso[17 * 2048], 34, "F", 1, 17, 2048, false);
        write_test_file(fpath, nest_iso, sizeof(nest_iso));
        for (int level = 2; level <= 15; level++) strcat(nest_path, "/A");
        assert(nk_iso_extract_file(fpath, nest_path, out_file) == NK_ERROR_FILE_NOT_FOUND);
        strcat(nest_path, "/F");
        assert(nk_iso_extract_file(fpath, nest_path, out_file) == NK_OK);
        snprintf(nest_path, sizeof(nest_path), "A");
        for (int level = 2; level <= 16; level++) strcat(nest_path, "/A");
        assert(nk_iso_extract_file(fpath, nest_path, out_file) == NK_ERROR_FILE_NOT_FOUND);
        strcat(nest_path, "/F");
        assert(nk_iso_extract_file(fpath, nest_path, out_file) == NK_ERROR_INVALID_ISO);
        snprintf(nest_path, sizeof(nest_path), "A");
        for (int level = 2; level <= 17; level++) strcat(nest_path, "/A");
        assert(nk_iso_extract_file(fpath, nest_path, out_file) == NK_ERROR_INVALID_ISO);
    }

    /* 6. Directory record crossing sector boundary (ECMA-119 6.8.1.1) */
    printf("[HOSTILE_TEST] Subtest 6: directory record crossing sector boundary\n"); fflush(stdout);
    snprintf(fpath, sizeof(fpath), "%s%csector_cross.iso", test_dir, nk_platform_path_separator());
    uint8_t cross_iso[18 * 2048];
    memset(cross_iso, 0, sizeof(cross_iso));
    uint8_t *pvd_cross = &cross_iso[16 * 2048];
    pvd_cross[0] = 0x01;
    memcpy(&pvd_cross[1], "CD001", 5);
    memcpy(&pvd_cross[40], "SECTOR_CROSS_VOL                ", 32);
    pvd_cross[158] = 17; pvd_cross[159] = 0; pvd_cross[160] = 0; pvd_cross[161] = 0;
    pvd_cross[181] = 0x02; /* the root record is a directory */
    pvd_cross[162] = 0; pvd_cross[163] = 0; pvd_cross[164] = 0; pvd_cross[165] = 17;
    pvd_cross[166] = 0x00; pvd_cross[167] = 0x08; pvd_cross[168] = 0; pvd_cross[169] = 0;
    pvd_cross[170] = 0; pvd_cross[171] = 0; pvd_cross[172] = 0x08; pvd_cross[173] = 0x00;
    uint8_t *sec17 = &cross_iso[17 * 2048];
    fill_dir_chain(sec17, 2040);
    sec17[2040] = 34; /* 2040 + 34 = 2074 > 2048 -> crosses boundary! */
    write_test_file(fpath, cross_iso, sizeof(cross_iso));
    /* MUST be rejected with NK_ERROR_INVALID_ISO */
    assert(nk_iso_inspect(fpath, &meta) == NK_ERROR_INVALID_ISO);

    /* 6b. A record's fields and identifier lie inside the record (ECMA-119 9.1). The identifier
     * below runs past its record's end, so read as a name it is bytes of the next record. */
    printf("[HOSTILE_TEST] Subtest 6b: directory identifier past its record\n"); fflush(stdout);
    snprintf(fpath, sizeof(fpath), "%s%cname_past_record.iso", test_dir, nk_platform_path_separator());
    uint8_t short_iso[20 * 2048];
    memset(short_iso, 0, sizeof(short_iso));
    uint8_t *pvd_short = &short_iso[16 * 2048];
    pvd_short[0] = 0x01;
    memcpy(&pvd_short[1], "CD001", 5);
    memcpy(&pvd_short[40], "SHORT_RECORD_VOL                ", 32);
    write_dir_record(pvd_short, 156, "\0", 1, 17, 2048, true);
    write_dir_record(&short_iso[17 * 2048], 0, "PSP_GAME", 8, 18, 2048, true);
    short_iso[17 * 2048] = 34;
    write_test_file(fpath, short_iso, sizeof(short_iso));
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(fpath, &meta) == NK_ERROR_INVALID_ISO);
    assert(!meta.has_psp_game_folder);
    assert(nk_iso_extract_file(fpath, "PSP_GAME", out_file) == NK_ERROR_INVALID_ISO);

    /* The same rule inside PSP_GAME, where PARAM.SFO is found. */
    write_dir_record(&short_iso[17 * 2048], 0, "PSP_GAME", 8, 18, 2048, true);
    write_dir_record(&short_iso[18 * 2048], 0, "PARAM.SFO;1", 11, 19, 100, false);
    short_iso[18 * 2048] = 34;
    write_test_file(fpath, short_iso, sizeof(short_iso));
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(fpath, &meta) == NK_ERROR_INVALID_ISO);
    /* Sector 19 is no PARAM.SFO either, so the refusal must name the short record. */
    assert(strstr(meta.error_message, "too short for its identifier") != NULL);

    /* A one-byte record in the last byte of the directory: its fields would lie past the
     * allocation, which the sanitizer legs of fuzz-parsers and this test see as an overread. */
    memset(&short_iso[17 * 2048], 0, 2048);
    fill_dir_chain(&short_iso[17 * 2048], 2047);
    short_iso[17 * 2048 + 2047] = 1;
    write_test_file(fpath, short_iso, sizeof(short_iso));
    assert(nk_iso_inspect(fpath, &meta) == NK_ERROR_INVALID_ISO);

    /* 7. Both-endian disagreement (ECMA-119 7.3.3) */
    printf("[HOSTILE_TEST] Subtest 7: both-endian disagreement\n"); fflush(stdout);
    snprintf(fpath, sizeof(fpath), "%s%cendian_disagree.iso", test_dir, nk_platform_path_separator());
    uint8_t endian_iso[19 * 2048];
    memset(endian_iso, 0, sizeof(endian_iso));
    uint8_t *pvd_endian = &endian_iso[16 * 2048];
    pvd_endian[0] = 0x01;
    memcpy(&pvd_endian[1], "CD001", 5);
    memcpy(&pvd_endian[40], "ENDIAN_TEST_VOL                 ", 32);
    pvd_endian[158] = 17; pvd_endian[159] = 0; pvd_endian[160] = 0; pvd_endian[161] = 0;
    pvd_endian[181] = 0x02; /* the root record is a directory */
    pvd_endian[162] = 0; pvd_endian[163] = 0; pvd_endian[164] = 0; pvd_endian[165] = 17;
    pvd_endian[166] = 0x00; pvd_endian[167] = 0x08; pvd_endian[168] = 0; pvd_endian[169] = 0;
    pvd_endian[170] = 0; pvd_endian[171] = 0; pvd_endian[172] = 0x08; pvd_endian[173] = 0x00;
    uint8_t *sec17_endian = &endian_iso[17 * 2048];
    sec17_endian[0] = 42; /* rec_len */
    sec17_endian[2] = 18; sec17_endian[3] = 0; sec17_endian[4] = 0; sec17_endian[5] = 0; /* LE = 18 */
    sec17_endian[6] = 0; sec17_endian[7] = 0; sec17_endian[8] = 0x03; sec17_endian[9] = 0xE7; /* BE = 999 (DISAGREEMENT) */
    sec17_endian[10] = 0x00; sec17_endian[11] = 0x08; sec17_endian[12] = 0; sec17_endian[13] = 0;
    sec17_endian[14] = 0; sec17_endian[15] = 0; sec17_endian[16] = 0x08; sec17_endian[17] = 0x00;
    sec17_endian[32] = 8;
    memcpy(&sec17_endian[33], "PSP_GAME", 8);
    write_test_file(fpath, endian_iso, sizeof(endian_iso));
    /* Audit 2026-11-17 (F-02d33f36): the record is refused, as the stager and
     * iso_inspect.py refuse it. It used to be skipped, and the damaged disc was
     * accepted as one without PSP_GAME. */
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(fpath, &meta) == NK_ERROR_INVALID_ISO);
    assert(strstr(meta.error_message, "both-endian") != NULL);
    assert(!meta.has_psp_game_folder);

    /* 7b. The same disagreement on the PARAM.SFO record inside PSP_GAME. */
    memset(sec17_endian, 0, 2048);
    write_dir_record(sec17_endian, 0, "PSP_GAME", 8, 18, 2048, true);
    write_dir_record(&endian_iso[18 * 2048], 0, "PARAM.SFO;1", 11, 18, 64, false);
    endian_iso[18 * 2048 + 17] = 65; /* big-endian size: 65, not 64 */
    write_test_file(fpath, endian_iso, sizeof(endian_iso));
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(fpath, &meta) == NK_ERROR_INVALID_ISO);
    assert(strstr(meta.error_message, "PSP_GAME directory record") != NULL);
    assert(strstr(meta.error_message, "both-endian") != NULL);

    /* 8. Duplicate SFO keys */
    printf("[HOSTILE_TEST] Subtest 8a: conflicting duplicate SFO keys (must reject as ambiguous)\n"); fflush(stdout);
    snprintf(fpath, sizeof(fpath), "%s%cdup_sfo_conflict.iso", test_dir, nk_platform_path_separator());
    uint8_t dup_iso[20 * 2048];
    memset(dup_iso, 0, sizeof(dup_iso));
    uint8_t *pvd_dup = &dup_iso[16 * 2048];
    pvd_dup[0] = 0x01;
    memcpy(&pvd_dup[1], "CD001", 5);
    memcpy(&pvd_dup[40], "DUP_SFO_VOL                     ", 32);
    pvd_dup[158] = 17; pvd_dup[159] = 0; pvd_dup[160] = 0; pvd_dup[161] = 0;
    pvd_dup[181] = 0x02; /* the root record is a directory */
    pvd_dup[162] = 0; pvd_dup[163] = 0; pvd_dup[164] = 0; pvd_dup[165] = 17;
    pvd_dup[166] = 0x00; pvd_dup[167] = 0x08; pvd_dup[168] = 0; pvd_dup[169] = 0;
    pvd_dup[170] = 0; pvd_dup[171] = 0; pvd_dup[172] = 0x08; pvd_dup[173] = 0;
    write_dir_record(pvd_dup, 156, "\0", 1, 17, 2048, true);
    write_dir_record(&dup_iso[17 * 2048], 0, "\0", 1, 17, 2048, true);
    write_dir_record(&dup_iso[17 * 2048], 34, "\1", 1, 17, 2048, true);
    write_dir_record(&dup_iso[17 * 2048], 68, "PSP_GAME", 8, 18, 2048, true);
    write_dir_record(&dup_iso[18 * 2048], 0, "\0", 1, 18, 2048, true);
    write_dir_record(&dup_iso[18 * 2048], 34, "\1", 1, 17, 2048, true);
    write_dir_record(&dup_iso[18 * 2048], 68, "PARAM.SFO;1", 11, 19, 100, false);

    uint8_t *sfo = &dup_iso[19 * 2048];
    sfo[0] = 0x00; sfo[1] = 'P'; sfo[2] = 'S'; sfo[3] = 'F';
    sfo[4] = 0x01; sfo[5] = 0x01;
    sfo[8] = 52; sfo[9] = 0; sfo[10] = 0; sfo[11] = 0;
    sfo[12] = 68; sfo[13] = 0; sfo[14] = 0; sfo[15] = 0;
    sfo[16] = 2; sfo[17] = 0; sfo[18] = 0; sfo[19] = 0;

    sfo[20] = 0; sfo[21] = 0;
    sfo[22] = 0x04; sfo[23] = 0x02;
    sfo[24] = 10; sfo[25] = 0; sfo[26] = 0; sfo[27] = 0;
    sfo[28] = 16; sfo[29] = 0; sfo[30] = 0; sfo[31] = 0;
    sfo[32] = 0; sfo[33] = 0; sfo[34] = 0; sfo[35] = 0;

    sfo[36] = 8; sfo[37] = 0;
    sfo[38] = 0x04; sfo[39] = 0x02;
    sfo[40] = 10; sfo[41] = 0; sfo[42] = 0; sfo[43] = 0;
    sfo[44] = 16; sfo[45] = 0; sfo[46] = 0; sfo[47] = 0;
    sfo[48] = 10; sfo[49] = 0; sfo[50] = 0; sfo[51] = 0;

    memcpy(&sfo[52], "DISC_ID\0", 8);
    memcpy(&sfo[60], "DISC_ID\0", 8);
    memcpy(&sfo[68], "UCUS98701\0", 10);
    memcpy(&sfo[78], "MALICIOUS\0", 10);

    write_test_file(fpath, dup_iso, sizeof(dup_iso));
    memset(&meta, 0, sizeof(meta));
    /* Conflicting duplicate keys MUST be rejected with NK_ERROR_INVALID_ISO */
    assert(nk_iso_inspect(fpath, &meta) == NK_ERROR_INVALID_ISO);

    printf("[HOSTILE_TEST] Subtest 8b: byte-identical duplicate SFO keys (must accept)\n"); fflush(stdout);
    char fpath_identical[512];
    snprintf(fpath_identical, sizeof(fpath_identical), "%s%cdup_sfo_identical.iso", test_dir, nk_platform_path_separator());
    memcpy(&sfo[78], "UCUS98701\0", 10); /* Same byte-identical value */
    write_test_file(fpath_identical, dup_iso, sizeof(dup_iso));
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(fpath_identical, &meta) == NK_OK);
    assert(strcmp(meta.disc_id, "UCUS98701") == 0);

    /* 9. ECMA-119 6.8.1.1 Sector Boundary Edge Cases */
    printf("[HOSTILE_TEST] Subtest 9a: valid sector padding (rec_len = 0 at byte 2040)\n"); fflush(stdout);
    char fpath_pad[512];
    snprintf(fpath_pad, sizeof(fpath_pad), "%s%csector_padding.iso", test_dir, nk_platform_path_separator());
    uint8_t pad_iso[19 * 2048];
    memset(pad_iso, 0, sizeof(pad_iso));
    uint8_t *pvd_pad = &pad_iso[16 * 2048];
    pvd_pad[0] = 0x01;
    memcpy(&pvd_pad[1], "CD001", 5);
    memcpy(&pvd_pad[40], "PAD_VOL                         ", 32);
    pvd_pad[158] = 17; pvd_pad[165] = 17;
    pvd_pad[181] = 0x02; /* the root record is a directory */
    pvd_pad[166] = 0x00; pvd_pad[167] = 0x10; /* 4096 bytes (2 sectors: 17 and 18) */
    pvd_pad[172] = 0x10; pvd_pad[173] = 0x00;
    /* In sector 17, fill chain up to 2000, and byte 2000 is 0 (padding) */
    fill_dir_chain(&pad_iso[17 * 2048], 2000);
    pad_iso[17 * 2048 + 2000] = 0; /* padding */
    /* In sector 18 (offset 18*2048), put valid record */
    pad_iso[18 * 2048 + 0] = 34;
    pad_iso[18 * 2048 + 32] = 1;
    write_test_file(fpath_pad, pad_iso, sizeof(pad_iso));
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(fpath_pad, &meta) == NK_OK);

    printf("[HOSTILE_TEST] Subtest 9b: record exactly ending at sector edge (rec_len 48 at 2000)\n"); fflush(stdout);
    char fpath_edge[512];
    snprintf(fpath_edge, sizeof(fpath_edge), "%s%csector_edge.iso", test_dir, nk_platform_path_separator());
    fill_dir_chain(&pad_iso[17 * 2048], 2000);
    pad_iso[17 * 2048 + 2000] = 48; /* 2000 + 48 = 2048 (exact edge) */
    pad_iso[17 * 2048 + 2000 + 32] = 1;
    write_test_file(fpath_edge, pad_iso, sizeof(pad_iso));
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(fpath_edge, &meta) == NK_OK);

    printf("[HOSTILE_TEST] Subtest 9c: one-byte-over boundary (rec_len 49 at 2000 -> 2049)\n"); fflush(stdout);
    char fpath_over[512];
    snprintf(fpath_over, sizeof(fpath_over), "%s%csector_over.iso", test_dir, nk_platform_path_separator());
    fill_dir_chain(&pad_iso[17 * 2048], 2000);
    pad_iso[17 * 2048 + 2000] = 49; /* 2000 + 49 = 2049 > 2048 */
    write_test_file(fpath_over, pad_iso, sizeof(pad_iso));
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(fpath_over, &meta) == NK_ERROR_INVALID_ISO);

    printf("[HOSTILE_TEST] Subtest 9d: absurd record length (rec_len 255 at 2000)\n"); fflush(stdout);
    char fpath_absurd[512];
    snprintf(fpath_absurd, sizeof(fpath_absurd), "%s%csector_absurd.iso", test_dir, nk_platform_path_separator());
    fill_dir_chain(&pad_iso[17 * 2048], 2000);
    pad_iso[17 * 2048 + 2000] = 255;
    write_test_file(fpath_absurd, pad_iso, sizeof(pad_iso));
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(fpath_absurd, &meta) == NK_ERROR_INVALID_ISO);

    printf("[HOSTILE_TEST] Subtest 9e: truncated next sector (root size 4096 but file 18 sectors)\n"); fflush(stdout);
    char fpath_trunc[512];
    snprintf(fpath_trunc, sizeof(fpath_trunc), "%s%csector_trunc.iso", test_dir, nk_platform_path_separator());
    /* Sector 17 back to 9a's valid state, so the missing sector is the only defect. */
    fill_dir_chain(&pad_iso[17 * 2048], 2000);
    pad_iso[17 * 2048 + 2000] = 0;
    /* Write only 18 sectors: sector 17 exists, but sector 18 does not! */
    write_test_file(fpath_trunc, pad_iso, 18 * 2048);
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(fpath_trunc, &meta) == NK_ERROR_INVALID_ISO);
    /* The refusal is the root extent's: nk_iso_inspect applies the reader's root-extent
     * rule (nk_iso_pvd_root_extent), whose message names the bounds among its causes. */
    assert(strstr(meta.error_message, "Root directory extent is invalid") != NULL);
    assert(strstr(meta.error_message, "extends beyond the ISO file") != NULL);

    char fpath_scan[512];
    snprintf(fpath_scan, sizeof(fpath_scan), "%s%cscan_identity.iso", test_dir, nk_platform_path_separator());
    static uint8_t scan_iso[20 * 2048];
    memset(scan_iso, 0, sizeof(scan_iso));
    uint8_t *spvd = &scan_iso[16 * 2048];
    spvd[0] = 0x01;
    memcpy(&spvd[1], "CD001", 5);
    memcpy(&spvd[40], "SCANPROBE_VOL                   ", 32);
    /* Root extent LBA = 17 (an empty directory sector), size = 2048 */
    spvd[158] = 17; spvd[159] = 0; spvd[160] = 0; spvd[161] = 0;
    spvd[181] = 0x02; /* the root record is a directory */
    spvd[165] = 17; /* big-endian copy */
    spvd[166] = 0x00; spvd[167] = 0x08; spvd[168] = 0; spvd[169] = 0;
    spvd[172] = 0x08; /* big-endian copy */
    /* Catalog-known disc id present only as loose bytes, with no SFO structure */
    memcpy(&scan_iso[18 * 2048], "TEST00001", 9);
    write_test_file(fpath_scan, scan_iso, sizeof(scan_iso));
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(fpath_scan, &meta) == NK_OK);
    assert(strcmp(meta.disc_id, "UNKNOWN") == 0);
    assert(strcmp(meta.title_name, "Unknown PSP Title") == 0);
    assert(meta.param_sfo_parsed == false);
    assert(meta.is_supported == false);
    assert(meta.status != NK_STATUS_VERIFIED);
    assert(meta.matched_title_id[0] == '\0');

    printf("[HOSTILE_TEST] embedded valid SFO with no directory provenance\n"); fflush(stdout);
    char fpath_embed[512];
    snprintf(fpath_embed, sizeof(fpath_embed), "%s%cembedded_sfo.iso", test_dir, nk_platform_path_separator());
    static uint8_t embed_iso[20 * 2048];
    memset(embed_iso, 0, sizeof(embed_iso));
    uint8_t *epvd = &embed_iso[16 * 2048];
    epvd[0] = 0x01;
    memcpy(&epvd[1], "CD001", 5);
    memcpy(&epvd[40], "EMBEDPROBE_VOL                  ", 32);
    /* Root extent is sector 17, an empty directory: PARAM.SFO is NOT reachable. */
    epvd[158] = 17; epvd[166] = 0x00; epvd[167] = 0x08;
    epvd[181] = 0x02; /* the root record is a directory */
    epvd[165] = 17; epvd[172] = 0x08; /* big-endian copies */

    /* A well-formed one-entry SFO parked in unreferenced sector 18. Every
       string is copied without its terminator; the buffer is already zeroed. */
    uint8_t *esfo = &embed_iso[18 * 2048];
    esfo[1] = 'P'; esfo[2] = 'S'; esfo[3] = 'F';
    esfo[4] = 0x01; esfo[5] = 0x01;
    esfo[8] = 36;               /* key table offset   */
    esfo[12] = 44;              /* data table offset  */
    esfo[16] = 1;               /* one entry          */
    esfo[20] = 0; esfo[21] = 0; /* key offset 0       */
    esfo[22] = 0x04;            /* format 0x0204:     */
    esfo[23] = 0x02;            /* NUL-terminated UTF-8 */
    esfo[24] = 10;              /* data length        */
    esfo[28] = 10;              /* data max length    */
    esfo[32] = 0;               /* data offset 0      */
    memcpy(&esfo[36], "DISC_ID", 7);
    memcpy(&esfo[44], "TEST00001", 9);

    write_test_file(fpath_embed, embed_iso, sizeof(embed_iso));
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(fpath_embed, &meta) == NK_OK);
    assert(strcmp(meta.disc_id, "UNKNOWN") == 0);
    assert(strcmp(meta.title_name, "Unknown PSP Title") == 0);
    assert(meta.param_sfo_parsed == false);
    assert(meta.is_supported == false);
    assert(meta.status != NK_STATUS_VERIFIED);
    assert(meta.matched_title_id[0] == '\0');


    /* 11. An identity field declaring a non-string parameter format.
     *
     * The parser ignored the format field at entry offset +2 and decoded the
     * bytes as text whatever it said. tools/nk_core/iso_inspect.py does not:
     * for an integer format it yields the decoded number, and for an
     * unrecognised one an empty string. A disc whose DISC_ID declared a
     * non-string format could therefore be matched to a catalog title by the
     * native reader and not by the canonical one -- the exact divergence the
     * two parsers exist to prevent. Identity is decoded only from UTF-8.
     *
     * The image is otherwise the directory-reachable, well-formed one used
     * above, so nothing but the format field can explain a rejection. */
    printf("[HOSTILE_TEST] Subtest 11: non-string SFO parameter format\n"); fflush(stdout);
    char fpath_fmt[512];
    snprintf(fpath_fmt, sizeof(fpath_fmt), "%s%csfo_int_discid.iso", test_dir, nk_platform_path_separator());

    static uint8_t fmt_iso[20 * 2048];
    memset(fmt_iso, 0, sizeof(fmt_iso));
    uint8_t *fpvd = &fmt_iso[16 * 2048];
    fpvd[0] = 0x01;
    memcpy(&fpvd[1], "CD001", 5);
    memcpy(&fpvd[40], "FMT_PROBE_VOL                   ", 32);
    fpvd[158] = 17; fpvd[159] = 0; fpvd[160] = 0; fpvd[161] = 0;
    fpvd[181] = 0x02; /* the root record is a directory */
    fpvd[162] = 0; fpvd[163] = 0; fpvd[164] = 0; fpvd[165] = 17;
    fpvd[166] = 0x00; fpvd[167] = 0x08; fpvd[168] = 0; fpvd[169] = 0;
    fpvd[170] = 0; fpvd[171] = 0; fpvd[172] = 0x08; fpvd[173] = 0;
    write_dir_record(fpvd, 156, "\0", 1, 17, 2048, true);
    write_dir_record(&fmt_iso[17 * 2048], 0, "\0", 1, 17, 2048, true);
    write_dir_record(&fmt_iso[17 * 2048], 34, "\1", 1, 17, 2048, true);
    write_dir_record(&fmt_iso[17 * 2048], 68, "PSP_GAME", 8, 18, 2048, true);
    write_dir_record(&fmt_iso[18 * 2048], 0, "\0", 1, 18, 2048, true);
    write_dir_record(&fmt_iso[18 * 2048], 34, "\1", 1, 17, 2048, true);
    write_dir_record(&fmt_iso[18 * 2048], 68, "PARAM.SFO;1", 11, 19, 100, false);

    uint8_t *fsfo = &fmt_iso[19 * 2048];
    fsfo[0] = 0x00; fsfo[1] = 'P'; fsfo[2] = 'S'; fsfo[3] = 'F';
    fsfo[4] = 0x01; fsfo[5] = 0x01;
    fsfo[8] = 36; fsfo[9] = 0; fsfo[10] = 0; fsfo[11] = 0;
    fsfo[12] = 44; fsfo[13] = 0; fsfo[14] = 0; fsfo[15] = 0;
    fsfo[16] = 1; fsfo[17] = 0; fsfo[18] = 0; fsfo[19] = 0;
    fsfo[20] = 0; fsfo[21] = 0;
    fsfo[22] = 0x04; fsfo[23] = 0x04;
    fsfo[24] = 10; fsfo[25] = 0; fsfo[26] = 0; fsfo[27] = 0;
    fsfo[28] = 10; fsfo[29] = 0; fsfo[30] = 0; fsfo[31] = 0;
    fsfo[32] = 0; fsfo[33] = 0; fsfo[34] = 0; fsfo[35] = 0;
    memcpy(&fsfo[36], "DISC_ID", 7);
    memcpy(&fsfo[44], "TEST00001", 9);

    write_test_file(fpath_fmt, fmt_iso, sizeof(fmt_iso));
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(fpath_fmt, &meta) == NK_ERROR_INVALID_ISO);
    assert(meta.is_supported == false);
    assert(meta.matched_title_id[0] == '\0');

    /* The same image with the string format parses and identifies. Without
     * this the subtest above could pass for some unrelated reason. */
    fsfo[22] = 0x04; fsfo[23] = 0x02;   /* format 0x0204 */
    write_test_file(fpath_fmt, fmt_iso, sizeof(fmt_iso));
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(fpath_fmt, &meta) == NK_OK);
    assert(strcmp(meta.disc_id, "TEST00001") == 0);

    printf("[HOSTILE_TEST] ISO parser tests PASSED!\n");
}

static void write_le16_test(uint8_t *dst, uint16_t value) {
    dst[0] = (uint8_t)value;
    dst[1] = (uint8_t)(value >> 8);
}

static void write_le32_test(uint8_t *dst, uint32_t value) {
    dst[0] = (uint8_t)value;
    dst[1] = (uint8_t)(value >> 8);
    dst[2] = (uint8_t)(value >> 16);
    dst[3] = (uint8_t)(value >> 24);
}

static void write_both_endian_test(uint8_t *dst, uint32_t value) {
    write_le32_test(dst, value);
    dst[4] = (uint8_t)(value >> 24);
    dst[5] = (uint8_t)(value >> 16);
    dst[6] = (uint8_t)(value >> 8);
    dst[7] = (uint8_t)value;
}

static size_t append_iso_record_test(uint8_t *directory, size_t offset,
                                     const uint8_t *name, uint8_t name_size,
                                     uint32_t lba, uint32_t size, bool is_dir) {
    size_t record_size = 33u + name_size;
    if ((record_size & 1u) != 0) record_size++;
    /* The length is one byte: a longer record would wrap and describe another one. */
    assert(record_size <= 255u);
    uint8_t *record = directory + offset;
    memset(record, 0, record_size);
    record[0] = (uint8_t)record_size;
    write_both_endian_test(record + 2, lba);
    write_both_endian_test(record + 10, size);
    record[25] = is_dir ? 2u : 0u;
    record[28] = 1u;
    record[31] = 1u;
    record[32] = name_size;
    memcpy(record + 33, name, name_size);
    return offset + record_size;
}

static void build_executable_iso_test(const char *path,
                                      const void *eboot, size_t eboot_size,
                                      const void *boot, size_t boot_size) {
    const size_t sector_size = 2048;
    const size_t image_size = 22u * sector_size;
    uint8_t *image = (uint8_t *)calloc(image_size, 1);
    assert(image != NULL);
    assert(eboot_size <= sector_size && boot_size <= sector_size);

    uint8_t *pvd = image + 16u * sector_size;
    pvd[0] = 1;
    memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 1;
    write_both_endian_test(pvd + 158, 17);
    pvd[181] = 0x02; /* the root record is a directory */
    write_both_endian_test(pvd + 166, (uint32_t)sector_size);
    {
        const uint8_t dot[] = { 0 };
        append_iso_record_test(pvd + 156, 0, dot, 1, 17,
                               (uint32_t)sector_size, true);
    }

    uint8_t *root = image + 17u * sector_size;
    uint8_t *game = image + 18u * sector_size;
    uint8_t *sysdir = image + 19u * sector_size;
    const uint8_t dot[] = { 0 }, dotdot[] = { 1 };
    size_t used = 0;
    used = append_iso_record_test(root, used, dot, 1, 17, (uint32_t)sector_size, true);
    used = append_iso_record_test(root, used, dotdot, 1, 17, (uint32_t)sector_size, true);
    used = append_iso_record_test(root, used, (const uint8_t *)"PSP_GAME", 8,
                                  18, (uint32_t)sector_size, true);
    (void)used;

    used = 0;
    used = append_iso_record_test(game, used, dot, 1, 18, (uint32_t)sector_size, true);
    used = append_iso_record_test(game, used, dotdot, 1, 17, (uint32_t)sector_size, true);
    used = append_iso_record_test(game, used, (const uint8_t *)"SYSDIR", 6,
                                  19, (uint32_t)sector_size, true);
    (void)used;

    used = 0;
    used = append_iso_record_test(sysdir, used, dot, 1, 19, (uint32_t)sector_size, true);
    used = append_iso_record_test(sysdir, used, dotdot, 1, 18, (uint32_t)sector_size, true);
    used = append_iso_record_test(sysdir, used, (const uint8_t *)"EBOOT.BIN;1", 11,
                                  20, (uint32_t)eboot_size, false);
    append_iso_record_test(sysdir, used, (const uint8_t *)"BOOT.BIN;1", 10,
                           21, (uint32_t)boot_size, false);
    if (eboot_size) memcpy(image + 20u * sector_size, eboot, eboot_size);
    if (boot_size) memcpy(image + 21u * sector_size, boot, boot_size);
    write_test_file(path, image, image_size);
    free(image);
}

/* Build a two-entry UTF-8 PARAM.SFO (DISC_ID then TITLE) the way the shared
   parser reads it: header, entry table, key table, padded data table. */
static size_t build_sfo_test(uint8_t *dst, size_t cap, const char *disc_id,
                             const char *title) {
    const size_t key_table_start = 52;
    const size_t data_table_start = 68;
    const size_t title_value_offset = 12;
    size_t disc_len = strlen(disc_id);
    size_t title_len = strlen(title);
    size_t total = data_table_start + title_value_offset +
                   ((title_len + 1u + 3u) & ~(size_t)3u);
    if (total > cap) return 0;
    memset(dst, 0, total);
    dst[0] = 0x00; dst[1] = 'P'; dst[2] = 'S'; dst[3] = 'F';
    dst[4] = 0x01; dst[5] = 0x01;
    write_le32_test(dst + 8, (uint32_t)key_table_start);
    write_le32_test(dst + 12, (uint32_t)data_table_start);
    write_le32_test(dst + 16, 2);

    write_le16_test(dst + 20, 0);
    write_le16_test(dst + 22, 0x0204);
    write_le32_test(dst + 24, (uint32_t)(disc_len + 1));
    write_le32_test(dst + 28, (uint32_t)(disc_len + 1));
    write_le32_test(dst + 32, 0);

    write_le16_test(dst + 36, 8);
    write_le16_test(dst + 38, 0x0204);
    write_le32_test(dst + 40, (uint32_t)(title_len + 1));
    write_le32_test(dst + 44, (uint32_t)(title_len + 1));
    write_le32_test(dst + 48, (uint32_t)title_value_offset);

    memcpy(dst + key_table_start, "DISC_ID\0", 8);
    memcpy(dst + key_table_start + 8, "TITLE\0", 6);
    memcpy(dst + data_table_start, disc_id, disc_len);
    memcpy(dst + data_table_start + title_value_offset, title, title_len);
    return total;
}

static void build_pbp_header_test(uint8_t header[40], const uint32_t *offsets) {
    memset(header, 0, 40);
    header[0] = 0x00; header[1] = 'P'; header[2] = 'B'; header[3] = 'P';
    write_le32_test(header + 4, 0x00010000u);
    for (uint32_t index = 0; index < 8; index++) {
        write_le32_test(header + 8 + index * 4, offsets[index]);
    }
}

static void write_pbp_test(const char *path, const uint8_t *header,
                           size_t header_len, const uint8_t *body,
                           size_t body_size) {
    size_t total = header_len + body_size;
    uint8_t *buffer = (uint8_t *)calloc(total + 1u, 1);
    assert(buffer != NULL);
    if (header_len) memcpy(buffer, header, header_len);
    if (body_size) memcpy(buffer + header_len, body, body_size);
    write_test_file(path, buffer, total);
    free(buffer);
}

/* A PlayStation Store package must be refused at a named boundary with the
   sentence it carries, instead of being reported as a disc with no volume
   descriptor. Every hostile variant still has to fail closed. */
static void test_hostile_pbp_package(const char *test_dir) {
    char path[600];
    uint8_t header[40];
    uint8_t sfo[512];
    uint32_t offsets[8];
    NkIsoMetadata meta;
    size_t sfo_size;
    int index;

    printf("[HOSTILE_TEST] Testing PBP package identification...\n"); fflush(stdout);

    printf("[HOSTILE_TEST] PBP subtest 1: well-formed package names its title\n"); fflush(stdout);
    snprintf(path, sizeof(path), "%s%cpbp-package.iso", test_dir, nk_platform_path_separator());
    sfo_size = build_sfo_test(sfo, sizeof(sfo), "TEST00424", "Hostile PBP Title");
    assert(sfo_size > 0);
    offsets[0] = 40;
    for (index = 1; index < 8; index++) offsets[index] = (uint32_t)(40 + sfo_size);
    build_pbp_header_test(header, offsets);
    write_pbp_test(path, header, sizeof(header), sfo, sfo_size);
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(path, &meta) == NK_ERROR_INVALID_ISO);
    assert(strcmp(meta.boundary_code, "PBP_PACKAGE_UNSUPPORTED") == 0);
    assert(strstr(meta.error_message, "Hostile PBP Title") != NULL);
    assert(strstr(meta.error_message, "TEST00424") != NULL);
    assert(strstr(meta.error_message, "disc image") != NULL);
    assert(strchr(meta.error_message, '#') == NULL);
    assert(strcmp(meta.disc_id, "TEST00424") == 0);

    printf("[HOSTILE_TEST] PBP subtest 2: package without a TITLE reports the ID only\n"); fflush(stdout);
    snprintf(path, sizeof(path), "%s%cpbp-no-title.iso", test_dir, nk_platform_path_separator());
    sfo_size = build_sfo_test(sfo, sizeof(sfo), "TEST00424", "");
    assert(sfo_size > 0);
    offsets[0] = 40;
    for (index = 1; index < 8; index++) offsets[index] = (uint32_t)(40 + sfo_size);
    build_pbp_header_test(header, offsets);
    write_pbp_test(path, header, sizeof(header), sfo, sfo_size);
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(path, &meta) == NK_ERROR_INVALID_ISO);
    assert(strcmp(meta.boundary_code, "PBP_PACKAGE_UNSUPPORTED") == 0);
    assert(strstr(meta.error_message, "ID: TEST00424") != NULL);
    assert(strstr(meta.error_message, "Title:") == NULL);

    printf("[HOSTILE_TEST] PBP subtest 3: header shorter than 40 bytes\n"); fflush(stdout);
    snprintf(path, sizeof(path), "%s%cpbp-short-header.iso", test_dir, nk_platform_path_separator());
    {
        static const uint8_t short_header[8] = { 0x00, 'P', 'B', 'P', 0x00, 0x00, 0x01, 0x00 };
        write_pbp_test(path, short_header, sizeof(short_header), NULL, 0);
    }
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(path, &meta) == NK_ERROR_INVALID_ISO);
    assert(strcmp(meta.boundary_code, "PBP_HEADER_TRUNCATED") == 0);
    assert(strstr(meta.error_message, "Use a complete copy of the file.") != NULL); /* #4886 */

    printf("[HOSTILE_TEST] PBP subtest 4: descending section offsets\n"); fflush(stdout);
    snprintf(path, sizeof(path), "%s%cpbp-descending.iso", test_dir, nk_platform_path_separator());
    sfo_size = build_sfo_test(sfo, sizeof(sfo), "TEST00424", "Descending");
    assert(sfo_size > 0);
    offsets[0] = 40; offsets[1] = 16;
    for (index = 2; index < 8; index++) offsets[index] = (uint32_t)(40 + sfo_size);
    build_pbp_header_test(header, offsets);
    write_pbp_test(path, header, sizeof(header), sfo, sfo_size);
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(path, &meta) == NK_ERROR_INVALID_ISO);
    assert(strcmp(meta.boundary_code, "PBP_OFFSETS_INVALID") == 0);

    printf("[HOSTILE_TEST] PBP subtest 5: section table pointing past the file\n"); fflush(stdout);
    snprintf(path, sizeof(path), "%s%cpbp-past-eof.iso", test_dir, nk_platform_path_separator());
    sfo_size = build_sfo_test(sfo, sizeof(sfo), "TEST00424", "Past EOF");
    assert(sfo_size > 0);
    for (index = 0; index < 7; index++) {
        offsets[index] = index == 0 ? 40u : (uint32_t)(40 + sfo_size);
    }
    offsets[7] = (uint32_t)(40 + sfo_size + 4096u);
    build_pbp_header_test(header, offsets);
    write_pbp_test(path, header, sizeof(header), sfo, sfo_size);
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(path, &meta) == NK_ERROR_INVALID_ISO);
    assert(strcmp(meta.boundary_code, "PBP_OFFSETS_INVALID") == 0);

    printf("[HOSTILE_TEST] PBP subtest 6: empty PARAM.SFO section\n"); fflush(stdout);
    snprintf(path, sizeof(path), "%s%cpbp-empty-sfo.iso", test_dir, nk_platform_path_separator());
    for (index = 0; index < 8; index++) offsets[index] = 40;
    build_pbp_header_test(header, offsets);
    write_pbp_test(path, header, sizeof(header), NULL, 0);
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(path, &meta) == NK_ERROR_INVALID_ISO);
    assert(strcmp(meta.boundary_code, "PBP_SFO_INVALID") == 0);

    printf("[HOSTILE_TEST] PBP subtest 7: PARAM.SFO with the wrong magic\n"); fflush(stdout);
    snprintf(path, sizeof(path), "%s%cpbp-bad-magic.iso", test_dir, nk_platform_path_separator());
    memset(sfo, 0, 32);
    sfo[1] = 'X';
    offsets[0] = 40;
    for (index = 1; index < 8; index++) offsets[index] = 40 + 32;
    build_pbp_header_test(header, offsets);
    write_pbp_test(path, header, sizeof(header), sfo, 32);
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(path, &meta) == NK_ERROR_INVALID_ISO);
    assert(strcmp(meta.boundary_code, "PBP_SFO_INVALID") == 0);

    printf("[HOSTILE_TEST] PBP subtest 8: PARAM.SFO without a usable DISC_ID\n"); fflush(stdout);
    snprintf(path, sizeof(path), "%s%cpbp-no-disc-id.iso", test_dir, nk_platform_path_separator());
    sfo_size = build_sfo_test(sfo, sizeof(sfo), "", "No disc ID");
    assert(sfo_size > 0);
    offsets[0] = 40;
    for (index = 1; index < 8; index++) offsets[index] = (uint32_t)(40 + sfo_size);
    build_pbp_header_test(header, offsets);
    write_pbp_test(path, header, sizeof(header), sfo, sfo_size);
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(path, &meta) == NK_ERROR_INVALID_ISO);
    assert(strcmp(meta.boundary_code, "PBP_SFO_INVALID") == 0);

    printf("[HOSTILE_TEST] PBP subtest 9: a small non-PBP file keeps the ordinary error\n"); fflush(stdout);
    snprintf(path, sizeof(path), "%s%cpbp-not-a-package.iso", test_dir, nk_platform_path_separator());
    write_test_file(path, "short data", 10);
    memset(&meta, 0, sizeof(meta));
    assert(nk_iso_inspect(path, &meta) == NK_ERROR_INVALID_ISO);
    assert(meta.boundary_code[0] == '\0');
    assert(strstr(meta.error_message, "too small") != NULL);

    printf("[HOSTILE_TEST] PBP package tests PASSED!\n");
}

static void make_plain_mips_elf_test(uint8_t elf[88]) {
    memset(elf, 0, 88);
    memcpy(elf, "\x7f" "ELF", 4);
    elf[4] = 1; /* ELF32 */
    elf[5] = 1; /* little-endian */
    elf[6] = 1;
    write_le16_test(elf + 16, 2); /* ET_EXEC */
    write_le16_test(elf + 18, 8); /* EM_MIPS */
    write_le32_test(elf + 20, 1);
    write_le32_test(elf + 24, 0x08800000u);
    write_le32_test(elf + 28, 52);
    write_le16_test(elf + 40, 52);
    write_le16_test(elf + 42, 32);
    write_le16_test(elf + 44, 1);
    write_le32_test(elf + 52, 1); /* PT_LOAD */
    write_le32_test(elf + 56, 84);
    write_le32_test(elf + 60, 0x08800000u);
    write_le32_test(elf + 64, 0x08800000u);
    write_le32_test(elf + 68, 4);
    write_le32_test(elf + 72, 4);
    write_le32_test(elf + 76, 5); /* PF_R | PF_X */
    write_le32_test(elf + 80, 4);
    elf[84] = 0x34; elf[85] = 0x12; elf[86] = 0x00; elf[87] = 0x00;
}

static NkIsoExecutableReport classify_executable_fixture(
    const char *test_dir, const char *name,
    const void *eboot, size_t eboot_size, const void *boot, size_t boot_size) {
    char path[600];
    NkIsoExecutableReport report;
    snprintf(path, sizeof(path), "%s%c%s.iso", test_dir,
             nk_platform_path_separator(), name);
    build_executable_iso_test(path, eboot, eboot_size, boot, boot_size);
    assert(nk_iso_classify_executables(path, &report) == NK_OK);
    return report;
}

static void test_iso_executable_classification(const char *test_dir) {
    uint8_t elf[88], encrypted[0x80] = { 0 }, wrapper[32] = { 0 };
    uint8_t pbp[32] = { 0 }, zeros[64] = { 0 }, unknown[16] = { 1 };
    uint8_t hostile_elf[88] = { 0 }, truncated_psp[16] = { 0 };
    make_plain_mips_elf_test(elf);
    memcpy(encrypted, "~PSP", 4);
    encrypted[0x27] = 1;
    write_le32_test(encrypted + 0x54, 0x1000);
    memcpy(wrapper, "~SCE", 4);
    memcpy(pbp, "\0PBP", 4);
    memcpy(hostile_elf, "\x7f" "ELF", 4);
    hostile_elf[4] = 1; hostile_elf[5] = 1; hostile_elf[6] = 1;
    write_le16_test(hostile_elf + 16, 2);
    write_le16_test(hostile_elf + 18, 8);
    write_le32_test(hostile_elf + 20, 1);
    write_le32_test(hostile_elf + 28, UINT32_MAX - 3u);
    write_le16_test(hostile_elf + 40, 52);
    write_le16_test(hostile_elf + 42, 32);
    write_le16_test(hostile_elf + 44, 2);
    memcpy(truncated_psp, "~PSP", 4);

    printf("[HOSTILE_TEST] Testing ISO executable classification and BOOT fallback...\n");
    NkIsoExecutableReport report = classify_executable_fixture(
        test_dir, "exec_plain_elf", elf, sizeof(elf), NULL, 0);
    assert(report.eboot.kind == NK_ISO_EXEC_MIPS_ELF32);
    assert(report.selected == NK_ISO_EXEC_SELECTION_EBOOT);
    assert(strcmp(report.selected_path, "EBOOT.BIN") == 0);

    report = classify_executable_fixture(test_dir, "exec_boot_fallback",
                                         encrypted, sizeof(encrypted), elf, sizeof(elf));
    assert(report.eboot.kind == NK_ISO_EXEC_PSP_ENCRYPTED);
    assert(report.boot.kind == NK_ISO_EXEC_MIPS_ELF32);
    assert(report.selected == NK_ISO_EXEC_SELECTION_BOOT && report.boot_fallback);
    assert(strcmp(report.selected_path, "BOOT.BIN") == 0);

    report = classify_executable_fixture(test_dir, "exec_encrypted",
                                         encrypted, sizeof(encrypted), NULL, 0);
    assert(report.eboot.kind == NK_ISO_EXEC_PSP_ENCRYPTED);
    assert(report.selected == NK_ISO_EXEC_SELECTION_NONE);

    report = classify_executable_fixture(test_dir, "exec_sce_wrapper",
                                         wrapper, sizeof(wrapper), NULL, 0);
    assert(report.eboot.kind == NK_ISO_EXEC_SCE_WRAPPER);
    report = classify_executable_fixture(test_dir, "exec_empty",
                                         NULL, 0, NULL, 0);
    assert(report.eboot.kind == NK_ISO_EXEC_EMPTY_OR_ZERO);
    report = classify_executable_fixture(test_dir, "exec_zero_filled",
                                         zeros, sizeof(zeros), NULL, 0);
    assert(report.eboot.kind == NK_ISO_EXEC_EMPTY_OR_ZERO);
    report = classify_executable_fixture(test_dir, "exec_pbp",
                                         pbp, sizeof(pbp), NULL, 0);
    assert(report.eboot.kind == NK_ISO_EXEC_PBP);
    report = classify_executable_fixture(test_dir, "exec_unknown",
                                         unknown, sizeof(unknown), NULL, 0);
    assert(report.eboot.kind == NK_ISO_EXEC_UNKNOWN);
    report = classify_executable_fixture(test_dir, "exec_hostile_elf",
                                         hostile_elf, sizeof(hostile_elf), NULL, 0);
    assert(report.eboot.kind == NK_ISO_EXEC_UNKNOWN);
    report = classify_executable_fixture(test_dir, "exec_truncated_psp",
                                         truncated_psp, sizeof(truncated_psp), NULL, 0);
    assert(report.eboot.kind == NK_ISO_EXEC_UNKNOWN);
}

typedef struct {
    char paths[32][256];
    size_t count;
    size_t stop_after;
} TestWalkCtx;

static bool test_module_walk_cb(const char *member_path, const NkIsoDirEntry *entry, void *userdata) {
    TestWalkCtx *ctx = (TestWalkCtx *)userdata;
    (void)entry;
    if (ctx->count < 32) {
        snprintf(ctx->paths[ctx->count], sizeof(ctx->paths[0]), "%s", member_path);
    }
    ctx->count++;
    if (ctx->stop_after > 0 && ctx->count >= ctx->stop_after) {
        return false;
    }
    return true;
}

/* Records whether the walk reported exactly one member, at the expected full path. */
typedef struct {
    char expected[1200];
    size_t calls;
    size_t matched;
} LongPathCtx;

static bool long_path_walk_cb(const char *member_path, const NkIsoDirEntry *entry,
                              void *userdata) {
    LongPathCtx *ctx = (LongPathCtx *)userdata;
    (void)entry;
    ctx->calls++;
    if (strcmp(member_path, ctx->expected) == 0) ctx->matched++;
    return true;
}

/* Every walk fixture uses the same geometry. The deepest record (the depth
 * case, LBA 27) fits inside these 28 sectors. */
#define WALK_SECTOR_SIZE 2048u
#define WALK_TOTAL_SECTORS 28u
#define WALK_SECTOR(image, lba) ((image) + (size_t)(lba) * WALK_SECTOR_SIZE)

/* Each case builds a fresh, zeroed image holding only the PVD and an empty
 * root. The case then adds exactly the records it tests, so no record from an
 * earlier case can leak into a later one. */
static uint8_t *walk_image_new(void) {
    uint8_t *image = (uint8_t *)calloc(WALK_TOTAL_SECTORS, WALK_SECTOR_SIZE);
    assert(image != NULL);
    uint8_t *pvd = WALK_SECTOR(image, 16);
    pvd[0] = 0x01;
    memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 0x01;
    write_both_endian_test(pvd + 158, 17);
    pvd[181] = 0x02; /* the root record is a directory */
    write_both_endian_test(pvd + 166, WALK_SECTOR_SIZE);
    write_dir_record(pvd, 156, "\0", 1, 17, WALK_SECTOR_SIZE, true);
    return image;
}

/* Writes the "." and ".." records every ISO directory starts with. */
static size_t walk_dot_records(uint8_t *dir, uint32_t self_lba, uint32_t parent_lba) {
    size_t off = append_iso_record_test(dir, 0, (const uint8_t *)"\0", 1,
                                        self_lba, WALK_SECTOR_SIZE, true);
    return append_iso_record_test(dir, off, (const uint8_t *)"\1", 1,
                                  parent_lba, WALK_SECTOR_SIZE, true);
}

/* Writes the image to its own file, opens it, and runs the module walk. The directory bytes
 * the walk read come back through directory_bytes when it is not NULL. */
static NkIsoModuleWalkStatus walk_image_counted(const char *test_dir, const char *name,
                                                const uint8_t *image, TestWalkCtx *ctx,
                                                uint64_t *directory_bytes) {
    char path[600];
    snprintf(path, sizeof(path), "%s%c%s", test_dir,
             nk_platform_path_separator(), name);
    write_test_file(path, image, WALK_TOTAL_SECTORS * WALK_SECTOR_SIZE);
    NkIsoReader *reader = nk_iso_reader_open(path);
    assert(reader != NULL);
    NkIsoModuleWalkStatus status =
        nk_iso_reader_walk_module_tree(reader, test_module_walk_cb, ctx);
    if (directory_bytes) *directory_bytes = nk_iso_reader_directory_bytes_read(reader);
    nk_iso_reader_close(reader);
    return status;
}

static NkIsoModuleWalkStatus walk_image(const char *test_dir, const char *name,
                                        const uint8_t *image, TestWalkCtx *ctx) {
    return walk_image_counted(test_dir, name, image, ctx, NULL);
}

/* The root and PSP_GAME of a walk fixture whose USRDIR is the directory of usrdir_size bytes
 * at LBA 19. root_sibling and game_sibling, when not NULL, name a file record that follows
 * PSP_GAME in the root and USRDIR in PSP_GAME. */
static void walk_usrdir_parents(uint8_t *image, uint32_t usrdir_size, const char *root_sibling,
                                const char *game_sibling) {
    size_t off = walk_dot_records(WALK_SECTOR(image, 17), 17, 17);
    off = append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)"PSP_GAME", 8,
                                 18, WALK_SECTOR_SIZE, true);
    if (root_sibling) {
        append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)root_sibling,
                               (uint8_t)strlen(root_sibling), 26, 4, false);
    }
    off = walk_dot_records(WALK_SECTOR(image, 18), 18, 17);
    off = append_iso_record_test(WALK_SECTOR(image, 18), off, (const uint8_t *)"USRDIR", 6,
                                 19, usrdir_size, true);
    if (game_sibling) {
        append_iso_record_test(WALK_SECTOR(image, 18), off, (const uint8_t *)game_sibling,
                               (uint8_t)strlen(game_sibling), 26, 4, false);
    }
}

static void test_iso_walk_module_tree(const char *test_dir) {
    printf("[HOSTILE_TEST] Testing nk_iso_reader_walk_module_tree...\n"); fflush(stdout);

    TestWalkCtx ctx;
    NkIsoModuleWalkStatus status;
    uint8_t *image;
    size_t off;

    /* 1. NULL reader or NULL callback is refused. The image has no module
     * roots, so an unguarded NULL callback would return OK, not the
     * argument error. */
    printf("[HOSTILE_TEST] Walk subtest 1: invalid arguments\n"); fflush(stdout);
    image = walk_image_new();
    walk_dot_records(WALK_SECTOR(image, 17), 17, 17);
    {
        char path[600];
        snprintf(path, sizeof(path), "%s%cwalk_args.iso", test_dir,
                 nk_platform_path_separator());
        write_test_file(path, image, WALK_TOTAL_SECTORS * WALK_SECTOR_SIZE);
        NkIsoReader *reader = nk_iso_reader_open(path);
        assert(reader != NULL);
        memset(&ctx, 0, sizeof(ctx));
        status = nk_iso_reader_walk_module_tree(NULL, test_module_walk_cb, &ctx);
        assert(status == NK_ISO_MODULE_WALK_INVALID_ARGUMENT);
        status = nk_iso_reader_walk_module_tree(reader, NULL, NULL);
        assert(status == NK_ISO_MODULE_WALK_INVALID_ARGUMENT);
        nk_iso_reader_close(reader);
    }
    free(image);

    /* 2. A callback that returns false ends the walk at once. The same
     * two-file fixture walked without a stop reports both files, so the
     * stopped run shows the stop itself, not an empty tree. */
    printf("[HOSTILE_TEST] Walk subtest 2: callback stops walk\n"); fflush(stdout);
    image = walk_image_new();
    off = walk_dot_records(WALK_SECTOR(image, 17), 17, 17);
    append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)"PSP_GAME", 8,
                           18, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 18), 18, 17);
    append_iso_record_test(WALK_SECTOR(image, 18), off, (const uint8_t *)"SYSDIR", 6,
                           19, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 19), 19, 18);
    off = append_iso_record_test(WALK_SECTOR(image, 19), off, (const uint8_t *)"A.PRX;1", 7,
                                 20, 100, false);
    append_iso_record_test(WALK_SECTOR(image, 19), off, (const uint8_t *)"B.PRX;1", 7,
                           21, 100, false);
    memset(&ctx, 0, sizeof(ctx));
    status = walk_image(test_dir, "walk_callback.iso", image, &ctx);
    assert(status == NK_ISO_MODULE_WALK_OK);
    assert(ctx.count == 2);
    memset(&ctx, 0, sizeof(ctx));
    ctx.stop_after = 1;
    status = walk_image(test_dir, "walk_callback.iso", image, &ctx);
    assert(status == NK_ISO_MODULE_WALK_CALLBACK_STOPPED);
    assert(ctx.count == 1);
    assert(strcmp(ctx.paths[0], "PSP_GAME/SYSDIR/A.PRX") == 0);
    free(image);

    /* 3. No PSP_GAME record means there is no module tree. That is OK with no
     * members, because both module roots are optional. */
    printf("[HOSTILE_TEST] Walk subtest 3: missing PSP_GAME directory\n"); fflush(stdout);
    image = walk_image_new();
    walk_dot_records(WALK_SECTOR(image, 17), 17, 17);
    memset(&ctx, 0, sizeof(ctx));
    status = walk_image(test_dir, "walk_no_psp_game.iso", image, &ctx);
    assert(status == NK_ISO_MODULE_WALK_OK);
    assert(ctx.count == 0);
    free(image);

    /* 4. PSP_GAME as a regular file is not a module tree: OK with no members.
     * The game sector stays zero, so the walk could reach nothing else even if
     * the file were misread as a directory. */
    printf("[HOSTILE_TEST] Walk subtest 4: PSP_GAME is a file\n"); fflush(stdout);
    image = walk_image_new();
    off = walk_dot_records(WALK_SECTOR(image, 17), 17, 17);
    append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)"PSP_GAME", 8,
                           18, 100, false);
    memset(&ctx, 0, sizeof(ctx));
    status = walk_image(test_dir, "walk_game_file.iso", image, &ctx);
    assert(status == NK_ISO_MODULE_WALK_OK);
    assert(ctx.count == 0);
    free(image);

    /* 5. Two PSP_GAME records in the root -> INVALID_TREE, before any member is
     * reported. The second record is a directory too, so only the duplicate
     * check can reject this image. */
    printf("[HOSTILE_TEST] Walk subtest 5: duplicate PSP_GAME directory\n"); fflush(stdout);
    image = walk_image_new();
    off = walk_dot_records(WALK_SECTOR(image, 17), 17, 17);
    off = append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)"PSP_GAME", 8,
                                 18, WALK_SECTOR_SIZE, true);
    append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)"PSP_GAME", 8,
                           18, WALK_SECTOR_SIZE, true);
    memset(&ctx, 0, sizeof(ctx));
    status = walk_image(test_dir, "walk_dup_psp_game.iso", image, &ctx);
    assert(status == NK_ISO_MODULE_WALK_INVALID_TREE);
    assert(ctx.count == 0);
    free(image);

    /* 6. Two SYSDIR records in PSP_GAME -> INVALID_TREE, before any member is
     * reported. The sysdir holds a walkable file, so an unguarded duplicate
     * would walk it and report a member instead. */
    printf("[HOSTILE_TEST] Walk subtest 6: duplicate SYSDIR in PSP_GAME\n"); fflush(stdout);
    image = walk_image_new();
    off = walk_dot_records(WALK_SECTOR(image, 17), 17, 17);
    append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)"PSP_GAME", 8,
                           18, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 18), 18, 17);
    off = append_iso_record_test(WALK_SECTOR(image, 18), off, (const uint8_t *)"SYSDIR", 6,
                                 19, WALK_SECTOR_SIZE, true);
    append_iso_record_test(WALK_SECTOR(image, 18), off, (const uint8_t *)"SYSDIR", 6,
                           19, WALK_SECTOR_SIZE, true);
    walk_dot_records(WALK_SECTOR(image, 19), 19, 18);
    append_iso_record_test(WALK_SECTOR(image, 19), 68, (const uint8_t *)"X.PRX;1", 7,
                           20, 100, false);
    memset(&ctx, 0, sizeof(ctx));
    status = walk_image(test_dir, "walk_dup_sysdir.iso", image, &ctx);
    assert(status == NK_ISO_MODULE_WALK_INVALID_TREE);
    assert(ctx.count == 0);
    free(image);

    /* 7. Recursion depth. Directories below USRDIR are walked while their
     * depth is under NK_ISO_MODULE_TREE_MAX_DEPTH (4). D4 is the last level
     * walked, so AT_LIMIT.PRX inside it is reported. D5 is one level past the
     * limit, so DEEPMOD.PRX inside it is not. The reported file proves the
     * recursion works; the missing one proves the bound. */
    printf("[HOSTILE_TEST] Walk subtest 7: recursion depth limit\n"); fflush(stdout);
    image = walk_image_new();
    off = walk_dot_records(WALK_SECTOR(image, 17), 17, 17);
    append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)"PSP_GAME", 8,
                           18, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 18), 18, 17);
    append_iso_record_test(WALK_SECTOR(image, 18), off, (const uint8_t *)"USRDIR", 6,
                           20, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 20), 20, 18);
    append_iso_record_test(WALK_SECTOR(image, 20), off, (const uint8_t *)"D1", 2,
                           21, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 21), 21, 20);
    append_iso_record_test(WALK_SECTOR(image, 21), off, (const uint8_t *)"D2", 2,
                           22, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 22), 22, 21);
    append_iso_record_test(WALK_SECTOR(image, 22), off, (const uint8_t *)"D3", 2,
                           23, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 23), 23, 22);
    append_iso_record_test(WALK_SECTOR(image, 23), off, (const uint8_t *)"D4", 2,
                           24, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 24), 24, 23);
    off = append_iso_record_test(WALK_SECTOR(image, 24), off, (const uint8_t *)"D5", 2,
                                 25, WALK_SECTOR_SIZE, true);
    append_iso_record_test(WALK_SECTOR(image, 24), off, (const uint8_t *)"AT_LIMIT.PRX;1", 14,
                           26, 100, false);
    walk_dot_records(WALK_SECTOR(image, 25), 25, 24);
    append_iso_record_test(WALK_SECTOR(image, 25), 68, (const uint8_t *)"DEEPMOD.PRX;1", 13,
                           27, 100, false);
    memset(&ctx, 0, sizeof(ctx));
    status = walk_image(test_dir, "walk_depth.iso", image, &ctx);
    assert(status == NK_ISO_MODULE_WALK_OK);
    assert(ctx.count == 1);
    assert(strcmp(ctx.paths[0], "PSP_GAME/USRDIR/D1/D2/D3/D4/AT_LIMIT.PRX") == 0);
    free(image);

    /* 8. Full walk: visits both SYSDIR and USRDIR modules */
    printf("[HOSTILE_TEST] Walk subtest 8: full walk SYSDIR and USRDIR\n"); fflush(stdout);
    image = walk_image_new();
    off = walk_dot_records(WALK_SECTOR(image, 17), 17, 17);
    append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)"PSP_GAME", 8,
                           18, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 18), 18, 17);
    off = append_iso_record_test(WALK_SECTOR(image, 18), off, (const uint8_t *)"SYSDIR", 6,
                                 19, WALK_SECTOR_SIZE, true);
    append_iso_record_test(WALK_SECTOR(image, 18), off, (const uint8_t *)"USRDIR", 6,
                           20, WALK_SECTOR_SIZE, true);
    walk_dot_records(WALK_SECTOR(image, 19), 19, 18);
    append_iso_record_test(WALK_SECTOR(image, 19), 68, (const uint8_t *)"EBOOT.BIN;1", 11,
                           21, 100, false);
    walk_dot_records(WALK_SECTOR(image, 20), 20, 18);
    append_iso_record_test(WALK_SECTOR(image, 20), 68, (const uint8_t *)"MODULE.PRX;1", 12,
                           22, 100, false);
    memset(&ctx, 0, sizeof(ctx));
    status = walk_image(test_dir, "walk_full.iso", image, &ctx);
    assert(status == NK_ISO_MODULE_WALK_OK);
    assert(ctx.count == 2);
    assert(strcmp(ctx.paths[0], "PSP_GAME/SYSDIR/EBOOT.BIN") == 0);
    assert(strcmp(ctx.paths[1], "PSP_GAME/USRDIR/MODULE.PRX") == 0);
    free(image);

    /* 9. KMODULE subtree skip (case-insensitive) */
    printf("[HOSTILE_TEST] Walk subtest 9: KMODULE directory subtree skipping\n"); fflush(stdout);
    image = walk_image_new();
    off = walk_dot_records(WALK_SECTOR(image, 17), 17, 17);
    append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)"PSP_GAME", 8,
                           18, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 18), 18, 17);
    off = append_iso_record_test(WALK_SECTOR(image, 18), off, (const uint8_t *)"SYSDIR", 6,
                                 19, WALK_SECTOR_SIZE, true);
    append_iso_record_test(WALK_SECTOR(image, 18), off, (const uint8_t *)"USRDIR", 6,
                           20, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 19), 19, 18);
    off = append_iso_record_test(WALK_SECTOR(image, 19), off, (const uint8_t *)"KMODULE", 7,
                                 21, WALK_SECTOR_SIZE, true);
    append_iso_record_test(WALK_SECTOR(image, 19), off, (const uint8_t *)"SYS.PRX;1", 9,
                           22, 100, false);
    walk_dot_records(WALK_SECTOR(image, 21), 21, 19);
    append_iso_record_test(WALK_SECTOR(image, 21), 68, (const uint8_t *)"SKIPPED.PRX;1", 13,
                           23, 100, false);
    off = walk_dot_records(WALK_SECTOR(image, 20), 20, 18);
    off = append_iso_record_test(WALK_SECTOR(image, 20), off, (const uint8_t *)"kmodule", 7,
                                 24, WALK_SECTOR_SIZE, true);
    append_iso_record_test(WALK_SECTOR(image, 20), off, (const uint8_t *)"USR.PRX;1", 9,
                           25, 100, false);
    walk_dot_records(WALK_SECTOR(image, 24), 24, 20);
    append_iso_record_test(WALK_SECTOR(image, 24), 68, (const uint8_t *)"SKIPPED2.PRX;1", 14,
                           26, 100, false);
    memset(&ctx, 0, sizeof(ctx));
    status = walk_image(test_dir, "walk_kmodule.iso", image, &ctx);
    assert(status == NK_ISO_MODULE_WALK_OK);
    assert(ctx.count == 2);
    assert(strcmp(ctx.paths[0], "PSP_GAME/SYSDIR/SYS.PRX") == 0);
    assert(strcmp(ctx.paths[1], "PSP_GAME/USRDIR/USR.PRX") == 0);
    free(image);

    /* 10. Excess directory count limit */
    printf("[HOSTILE_TEST] Walk subtest 10: directory limit\n"); fflush(stdout);
    {
        const size_t total_sec = 60;
        uint8_t *big_image = (uint8_t *)calloc(total_sec, WALK_SECTOR_SIZE);
        assert(big_image != NULL);
        uint8_t *pvd = big_image + 16 * WALK_SECTOR_SIZE;
        pvd[0] = 0x01;
        memcpy(pvd + 1, "CD001", 5);
        pvd[6] = 0x01;
        write_both_endian_test(pvd + 158, 17);
        pvd[181] = 0x02; /* the root record is a directory */
        write_both_endian_test(pvd + 166, WALK_SECTOR_SIZE);
        write_dir_record(pvd, 156, "\0", 1, 17, WALK_SECTOR_SIZE, true);

        off = walk_dot_records(big_image + 17 * WALK_SECTOR_SIZE, 17, 17);
        append_iso_record_test(big_image + 17 * WALK_SECTOR_SIZE, off,
                               (const uint8_t *)"PSP_GAME", 8, 18, WALK_SECTOR_SIZE, true);
        off = walk_dot_records(big_image + 18 * WALK_SECTOR_SIZE, 18, 17);
        append_iso_record_test(big_image + 18 * WALK_SECTOR_SIZE, off,
                               (const uint8_t *)"USRDIR", 6, 19, WALK_SECTOR_SIZE, true);

        off = walk_dot_records(big_image + 19 * WALK_SECTOR_SIZE, 19, 18);
        for (uint32_t d = 0; d < 32; d++) {
            char dname[8];
            snprintf(dname, sizeof(dname), "D%02u", d);
            off = append_iso_record_test(big_image + 19 * WALK_SECTOR_SIZE, off,
                                           (const uint8_t *)dname, (uint8_t)strlen(dname),
                                           20 + d, WALK_SECTOR_SIZE, true);
        }

        for (uint32_t d = 0; d < 32; d++) {
            uint32_t lba = 20 + d;
            off = walk_dot_records(big_image + lba * WALK_SECTOR_SIZE, lba, 19);
            for (uint32_t s = 0; s < 33; s++) {
                char sname[8];
                snprintf(sname, sizeof(sname), "S%02u", s);
                off = append_iso_record_test(big_image + lba * WALK_SECTOR_SIZE, off,
                                               (const uint8_t *)sname, (uint8_t)strlen(sname),
                                               52, WALK_SECTOR_SIZE, true);
            }
        }
        walk_dot_records(big_image + 52 * WALK_SECTOR_SIZE, 52, 20);

        char path[600];
        snprintf(path, sizeof(path), "%s%cwalk_dir_limit.iso", test_dir,
                 nk_platform_path_separator());
        write_test_file(path, big_image, total_sec * WALK_SECTOR_SIZE);
        NkIsoReader *reader = nk_iso_reader_open(path);
        assert(reader != NULL);
        memset(&ctx, 0, sizeof(ctx));
        status = nk_iso_reader_walk_module_tree(reader, test_module_walk_cb, &ctx);
        assert(status == NK_ISO_MODULE_WALK_DIRECTORY_LIMIT);
        nk_iso_reader_close(reader);
        free(big_image);
    }

    /* 11. A long member path is reported whole. A record is at most 255 bytes, so an
     * identifier is at most 221 (append_iso_record_test refuses a longer record instead of
     * wrapping its one-byte length), and the walk descends 4 directories below USRDIR. The
     * path below has a 221-byte file name four directories down, 721 bytes in all, inside
     * NK_ISO_MODULE_TREE_MAX_PATH_BYTES; no legal disc reaches that limit's 1200 bytes, so
     * NK_ISO_MODULE_WALK_PATH_LIMIT is checked with a smaller build-time limit in
     * tools/test_iso_parity.py. */
    printf("[HOSTILE_TEST] Walk subtest 11: long member path reported whole\n"); fflush(stdout);
    image = walk_image_new();
    off = walk_dot_records(WALK_SECTOR(image, 17), 17, 17);
    append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)"PSP_GAME", 8,
                           18, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 18), 18, 17);
    append_iso_record_test(WALK_SECTOR(image, 18), off, (const uint8_t *)"USRDIR", 6,
                           19, WALK_SECTOR_SIZE, true);
    {
        enum { DIR_NAME = 120, FILE_NAME = 221 };
        char names[5][FILE_NAME + 1];
        LongPathCtx long_ctx;
        for (int level = 0; level < 5; level++) {
            size_t length = level < 4 ? DIR_NAME : FILE_NAME;
            memset(names[level], 'A' + level, length);
            names[level][length] = '\0';
        }
        memcpy(names[4] + FILE_NAME - 4, ".PRX", 4);
        snprintf(long_ctx.expected, sizeof(long_ctx.expected), "PSP_GAME/USRDIR/%s/%s/%s/%s/%s",
                 names[0], names[1], names[2], names[3], names[4]);
        assert(strlen(long_ctx.expected) == 721u);
        for (uint32_t level = 0; level < 5; level++) {
            uint32_t lba = 19 + level;
            off = walk_dot_records(WALK_SECTOR(image, lba), lba, lba - 1);
            append_iso_record_test(WALK_SECTOR(image, lba), off, (const uint8_t *)names[level],
                                   (uint8_t)strlen(names[level]), level < 4 ? lba + 1 : 24,
                                   level < 4 ? WALK_SECTOR_SIZE : 100u, level < 4);
        }
        long_ctx.calls = 0;
        long_ctx.matched = 0;
        char path[600];
        snprintf(path, sizeof(path), "%s%cwalk_path_limit.iso", test_dir,
                 nk_platform_path_separator());
        write_test_file(path, image, WALK_TOTAL_SECTORS * WALK_SECTOR_SIZE);
        NkIsoReader *reader = nk_iso_reader_open(path);
        assert(reader != NULL);
        status = nk_iso_reader_walk_module_tree(reader, long_path_walk_cb, &long_ctx);
        nk_iso_reader_close(reader);
        assert(status == NK_ISO_MODULE_WALK_OK);
        assert(long_ctx.calls == 1 && long_ctx.matched == 1);
    }
    free(image);

    /* 12. Invalid tree structure */
    printf("[HOSTILE_TEST] Walk subtest 12: invalid tree structure\n"); fflush(stdout);
    image = walk_image_new();
    off = walk_dot_records(WALK_SECTOR(image, 17), 17, 17);
    append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)"PSP_GAME", 8,
                           18, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 18), 18, 17);
    append_iso_record_test(WALK_SECTOR(image, 18), off, (const uint8_t *)"SYSDIR", 6,
                           19, 100, false);
    memset(&ctx, 0, sizeof(ctx));
    status = walk_image(test_dir, "walk_invalid_tree.iso", image, &ctx);
    assert(status == NK_ISO_MODULE_WALK_INVALID_TREE);
    free(image);

    /* 13. Two directory records of one name. A path names the first record of its name, so
     * the walk lists that directory for each of the two records, as a lookup of the member
     * paths it reports resolves them. */
    printf("[HOSTILE_TEST] Walk subtest 13: two directories of one name\n"); fflush(stdout);
    image = walk_image_new();
    walk_usrdir_parents(image, WALK_SECTOR_SIZE, NULL, NULL);
    off = walk_dot_records(WALK_SECTOR(image, 19), 19, 18);
    off = append_iso_record_test(WALK_SECTOR(image, 19), off, (const uint8_t *)"DUP", 3,
                                 20, WALK_SECTOR_SIZE, true);
    append_iso_record_test(WALK_SECTOR(image, 19), off, (const uint8_t *)"DUP", 3,
                           21, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 20), 20, 19);
    append_iso_record_test(WALK_SECTOR(image, 20), off, (const uint8_t *)"FIRST.PRX;1", 11,
                           22, 4, false);
    off = walk_dot_records(WALK_SECTOR(image, 21), 21, 19);
    append_iso_record_test(WALK_SECTOR(image, 21), off, (const uint8_t *)"SECOND.PRX;1", 12,
                           23, 4, false);
    memset(&ctx, 0, sizeof(ctx));
    status = walk_image(test_dir, "walk_same_name.iso", image, &ctx);
    assert(status == NK_ISO_MODULE_WALK_OK);
    assert(ctx.count == 2);
    assert(strcmp(ctx.paths[0], "PSP_GAME/USRDIR/DUP/FIRST.PRX") == 0);
    assert(strcmp(ctx.paths[1], "PSP_GAME/USRDIR/DUP/FIRST.PRX") == 0);
    free(image);

    /* 14. Issue #3416: a directory record that names its own directory. The walk listed a
     * directory by index, reading it again for every record, and followed the record to the
     * depth limit: 104 files were reported five times over and the cost grew with the square
     * of the record count. Now USRDIR's two sectors are read once, its files are reported
     * once, and the record that closes the cycle refuses the tree. The directory reads are at
     * most the root for the PSP_GAME check and again for each of the two lookups, PSP_GAME for
     * the root check and for the USRDIR lookup, and USRDIR itself. */
    printf("[HOSTILE_TEST] Walk subtest 14: a directory that names itself\n"); fflush(stdout);
    {
        uint64_t directory_bytes = 0;
        size_t files = 0;
        image = walk_image_new();
        walk_usrdir_parents(image, 2u * WALK_SECTOR_SIZE, NULL, NULL);
        for (uint32_t sector = 0; sector < 2u; sector++) {
            uint8_t *records = WALK_SECTOR(image, 19u + sector);
            off = sector == 0 ? walk_dot_records(records, 19, 18) : 0;
            for (uint32_t i = 0; i < 52u; i++, files++) {
                char name[16];
                snprintf(name, sizeof(name), "F%03u", (unsigned)files);
                off = append_iso_record_test(records, off, (const uint8_t *)name, 4, 21, 0,
                                             false);
            }
            if (sector == 1u) {
                append_iso_record_test(records, off, (const uint8_t *)"LOOP", 4, 19,
                                       2u * WALK_SECTOR_SIZE, true);
            }
        }
        memset(&ctx, 0, sizeof(ctx));
        status = walk_image_counted(test_dir, "walk_self_cycle.iso", image, &ctx,
                                    &directory_bytes);
        assert(status == NK_ISO_MODULE_WALK_INVALID_TREE);
        assert(ctx.count == files);
        assert(directory_bytes != 0 &&
               directory_bytes <= 5u * WALK_SECTOR_SIZE + 2u * WALK_SECTOR_SIZE);
        free(image);
    }

    /* 15. A cycle through a directory further up: USRDIR/SUB holds a record for USRDIR. */
    printf("[HOSTILE_TEST] Walk subtest 15: a directory that names one above it\n");
    fflush(stdout);
    image = walk_image_new();
    walk_usrdir_parents(image, WALK_SECTOR_SIZE, NULL, NULL);
    off = walk_dot_records(WALK_SECTOR(image, 19), 19, 18);
    append_iso_record_test(WALK_SECTOR(image, 19), off, (const uint8_t *)"SUB", 3,
                           20, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 20), 20, 19);
    off = append_iso_record_test(WALK_SECTOR(image, 20), off, (const uint8_t *)"IN.PRX;1", 8,
                                 22, 4, false);
    append_iso_record_test(WALK_SECTOR(image, 20), off, (const uint8_t *)"UP", 2,
                           19, WALK_SECTOR_SIZE, true);
    memset(&ctx, 0, sizeof(ctx));
    status = walk_image(test_dir, "walk_cycle_above.iso", image, &ctx);
    assert(status == NK_ISO_MODULE_WALK_INVALID_TREE);
    assert(ctx.count == 1);
    assert(strcmp(ctx.paths[0], "PSP_GAME/USRDIR/SUB/IN.PRX") == 0);
    free(image);

    /* 16. A member whose name holds a path separator or a NUL would be reported under a path
     * that names something else, so the tree is refused when the walk reaches it; the member
     * before it has been reported by then. */
    printf("[HOSTILE_TEST] Walk subtest 16: member names that are not one path component\n");
    fflush(stdout);
    {
        static const char *const bad_names[] = { "A/B.PRX", "A\\B.PRX", "A\0B.PRX" };
        for (size_t i = 0; i < sizeof(bad_names) / sizeof(bad_names[0]); i++) {
            image = walk_image_new();
            walk_usrdir_parents(image, WALK_SECTOR_SIZE, NULL, NULL);
            off = walk_dot_records(WALK_SECTOR(image, 19), 19, 18);
            off = append_iso_record_test(WALK_SECTOR(image, 19), off,
                                         (const uint8_t *)"GOOD.PRX;1", 10, 22, 4, false);
            append_iso_record_test(WALK_SECTOR(image, 19), off, (const uint8_t *)bad_names[i],
                                   7, 23, 4, false);
            memset(&ctx, 0, sizeof(ctx));
            status = walk_image(test_dir, "walk_bad_member_name.iso", image, &ctx);
            assert(status == NK_ISO_MODULE_WALK_INVALID_TREE);
            assert(ctx.count == 1);
            assert(strcmp(ctx.paths[0], "PSP_GAME/USRDIR/GOOD.PRX") == 0);
            free(image);
        }
    }

    /* 17. A cycle through the directories above the module root: a record three levels below
     * USRDIR that names the disc root, and one that names PSP_GAME. From there the walk would
     * not come back to a directory below the module root before the depth bound, so only the
     * root's and PSP_GAME's own places on the path refuse them. A record that names its own
     * directory with another size is the same cycle. The file in front of each closing record
     * is reported once: the cycle is not entered. */
    printf("[HOSTILE_TEST] Walk subtest 17: cycles through the root, PSP_GAME and a resized self\n");
    fflush(stdout);
    {
        static const struct { uint32_t levels; uint32_t target_lba; uint32_t target_size; } loops[] = {
            { 3, 17, WALK_SECTOR_SIZE },       /* USRDIR/C1/C2/C3/LOOP -> the disc root */
            { 3, 18, WALK_SECTOR_SIZE },       /* USRDIR/C1/C2/C3/LOOP -> PSP_GAME */
            { 0, 19, 2u * WALK_SECTOR_SIZE },  /* USRDIR/LOOP -> USRDIR, with twice its size */
        };
        for (size_t i = 0; i < sizeof(loops) / sizeof(loops[0]); i++) {
            image = walk_image_new();
            walk_usrdir_parents(image, WALK_SECTOR_SIZE, NULL, NULL);
            for (uint32_t level = 0; level <= loops[i].levels; level++) {
                uint32_t lba = 19u + level;
                off = walk_dot_records(WALK_SECTOR(image, lba), lba, lba - 1u);
                if (level < loops[i].levels) {
                    char name[16];
                    snprintf(name, sizeof(name), "C%u", (unsigned)(level + 1u));
                    append_iso_record_test(WALK_SECTOR(image, lba), off, (const uint8_t *)name, 2,
                                           lba + 1u, WALK_SECTOR_SIZE, true);
                } else {
                    off = append_iso_record_test(WALK_SECTOR(image, lba), off,
                                                 (const uint8_t *)"ONE.PRX;1", 9, 26, 4, false);
                    append_iso_record_test(WALK_SECTOR(image, lba), off, (const uint8_t *)"LOOP", 4,
                                           loops[i].target_lba, loops[i].target_size, true);
                }
            }
            memset(&ctx, 0, sizeof(ctx));
            status = walk_image(test_dir, "walk_cycle_above_root.iso", image, &ctx);
            assert(status == NK_ISO_MODULE_WALK_INVALID_TREE);
            assert(ctx.count == 1);
            free(image);
        }
    }

    /* 18. A child directory that cannot be listed refuses the tree there: the file and the
     * good directory that follow it are not reported. */
    printf("[HOSTILE_TEST] Walk subtest 18: a damaged child directory stops the walk\n");
    fflush(stdout);
    image = walk_image_new();
    walk_usrdir_parents(image, WALK_SECTOR_SIZE, NULL, NULL);
    off = walk_dot_records(WALK_SECTOR(image, 19), 19, 18);
    off = append_iso_record_test(WALK_SECTOR(image, 19), off, (const uint8_t *)"BAD", 3,
                                 20, WALK_SECTOR_SIZE, true);
    off = append_iso_record_test(WALK_SECTOR(image, 19), off, (const uint8_t *)"LATER.PRX;1", 11,
                                 22, 4, false);
    append_iso_record_test(WALK_SECTOR(image, 19), off, (const uint8_t *)"GOOD", 4,
                           21, WALK_SECTOR_SIZE, true);
    WALK_SECTOR(image, 20)[0] = 5; /* a record shorter than a directory record can be */
    off = walk_dot_records(WALK_SECTOR(image, 21), 21, 19);
    append_iso_record_test(WALK_SECTOR(image, 21), off, (const uint8_t *)"IN.PRX;1", 8, 22, 4, false);
    memset(&ctx, 0, sizeof(ctx));
    status = walk_image(test_dir, "walk_damaged_child.iso", image, &ctx);
    assert(status == NK_ISO_MODULE_WALK_INVALID_TREE);
    assert(ctx.count == 0);
    free(image);

    /* 19. A file record and a directory record of one name, the file first. The file is
     * reported; the directory's path names the file, so it cannot be listed and the tree is
     * refused. */
    printf("[HOSTILE_TEST] Walk subtest 19: a file and a directory of one name\n"); fflush(stdout);
    image = walk_image_new();
    walk_usrdir_parents(image, WALK_SECTOR_SIZE, NULL, NULL);
    off = walk_dot_records(WALK_SECTOR(image, 19), 19, 18);
    off = append_iso_record_test(WALK_SECTOR(image, 19), off, (const uint8_t *)"X", 1, 22, 4, false);
    append_iso_record_test(WALK_SECTOR(image, 19), off, (const uint8_t *)"X", 1,
                           20, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 20), 20, 19);
    append_iso_record_test(WALK_SECTOR(image, 20), off, (const uint8_t *)"IN.PRX;1", 8, 22, 4, false);
    memset(&ctx, 0, sizeof(ctx));
    status = walk_image(test_dir, "walk_file_then_directory.iso", image, &ctx);
    assert(status == NK_ISO_MODULE_WALK_INVALID_TREE);
    assert(ctx.count == 1);
    assert(strcmp(ctx.paths[0], "PSP_GAME/USRDIR/X") == 0);
    free(image);

    /* 20. The records beside PSP_GAME and beside the module roots are checked like any
     * listed record: a name that holds a path separator refuses the tree. */
    printf("[HOSTILE_TEST] Walk subtest 20: bad names beside PSP_GAME and USRDIR\n"); fflush(stdout);
    for (int beside_usrdir = 0; beside_usrdir < 2; beside_usrdir++) {
        image = walk_image_new();
        walk_usrdir_parents(image, WALK_SECTOR_SIZE, beside_usrdir ? NULL : "A/B",
                            beside_usrdir ? "A\\B" : NULL);
        off = walk_dot_records(WALK_SECTOR(image, 19), 19, 18);
        append_iso_record_test(WALK_SECTOR(image, 19), off, (const uint8_t *)"IN.PRX;1", 8,
                               22, 4, false);
        memset(&ctx, 0, sizeof(ctx));
        status = walk_image(test_dir, "walk_bad_sibling_name.iso", image, &ctx);
        assert(status == NK_ISO_MODULE_WALK_INVALID_TREE);
        assert(ctx.count == 0);
        free(image);
    }

    /* 21. A module root whose own record names PSP_GAME is refused before it is listed: the
     * file ahead of the USRDIR record in that directory is not reported as a member. */
    printf("[HOSTILE_TEST] Walk subtest 21: a module root that names PSP_GAME\n"); fflush(stdout);
    image = walk_image_new();
    off = walk_dot_records(WALK_SECTOR(image, 17), 17, 17);
    append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)"PSP_GAME", 8,
                           18, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 18), 18, 17);
    off = append_iso_record_test(WALK_SECTOR(image, 18), off, (const uint8_t *)"EARLY.PRX;1", 11,
                                 22, 4, false);
    append_iso_record_test(WALK_SECTOR(image, 18), off, (const uint8_t *)"USRDIR", 6,
                           18, WALK_SECTOR_SIZE, true);
    memset(&ctx, 0, sizeof(ctx));
    status = walk_image(test_dir, "walk_root_names_psp_game.iso", image, &ctx);
    assert(status == NK_ISO_MODULE_WALK_INVALID_TREE);
    assert(ctx.count == 0);
    free(image);

    printf("[HOSTILE_TEST] nk_iso_reader_walk_module_tree tests PASSED!\n");
    fflush(stdout);
}

static char s_long_walk_path[NK_ISO_MODULE_TREE_MAX_PATH_BYTES];
static size_t s_long_walk_count;

static bool long_walk_cb(const char *member_path, const NkIsoDirEntry *entry, void *userdata) {
    (void)entry;
    (void)userdata;
    snprintf(s_long_walk_path, sizeof(s_long_walk_path), "%s", member_path);
    s_long_walk_count++;
    return true;
}

/* Audit 2026-11-17 (F-97a08b4e, F-08e9fb20): a lookup refuses a path longer
 * than it resolves instead of cutting it to a prefix, the module walk lists a
 * directory whose path is past 511 bytes, and a listing fails on a damaged
 * record instead of leaving that member out. */
static void test_iso_reader_paths_and_damaged_records(const char *test_dir) {
    printf("[HOSTILE_TEST] Testing ISO lookup path length and damaged listing records...\n");
    fflush(stdout);
    const char sep = nk_platform_path_separator();
    char path[700];
    uint8_t *image;
    size_t off;

    /* 1. USRDIR/<200 A>/<200 B>/<200 C>/MOD.PRX: the C directory's path is 619
     * bytes, well inside the walk's 1200-byte bound. Its listing used to cut
     * the path at 511 bytes and report the valid tree as INVALID_TREE. */
    char name_a[201], name_b[201], name_c[201];
    memset(name_a, 'A', 200); name_a[200] = '\0';
    memset(name_b, 'B', 200); name_b[200] = '\0';
    memset(name_c, 'C', 200); name_c[200] = '\0';
    image = walk_image_new();
    off = walk_dot_records(WALK_SECTOR(image, 17), 17, 17);
    off = append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)"PSP_GAME", 8,
                                 18, WALK_SECTOR_SIZE, true);
    append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)"ROOT.BIN;1", 10,
                           24, 4, false);
    memcpy(WALK_SECTOR(image, 24), "ROOT", 4);
    off = walk_dot_records(WALK_SECTOR(image, 18), 18, 17);
    append_iso_record_test(WALK_SECTOR(image, 18), off, (const uint8_t *)"USRDIR", 6,
                           19, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 19), 19, 18);
    append_iso_record_test(WALK_SECTOR(image, 19), off, (const uint8_t *)name_a, 200,
                           20, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 20), 20, 19);
    append_iso_record_test(WALK_SECTOR(image, 20), off, (const uint8_t *)name_b, 200,
                           21, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 21), 21, 20);
    append_iso_record_test(WALK_SECTOR(image, 21), off, (const uint8_t *)name_c, 200,
                           22, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 22), 22, 21);
    append_iso_record_test(WALK_SECTOR(image, 22), off, (const uint8_t *)"MOD.PRX;1", 9,
                           23, 100, false);
    snprintf(path, sizeof(path), "%s%cwalk_long_path.iso", test_dir, sep);
    write_test_file(path, image, WALK_TOTAL_SECTORS * WALK_SECTOR_SIZE);
    free(image);
    {
        NkIsoReader *reader = nk_iso_reader_open(path);
        assert(reader != NULL);
        s_long_walk_count = 0;
        s_long_walk_path[0] = '\0';
        NkIsoModuleWalkStatus status =
            nk_iso_reader_walk_module_tree(reader, long_walk_cb, NULL);
        assert(status == NK_ISO_MODULE_WALK_OK);
        assert(s_long_walk_count == 1);
        char expected[NK_ISO_MODULE_TREE_MAX_PATH_BYTES];
        snprintf(expected, sizeof(expected), "PSP_GAME/USRDIR/%s/%s/%s/MOD.PRX",
                 name_a, name_b, name_c);
        assert(strcmp(s_long_walk_path, expected) == 0);

        /* 2. A path longer than a lookup resolves is refused, not cut. Past
         * the cut there are only separators and a missing name, so a cut
         * path would resolve to PSP_GAME itself. */
        static char overlong[5000];
        size_t used = (size_t)snprintf(overlong, sizeof(overlong), "PSP_GAME");
        while (used < 4200) overlong[used++] = '/';
        snprintf(overlong + used, sizeof(overlong) - used, "MISSING");
        uint32_t lba = 0, size = 0;
        bool is_dir = false;
        assert(nk_iso_reader_lookup(reader, "PSP_GAME", &lba, &size, &is_dir) == 0);
        assert(is_dir && lba == 18);
        assert(nk_iso_reader_lookup(reader, overlong, &lba, &size, &is_dir) == -1);

        /* 3. nk_iso_extract_file has the same rule: the cut path used to
         * extract ROOT.BIN rather than refuse the path that names a missing
         * file below it. */
        used = (size_t)snprintf(overlong, sizeof(overlong), "ROOT.BIN");
        while (used < 4200) overlong[used++] = '/';
        snprintf(overlong + used, sizeof(overlong) - used, "MISSING.BIN");
        char out_file[800];
        snprintf(out_file, sizeof(out_file), "%s%cwalk_long_path.out", test_dir, sep);
        remove(out_file);
        assert(nk_iso_extract_file(path, overlong, out_file) == NK_ERROR_GENERIC);
        assert(!nk_platform_file_exists(out_file));
        nk_iso_reader_close(reader);
    }
    remove(path);

    /* 4. A USRDIR record whose big-endian size disagrees with its
     * little-endian copy fails the listing, as the stager refuses it. It used
     * to be skipped, so the walk reported OK with GOOD.PRX alone. */
    image = walk_image_new();
    off = walk_dot_records(WALK_SECTOR(image, 17), 17, 17);
    append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)"PSP_GAME", 8,
                           18, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 18), 18, 17);
    append_iso_record_test(WALK_SECTOR(image, 18), off, (const uint8_t *)"USRDIR", 6,
                           19, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 19), 19, 18);
    off = append_iso_record_test(WALK_SECTOR(image, 19), off, (const uint8_t *)"GOOD.PRX;1",
                                 10, 20, 100, false);
    {
        size_t damaged = off;
        append_iso_record_test(WALK_SECTOR(image, 19), off, (const uint8_t *)"MOD.PRX;1", 9,
                               21, 100, false);
        WALK_SECTOR(image, 19)[damaged + 17] = 101;  /* big-endian size: 101, not 100 */
    }
    {
        TestWalkCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        NkIsoModuleWalkStatus status = walk_image(test_dir, "walk_damaged_record.iso", image, &ctx);
        assert(status == NK_ISO_MODULE_WALK_INVALID_TREE);
    }
    /* An extent past the end of the image fails the listing the same way. */
    {
        append_iso_record_test(WALK_SECTOR(image, 19), off, (const uint8_t *)"MOD.PRX;1", 9,
                               WALK_TOTAL_SECTORS + 4u, 100, false);
        TestWalkCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        NkIsoModuleWalkStatus status = walk_image(test_dir, "walk_record_past_end.iso", image, &ctx);
        assert(status == NK_ISO_MODULE_WALK_INVALID_TREE);
    }
    /* Control: the same directory with both records intact lists both. */
    append_iso_record_test(WALK_SECTOR(image, 19), off, (const uint8_t *)"MOD.PRX;1", 9,
                           21, 100, false);
    {
        TestWalkCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        NkIsoModuleWalkStatus status = walk_image(test_dir, "walk_intact_records.iso", image, &ctx);
        assert(status == NK_ISO_MODULE_WALK_OK);
        assert(ctx.count == 2);
    }
    free(image);
    printf("[HOSTILE_TEST] ISO lookup path length and damaged listing records PASSED!\n");
    fflush(stdout);
}

/* Audit 2026-11-17 (F-207e0e40): nk_iso_inspect applies nk_iso_reader_open's
 * root extent rule and refuses an oversized PSP_GAME extent, instead of
 * reading a 4-sector window and reporting a disc the reader, the classifier
 * and the stager then refuse for another reason. */
static void test_iso_inspect_root_extent_matches_reader(const char *test_dir) {
    printf("[HOSTILE_TEST] Testing nk_iso_inspect root extent rule...\n");
    fflush(stdout);
    const char sep = nk_platform_path_separator();
    uint8_t sfo[256];
    size_t sfo_size = build_sfo_test(sfo, sizeof(sfo), "TEST00001", "Root Extent");
    assert(sfo_size > 0);
    /* Room for a PSP_GAME extent just past NK_ISO_MAX_DIR_BYTES (512 KiB). */
    const size_t total_sectors = 19u + 257u;
    const size_t image_size = total_sectors * WALK_SECTOR_SIZE;
    uint8_t *image = (uint8_t *)calloc(total_sectors, WALK_SECTOR_SIZE);
    assert(image != NULL);
    uint8_t *pvd = WALK_SECTOR(image, 16);
    pvd[0] = 0x01;
    memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 0x01;
    write_dir_record(pvd, 156, "\0", 1, 17, WALK_SECTOR_SIZE, true);
    size_t off = walk_dot_records(WALK_SECTOR(image, 17), 17, 17);
    append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)"PSP_GAME", 8,
                           18, WALK_SECTOR_SIZE, true);
    off = walk_dot_records(WALK_SECTOR(image, 18), 18, 17);
    append_iso_record_test(WALK_SECTOR(image, 18), off, (const uint8_t *)"PARAM.SFO;1", 11,
                           19, (uint32_t)sfo_size, false);
    memcpy(WALK_SECTOR(image, 19), sfo, sfo_size);

    static const struct {
        const char *tag;
        uint32_t lba_le, lba_be, size_le, size_be;
        NkResult expected;
    } cases[] = {
        { "valid", 17, 17, WALK_SECTOR_SIZE, WALK_SECTOR_SIZE, NK_OK },
        { "size_zero", 17, 17, 0, 0, NK_ERROR_INVALID_ISO },
        { "size_endian", 17, 17, WALK_SECTOR_SIZE, 2u * WALK_SECTOR_SIZE, NK_ERROR_INVALID_ISO },
        { "lba_endian", 17, 18, WALK_SECTOR_SIZE, WALK_SECTOR_SIZE, NK_ERROR_INVALID_ISO },
        { "oversized", 17, 17, 512u * 1024u + WALK_SECTOR_SIZE, 512u * 1024u + WALK_SECTOR_SIZE,
          NK_ERROR_INVALID_ISO },
    };
    char path[700];
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        write_le32_test(pvd + 158, cases[i].lba_le);
        pvd[181] = 0x02; /* the root record is a directory */
        pvd[162] = (uint8_t)(cases[i].lba_be >> 24); pvd[163] = (uint8_t)(cases[i].lba_be >> 16);
        pvd[164] = (uint8_t)(cases[i].lba_be >> 8);  pvd[165] = (uint8_t)cases[i].lba_be;
        write_le32_test(pvd + 166, cases[i].size_le);
        pvd[170] = (uint8_t)(cases[i].size_be >> 24); pvd[171] = (uint8_t)(cases[i].size_be >> 16);
        pvd[172] = (uint8_t)(cases[i].size_be >> 8);  pvd[173] = (uint8_t)cases[i].size_be;
        snprintf(path, sizeof(path), "%s%croot_extent_%s.iso", test_dir, sep, cases[i].tag);
        write_test_file(path, image, image_size);
        NkIsoMetadata meta;
        memset(&meta, 0, sizeof(meta));
        NkResult result = nk_iso_inspect(path, &meta);
        if (result != cases[i].expected) {
            fprintf(stderr, "[HOSTILE_TEST] root extent case %s gave %d, expected %d\n",
                    cases[i].tag, (int)result, (int)cases[i].expected);
        }
        assert(result == cases[i].expected);
        /* The reader agrees with inspect about every case. */
        NkIsoReader *reader = nk_iso_reader_open(path);
        assert((reader != NULL) == (cases[i].expected == NK_OK));
        nk_iso_reader_close(reader);
        if (cases[i].expected == NK_OK) assert(strcmp(meta.disc_id, "TEST00001") == 0);
        remove(path);
    }

    /* A PSP_GAME extent above 512 KiB is refused, not read as a 4-sector
     * window: the reader would not buffer it either. */
    write_both_endian_test(pvd + 158, 17);
    pvd[181] = 0x02; /* the root record is a directory */
    write_both_endian_test(pvd + 166, WALK_SECTOR_SIZE);
    off = walk_dot_records(WALK_SECTOR(image, 17), 17, 17);
    append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)"PSP_GAME", 8,
                           18, 512u * 1024u + WALK_SECTOR_SIZE, true);
    snprintf(path, sizeof(path), "%s%cpsp_game_oversized.iso", test_dir, sep);
    write_test_file(path, image, image_size);
    {
        NkIsoMetadata meta;
        memset(&meta, 0, sizeof(meta));
        assert(nk_iso_inspect(path, &meta) == NK_ERROR_INVALID_ISO);
        assert(strstr(meta.error_message, "PSP_GAME directory extent is larger") != NULL);
    }
    remove(path);
    free(image);
    printf("[HOSTILE_TEST] nk_iso_inspect root extent rule PASSED!\n");
    fflush(stdout);
}

/* Audit 2026-11-17 (F-074a12a4): nk_iso_inspect finds PSP_GAME and PARAM.SFO by
 * the reader's name rules (case-insensitive, without a ';' version, one trailing
 * separator '.' dropped), so a disc the reader, the stager and the Python inspect
 * accept is not reported here as one without PSP_GAME. */
static void test_iso_inspect_uses_reader_name_rules(const char *test_dir) {
    printf("[HOSTILE_TEST] Testing nk_iso_inspect name rules...\n");
    fflush(stdout);
    const char sep = nk_platform_path_separator();
    uint8_t sfo[256];
    size_t sfo_size = build_sfo_test(sfo, sizeof(sfo), "TEST00001", "Name Rules");
    assert(sfo_size > 0);
    static const struct {
        const char *tag;
        const char *game;
        const char *param;
    } cases[] = {
        { "lower", "psp_game", "param.sfo;1" },
        { "mixed", "Psp_Game", "Param.Sfo" },
        { "dot", "PSP_GAME.", "PARAM.SFO.;1" },
    };
    const size_t image_size = 20u * WALK_SECTOR_SIZE;
    char path[700];
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        uint8_t *image = (uint8_t *)calloc(20u, WALK_SECTOR_SIZE);
        assert(image != NULL);
        uint8_t *pvd = WALK_SECTOR(image, 16);
        pvd[0] = 0x01;
        memcpy(pvd + 1, "CD001", 5);
        pvd[6] = 0x01;
        write_dir_record(pvd, 156, "\0", 1, 17, WALK_SECTOR_SIZE, true);
        size_t off = walk_dot_records(WALK_SECTOR(image, 17), 17, 17);
        append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)cases[i].game,
                               (uint8_t)strlen(cases[i].game), 18, WALK_SECTOR_SIZE, true);
        off = walk_dot_records(WALK_SECTOR(image, 18), 18, 17);
        append_iso_record_test(WALK_SECTOR(image, 18), off, (const uint8_t *)cases[i].param,
                               (uint8_t)strlen(cases[i].param), 19, (uint32_t)sfo_size, false);
        memcpy(WALK_SECTOR(image, 19), sfo, sfo_size);
        snprintf(path, sizeof(path), "%s%cname_rules_%s.iso", test_dir, sep, cases[i].tag);
        write_test_file(path, image, image_size);
        free(image);

        NkIsoMetadata meta;
        memset(&meta, 0, sizeof(meta));
        NkResult result = nk_iso_inspect(path, &meta);
        if (result != NK_OK || !meta.has_psp_game_folder || !meta.param_sfo_parsed ||
            strcmp(meta.disc_id, "TEST00001") != 0) {
            fprintf(stderr, "[HOSTILE_TEST] name rule case %s: result %d, PSP_GAME %d, "
                    "PARAM.SFO parsed %d, disc id '%s'\n", cases[i].tag, (int)result,
                    meta.has_psp_game_folder ? 1 : 0, meta.param_sfo_parsed ? 1 : 0,
                    meta.disc_id);
        }
        assert(result == NK_OK);
        assert(meta.has_psp_game_folder);
        assert(meta.param_sfo_parsed);
        assert(strcmp(meta.disc_id, "TEST00001") == 0);
        assert(strcmp(meta.title_name, "Name Rules") == 0);

        /* The reader resolves the same names to the same record. */
        NkIsoReader *reader = nk_iso_reader_open(path);
        assert(reader != NULL);
        uint32_t lba = 0, size = 0;
        bool is_dir = true;
        assert(nk_iso_reader_lookup(reader, "PSP_GAME/PARAM.SFO", &lba, &size, &is_dir) == 0);
        assert(lba == 19u && size == (uint32_t)sfo_size && !is_dir);
        nk_iso_reader_close(reader);
        remove(path);
    }
    printf("[HOSTILE_TEST] nk_iso_inspect name rules PASSED!\n");
    fflush(stdout);
}


#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>

/* Invalid UTF-8 must never be "repaired" into U+FFFD and then resolve to a
 * different file. A decoy named U+FFFD.iso sits next to the requested path; a
 * lenient conversion would find it and report it as a malformed ISO. */
static void test_invalid_utf8_path_is_refused(const char *test_dir) {
    printf("[HOSTILE_TEST] Testing invalid UTF-8 path refusal...\n");
    fflush(stdout);

    WCHAR wdir[1024];
    assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, test_dir, -1,
                               wdir, (int)(sizeof(wdir) / sizeof(wdir[0]))) > 0);
    WCHAR wdecoy[1100];
    _snwprintf(wdecoy, sizeof(wdecoy) / sizeof(wdecoy[0]), L"%ls\\\xFFFD.iso", wdir);
    wdecoy[(sizeof(wdecoy) / sizeof(wdecoy[0])) - 1] = L'\0';
    FILE *decoy = _wfopen(wdecoy, L"wb");
    assert(decoy != NULL);
    fputs("not an iso", decoy);
    fclose(decoy);

    char bad_path[600];
    snprintf(bad_path, sizeof(bad_path), "%s\\\xff.iso", test_dir);

    assert(!nk_platform_file_exists(bad_path));
    NkIsoMetadata meta;
    NkResult res = nk_iso_inspect(bad_path, &meta);
    assert(res == NK_ERROR_FILE_NOT_FOUND);

    assert(DeleteFileW(wdecoy));

    const char library_json[] =
        "{\"schema_version\":1,\"games\":[{\"disc_id\":\"TEST00001\"}]}";
    const WCHAR *suffixes[] = {L"", L".tmp", L".bak"};
    WCHAR library_decoys[3][1100];
    for (int i = 0; i < 3; i++) {
        int written = _snwprintf(library_decoys[i], 1100,
                                L"%ls%lc\xFFFD.json%ls", wdir, (wint_t)nk_platform_path_separator(), suffixes[i]);
        assert(written > 0 && written < 1100);
        decoy = _wfopen(library_decoys[i], L"wb");
        assert(decoy != NULL);
        assert(fwrite(library_json, 1, sizeof(library_json) - 1, decoy) == sizeof(library_json) - 1);
        assert(fclose(decoy) == 0);
    }

    char valid_path[600];
    snprintf(valid_path, sizeof(valid_path), "%s%c\xef\xbf\xbd.json", test_dir, nk_platform_path_separator());
    static NkLibrary lib;  /* too large for the stack (NK_MAX_GAMES) */
    assert(nk_library_load(&lib, valid_path) == NK_OK);
    assert(nk_library_count(&lib) == 1);
    snprintf(bad_path, sizeof(bad_path), "%s%c\xff.json", test_dir, nk_platform_path_separator());
    /* A name the system can't answer for is no empty library: what it holds is unknown. */
    assert(nk_library_load(&lib, bad_path) == NK_ERROR_IO);
    assert(nk_library_count(&lib) == 0);
    assert(nk_library_save(&lib, bad_path) == NK_ERROR_IO);
    assert(nk_library_save(&lib, NULL) == NK_ERROR_IO);

    for (int i = 0; i < 3; i++) {
        char contents[sizeof(library_json)];
        decoy = _wfopen(library_decoys[i], L"rb");
        assert(decoy != NULL);
        size_t count = fread(contents, 1, sizeof(contents), decoy);
        assert(count == sizeof(library_json) - 1);
        assert(memcmp(contents, library_json, count) == 0);
        assert(fclose(decoy) == 0);
        assert(DeleteFileW(library_decoys[i]));
    }
    printf("[HOSTILE_TEST] Invalid UTF-8 ISO and library paths refused.\n");
}
#endif

/* A staging ISO: PSP_GAME/SYSDIR/EBOOT.BIN plus PSP_GAME/USRDIR/DATA holding one
 * member (a file, or a directory holding X.BIN). Optional unstaged siblings sit beside
 * EBOOT.BIN in SYSDIR and beside DATA in USRDIR. Each case writes its own image. */
static void build_stage_iso_test(const char *path, const char *member, bool member_is_dir,
                                 const char *sysdir_sibling, const char *usrdir_sibling) {
    const size_t sector_size = 2048;
    const size_t image_size = 25u * sector_size;
    uint8_t *image = (uint8_t *)calloc(image_size, 1);
    assert(image != NULL);

    uint8_t *pvd = image + 16u * sector_size;
    pvd[0] = 1;
    memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 1;
    write_both_endian_test(pvd + 158, 17);
    pvd[181] = 0x02; /* the root record is a directory */
    write_both_endian_test(pvd + 166, (uint32_t)sector_size);

    const uint8_t dot[] = { 0 }, dotdot[] = { 1 };
    const uint32_t dir = (uint32_t)sector_size;
    uint8_t *root = image + 17u * sector_size;
    uint8_t *game = image + 18u * sector_size;
    uint8_t *sysdir = image + 19u * sector_size;
    uint8_t *usrdir = image + 21u * sector_size;
    uint8_t *data = image + 22u * sector_size;
    size_t used = 0;
    used = append_iso_record_test(root, used, dot, 1, 17, dir, true);
    used = append_iso_record_test(root, used, dotdot, 1, 17, dir, true);
    append_iso_record_test(root, used, (const uint8_t *)"PSP_GAME", 8, 18, dir, true);

    used = 0;
    used = append_iso_record_test(game, used, dot, 1, 18, dir, true);
    used = append_iso_record_test(game, used, dotdot, 1, 17, dir, true);
    used = append_iso_record_test(game, used, (const uint8_t *)"SYSDIR", 6, 19, dir, true);
    append_iso_record_test(game, used, (const uint8_t *)"USRDIR", 6, 21, dir, true);

    used = 0;
    used = append_iso_record_test(sysdir, used, dot, 1, 19, dir, true);
    used = append_iso_record_test(sysdir, used, dotdot, 1, 18, dir, true);
    used = append_iso_record_test(sysdir, used, (const uint8_t *)"EBOOT.BIN;1", 11, 20, 5, false);
    if (sysdir_sibling)
        append_iso_record_test(sysdir, used, (const uint8_t *)sysdir_sibling,
                               (uint8_t)strlen(sysdir_sibling), 23, 7, false);
    memcpy(image + 20u * sector_size, "EBOOT", 5);

    used = 0;
    used = append_iso_record_test(usrdir, used, dot, 1, 21, dir, true);
    used = append_iso_record_test(usrdir, used, dotdot, 1, 18, dir, true);
    used = append_iso_record_test(usrdir, used, (const uint8_t *)"DATA", 4, 22, dir, true);
    if (usrdir_sibling)
        append_iso_record_test(usrdir, used, (const uint8_t *)usrdir_sibling,
                               (uint8_t)strlen(usrdir_sibling), 23, 7, false);

    used = 0;
    used = append_iso_record_test(data, used, dot, 1, 22, dir, true);
    used = append_iso_record_test(data, used, dotdot, 1, 21, dir, true);
    if (member_is_dir) {
        uint8_t *child = image + 24u * sector_size;
        append_iso_record_test(data, used, (const uint8_t *)member, (uint8_t)strlen(member),
                               24, dir, true);
        used = 0;
        used = append_iso_record_test(child, used, dot, 1, 24, dir, true);
        used = append_iso_record_test(child, used, dotdot, 1, 22, dir, true);
        append_iso_record_test(child, used, (const uint8_t *)"X.BIN;1", 7, 23, 7, false);
    } else {
        append_iso_record_test(data, used, (const uint8_t *)member, (uint8_t)strlen(member),
                               23, 7, false);
    }
    memcpy(image + 23u * sector_size, "payload", 7);
    write_test_file(path, image, image_size);
    free(image);
}

/* Staged disc members become host entries under their disc names, so a member whose base name
 * is a reserved Windows device name is refused (the portability rule tools/extract_xb.py
 * applies; on Windows 11 build 26300 "NUL", "NUL." and "NUL " even swallow their bytes). The
 * refusal happens while
 * the disc is counted, before anything is written, on every host. Records the stager never
 * writes do not refuse the disc. */
static void stage_one(const char *test_dir, const char *tag, const char *member, bool is_dir,
                      const char *sysdir_sibling, const char *usrdir_sibling,
                      const char *const *roots, NkResult expected, char *host_root,
                      size_t host_root_size) {
    const char sep = nk_platform_path_separator();
    char iso_path[700];
    snprintf(iso_path, sizeof(iso_path), "%s%cstage_%s.iso", test_dir, sep, tag);
    snprintf(host_root, host_root_size, "%s%cstage_%s", test_dir, sep, tag);
    build_stage_iso_test(iso_path, member, is_dir, sysdir_sibling, usrdir_sibling);
    NkResult result = nk_iso_extract_game(iso_path, host_root, roots, 1, NULL, NULL);
    if (result != expected) {
        fprintf(stderr, "[HOSTILE_TEST] staging case %s (%s) gave %d, expected %d\n",
                tag, member, (int)result, (int)expected);
    }
    assert(result == expected);
    remove(iso_path);
}

static void test_iso_stage_refuses_device_names(const char *test_dir) {
    static const struct {
        const char *member;
        bool is_dir;
    } refused[] = {
        { "NUL.BIN;1", false },
        { "com1;1", false },        /* any case, no extension */
        { "CON.;1", false },        /* ISO9660 spelling of an extensionless file */
        { "LPT0.TXT;1", false },
        { "CONIN$.DAT;1", false },
        { "NUL ;1", false },        /* Win32 drops the trailing space: still NUL */
        { "NUL .BIN;1", false },    /* and the spaces before the extension */
        { "AUX", true },            /* a directory, not only a file */
    };
    const char sep = nk_platform_path_separator();
    const char *roots[] = { "DATA" };
    char host_root[700], probe[800], tag[32];
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        snprintf(tag, sizeof(tag), "device_%u", (unsigned)i);
        stage_one(test_dir, tag, refused[i].member, refused[i].is_dir, NULL, NULL, roots,
                  NK_ERROR_INVALID_ISO, host_root, sizeof(host_root));
        /* Refused while counting: the staging root was never created. */
        assert(!nk_platform_dir_exists(host_root));
    }

    /* Controls: names that only resemble a device stage normally. */
    static const char *const allowed[] = { "NULL.BIN;1", "CONSOLE.BIN;1", "COM10.BIN;1" };
    static const char *const allowed_host[] = { "NULL.BIN", "CONSOLE.BIN", "COM10.BIN" };
    for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) {
        snprintf(tag, sizeof(tag), "allowed_%u", (unsigned)i);
        stage_one(test_dir, tag, allowed[i], false, NULL, NULL, roots, NK_OK, host_root,
                  sizeof(host_root));
        snprintf(probe, sizeof(probe), "%s%cEBOOT.BIN", host_root, sep);
        assert(nk_platform_get_file_size(probe) == 5);
        snprintf(probe, sizeof(probe), "%s%cDATA%c%s", host_root, sep, sep, allowed_host[i]);
        assert(nk_platform_get_file_size(probe) == 7);
    }

    /* Device-named records the stager never writes do not refuse the disc. */
    stage_one(test_dir, "sibling", "OK.BIN;1", false, "CON;1", "NUL.BIN;1", roots, NK_OK,
              host_root, sizeof(host_root));
    snprintf(probe, sizeof(probe), "%s%cDATA%cOK.BIN", host_root, sep, sep);
    assert(nk_platform_get_file_size(probe) == 7);

    /* Under the "." root a member that Win32 would store as EBOOT.BIN (trailing dot or space)
     * is refused while counting, so the staged EBOOT.BIN is neither overwritten nor written. */
    static const char *const eboot_aliases[] = { "EBOOT.BIN.;1", "eboot.bin ;1", "EBOOT.BIN;1" };
    const char *dot_root[] = { "." };
    for (size_t i = 0; i < sizeof(eboot_aliases) / sizeof(eboot_aliases[0]); i++) {
        snprintf(tag, sizeof(tag), "eboot_alias_%u", (unsigned)i);
        stage_one(test_dir, tag, "OK.BIN;1", false, NULL, eboot_aliases[i], dot_root,
                  NK_ERROR_INVALID_ISO, host_root, sizeof(host_root));
        assert(!nk_platform_dir_exists(host_root));
    }
    /* The guard is scoped to the top level of ".": below it EBOOT.BIN is an ordinary member. */
    stage_one(test_dir, "eboot_nested", "EBOOT.BIN;1", false, NULL, NULL, dot_root, NK_OK,
              host_root, sizeof(host_root));
    snprintf(probe, sizeof(probe), "%s%cEBOOT.BIN", host_root, sep);
    assert(nk_platform_get_file_size(probe) == 5);
    snprintf(probe, sizeof(probe), "%s%cDATA%cEBOOT.BIN", host_root, sep, sep);
    assert(nk_platform_get_file_size(probe) == 7);

    /* A configured content root named after a device is refused before the disc is read. */
    const char *device_root[] = { "AUX" };
    stage_one(test_dir, "device_root", "OK.BIN;1", false, NULL, NULL, device_root,
              NK_ERROR_INVALID_ISO, host_root, sizeof(host_root));
    assert(!nk_platform_dir_exists(host_root));
    printf("[HOSTILE_TEST] ISO staging refuses Windows device member names.\n");
}

/* Writes `prefix` then `path` into out and asserts that the result fits. */
static void device_join(char *out, size_t out_size, const char *prefix, const char *path) {
    int written = snprintf(out, out_size, "%s%s", prefix, path);
    assert(written > 0 && (size_t)written < out_size);
}

#if defined(_WIN32) || defined(_WIN64)
static NkPbpHomebrewView g_pipe_view;
static DWORD WINAPI find_view_of_pipe_thread(LPVOID path) {
    g_pipe_view = nk_pbp_homebrew_find_view((const char *)path, NULL, 0);
    return 0;
}

/* Every reader of a disc image refuses a path that names a Windows device before it opens
 * it (#3337). The device-namespace spellings name this test's own image, which Windows opens
 * as that file, so a missing refusal reads the disc instead of failing; the reserved names
 * open the null or console device. Ordinary, forward-slash and extended-length spellings of
 * the same image are files and stay readable. */
static void test_iso_readers_refuse_device_paths(const char *test_dir) {
    printf("[HOSTILE_TEST] Testing disc image readers refuse Windows device paths...\n");
    fflush(stdout);
    const char sep = nk_platform_path_separator();
    char iso_path[700];
    device_join(iso_path, sizeof(iso_path), test_dir, "\\device_reader.iso");
    build_stage_iso_test(iso_path, "OK.BIN;1", false, NULL, NULL);
    char absolute_iso[700];
    assert(nk_platform_absolute_path(iso_path, absolute_iso, sizeof(absolute_iso)));

    /* The image's folder, absolute, and the drive-relative form of a path on its drive. */
    char absolute_dir[700];
    device_join(absolute_dir, sizeof(absolute_dir), "", absolute_iso);
    char *last_sep = strrchr(absolute_dir, '\\');
    assert(last_sep != NULL && absolute_dir[1] == ':');
    *last_sep = '\0';
    char drive_relative[4] = { absolute_dir[0], ':', '\0', '\0' };

    char device_isos[12][800];
    device_join(device_isos[0], sizeof(device_isos[0]), "\\\\.\\", absolute_iso);
    device_join(device_isos[1], sizeof(device_isos[1]), "\\??\\", absolute_iso);
    device_join(device_isos[2], sizeof(device_isos[2]), "\\\\?\\GLOBALROOT\\??\\", absolute_iso);
    device_join(device_isos[3], sizeof(device_isos[3]), "//./", absolute_iso);
    device_join(device_isos[4], sizeof(device_isos[4]), test_dir, "\\NUL");
    device_join(device_isos[5], sizeof(device_isos[5]), test_dir, "\\CON.iso");
    /* A reserved name before the last component is refused too (#3631): in the middle, first,
     * after a drive letter, behind \\?\, with mixed separators, an extension, trailing dots
     * and spaces, or a stream colon on the last component. Windows opens no device for these,
     * so a missing refusal fails at the open with a different code than the refusal's. */
    device_join(device_isos[6], sizeof(device_isos[6]), absolute_dir, "\\NUL\\device_reader.iso");
    device_join(device_isos[7], sizeof(device_isos[7]), "AUX\\", "device_reader.iso");
    device_join(device_isos[8], sizeof(device_isos[8]), absolute_dir, "/com1.bin\\device_reader.iso");
    char extended_dir[760];
    device_join(extended_dir, sizeof(extended_dir), "\\\\?\\", absolute_dir);
    device_join(device_isos[9], sizeof(device_isos[9]), extended_dir, "\\LPT9. \\device_reader.iso");
    device_join(device_isos[10], sizeof(device_isos[10]), absolute_dir,
                "\\PRN .log\\device_reader.iso:stream");
    device_join(device_isos[11], sizeof(device_isos[11]), drive_relative,
                "CONOUT$\\COM" "\xC2\xB2" "\\device_reader.iso");
    const char *const roots[] = { "DATA" };
    char probe[800], host_root[800];
    for (size_t i = 0; i < sizeof(device_isos) / sizeof(device_isos[0]); i++) {
        const char *device = device_isos[i];
        assert(nk_iso_reader_open(device) == NULL);

        NkIsoMetadata meta;
        assert(nk_iso_inspect(device, &meta) == NK_ERROR_INVALID_ISO);
        assert(strcmp(meta.boundary_code, "DISC_PATH_IS_DEVICE") == 0);
        assert(strstr(meta.error_message, "names a Windows device") != NULL);
        assert(strstr(meta.error_message, "Choose a disc image file instead.") != NULL);

        NkIsoExecutableReport report;
        assert(nk_iso_classify_executables(device, &report) == NK_ERROR_INVALID_ISO);

        snprintf(probe, sizeof(probe), "%s%cdevice_extract_%u.bin", test_dir, sep, (unsigned)i);
        assert(nk_iso_extract_file(device, "PSP_GAME/SYSDIR/EBOOT.BIN", probe) ==
               NK_ERROR_INVALID_ISO);
        assert(!nk_platform_file_exists(probe));

        snprintf(host_root, sizeof(host_root), "%s%cdevice_stage_%u", test_dir, sep, (unsigned)i);
        assert(nk_iso_extract_game(device, host_root, roots, 1, NULL, NULL) ==
               NK_ERROR_INVALID_ISO);
        assert(!nk_platform_dir_exists(host_root));

        /* The whole-image hash and the disc-member decrypt (the decrypt CLI's reader) refuse
         * it by name before the open (#3631); the image opens as a file if they do not. */
        NkDiscDigest digest;
        NkDiscExpandStatus hash_status;
        assert(!nk_disc_hash_file(device, NULL, &digest, &hash_status));
        assert(strcmp(hash_status.code, "DISC_PATH_IS_DEVICE") == 0);
        assert(digest.sha1[0] == '\0' && digest.size_bytes == 0);

        NkPspCtx psp_ctx;
        uint8_t *plain = NULL;
        size_t plain_size = 0;
        nk_psp_ctx_init(&psp_ctx, NULL);
        assert(nk_container_decrypt_disc_member_file(&psp_ctx, device, "PSP_GAME/SYSDIR/EBOOT.BIN",
                                                     &plain, &plain_size) == NK_PSP_ERR_INPUT);
        assert(strstr(psp_ctx.message, "DISC_PATH_IS_DEVICE") != NULL);
        assert(plain == NULL && plain_size == 0);
    }

    /* The same image through spellings that are files: each reader reads it. */
    char forward_iso[700];
    device_join(forward_iso, sizeof(forward_iso), "", absolute_iso);
    for (char *p = forward_iso; *p; p++) if (*p == '\\') *p = '/';
    char extended_iso[760];
    device_join(extended_iso, sizeof(extended_iso), "\\\\?\\", absolute_iso);
    /* Folders whose names only contain or resemble a device name are ordinary (#3631). */
    char look_alike_dir[760], look_alike_iso[800];
    device_join(look_alike_dir, sizeof(look_alike_dir), absolute_dir,
                "\\CONSOLE\\COM10\\aux_data\\nulled\\LPT0\\CON foo\\.nul");
    assert(nk_platform_mkdir_p(look_alike_dir));
    device_join(look_alike_iso, sizeof(look_alike_iso), look_alike_dir, "\\device_reader.iso");
    build_stage_iso_test(look_alike_iso, "OK.BIN;1", false, NULL, NULL);
    const char *const files[] = { absolute_iso, forward_iso, extended_iso, look_alike_iso };
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        NkIsoReader *reader = nk_iso_reader_open(files[i]);
        assert(reader != NULL);
        nk_iso_reader_close(reader);

        NkIsoMetadata meta;
        (void)nk_iso_inspect(files[i], &meta);
        assert(strcmp(meta.boundary_code, "DISC_PATH_IS_DEVICE") != 0);

        NkIsoExecutableReport report;
        assert(nk_iso_classify_executables(files[i], &report) == NK_OK);

        snprintf(probe, sizeof(probe), "%s%cfile_extract_%u.bin", test_dir, sep, (unsigned)i);
        assert(nk_iso_extract_file(files[i], "PSP_GAME/SYSDIR/EBOOT.BIN", probe) == NK_OK);
        assert(nk_platform_get_file_size(probe) == 5);

        snprintf(host_root, sizeof(host_root), "%s%cfile_stage_%u", test_dir, sep, (unsigned)i);
        assert(nk_iso_extract_game(files[i], host_root, roots, 1, NULL, NULL) == NK_OK);
        snprintf(probe, sizeof(probe), "%s%cDATA%cOK.BIN", host_root, sep, sep);
        assert(nk_platform_get_file_size(probe) == 7);

        NkDiscDigest digest;
        NkDiscExpandStatus hash_status;
        assert(nk_disc_hash_file(files[i], NULL, &digest, &hash_status));
        assert(digest.size_bytes == (uint64_t)nk_platform_get_file_size(absolute_iso));

        NkPspCtx psp_ctx;
        uint8_t *plain = NULL;
        size_t plain_size = 0;
        nk_psp_ctx_init(&psp_ctx, NULL);
        (void)nk_container_decrypt_disc_member_file(&psp_ctx, files[i], "PSP_GAME/SYSDIR/EBOOT.BIN",
                                                    &plain, &plain_size);
        assert(strstr(psp_ctx.message, "DISC_PATH_IS_DEVICE") == NULL);
        free(plain);
    }

    /* The homebrew image check opens nothing that names a device (#3631). A named pipe is a
     * device path whose open is visible to its server: a client that connected is the open. */
    {
        const char pipe_path[] = "\\\\.\\pipe\\nk-hostile-3631-homebrew.iso";
        HANDLE server = CreateNamedPipeA(pipe_path, PIPE_ACCESS_DUPLEX,
                                         PIPE_TYPE_BYTE | PIPE_NOWAIT, 1, 4096, 4096, 0, NULL);
        assert(server != INVALID_HANDLE_VALUE);
        assert(nk_platform_path_is_device(pipe_path));
        /* An open of the pipe would block on its first read, so the check runs on a thread
         * that is given 10 s; a timeout closes the server end, which ends that read. */
        HANDLE worker = CreateThread(NULL, 0, find_view_of_pipe_thread, (LPVOID)pipe_path, 0, NULL);
        assert(worker != NULL);
        bool finished = WaitForSingleObject(worker, 10000) == WAIT_OBJECT_0;
        SetLastError(0);
        BOOL connected = ConnectNamedPipe(server, NULL);
        DWORD connect_error = GetLastError();
        CloseHandle(server);
        WaitForSingleObject(worker, INFINITE);
        CloseHandle(worker);
        assert(finished);
        assert(!connected && connect_error == ERROR_PIPE_LISTENING);
        assert(g_pipe_view == NK_PBP_HB_VIEW_NONE);
    }
    remove(look_alike_iso);
    remove(iso_path);
    printf("[HOSTILE_TEST] Disc image readers refuse Windows device paths.\n");
}
#else
/* POSIX has no device namespace or reserved names: an image whose file is named like a
 * Windows device is read like any other. */
static void test_iso_readers_take_windows_device_names_on_posix(const char *test_dir) {
    printf("[HOSTILE_TEST] Testing disc image readers take Windows device names on POSIX...\n");
    fflush(stdout);
    char iso_path[700];
    device_join(iso_path, sizeof(iso_path), test_dir, "/NUL");
    build_stage_iso_test(iso_path, "OK.BIN;1", false, NULL, NULL);
    NkIsoReader *reader = nk_iso_reader_open(iso_path);
    assert(reader != NULL);
    nk_iso_reader_close(reader);
    NkIsoMetadata meta;
    (void)nk_iso_inspect(iso_path, &meta);
    assert(strcmp(meta.boundary_code, "DISC_PATH_IS_DEVICE") != 0);
    NkIsoExecutableReport report;
    assert(nk_iso_classify_executables(iso_path, &report) == NK_OK);
    char probe[800];
    device_join(probe, sizeof(probe), test_dir, "/posix_nul_extract.bin");
    assert(nk_iso_extract_file(iso_path, "PSP_GAME/SYSDIR/EBOOT.BIN", probe) == NK_OK);
    assert(nk_platform_get_file_size(probe) == 5);

    /* A folder named like a device before the last component is ordinary too (#3631). */
    char middle_dir[760], middle_iso[800];
    device_join(middle_dir, sizeof(middle_dir), test_dir, "/CON/com1.bin");
    assert(nk_platform_mkdir_p(middle_dir));
    device_join(middle_iso, sizeof(middle_iso), middle_dir, "/disc.iso");
    build_stage_iso_test(middle_iso, "OK.BIN;1", false, NULL, NULL);
    NkDiscDigest digest;
    NkDiscExpandStatus hash_status;
    assert(nk_disc_hash_file(middle_iso, NULL, &digest, &hash_status));
    assert(digest.size_bytes == (uint64_t)nk_platform_get_file_size(middle_iso));
    remove(middle_iso);
    remove(iso_path);
    printf("[HOSTILE_TEST] Disc image readers take Windows device names on POSIX.\n");
}
#endif

/* Issue #3273: "." and ".." name a folder itself and its parent. Win32 drops a name's trailing
 * dots and spaces, so there a member made only of dots and spaces (". ", ".. ", " ") names one
 * of those two, or nothing. Such a member is refused on every host while the disc is counted,
 * before anything is written, as nk_zip.c and sr_vfs_is_safe_component refuse it. */
static void test_iso_stage_refuses_dot_space_names(const char *test_dir) {
    static const struct {
        const char *member;
        bool is_dir;
    } refused[] = {
        { ". ", true },        /* the folder itself on Win32 */
        { ".. ", true },       /* its parent on Win32 */
        { " ", true },         /* nothing on Win32 */
        { ". ;1", false },     /* a file, ;version removed */
        { ". .;1", false },    /* one separator dot dropped: ". " */
        { "...", true },
    };
    const char sep = nk_platform_path_separator();
    const char *roots[] = { "DATA" };
    char host_root[700], probe[800], tag[32];
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        snprintf(tag, sizeof(tag), "dot_space_%u", (unsigned)i);
        stage_one(test_dir, tag, refused[i].member, refused[i].is_dir, NULL, NULL, roots,
                  NK_ERROR_INVALID_ISO, host_root, sizeof(host_root));
        /* Refused while counting: the staging root was never created. */
        assert(!nk_platform_dir_exists(host_root));
    }

    /* Controls: names that begin with dots or hold a space but keep other characters stage
     * normally, file and directory alike. */
    static const char *const allowed[] = { "..X.BIN;1", ".A;1", "A B.BIN;1" };
    static const char *const allowed_host[] = { "..X.BIN", ".A", "A B.BIN" };
    for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) {
        snprintf(tag, sizeof(tag), "dot_space_ok_%u", (unsigned)i);
        stage_one(test_dir, tag, allowed[i], false, NULL, NULL, roots, NK_OK, host_root,
                  sizeof(host_root));
        snprintf(probe, sizeof(probe), "%s%cDATA%c%s", host_root, sep, sep, allowed_host[i]);
        assert(nk_platform_get_file_size(probe) == 7);
    }
    stage_one(test_dir, "dot_space_ok_dir", ".D", true, NULL, NULL, roots, NK_OK, host_root,
              sizeof(host_root));
    snprintf(probe, sizeof(probe), "%s%cDATA%c.D%cX.BIN", host_root, sep, sep, sep);
    assert(nk_platform_get_file_size(probe) == 7);
    printf("[HOSTILE_TEST] ISO staging refuses member names made only of dots and spaces.\n");
}

/* One file of the USRDIR/DATA directory of a staging ISO. Every file has its own extent. */
typedef struct {
    const char *name;   /* ISO identifier, for example "A;1.BIN" */
    const char *bytes;  /* content, one byte per character */
} StageDataFile;

/* The fixed part of a staging ISO, written into a zeroed image of at least 23 sectors: the volume
 * descriptor, PSP_GAME/SYSDIR/EBOOT.BIN and PSP_GAME/USRDIR/DATA, whose one-sector directory is
 * at LBA 22. Returns the offset in that directory where its first member record goes, and
 * through usrdir_used, when it is not NULL, the offset where USRDIR's next record goes. */
static size_t begin_stage_data_iso_test(uint8_t *image, size_t *usrdir_used) {
    const size_t sector_size = 2048;
    uint8_t *pvd = image + 16u * sector_size;
    pvd[0] = 1;
    memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 1;
    write_both_endian_test(pvd + 158, 17);
    pvd[181] = 0x02; /* the root record is a directory */
    write_both_endian_test(pvd + 166, (uint32_t)sector_size);

    const uint8_t dot[] = { 0 }, dotdot[] = { 1 };
    const uint32_t dir = (uint32_t)sector_size;
    uint8_t *root = image + 17u * sector_size;
    uint8_t *game = image + 18u * sector_size;
    uint8_t *sysdir = image + 19u * sector_size;
    uint8_t *usrdir = image + 21u * sector_size;
    uint8_t *data = image + 22u * sector_size;
    size_t used = 0;
    used = append_iso_record_test(root, used, dot, 1, 17, dir, true);
    used = append_iso_record_test(root, used, dotdot, 1, 17, dir, true);
    append_iso_record_test(root, used, (const uint8_t *)"PSP_GAME", 8, 18, dir, true);

    used = 0;
    used = append_iso_record_test(game, used, dot, 1, 18, dir, true);
    used = append_iso_record_test(game, used, dotdot, 1, 17, dir, true);
    used = append_iso_record_test(game, used, (const uint8_t *)"SYSDIR", 6, 19, dir, true);
    append_iso_record_test(game, used, (const uint8_t *)"USRDIR", 6, 21, dir, true);

    used = 0;
    used = append_iso_record_test(sysdir, used, dot, 1, 19, dir, true);
    used = append_iso_record_test(sysdir, used, dotdot, 1, 18, dir, true);
    append_iso_record_test(sysdir, used, (const uint8_t *)"EBOOT.BIN;1", 11, 20, 5, false);
    memcpy(image + 20u * sector_size, "EBOOT", 5);

    used = 0;
    used = append_iso_record_test(usrdir, used, dot, 1, 21, dir, true);
    used = append_iso_record_test(usrdir, used, dotdot, 1, 18, dir, true);
    used = append_iso_record_test(usrdir, used, (const uint8_t *)"DATA", 4, 22, dir, true);
    if (usrdir_used) *usrdir_used = used;

    used = 0;
    used = append_iso_record_test(data, used, dot, 1, 22, dir, true);
    return append_iso_record_test(data, used, dotdot, 1, 21, dir, true);
}

/* A staging ISO: PSP_GAME/SYSDIR/EBOOT.BIN plus PSP_GAME/USRDIR/DATA holding the given files.
 * File i is written at LBA 23 + i, so byte-identical files never share an extent. */
static void build_stage_data_iso_test(const char *path, const StageDataFile *files, size_t count) {
    const size_t sector_size = 2048;
    const size_t image_size = (23u + count + 1u) * sector_size;
    uint8_t *image = (uint8_t *)calloc(image_size, 1);
    assert(image != NULL);
    uint8_t *data = image + 22u * sector_size;
    size_t used = begin_stage_data_iso_test(image, NULL);
    for (size_t i = 0; i < count; i++) {
        uint32_t lba = (uint32_t)(23u + i);
        size_t length = strlen(files[i].bytes);
        used = append_iso_record_test(data, used, (const uint8_t *)files[i].name,
                                      (uint8_t)strlen(files[i].name), lba, (uint32_t)length,
                                      false);
        memcpy(image + (size_t)lba * sector_size, files[i].bytes, length);
    }
    write_test_file(path, image, image_size);
    free(image);
}

/* A staging ISO whose members "A;1", "A;2", ... all stage as "A" and hold the same bytes: every
 * byte from LBA 23 on is 'Z'. Member i names LBA 23 + i * lba_step: a step of 0 puts every name
 * on one extent, and a step shorter than a member gives extents that overlap. */
typedef struct {
    size_t image_sectors;
    size_t count;        /* members, at most 40 so their records fit one sector */
    uint32_t lba_step;
    uint32_t size;       /* bytes of each member */
    uint32_t last_size;  /* bytes of the last member when it differs, else 0 */
    size_t aliases;      /* further USRDIR records "D2", "D3", ... that name DATA's extent */
    bool in_usrdir;      /* the members are USRDIR's own records, not DATA's */
} StageDuplicates;

static void build_stage_duplicates_iso_test(const char *path, const StageDuplicates *shape) {
    const size_t sector_size = 2048;
    const size_t image_size = shape->image_sectors * sector_size;
    assert(shape->count >= 1u && shape->count <= 40u);
    assert((23u + (shape->count - 1u) * shape->lba_step) * sector_size + shape->size <=
           image_size);
    uint8_t *image = (uint8_t *)calloc(image_size, 1);
    assert(image != NULL);
    memset(image + 23u * sector_size, 'Z', image_size - 23u * sector_size);
    size_t usrdir_used = 0;
    size_t data_used = begin_stage_data_iso_test(image, &usrdir_used);
    uint8_t *usrdir = image + 21u * sector_size;
    for (size_t i = 0; i < shape->aliases; i++) {
        char name[16];
        int length = snprintf(name, sizeof(name), "D%u", (unsigned)(i + 2u));
        usrdir_used = append_iso_record_test(usrdir, usrdir_used, (const uint8_t *)name,
                                             (uint8_t)length, 22, (uint32_t)sector_size, true);
    }
    uint8_t *directory = shape->in_usrdir ? usrdir : image + 22u * sector_size;
    size_t used = shape->in_usrdir ? usrdir_used : data_used;
    for (size_t i = 0; i < shape->count; i++) {
        char name[16];
        int length = snprintf(name, sizeof(name), "A;%u", (unsigned)(i + 1u));
        uint32_t size = i + 1u == shape->count && shape->last_size ? shape->last_size
                                                                   : shape->size;
        used = append_iso_record_test(directory, used, (const uint8_t *)name, (uint8_t)length,
                                      (uint32_t)(23u + i * shape->lba_step), size, false);
    }
    write_test_file(path, image, image_size);
    free(image);
}

typedef struct {
    size_t total_files;
} StageProgress;

/* Records the file count the stager planned: the EBOOT.BIN file plus each member it writes. */
static bool stage_progress_record(const char *relative_path, uint64_t bytes_complete,
                                  uint64_t bytes_total, size_t files_complete,
                                  size_t total_files, void *userdata) {
    (void)relative_path;
    (void)bytes_complete;
    (void)bytes_total;
    (void)files_complete;
    ((StageProgress *)userdata)->total_files = total_files;
    return true;
}

/* True when the host file at path holds exactly the given bytes. */
static bool host_file_holds(const char *path, const char *bytes) {
    size_t length = strlen(bytes);
    char buf[64];
    if (length > sizeof(buf) || nk_platform_get_file_size(path) != (int64_t)length) return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t got = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    return got == length && memcmp(buf, bytes, length) == 0;
}

/* Stages a build_stage_data_iso_test image under host_root. The planned file count comes back
 * through total_files when it is not NULL. */
static void stage_data_files(const char *test_dir, const char *tag, const StageDataFile *files,
                             size_t count, const char *const *roots, NkResult expected,
                             char *host_root, size_t host_root_size, size_t *total_files) {
    const char sep = nk_platform_path_separator();
    char iso_path[700];
    snprintf(iso_path, sizeof(iso_path), "%s%cstage_%s.iso", test_dir, sep, tag);
    snprintf(host_root, host_root_size, "%s%cstage_%s", test_dir, sep, tag);
    build_stage_data_iso_test(iso_path, files, count);
    StageProgress progress;
    memset(&progress, 0, sizeof(progress));
    NkResult result = nk_iso_extract_game(iso_path, host_root, roots, 1,
                                          stage_progress_record, &progress);
    if (result != expected) {
        fprintf(stderr, "[HOSTILE_TEST] staging case %s gave %d, expected %d\n",
                tag, (int)result, (int)expected);
    }
    assert(result == expected);
    if (total_files) *total_files = progress.total_files;
    remove(iso_path);
}

/* A staging ISO whose USRDIR holds, beside an empty DATA, a folder `top` with one member:
 * the file `leaf` (holding "disc") when `middle` is NULL, else a folder `middle` holding that
 * file. Under the "." root they stage as <top>/<leaf> or <top>/<middle>/<leaf>. */
static void build_stage_top_folder_iso_test(const char *path, const char *top,
                                            const char *middle, const char *leaf) {
    const size_t sector_size = 2048;
    const uint32_t dir = (uint32_t)sector_size;
    const size_t image_size = 26u * sector_size;
    uint8_t *image = (uint8_t *)calloc(image_size, 1);
    assert(image != NULL);
    const uint8_t dot[] = { 0 }, dotdot[] = { 1 };
    size_t usrdir_used = 0;
    (void)begin_stage_data_iso_test(image, &usrdir_used);
    append_iso_record_test(image + 21u * sector_size, usrdir_used, (const uint8_t *)top,
                           (uint8_t)strlen(top), 23, dir, true);
    uint8_t *top_dir = image + 23u * sector_size;
    size_t used = append_iso_record_test(top_dir, 0, dot, 1, 23, dir, true);
    used = append_iso_record_test(top_dir, used, dotdot, 1, 21, dir, true);
    uint8_t *leaf_dir = top_dir;
    if (middle) {
        append_iso_record_test(top_dir, used, (const uint8_t *)middle, (uint8_t)strlen(middle),
                               24, dir, true);
        leaf_dir = image + 24u * sector_size;
        used = append_iso_record_test(leaf_dir, 0, dot, 1, 24, dir, true);
        used = append_iso_record_test(leaf_dir, used, dotdot, 1, 23, dir, true);
    }
    append_iso_record_test(leaf_dir, used, (const uint8_t *)leaf, (uint8_t)strlen(leaf), 25, 4,
                           false);
    memcpy(image + 25u * sector_size, "disc", 4);
    write_test_file(path, image, image_size);
    free(image);
}

/* Standard error sent to `path` until stage_stderr_end, so a test can read the diagnostic a
 * refusal printed. Returns the saved descriptor. */
static int stage_stderr_begin(const char *path) {
    int saved, fd;
    fflush(stderr);
#if defined(_WIN32) || defined(_WIN64)
    saved = _dup(_fileno(stderr));
    fd = _open(path, _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _S_IREAD | _S_IWRITE);
    assert(saved >= 0 && fd >= 0);
    assert(_dup2(fd, _fileno(stderr)) == 0);
    _close(fd);
#else
    saved = dup(fileno(stderr));
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(saved >= 0 && fd >= 0);
    assert(dup2(fd, fileno(stderr)) >= 0);
    close(fd);
#endif
    return saved;
}

/* Puts standard error back and removes the log; whether the log held `needle`. */
static bool stage_stderr_end(int saved, const char *path, const char *needle) {
    char log[4096];
    size_t got;
    FILE *f;
    fflush(stderr);
#if defined(_WIN32) || defined(_WIN64)
    assert(_dup2(saved, _fileno(stderr)) == 0);
    _close(saved);
#else
    assert(dup2(saved, fileno(stderr)) >= 0);
    close(saved);
#endif
    f = fopen(path, "rb");
    assert(f != NULL);
    got = fread(log, 1, sizeof(log) - 1, f);
    fclose(f);
    log[got] = '\0';
    remove(path);
    return strstr(log, needle) != NULL;
}

/* #3621: setup writes its own files below the staged title's EXTRACTED folder: the staging
 * record, EXTRACTED/staging-record.txt, and the decrypted PRXs the runtime loads as modules,
 * EXTRACTED/decrypted/<name>.prx. Under the "." root a disc member that lands there would
 * replace them or be replaced by them, so the stager refuses a top-level member stored as
 * EXTRACTED (any case, trailing dots or spaces), and a content root named so, before anything
 * is written. Below the top level the name is an ordinary member. */
/* An image whose USRDIR holds `below` nested folders "D" ending in the file "F.BIN". */
static void build_nested_stage_iso_test(const char *path, unsigned below) {
    const size_t sector_size = 2048;
    const uint32_t dir = (uint32_t)sector_size;
    const uint8_t dot[] = { 0 }, dotdot[] = { 1 };
    const uint32_t file_lba = 22u + below;
    const size_t image_size = (file_lba + 1u) * sector_size;
    uint8_t *image = (uint8_t *)calloc(image_size, 1);
    assert(image != NULL);
    uint8_t *pvd = image + 16u * sector_size;
    pvd[0] = 1;
    memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 1;
    write_both_endian_test(pvd + 158, 17);
    write_both_endian_test(pvd + 166, dir);
    pvd[181] = 0x02;
    append_iso_record_test(image + 17u * sector_size, 0, (const uint8_t *)"PSP_GAME", 8, 18, dir, true);
    size_t used = append_iso_record_test(image + 18u * sector_size, 0, (const uint8_t *)"SYSDIR", 6,
                                         19, dir, true);
    append_iso_record_test(image + 18u * sector_size, used, (const uint8_t *)"USRDIR", 6, 21, dir, true);
    append_iso_record_test(image + 19u * sector_size, 0, (const uint8_t *)"EBOOT.BIN;1", 11, 20, 5, false);
    memcpy(image + 20u * sector_size, "EBOOT", 5);
    for (uint32_t level = 0; level <= below; level++) {
        uint8_t *folder = image + (21u + level) * sector_size;
        used = append_iso_record_test(folder, 0, dot, 1, 21u + level, dir, true);
        used = append_iso_record_test(folder, used, dotdot, 1, level ? 20u + level : 18u, dir, true);
        if (level < below)
            append_iso_record_test(folder, used, (const uint8_t *)"D", 1, 22u + level, dir, true);
        else
            append_iso_record_test(folder, used, (const uint8_t *)"F.BIN;1", 7, file_lba, 4, false);
    }
    memcpy(image + file_lba * sector_size, "deep", 4);
    write_test_file(path, image, image_size);
    free(image);
}

typedef struct {
    const char *iso_path;
    const char *host_root;
    NkResult result;
} NestedStageRun;

static void nested_stage_run(NestedStageRun *run) {
    static const char *const roots[] = { "." };
    run->result = nk_iso_extract_game(run->iso_path, run->host_root, roots, 1, NULL, NULL);
}

#if defined(_WIN32) || defined(_WIN64)
static DWORD WINAPI nested_stage_thread(LPVOID data) {
    nested_stage_run((NestedStageRun *)data);
    return 0;
}
#else
static void *nested_stage_thread(void *data) {
    nested_stage_run((NestedStageRun *)data);
    return NULL;
}
#endif

/* The whole-disc copy runs on a worker thread, whose stack is about 1 MB on some hosts. A disc
 * nested to the walk's limit (16 folders, the root included) stages on half of that; each level
 * once needed about 80 KB, more than twice this stack in all. One folder more is refused. */
static void test_iso_stage_deepest_folders_fit_a_small_stack(const char *test_dir) {
    enum { STACK_BYTES = 512 * 1024 };
    const char sep = nk_platform_path_separator();
    char iso_path[700], host_root[700], probe[900];
    printf("[HOSTILE_TEST] Testing staging of the deepest folders on a small stack...\n");
    fflush(stdout);
    for (unsigned below = 15u; below <= 16u; below++) {
        snprintf(iso_path, sizeof(iso_path), "%s%cstage_nested_%u.iso", test_dir, sep, below);
        snprintf(host_root, sizeof(host_root), "%s%cstage_nested_%u", test_dir, sep, below);
        build_nested_stage_iso_test(iso_path, below);
        NestedStageRun run = { iso_path, host_root, NK_ERROR_GENERIC };
#if defined(_WIN32) || defined(_WIN64)
        HANDLE worker = CreateThread(NULL, STACK_BYTES, nested_stage_thread, &run,
                                     STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
        assert(worker != NULL);
        assert(WaitForSingleObject(worker, INFINITE) == WAIT_OBJECT_0);
        CloseHandle(worker);
#else
        pthread_attr_t attributes;
        pthread_t worker;
        assert(pthread_attr_init(&attributes) == 0);
        assert(pthread_attr_setstacksize(&attributes, STACK_BYTES) == 0);
        assert(pthread_create(&worker, &attributes, nested_stage_thread, &run) == 0);
        assert(pthread_join(worker, NULL) == 0);
        assert(pthread_attr_destroy(&attributes) == 0);
#endif
        remove(iso_path);
        if (below == 16u) {
            assert(run.result == NK_ERROR_INVALID_ISO);
            assert(!nk_platform_dir_exists(host_root));
            break;
        }
        assert(run.result == NK_OK);
        char below_root[2u * 15u + 1u];
        for (unsigned level = 0; level < below; level++) {
            below_root[2u * level] = sep;
            below_root[2u * level + 1u] = 'D';
        }
        below_root[2u * below] = '\0';
        snprintf(probe, sizeof(probe), "%s%s%cF.BIN", host_root, below_root, sep);
        assert(host_file_holds(probe, "deep"));
    }
}

static void test_iso_stage_refuses_the_extracted_folder(const char *test_dir) {
    printf("[HOSTILE_TEST] ISO staging keeps EXTRACTED for setup's own files (#3621)...\n");
    fflush(stdout);
    const char sep = nk_platform_path_separator();
    const char *dot_root[] = { "." };
    char iso_path[700], host_root[700], probe[800], log_path[700];
    snprintf(log_path, sizeof(log_path), "%s%cstage_extracted_stderr.log", test_dir, sep);
    static const struct {
        const char *top, *middle, *leaf;
    } refused[] = {
        { "EXTRACTED", NULL, "STAGING-RECORD.TXT;1" },
        { "EXTRACTED", "DECRYPTED", "LIBFONT.PRX;1" },
        { "extracted", "decrypted", "scePsmf_library.prx;1" },
        { "EXTRACTED.", NULL, "staging-record.txt;1" },
        { "Extracted ", "Decrypted", "scePsmfP_library.prx;1" },
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        snprintf(iso_path, sizeof(iso_path), "%s%cstage_extracted_%u.iso", test_dir, sep,
                 (unsigned)i);
        snprintf(host_root, sizeof(host_root), "%s%cstage_extracted_%u", test_dir, sep,
                 (unsigned)i);
        build_stage_top_folder_iso_test(iso_path, refused[i].top, refused[i].middle,
                                        refused[i].leaf);
        const int saved = stage_stderr_begin(log_path);
        NkResult result = nk_iso_extract_game(iso_path, host_root, dot_root, 1, NULL, NULL);
        /* The refusal is visible: it names itself and says nothing was written (#3621). */
        const bool named = stage_stderr_end(
            saved, log_path, "[STAGE_RESERVED_NAME] A disc member would be staged as EXTRACTED, ");
        if (result != NK_ERROR_INVALID_ISO)
            fprintf(stderr, "[HOSTILE_TEST] a member staged under \"%s\" gave %d, expected "
                    "NK_ERROR_INVALID_ISO\n", refused[i].top, (int)result);
        assert(result == NK_ERROR_INVALID_ISO);
        if (!named)
            fprintf(stderr, "[HOSTILE_TEST] a member staged under \"%s\" was refused without "
                    "the [STAGE_RESERVED_NAME] disc-member diagnostic\n", refused[i].top);
        assert(named);
        /* Refused while counting: the staging root, EBOOT.BIN included, was never written. */
        assert(!nk_platform_dir_exists(host_root));
        remove(iso_path);
    }

    /* Controls: a top-level folder that only resembles the name, and EXTRACTED below the top
     * level, stage normally. */
    snprintf(iso_path, sizeof(iso_path), "%s%cstage_extracted_like.iso", test_dir, sep);
    snprintf(host_root, sizeof(host_root), "%s%cstage_extracted_like", test_dir, sep);
    build_stage_top_folder_iso_test(iso_path, "EXTRACTED2", "DECRYPTED", "LIBFONT.PRX;1");
    assert(nk_iso_extract_game(iso_path, host_root, dot_root, 1, NULL, NULL) == NK_OK);
    snprintf(probe, sizeof(probe), "%s%cEXTRACTED2%cDECRYPTED%cLIBFONT.PRX", host_root, sep, sep,
             sep);
    assert(host_file_holds(probe, "disc"));
    remove(iso_path);
    snprintf(iso_path, sizeof(iso_path), "%s%cstage_extracted_nested.iso", test_dir, sep);
    snprintf(host_root, sizeof(host_root), "%s%cstage_extracted_nested", test_dir, sep);
    build_stage_top_folder_iso_test(iso_path, "MOVIES", "EXTRACTED", "STAGING-RECORD.TXT;1");
    assert(nk_iso_extract_game(iso_path, host_root, dot_root, 1, NULL, NULL) == NK_OK);
    snprintf(probe, sizeof(probe), "%s%cMOVIES%cEXTRACTED%cSTAGING-RECORD.TXT", host_root, sep,
             sep, sep);
    assert(host_file_holds(probe, "disc"));
    remove(iso_path);

    /* A configured content root whose first component is stored as EXTRACTED is refused before
     * the disc is read. */
    static const char *const extracted_roots[] = { "EXTRACTED", "Extracted/decrypted" };
    for (size_t i = 0; i < sizeof(extracted_roots) / sizeof(extracted_roots[0]); i++) {
        const char *root[] = { extracted_roots[i] };
        snprintf(iso_path, sizeof(iso_path), "%s%cstage_extracted_root_%u.iso", test_dir, sep,
                 (unsigned)i);
        snprintf(host_root, sizeof(host_root), "%s%cstage_extracted_root_%u", test_dir, sep,
                 (unsigned)i);
        build_stage_top_folder_iso_test(iso_path, "EXTRACTED", "DECRYPTED", "LIBFONT.PRX;1");
        assert(nk_iso_extract_game(iso_path, host_root, root, 1, NULL, NULL) ==
               NK_ERROR_INVALID_ISO);
        assert(!nk_platform_dir_exists(host_root));
        remove(iso_path);
    }
    printf("[HOSTILE_TEST] ISO staging refuses a member or root staged as EXTRACTED.\n");
}

/* A version is a ';' and digits at the very end of an identifier. A ';' inside a name is part of
 * the name, so "A;1.BIN" and "A;2.BIN" are two files, not two versions of "A". */
static void test_iso_stage_keeps_semicolon_names(const char *test_dir) {
    const char sep = nk_platform_path_separator();
    static const StageDataFile files[] = {
        { "A;1.BIN", "first-bytes" },
        { "A;2.BIN", "second-bytes" },
        { "FOO.BIN;1", "plain" },
    };
    static const char *const host_names[] = { "A;1.BIN", "A;2.BIN", "FOO.BIN" };
    const char *roots[] = { "DATA" };
    char iso_path[700], host_root[700], probe[800];
    snprintf(iso_path, sizeof(iso_path), "%s%csemicolon.iso", test_dir, sep);
    build_stage_data_iso_test(iso_path, files, sizeof(files) / sizeof(files[0]));

    /* Lookup resolves each name to its own extent, not to a sibling that shares its stem. */
    NkIsoReader *reader = nk_iso_reader_open(iso_path);
    assert(reader != NULL);
    static const char *const wanted[] = {
        "PSP_GAME/USRDIR/DATA/A;1.BIN", "PSP_GAME/USRDIR/DATA/A;2.BIN",
    };
    for (size_t i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++) {
        uint32_t lba = 0, size = 0;
        bool is_dir = true;
        int found = nk_iso_reader_lookup(reader, wanted[i], &lba, &size, &is_dir);
        assert(found == 0);
        assert(!is_dir);
        assert(size == strlen(files[i].bytes));
        char buf[64] = { 0 };
        int got = nk_iso_reader_read(reader, lba, 0, buf, size);
        assert(got == (int)size);
        assert(memcmp(buf, files[i].bytes, size) == 0);
    }
    /* A different version of an existing name is not on the disc. */
    uint32_t lba = 0, size = 0;
    bool is_dir = false;
    int missing = nk_iso_reader_lookup(reader, "PSP_GAME/USRDIR/DATA/A;3.BIN", &lba, &size,
                                       &is_dir);
    assert(missing != 0);
    nk_iso_reader_close(reader);

    /* Staging writes each name to its own host file, with its own bytes. */
    snprintf(host_root, sizeof(host_root), "%s%cstage_semicolon", test_dir, sep);
    StageProgress progress;
    memset(&progress, 0, sizeof(progress));
    NkResult result = nk_iso_extract_game(iso_path, host_root, roots, 1,
                                          stage_progress_record, &progress);
    assert(result == NK_OK);
    assert(progress.total_files == 4);  /* EBOOT.BIN plus the three members */
    for (size_t i = 0; i < sizeof(host_names) / sizeof(host_names[0]); i++) {
        snprintf(probe, sizeof(probe), "%s%cDATA%c%s", host_root, sep, sep, host_names[i]);
        assert(host_file_holds(probe, files[i].bytes));
    }
    remove(iso_path);
}

static bool stage_cancel_in_data(const char *relative_path, uint64_t bytes_complete,
                                 uint64_t bytes_total, size_t files_complete,
                                 size_t total_files, void *userdata) {
    (void)bytes_complete; (void)bytes_total; (void)files_complete; (void)total_files;
    (void)userdata;
    return strncmp(relative_path, "DATA", 4) != 0;
}

/* Audit 2026-11-17 (F-6c6bedfa): a loose-content member that cannot be written, or a progress
 * callback that stops the copy, is reported as NK_ERROR_IO or NK_ERROR_CANCELLED, as the same
 * failure on EBOOT.BIN is, not as an invalid disc image. */
static void test_iso_stage_write_failures_are_named(const char *test_dir) {
    printf("[HOSTILE_TEST] Testing ISO staging write failure reasons...\n");
    fflush(stdout);
    const char sep = nk_platform_path_separator();
    const char *roots[] = { "DATA" };
    char iso_path[700], host_root[700], blocker[800];

    snprintf(iso_path, sizeof(iso_path), "%s%cstage_write_failure.iso", test_dir, sep);
    build_stage_iso_test(iso_path, "MEMBER.BIN;1", false, NULL, NULL);

    /* A cancel while DATA/MEMBER.BIN is copied. */
    snprintf(host_root, sizeof(host_root), "%s%cstage_cancelled", test_dir, sep);
    assert(nk_iso_extract_game(iso_path, host_root, roots, 1, stage_cancel_in_data, NULL) ==
           NK_ERROR_CANCELLED);
    snprintf(blocker, sizeof(blocker), "%s%cDATA%cMEMBER.BIN", host_root, sep, sep);
    assert(!nk_platform_file_exists(blocker));

    /* The member's host file cannot be created: a directory already holds its name. */
    snprintf(host_root, sizeof(host_root), "%s%cstage_blocked", test_dir, sep);
    snprintf(blocker, sizeof(blocker), "%s%cDATA%cMEMBER.BIN", host_root, sep, sep);
    assert(nk_platform_mkdir_p(blocker));
    assert(nk_iso_extract_game(iso_path, host_root, roots, 1, NULL, NULL) == NK_ERROR_IO);

    /* Control: a fresh staging root stages the same disc. */
    snprintf(host_root, sizeof(host_root), "%s%cstage_write_ok", test_dir, sep);
    assert(nk_iso_extract_game(iso_path, host_root, roots, 1, NULL, NULL) == NK_OK);
    snprintf(blocker, sizeof(blocker), "%s%cDATA%cMEMBER.BIN", host_root, sep, sep);
    assert(nk_platform_get_file_size(blocker) == 7);
    remove(iso_path);
    printf("[HOSTILE_TEST] ISO staging write failure reasons PASSED!\n");
    fflush(stdout);
}

/* Members of one directory whose host names collide. When their bytes differ, staging would
 * replace one file with the other, so the disc is refused and nothing is written. When they are
 * byte-identical, the duplicate is staged once, through the first member. */
static void test_iso_stage_collisions_by_content(const char *test_dir) {
    const char sep = nk_platform_path_separator();
    static const struct {
        const char *first;
        const char *second;
        const char *kept_host_name;
    } pairs[] = {
        { "FOO;1", "FOO..;1", "FOO" },   /* trailing dot (the reader drops one separator '.') */
        { "FOO;1", "FOO ;1", "FOO" },    /* trailing space */
        { "foo;1", "FOO;1", "foo" },     /* letter case */
        { "FOO;1", "FOO;2", "FOO" },     /* two versions of one member */
    };
    const char *roots[] = { "DATA" };
    char host_root[700], probe[800], tag[40];

    /* Differing content at the same size: refused, nothing written. */
    for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
        StageDataFile files[2] = { { pairs[i].first, "aaaaaa" }, { pairs[i].second, "bbbbbb" } };
        snprintf(tag, sizeof(tag), "differ_%u", (unsigned)i);
        stage_data_files(test_dir, tag, files, 2, roots, NK_ERROR_INVALID_ISO, host_root,
                         sizeof(host_root), NULL);
        assert(!nk_platform_dir_exists(host_root));
    }
    /* Differing content at different sizes: refused, nothing written. */
    {
        StageDataFile files[2] = { { "FOO;1", "aaaa" }, { "foo;1", "bbbbbb" } };
        stage_data_files(test_dir, "differ_size", files, 2, roots, NK_ERROR_INVALID_ISO,
                         host_root, sizeof(host_root), NULL);
        assert(!nk_platform_dir_exists(host_root));
    }

    /* Byte-identical content at different extents: staged once, one host file. */
    for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
        StageDataFile files[2] = { { pairs[i].first, "same-bytes" },
                                   { pairs[i].second, "same-bytes" } };
        size_t total_files = 0;
        snprintf(tag, sizeof(tag), "same_%u", (unsigned)i);
        stage_data_files(test_dir, tag, files, 2, roots, NK_OK, host_root, sizeof(host_root),
                         &total_files);
        assert(total_files == 2);  /* EBOOT.BIN plus one copy of the member */
        snprintf(probe, sizeof(probe), "%s%cDATA%c%s", host_root, sep, sep, pairs[i].kept_host_name);
        assert(host_file_holds(probe, "same-bytes"));
    }

    /* Control: names that share a prefix do not normalize alike and stage normally. */
    StageDataFile control[2] = { { "FOO;1", "one" }, { "FOOD;1", "two" } };
    size_t control_total = 0;
    stage_data_files(test_dir, "collide_control", control, 2, roots, NK_OK, host_root,
                     sizeof(host_root), &control_total);
    assert(control_total == 3);
    snprintf(probe, sizeof(probe), "%s%cDATA%cFOO", host_root, sep, sep);
    assert(host_file_holds(probe, "one"));
    snprintf(probe, sizeof(probe), "%s%cDATA%cFOOD", host_root, sep, sep);
    assert(host_file_holds(probe, "two"));

    /* A configured content root whose first component normalizes to the staged EBOOT.BIN would
     * create a directory where the executable is written, so it is refused before any directory
     * is created. */
    static const char *const eboot_roots[] = { "EBOOT.BIN", "eboot.bin ." };
    for (size_t i = 0; i < sizeof(eboot_roots) / sizeof(eboot_roots[0]); i++) {
        const char *root[] = { eboot_roots[i] };
        StageDataFile ok = { "OK.BIN;1", "ok" };
        snprintf(tag, sizeof(tag), "eboot_root_%u", (unsigned)i);
        stage_data_files(test_dir, tag, &ok, 1, root, NK_ERROR_INVALID_ISO, host_root,
                         sizeof(host_root), NULL);
        assert(!nk_platform_dir_exists(host_root));
    }
    printf("[HOSTILE_TEST] ISO staging keeps ';' names and resolves host name collisions by content.\n");
}

/* A build_stage_data_iso_test image whose USRDIR/DATA also holds, after the files, one
 * subdirectory named dir_name with one member "M.BIN;1" holding dir_member_bytes. */
static void build_stage_data_dir_iso_test(const char *path, const StageDataFile *files,
                                          size_t count, const char *dir_name,
                                          const char *dir_member_bytes) {
    const size_t sector_size = 2048;
    const uint32_t dir_lba = (uint32_t)(23u + count), member_lba = dir_lba + 1u;
    const size_t image_size = ((size_t)member_lba + 2u) * sector_size;
    uint8_t *image = (uint8_t *)calloc(image_size, 1);
    assert(image != NULL);
    uint8_t *data = image + 22u * sector_size;
    size_t used = begin_stage_data_iso_test(image, NULL);
    for (size_t i = 0; i < count; i++) {
        uint32_t lba = (uint32_t)(23u + i);
        size_t length = strlen(files[i].bytes);
        used = append_iso_record_test(data, used, (const uint8_t *)files[i].name,
                                      (uint8_t)strlen(files[i].name), lba, (uint32_t)length,
                                      false);
        memcpy(image + (size_t)lba * sector_size, files[i].bytes, length);
    }
    append_iso_record_test(data, used, (const uint8_t *)dir_name, (uint8_t)strlen(dir_name),
                           dir_lba, (uint32_t)sector_size, true);
    const uint8_t dot[] = { 0 }, dotdot[] = { 1 };
    uint8_t *sub = image + (size_t)dir_lba * sector_size;
    size_t sub_used = append_iso_record_test(sub, 0, dot, 1, dir_lba, (uint32_t)sector_size, true);
    sub_used = append_iso_record_test(sub, sub_used, dotdot, 1, 22, (uint32_t)sector_size, true);
    size_t member_length = strlen(dir_member_bytes);
    append_iso_record_test(sub, sub_used, (const uint8_t *)"M.BIN;1", 7, member_lba,
                           (uint32_t)member_length, false);
    memcpy(image + (size_t)member_lba * sector_size, dir_member_bytes, member_length);
    write_test_file(path, image, image_size);
    free(image);
}

/* #3572: hosts fold or normalize bytes outside ASCII by rules of their own (NTFS upper-cases "é"
 * to "É", APFS treats NFC and NFD alike), so a member with such a name is stored under an ASCII
 * name made from the disc's bytes, and no two members become one host file. */
static void test_iso_stage_escapes_non_ascii_names(const char *test_dir) {
    const char sep = nk_platform_path_separator();
    const char *roots[] = { "DATA" };
    char host_root[700], probe[1100], iso_path[700], log_path[700];

    static const struct { const char *name, *bytes, *stored; } cases[] = {
        { "\xC3\x89.DAT;1", "NFC", "%C3%89.DAT" },
        { "\xC3\xA9.DAT;1", "small", "%C3%A9.DAT" },
        { "E\xCC\x81.DAT;1", "NFD", "E%CC%81.DAT" },
        { "\x83" "A.DAT;1", "pair A", "%83%41.DAT" },
        { "\x83" "a.DAT;1", "pair a", "%83%61.DAT" },   /* not the name above in another case */
        { "\x95\\.DAT;1", "pair 5c", "%95%5C.DAT" },
        { "%C3%89.DAT;1", "looks escaped", "%25C3%2589.DAT" },
        { "%c3%a9.DAT;1", "looks escaped too", "%25c3%25a9.DAT" },
        { "100%.DAT;1", "plain percent", "100%.DAT" },
        { "A%41.BIN;1", "plain hex", "A%41.BIN" },
        { "\x83" "B.XB;1", "archive", "%83%42.XB" },
        { "PLAIN.DAT;1", "plain", "PLAIN.DAT" },
    };
    enum { CASES = sizeof(cases) / sizeof(cases[0]) };
    StageDataFile files[CASES];
    for (size_t i = 0; i < CASES; i++) {
        files[i].name = cases[i].name;
        files[i].bytes = cases[i].bytes;
    }
    size_t planned = 0;
    stage_data_files(test_dir, "non_ascii", files, CASES, roots, NK_OK, host_root,
                     sizeof(host_root), &planned);
    assert(planned == CASES + 1u);
    for (size_t i = 0; i < CASES; i++) {
        snprintf(probe, sizeof(probe), "%s%cDATA%c%s", host_root, sep, sep, cases[i].stored);
        assert(host_file_holds(probe, cases[i].bytes));
    }

    /* A folder's name is stored by the same rule. */
    StageDataFile beside = { "PLAIN.DAT;1", "plain" };
    snprintf(iso_path, sizeof(iso_path), "%s%cnon_ascii_dir.iso", test_dir, sep);
    snprintf(host_root, sizeof(host_root), "%s%cstage_non_ascii_dir", test_dir, sep);
    build_stage_data_dir_iso_test(iso_path, &beside, 1, "\x83\x5C", "inner");
    assert(nk_iso_extract_game(iso_path, host_root, roots, 1, NULL, NULL) == NK_OK);
    snprintf(probe, sizeof(probe), "%s%cDATA%c%%83%%5C%cM.BIN", host_root, sep, sep, sep);
    assert(host_file_holds(probe, "inner"));

    /* The two rules on a stored name still see it: ASCII letters around the bytes fold, and an
     * archive's unpack folder is its own. */
    static const StageDataFile refused[][2] = {
        { { "a\xC3\x89.DAT;1", "AAAA" }, { "A\xC3\x89.DAT;1", "BBBB" } },
        { { "\xB1.XB;1", "archive" }, { "\xB1.XB.D;1", "loose" } },
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        char tag[40];
        snprintf(tag, sizeof(tag), "non_ascii_refused_%u", (unsigned)i);
        stage_data_files(test_dir, tag, refused[i], 2, roots, NK_ERROR_INVALID_ISO, host_root,
                         sizeof(host_root), NULL);
        assert(!nk_platform_dir_exists(host_root));
    }

    /* The search for an archive's unpack folder needs the members in the order of their stored
     * names: these five sort before FOO.XB as stored ("%B1.DAT") and after it as the disc
     * spells them, which puts them in the middle of the search. */
    static const StageDataFile sorted[] = {
        { "FOO.XB;1", "archive" }, { "FOO.XB.D;1", "loose" }, { "\xB1.DAT;1", "1" },
        { "\xB2.DAT;1", "2" }, { "\xB3.DAT;1", "3" }, { "\xB4.DAT;1", "4" },
        { "\xB5.DAT;1", "5" },
    };
    snprintf(log_path, sizeof(log_path), "%s%cnon_ascii_sorted.log", test_dir, sep);
    int saved = stage_stderr_begin(log_path);
    stage_data_files(test_dir, "non_ascii_sorted", sorted, sizeof(sorted) / sizeof(sorted[0]),
                     roots, NK_ERROR_INVALID_ISO, host_root, sizeof(host_root), NULL);
    assert(stage_stderr_end(saved, log_path, "[STAGE_XB_FOLDER_COLLISION] DATA/FOO.XB and "
                            "DATA/FOO.XB.D"));
    assert(!nk_platform_dir_exists(host_root));

    /* 85 such bytes fill a host's 255 characters. One more, or an archive whose ".d" folder no
     * longer fits, is refused by name with nothing written; a name is never cut. */
    char most[96], over[96], archive[96];
    memset(most, 0xB1, 85);
    memcpy(most + 85, ";1", 3);
    memset(over, 0xB1, 86);
    memcpy(over + 86, ";1", 3);
    memset(archive, 0xB1, 84);   /* 252 stored characters and ".XB" are 255 */
    memcpy(archive + 84, ".XB;1", 6);
    StageDataFile longest = { most, "longest" };
    /* The name fits every host, but Windows without long paths takes 259 characters for the
     * whole path: there the member is refused for its path, with nothing written. */
    char stored[85 * 3 + 1];
    for (size_t i = 0; i < 85; i++) memcpy(stored + i * 3u, "%B1", 3);
    stored[85 * 3] = '\0';
    snprintf(probe, sizeof(probe), "%s%cstage_non_ascii_longest%cDATA%c%s", test_dir, sep, sep,
             sep, stored);
    const bool path_fits = !nk_platform_path_exceeds_limit(probe, false);
    stage_data_files(test_dir, "non_ascii_longest", &longest, 1, roots,
                     path_fits ? NK_OK : NK_ERROR_PATH_TOO_LONG, host_root, sizeof(host_root),
                     NULL);
    if (path_fits) assert(host_file_holds(probe, "longest"));
    else assert(!nk_platform_dir_exists(host_root));
    const char *const too_long[] = { over, archive };
    for (size_t i = 0; i < 2; i++) {
        StageDataFile pair[2] = { { "PLAIN.DAT;1", "plain" }, { too_long[i], "long" } };
        snprintf(log_path, sizeof(log_path), "%s%cnon_ascii_long.log", test_dir, sep);
        saved = stage_stderr_begin(log_path);
        stage_data_files(test_dir, "non_ascii_too_long", pair, 2, roots, NK_ERROR_INVALID_ISO,
                         host_root, sizeof(host_root), NULL);
        assert(stage_stderr_end(saved, log_path, "[STAGE_NAME_TOO_LONG] DATA/\\xB1\\xB1"));
        assert(!nk_platform_dir_exists(host_root));
    }

    /* A path that is too long only because its name is escaped is measured before the first
     * write, not met halfway. */
    char deep_root[4000];
    build_stage_data_iso_test(iso_path, &longest, 1);
    snprintf(host_root, sizeof(host_root), "%s%cstage_deep", test_dir, sep);
    size_t used = (size_t)snprintf(deep_root, sizeof(deep_root), "%s", host_root);
    while (used < 3850u) {
        used += (size_t)snprintf(deep_root + used, sizeof(deep_root) - used, "%cdddddddddddddddd",
                                 sep);
    }
    assert(nk_iso_extract_game(iso_path, deep_root, roots, 1, NULL, NULL) ==
           NK_ERROR_PATH_TOO_LONG);
    assert(!nk_platform_dir_exists(host_root));
    remove(iso_path);
    printf("[HOSTILE_TEST] ISO staging stores names outside ASCII under their escaped names.\n");
}

/* #3422: the player unpacks a staged XB archive "FOO.XB" into the folder "FOO.XB.d" beside it.
 * A disc member of that host name, a directory or a file, would share the folder with the
 * archive's members, and one would replace the other. The disc is refused by name before
 * anything is written. */
static void test_iso_stage_refuses_xb_folder_names(const char *test_dir) {
    const char sep = nk_platform_path_separator();
    const char *roots[] = { "DATA" };
    char iso_path[700], host_root[700], probe[800], tag[40];

    /* A file member that takes the folder's host name, in any letter case, after the
     * trailing dots the host drops, for any ".xb<N>" archive. The reader drops one ECMA-119
     * separator dot, so "FOO.XB12.D..;1" reaches the check as "FOO.XB12.D.". */
    static const StageDataFile refused[][2] = {
        { { "FOO.XB;1", "archive" }, { "FOO.XB.d;1", "loose" } },
        { { "foo.xb;1", "archive" }, { "FOO.XB.D;1", "loose" } },
        { { "FOO.XB12;1", "archive" }, { "FOO.XB12.D..;1", "loose" } },
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        snprintf(tag, sizeof(tag), "xb_file_%u", (unsigned)i);
        stage_data_files(test_dir, tag, refused[i], 2, roots, NK_ERROR_INVALID_ISO, host_root,
                         sizeof(host_root), NULL);
        assert(!nk_platform_dir_exists(host_root));
    }

    /* A directory member of that host name. */
    StageDataFile archive = { "FOO.XB;1", "archive" };
    snprintf(iso_path, sizeof(iso_path), "%s%cxb_dir.iso", test_dir, sep);
    snprintf(host_root, sizeof(host_root), "%s%cstage_xb_dir", test_dir, sep);
    build_stage_data_dir_iso_test(iso_path, &archive, 1, "FOO.XB.D", "loose");
    assert(nk_iso_extract_game(iso_path, host_root, roots, 1, NULL, NULL) ==
           NK_ERROR_INVALID_ISO);
    assert(!nk_platform_dir_exists(host_root));
    remove(iso_path);

    /* Controls: a name that only shares the prefix, or a ".d" beside a name that is not an
     * archive, stages normally. */
    static const StageDataFile staged[][2] = {
        { { "FOO.XB;1", "archive" }, { "FOO.XBD;1", "loose" } },
        { { "FOO.BIN;1", "plain" }, { "FOO.BIN.D;1", "loose" } },
        { { "FOO.XBA;1", "plain" }, { "FOO.XBA.D;1", "loose" } },
    };
    for (size_t i = 0; i < sizeof(staged) / sizeof(staged[0]); i++) {
        snprintf(tag, sizeof(tag), "xb_control_%u", (unsigned)i);
        stage_data_files(test_dir, tag, staged[i], 2, roots, NK_OK, host_root,
                         sizeof(host_root), NULL);
        snprintf(probe, sizeof(probe), "%s%cDATA%c%.*s", host_root, sep, sep,
                 (int)strcspn(staged[i][1].name, ";"), staged[i][1].name);
        assert(host_file_holds(probe, "loose"));
    }
    StageDataFile plain = { "FOO.BIN;1", "plain" };
    snprintf(iso_path, sizeof(iso_path), "%s%cxb_dir_control.iso", test_dir, sep);
    snprintf(host_root, sizeof(host_root), "%s%cstage_xb_dir_control", test_dir, sep);
    build_stage_data_dir_iso_test(iso_path, &plain, 1, "FOO.BIN.D", "loose");
    assert(nk_iso_extract_game(iso_path, host_root, roots, 1, NULL, NULL) == NK_OK);
    snprintf(probe, sizeof(probe), "%s%cDATA%cFOO.BIN.D%cM.BIN", host_root, sep, sep, sep);
    assert(host_file_holds(probe, "loose"));
    remove(iso_path);

    /* Control: a directory named like an archive is never unpacked, so a "FOO.XB.d" member
     * beside it stages normally. */
    StageDataFile folder_file = { "FOO.XB.d;1", "loose" };
    snprintf(iso_path, sizeof(iso_path), "%s%cxb_dir_named_archive.iso", test_dir, sep);
    snprintf(host_root, sizeof(host_root), "%s%cstage_xb_dir_named_archive", test_dir, sep);
    build_stage_data_dir_iso_test(iso_path, &folder_file, 1, "FOO.XB", "inner");
    assert(nk_iso_extract_game(iso_path, host_root, roots, 1, NULL, NULL) == NK_OK);
    snprintf(probe, sizeof(probe), "%s%cDATA%cFOO.XB.d", host_root, sep, sep);
    assert(host_file_holds(probe, "loose"));
    snprintf(probe, sizeof(probe), "%s%cDATA%cFOO.XB%cM.BIN", host_root, sep, sep, sep);
    assert(host_file_holds(probe, "inner"));
    remove(iso_path);
    printf("[HOSTILE_TEST] ISO staging refuses a member named like an XB archive's folder.\n");
}

/* #3421: a host may give one file several names (a Windows 8.3 short name such as
 * "LONGNA~1.BIN" for "LONGNAME1.BIN"), so a later member can open an earlier member's file
 * under a name the per-directory comparison never sees. A member is created only where no
 * file is yet: here a file already sits at the member's host name, as an alias would, and it
 * is neither truncated nor replaced. The staging is refused by name. */
static void test_iso_stage_never_replaces_an_existing_file(const char *test_dir) {
    const char sep = nk_platform_path_separator();
    const char *roots[] = { "DATA" };
    char iso_path[700], host_root[700], probe[800];

    /* The platform seam: "wbx" creates a new file and refuses an existing one untouched. */
    snprintf(probe, sizeof(probe), "%s%cexclusive_create.bin", test_dir, sep);
    remove(probe);
    FILE *created = nk_platform_fopen_private(probe, "wbx");
    assert(created != NULL);
    assert(fwrite("keep", 1, 4, created) == 4);
    assert(fclose(created) == 0);
    errno = 0;
    FILE *again = nk_platform_fopen_private(probe, "wbx");
    assert(again == NULL);
    assert(errno == EEXIST);
    assert(host_file_holds(probe, "keep"));
    remove(probe);

    /* The stager: a file at DATA/MEMBER.BIN before staging keeps its bytes. */
    snprintf(iso_path, sizeof(iso_path), "%s%cstage_existing.iso", test_dir, sep);
    build_stage_iso_test(iso_path, "MEMBER.BIN;1", false, NULL, NULL);
    snprintf(host_root, sizeof(host_root), "%s%cstage_existing", test_dir, sep);
    snprintf(probe, sizeof(probe), "%s%cDATA", host_root, sep);
    assert(nk_platform_mkdir_p(probe));
    snprintf(probe, sizeof(probe), "%s%cDATA%cMEMBER.BIN", host_root, sep, sep);
    FILE *earlier = fopen(probe, "wb");
    assert(earlier != NULL);
    assert(fwrite("earlier", 1, 7, earlier) == 7);
    assert(fclose(earlier) == 0);
    assert(nk_iso_extract_game(iso_path, host_root, roots, 1, NULL, NULL) ==
           NK_ERROR_INVALID_ISO);
    assert(host_file_holds(probe, "earlier"));
    remove(iso_path);
    printf("[HOSTILE_TEST] ISO staging never replaces a file already at a member's host name.\n");
}

#if defined(_WIN32) || defined(_WIN64)
/* #3421 on a real Windows alias: "LONGNA~1.BIN" is the 8.3 short name NTFS gives an earlier
 * "LONGNAME1.BIN". Hosted Windows CI runs this; a volume without 8.3 names skips it, saying so. */
static void test_iso_stage_refuses_8dot3_alias(const char *test_dir) {
    const char sep = nk_platform_path_separator();
    const char *roots[] = { "DATA" };
    char host_root[700], probe[800];

    /* Does this volume give "LONGNAME1.BIN" the short name "LONGNA~1.BIN"? */
    snprintf(probe, sizeof(probe), "%s%c8dot3_probe", test_dir, sep);
    assert(nk_platform_mkdir_p(probe));
    snprintf(probe, sizeof(probe), "%s%c8dot3_probe%cLONGNAME1.BIN", test_dir, sep, sep);
    FILE *f = fopen(probe, "wb");
    assert(f != NULL);
    fclose(f);
    WCHAR wlong[1024], wshort[1024];
    assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, probe, -1, wlong,
                               (int)(sizeof(wlong) / sizeof(wlong[0]))) > 0);
    DWORD got = GetShortPathNameW(wlong, wshort, (DWORD)(sizeof(wshort) / sizeof(wshort[0])));
    const WCHAR *last = got ? wcsrchr(wshort, L'\\') : NULL;
    bool has_alias = last && _wcsicmp(last + 1, L"LONGNA~1.BIN") == 0;
    remove(probe);
    if (!has_alias) {
        printf("[HOSTILE_TEST] SKIP: this volume gives LONGNAME1.BIN no 8.3 name LONGNA~1.BIN, "
               "so the 8.3 alias case cannot be staged here.\n");
        return;
    }

    StageDataFile files[2] = { { "LONGNAME1.BIN;1", "AAAA" }, { "LONGNA~1.BIN;1", "BBBB" } };
    stage_data_files(test_dir, "8dot3_alias", files, 2, roots, NK_ERROR_INVALID_ISO, host_root,
                     sizeof(host_root), NULL);
    snprintf(probe, sizeof(probe), "%s%cDATA%cLONGNAME1.BIN", host_root, sep, sep);
    assert(!nk_platform_file_exists(probe) || host_file_holds(probe, "AAAA"));
    printf("[HOSTILE_TEST] ISO staging refuses a member that is an earlier member's 8.3 name.\n");
}
#endif

typedef struct {
    char first_path[64];        /* the path of the first progress call */
    size_t calls;
    size_t calls_before_eboot;  /* calls before the EBOOT.BIN copy: those of the first pass */
    bool eboot_seen;
    size_t total_files;
    bool cancel_first;          /* stop the staging at the first call */
} StageFirstCall;

static bool stage_first_call_record(const char *relative_path, uint64_t bytes_complete,
                                    uint64_t bytes_total, size_t files_complete,
                                    size_t total_files, void *userdata) {
    (void)bytes_complete; (void)bytes_total; (void)files_complete;
    StageFirstCall *seen = (StageFirstCall *)userdata;
    if (seen->calls++ == 0) {
        snprintf(seen->first_path, sizeof(seen->first_path), "%s", relative_path);
    }
    if (strcmp(relative_path, "EBOOT.BIN") == 0) seen->eboot_seen = true;
    if (!seen->eboot_seen) seen->calls_before_eboot++;
    seen->total_files = total_files;
    return !seen->cancel_first;
}

/* Audit 2026-11-30 (#3418): every member that shared a host name with an earlier one was read
 * and compared with it in full, on each of the two passes, with no call of the progress callback.
 * Thousands of names for one large extent, or for extents that overlap, made first-time setup
 * read terabytes, and Cancel had no effect. Names of one extent now match without a read, the
 * bytes compared are bounded by the image's size, and a cancel reaches the compare. */
static void test_iso_stage_bounds_duplicate_compares(const char *test_dir) {
    const char sep = nk_platform_path_separator();
    const char *roots[] = { "DATA", "D2", "D3", "D4", "D5" };
    const char *usrdir_root[] = { "." };
    char iso_path[700], host_root[700], probe[800];
    StageFirstCall seen;
    snprintf(iso_path, sizeof(iso_path), "%s%cstage_duplicates.iso", test_dir, sep);

    /* Forty names for one 64 KiB extent total far more than the 128 KiB image, and stage once:
     * nothing is compared, so the first progress call is the EBOOT.BIN copy. */
    StageDuplicates one_extent = { .image_sectors = 64, .count = 40, .size = 65536 };
    build_stage_duplicates_iso_test(iso_path, &one_extent);
    snprintf(host_root, sizeof(host_root), "%s%cstage_dup_one_extent", test_dir, sep);
    memset(&seen, 0, sizeof(seen));
    assert(nk_iso_extract_game(iso_path, host_root, roots, 1, stage_first_call_record, &seen) ==
           NK_OK);
    assert(strcmp(seen.first_path, "EBOOT.BIN") == 0);
    assert(seen.total_files == 2);  /* EBOOT.BIN plus one copy of the member */
    snprintf(probe, sizeof(probe), "%s%cDATA%cA", host_root, sep, sep);
    assert(nk_platform_get_file_size(probe) == 65536);

    /* Two names for one LBA with different sizes are different contents: refused. */
    StageDuplicates one_lba = { .image_sectors = 64, .count = 2, .size = 65536,
                                .last_size = 32768 };
    build_stage_duplicates_iso_test(iso_path, &one_lba);
    snprintf(host_root, sizeof(host_root), "%s%cstage_dup_one_lba", test_dir, sep);
    assert(nk_iso_extract_game(iso_path, host_root, roots, 1, NULL, NULL) == NK_ERROR_INVALID_ISO);
    assert(!nk_platform_dir_exists(host_root));

    /* Extents one sector apart overlap. Five 32 KiB members compare four duplicates, 131072
     * bytes, which is the size of the image: the edge of the bound, staged once. */
    StageDuplicates overlapping = { .image_sectors = 64, .count = 5, .lba_step = 1,
                                    .size = 32768 };
    build_stage_duplicates_iso_test(iso_path, &overlapping);
    snprintf(host_root, sizeof(host_root), "%s%cstage_dup_at_limit", test_dir, sep);
    memset(&seen, 0, sizeof(seen));
    assert(nk_iso_extract_game(iso_path, host_root, roots, 1, stage_first_call_record, &seen) ==
           NK_OK);
    assert(seen.total_files == 2);
    snprintf(probe, sizeof(probe), "%s%cDATA%cA", host_root, sep, sep);
    assert(nk_platform_get_file_size(probe) == 32768);

    /* A sixth member takes the compared bytes past the image's size: refused, nothing written. */
    overlapping.count = 6;
    build_stage_duplicates_iso_test(iso_path, &overlapping);
    snprintf(host_root, sizeof(host_root), "%s%cstage_dup_past_limit", test_dir, sep);
    assert(nk_iso_extract_game(iso_path, host_root, roots, 1, NULL, NULL) == NK_ERROR_INVALID_ISO);
    assert(!nk_platform_dir_exists(host_root));

    /* The bound is one pass's, not one directory's. Two 32 KiB members at separate extents sit
     * in a directory that five USRDIR records name. Staged through four of them, the compared
     * bytes reach the image's size; through the fifth as well, they pass it. */
    StageDuplicates shared = { .image_sectors = 64, .count = 2, .lba_step = 16, .size = 32768,
                               .aliases = 4 };
    build_stage_duplicates_iso_test(iso_path, &shared);
    snprintf(host_root, sizeof(host_root), "%s%cstage_dup_four_roots", test_dir, sep);
    memset(&seen, 0, sizeof(seen));
    assert(nk_iso_extract_game(iso_path, host_root, roots, 4, stage_first_call_record, &seen) ==
           NK_OK);
    assert(seen.total_files == 5);  /* EBOOT.BIN plus one copy of the member under each root */
    snprintf(host_root, sizeof(host_root), "%s%cstage_dup_five_roots", test_dir, sep);
    assert(nk_iso_extract_game(iso_path, host_root, roots, 5, NULL, NULL) == NK_ERROR_INVALID_ISO);
    assert(!nk_platform_dir_exists(host_root));

    /* The compare calls the progress callback before the read and every 64 KiB: four times for
     * a 200 KiB pair on the first pass, before EBOOT.BIN is copied. */
    StageDuplicates long_pair = { .image_sectors = 224, .count = 2, .lba_step = 100,
                                  .size = 204800 };
    build_stage_duplicates_iso_test(iso_path, &long_pair);
    snprintf(host_root, sizeof(host_root), "%s%cstage_dup_polled", test_dir, sep);
    memset(&seen, 0, sizeof(seen));
    assert(nk_iso_extract_game(iso_path, host_root, roots, 1, stage_first_call_record, &seen) ==
           NK_OK);
    assert(seen.calls_before_eboot == 4);

    /* A cancel reaches the compare. Two members at separate extents are compared before
     * anything is written, under the path of the member that is kept. Staging all of USRDIR
     * makes DATA a nested directory, so the cancel is reported from below the root too. */
    StageDuplicates separate = { .image_sectors = 64, .count = 2, .lba_step = 16,
                                 .size = 32768 };
    build_stage_duplicates_iso_test(iso_path, &separate);
    snprintf(host_root, sizeof(host_root), "%s%cstage_dup_cancelled", test_dir, sep);
    memset(&seen, 0, sizeof(seen));
    seen.cancel_first = true;
    assert(nk_iso_extract_game(iso_path, host_root, usrdir_root, 1, stage_first_call_record,
                               &seen) == NK_ERROR_CANCELLED);
    assert(seen.calls == 1);
    assert(strcmp(seen.first_path, "DATA/A") == 0);
    assert(!nk_platform_dir_exists(host_root));

    /* Members at the top of the staged root are reported under their bare name. */
    separate.in_usrdir = true;
    build_stage_duplicates_iso_test(iso_path, &separate);
    snprintf(host_root, sizeof(host_root), "%s%cstage_dup_cancelled_top", test_dir, sep);
    memset(&seen, 0, sizeof(seen));
    seen.cancel_first = true;
    assert(nk_iso_extract_game(iso_path, host_root, usrdir_root, 1, stage_first_call_record,
                               &seen) == NK_ERROR_CANCELLED);
    assert(strcmp(seen.first_path, "A") == 0);
    assert(!nk_platform_dir_exists(host_root));
    remove(iso_path);
    printf("[HOSTILE_TEST] ISO staging bounds the compare of duplicate-named members.\n");
}

static void test_nk_json_utf8_encode(void) {
    printf("[HOSTILE_TEST] Testing nk_json_utf8_encode edge cases and boundaries...\n");
    fflush(stdout);

    char out[4];
    size_t len;

    /* 1. 1-byte ASCII range (0x00 .. 0x7F) with buffer sentinel verification */
    /* U+0000 NUL */
    memset(out, 0xCC, sizeof(out));
    len = nk_json_utf8_encode(0x00, out);
    assert(len == 1);
    assert(out[0] == 0x00);
    assert((uint8_t)out[1] == 0xCC && (uint8_t)out[2] == 0xCC && (uint8_t)out[3] == 0xCC);
    assert(nk_json_validate_utf8((const uint8_t *)out, len));

    /* U+0041 'A' */
    memset(out, 0xCC, sizeof(out));
    len = nk_json_utf8_encode(0x41, out);
    assert(len == 1);
    assert(out[0] == 'A');
    assert((uint8_t)out[1] == 0xCC && (uint8_t)out[2] == 0xCC && (uint8_t)out[3] == 0xCC);
    assert(nk_json_validate_utf8((const uint8_t *)out, len));

    /* U+007F DEL (max 1-byte) */
    memset(out, 0xCC, sizeof(out));
    len = nk_json_utf8_encode(0x7F, out);
    assert(len == 1);
    assert(out[0] == 0x7F);
    assert((uint8_t)out[1] == 0xCC && (uint8_t)out[2] == 0xCC && (uint8_t)out[3] == 0xCC);
    assert(nk_json_validate_utf8((const uint8_t *)out, len));

    /* 2. 2-byte range (0x80 .. 0x7FF) with buffer sentinel verification */
    /* U+0080 (min 2-byte) */
    memset(out, 0xCC, sizeof(out));
    len = nk_json_utf8_encode(0x80, out);
    assert(len == 2);
    assert((uint8_t)out[0] == 0xC2 && (uint8_t)out[1] == 0x80);
    assert((uint8_t)out[2] == 0xCC && (uint8_t)out[3] == 0xCC);
    assert(nk_json_validate_utf8((const uint8_t *)out, len));

    /* U+00A9 '©' */
    memset(out, 0xCC, sizeof(out));
    len = nk_json_utf8_encode(0x00A9, out);
    assert(len == 2);
    assert((uint8_t)out[0] == 0xC2 && (uint8_t)out[1] == 0xA9);
    assert((uint8_t)out[2] == 0xCC && (uint8_t)out[3] == 0xCC);
    assert(nk_json_validate_utf8((const uint8_t *)out, len));

    /* U+03B1 'α' */
    memset(out, 0xCC, sizeof(out));
    len = nk_json_utf8_encode(0x03B1, out);
    assert(len == 2);
    assert((uint8_t)out[0] == 0xCE && (uint8_t)out[1] == 0xB1);
    assert((uint8_t)out[2] == 0xCC && (uint8_t)out[3] == 0xCC);
    assert(nk_json_validate_utf8((const uint8_t *)out, len));

    /* U+07FF (max 2-byte) */
    memset(out, 0xCC, sizeof(out));
    len = nk_json_utf8_encode(0x07FF, out);
    assert(len == 2);
    assert((uint8_t)out[0] == 0xDF && (uint8_t)out[1] == 0xBF);
    assert((uint8_t)out[2] == 0xCC && (uint8_t)out[3] == 0xCC);
    assert(nk_json_validate_utf8((const uint8_t *)out, len));

    /* 3. 3-byte range (0x800 .. 0xFFFF) with buffer sentinel verification */
    /* U+0800 (min 3-byte) */
    memset(out, 0xCC, sizeof(out));
    len = nk_json_utf8_encode(0x0800, out);
    assert(len == 3);
    assert((uint8_t)out[0] == 0xE0 && (uint8_t)out[1] == 0xA0 && (uint8_t)out[2] == 0x80);
    assert((uint8_t)out[3] == 0xCC);
    assert(nk_json_validate_utf8((const uint8_t *)out, len));

    /* U+20AC '€' */
    memset(out, 0xCC, sizeof(out));
    len = nk_json_utf8_encode(0x20AC, out);
    assert(len == 3);
    assert((uint8_t)out[0] == 0xE2 && (uint8_t)out[1] == 0x82 && (uint8_t)out[2] == 0xAC);
    assert((uint8_t)out[3] == 0xCC);
    assert(nk_json_validate_utf8((const uint8_t *)out, len));

    /* U+65E5 '日' */
    memset(out, 0xCC, sizeof(out));
    len = nk_json_utf8_encode(0x65E5, out);
    assert(len == 3);
    assert((uint8_t)out[0] == 0xE6 && (uint8_t)out[1] == 0x97 && (uint8_t)out[2] == 0xA5);
    assert((uint8_t)out[3] == 0xCC);
    assert(nk_json_validate_utf8((const uint8_t *)out, len));

    /* U+D7FF (last scalar before surrogate area) */
    memset(out, 0xCC, sizeof(out));
    len = nk_json_utf8_encode(0xD7FF, out);
    assert(len == 3);
    assert((uint8_t)out[0] == 0xED && (uint8_t)out[1] == 0x9F && (uint8_t)out[2] == 0xBF);
    assert((uint8_t)out[3] == 0xCC);
    assert(nk_json_validate_utf8((const uint8_t *)out, len));

    /* U+E000 (min scalar after surrogate gap) */
    memset(out, 0xCC, sizeof(out));
    len = nk_json_utf8_encode(0xE000, out);
    assert(len == 3);
    assert((uint8_t)out[0] == 0xEE && (uint8_t)out[1] == 0x80 && (uint8_t)out[2] == 0x80);
    assert((uint8_t)out[3] == 0xCC);
    assert(nk_json_validate_utf8((const uint8_t *)out, len));

    /* U+FFFF (max 3-byte / BMP) */
    memset(out, 0xCC, sizeof(out));
    len = nk_json_utf8_encode(0xFFFF, out);
    assert(len == 3);
    assert((uint8_t)out[0] == 0xEF && (uint8_t)out[1] == 0xBF && (uint8_t)out[2] == 0xBF);
    assert((uint8_t)out[3] == 0xCC);
    assert(nk_json_validate_utf8((const uint8_t *)out, len));

    /* 4. 4-byte range (0x10000 .. 0x10FFFF) */
    /* U+10000 (min 4-byte) */
    memset(out, 0xCC, sizeof(out));
    len = nk_json_utf8_encode(0x10000, out);
    assert(len == 4);
    assert((uint8_t)out[0] == 0xF0 && (uint8_t)out[1] == 0x90 &&
           (uint8_t)out[2] == 0x80 && (uint8_t)out[3] == 0x80);
    assert(nk_json_validate_utf8((const uint8_t *)out, len));

    /* U+1F600 '😀' */
    memset(out, 0xCC, sizeof(out));
    len = nk_json_utf8_encode(0x1F600, out);
    assert(len == 4);
    assert((uint8_t)out[0] == 0xF0 && (uint8_t)out[1] == 0x9F &&
           (uint8_t)out[2] == 0x98 && (uint8_t)out[3] == 0x80);
    assert(nk_json_validate_utf8((const uint8_t *)out, len));

    /* U+10FFFF (max Unicode scalar value) */
    memset(out, 0xCC, sizeof(out));
    len = nk_json_utf8_encode(0x10FFFF, out);
    assert(len == 4);
    assert((uint8_t)out[0] == 0xF4 && (uint8_t)out[1] == 0x8F &&
           (uint8_t)out[2] == 0xBF && (uint8_t)out[3] == 0xBF);
    assert(nk_json_validate_utf8((const uint8_t *)out, len));

    printf("[HOSTILE_TEST] nk_json_utf8_encode tests PASSED!\n");
    fflush(stdout);
}

static void test_nk_json_scalar_extraction_and_queries(void) {
    printf("[HOSTILE_TEST] Testing nk_json get_* scalar extraction and query helpers...\n");
    fflush(stdout);

    /* 1. NULL node safety for all query and extraction functions */
    {
        bool b_out = true;
        double d_out = 1.0;
        int64_t i64_out = 1;
        uint32_t u32_out = 1;

        assert(nk_json_get_type(NULL) == NK_JSON_NULL);
        assert(nk_json_is_null(NULL) == false);
        assert(nk_json_is_bool(NULL) == false);
        assert(nk_json_is_number(NULL) == false);
        assert(nk_json_is_string(NULL) == false);
        assert(nk_json_is_array(NULL) == false);
        assert(nk_json_is_object(NULL) == false);

        assert(nk_json_get_string(NULL) == NULL);
        assert(nk_json_get_bool(NULL, &b_out) == false);
        assert(b_out == true); /* output unchanged */
        assert(nk_json_get_number(NULL, &d_out) == false);
        assert(d_out == 1.0);
        assert(nk_json_get_int64(NULL, &i64_out) == false);
        assert(i64_out == 1);
        assert(nk_json_get_uint32(NULL, &u32_out) == false);
        assert(u32_out == 1);

        assert(nk_json_array_count(NULL) == 0);
        assert(nk_json_array_get(NULL, 0) == NULL);
        assert(nk_json_obj_get(NULL, "key") == NULL);
        assert(nk_json_object_get(NULL, "key") == NULL);
    }

    /* 2. Parse a comprehensive JSON tree containing all types and numeric ranges */
    {
        const char json[] =
            "{\n"
            "  \"null_key\": null,\n"
            "  \"bool_true\": true,\n"
            "  \"bool_false\": false,\n"
            "  \"pos_int\": 42,\n"
            "  \"zero_int\": 0,\n"
            "  \"neg_int\": -100,\n"
            "  \"u32_max\": 4294967295,\n"
            "  \"u32_overflow\": 4294967296,\n"
            "  \"i64_val\": 9223372036854775807,\n"
            "  \"float_val\": 3.14159,\n"
            "  \"str_val\": \"nakagawa\",\n"
            "  \"arr_val\": [ 123, \"element\", false ],\n"
            "  \"obj_val\": { \"inner_bool\": true }\n"
            "}";

        char err[256] = "";
        NkJsonNode *root = nk_json_parse(json, strlen(json), err, sizeof(err));
        assert(root != NULL);
        assert(nk_json_is_object(root));

        /* --- NULL Node --- */
        const NkJsonNode *null_node = nk_json_obj_get(root, "null_key");
        assert(null_node != NULL);
        assert(nk_json_get_type(null_node) == NK_JSON_NULL);
        assert(nk_json_is_null(null_node) == true);
        assert(nk_json_is_bool(null_node) == false);
        assert(nk_json_is_number(null_node) == false);
        assert(nk_json_is_string(null_node) == false);
        assert(nk_json_is_array(null_node) == false);
        assert(nk_json_is_object(null_node) == false);
        assert(nk_json_get_string(null_node) == NULL);

        /* --- Boolean Nodes --- */
        const NkJsonNode *bt_node = nk_json_obj_get(root, "bool_true");
        assert(bt_node != NULL);
        assert(nk_json_get_type(bt_node) == NK_JSON_BOOL);
        assert(nk_json_is_bool(bt_node) == true);
        assert(nk_json_is_null(bt_node) == false);

        bool b_val = false;
        assert(nk_json_get_bool(bt_node, &b_val) == true);
        assert(b_val == true);
        /* Test NULL out_val pointer */
        assert(nk_json_get_bool(bt_node, NULL) == true);

        const NkJsonNode *bf_node = nk_json_obj_get(root, "bool_false");
        assert(bf_node != NULL);
        assert(nk_json_is_bool(bf_node) == true);
        assert(nk_json_get_bool(bf_node, &b_val) == true);
        assert(b_val == false);

        /* Boolean node mismatch extractions */
        double d_dummy = 0;
        int64_t i64_dummy = 0;
        uint32_t u32_dummy = 0;
        assert(nk_json_get_string(bt_node) == NULL);
        assert(nk_json_get_number(bt_node, &d_dummy) == false);
        assert(nk_json_get_int64(bt_node, &i64_dummy) == false);
        assert(nk_json_get_uint32(bt_node, &u32_dummy) == false);

        /* --- Positive Integer (42) --- */
        const NkJsonNode *pos_node = nk_json_obj_get(root, "pos_int");
        assert(pos_node != NULL);
        assert(nk_json_get_type(pos_node) == NK_JSON_NUMBER);
        assert(nk_json_is_number(pos_node) == true);

        double d_val = 0;
        assert(nk_json_get_number(pos_node, &d_val) == true);
        assert(d_val == 42.0);
        assert(nk_json_get_number(pos_node, NULL) == true);

        int64_t i64_val = 0;
        assert(nk_json_get_int64(pos_node, &i64_val) == true);
        assert(i64_val == 42);
        assert(nk_json_get_int64(pos_node, NULL) == true);

        uint32_t u32_val = 0;
        assert(nk_json_get_uint32(pos_node, &u32_val) == true);
        assert(u32_val == 42);
        assert(nk_json_get_uint32(pos_node, NULL) == true);

        /* Number node mismatch extractions */
        assert(nk_json_get_bool(pos_node, &b_val) == false);
        assert(nk_json_get_string(pos_node) == NULL);

        /* --- Zero Integer (0) --- */
        const NkJsonNode *zero_node = nk_json_obj_get(root, "zero_int");
        assert(zero_node != NULL);
        assert(nk_json_get_number(zero_node, &d_val) == true && d_val == 0.0);
        assert(nk_json_get_int64(zero_node, &i64_val) == true && i64_val == 0);
        assert(nk_json_get_uint32(zero_node, &u32_val) == true && u32_val == 0);

        /* --- Negative Integer (-100) --- */
        const NkJsonNode *neg_node = nk_json_obj_get(root, "neg_int");
        assert(neg_node != NULL);
        assert(nk_json_get_number(neg_node, &d_val) == true && d_val == -100.0);
        assert(nk_json_get_int64(neg_node, &i64_val) == true && i64_val == -100);
        /* Negative int must fail uint32 extraction */
        u32_val = 999;
        assert(nk_json_get_uint32(neg_node, &u32_val) == false);
        assert(u32_val == 999); /* unchanged */

        /* --- UINT32_MAX (4294967295) --- */
        const NkJsonNode *u32_max_node = nk_json_obj_get(root, "u32_max");
        assert(u32_max_node != NULL);
        assert(nk_json_get_uint32(u32_max_node, &u32_val) == true);
        assert(u32_val == 4294967295U);

        /* --- UINT32 Overflow (4294967296) --- */
        const NkJsonNode *u32_of_node = nk_json_obj_get(root, "u32_overflow");
        assert(u32_of_node != NULL);
        assert(nk_json_get_int64(u32_of_node, &i64_val) == true && i64_val == 4294967296LL);
        assert(nk_json_get_uint32(u32_of_node, &u32_val) == false);

        /* --- INT64 Value --- */
        const NkJsonNode *i64_node = nk_json_obj_get(root, "i64_val");
        assert(i64_node != NULL);
        assert(nk_json_get_int64(i64_node, &i64_val) == true && i64_val == 9223372036854775807LL);
        assert(nk_json_get_uint32(i64_node, &u32_val) == false);

        /* --- Floating Point (3.14159) --- */
        const NkJsonNode *float_node = nk_json_obj_get(root, "float_val");
        assert(float_node != NULL);
        assert(nk_json_get_number(float_node, &d_val) == true);
        assert(d_val > 3.1415 && d_val < 3.1417);
        /* Floating point number must fail int64 and uint32 extractions */
        assert(nk_json_get_int64(float_node, &i64_val) == false);
        assert(nk_json_get_uint32(float_node, &u32_val) == false);

        /* --- String Node --- */
        const NkJsonNode *str_node = nk_json_obj_get(root, "str_val");
        assert(str_node != NULL);
        assert(nk_json_get_type(str_node) == NK_JSON_STRING);
        assert(nk_json_is_string(str_node) == true);
        const char *s_val = nk_json_get_string(str_node);
        assert(s_val != NULL && strcmp(s_val, "nakagawa") == 0);

        /* String node mismatch extractions */
        assert(nk_json_get_bool(str_node, &b_val) == false);
        assert(nk_json_get_number(str_node, &d_val) == false);
        assert(nk_json_get_int64(str_node, &i64_val) == false);
        assert(nk_json_get_uint32(str_node, &u32_val) == false);

        /* --- Array Node --- */
        const NkJsonNode *arr_node = nk_json_obj_get(root, "arr_val");
        assert(arr_node != NULL);
        assert(nk_json_get_type(arr_node) == NK_JSON_ARRAY);
        assert(nk_json_is_array(arr_node) == true);
        assert(nk_json_array_count(arr_node) == 3);

        const NkJsonNode *a0 = nk_json_array_get(arr_node, 0);
        assert(a0 != NULL && nk_json_get_int64(a0, &i64_val) == true && i64_val == 123);

        const NkJsonNode *a1 = nk_json_array_get(arr_node, 1);
        assert(a1 != NULL && nk_json_is_string(a1) == true && strcmp(nk_json_get_string(a1), "element") == 0);

        const NkJsonNode *a2 = nk_json_array_get(arr_node, 2);
        assert(a2 != NULL && nk_json_get_bool(a2, &b_val) == true && b_val == false);

        /* Array out of bounds */
        assert(nk_json_array_get(arr_node, 3) == NULL);
        assert(nk_json_array_get(arr_node, 100) == NULL);

        /* Non-array array calls */
        assert(nk_json_array_count(str_node) == 0);
        assert(nk_json_array_get(str_node, 0) == NULL);

        /* --- Object Node & Alias --- */
        const NkJsonNode *obj_node = nk_json_obj_get(root, "obj_val");
        assert(obj_node != NULL);
        assert(nk_json_get_type(obj_node) == NK_JSON_OBJECT);
        assert(nk_json_is_object(obj_node) == true);

        const NkJsonNode *inner = nk_json_obj_get(obj_node, "inner_bool");
        assert(inner != NULL && nk_json_get_bool(inner, &b_val) == true && b_val == true);

        /* Test nk_json_object_get compatibility alias */
        const NkJsonNode *inner_alias = nk_json_object_get(obj_node, "inner_bool");
        assert(inner_alias == inner);

        /* Nonexistent key and NULL key */
        assert(nk_json_obj_get(obj_node, "nonexistent") == NULL);
        assert(nk_json_obj_get(obj_node, NULL) == NULL);
        assert(nk_json_object_get(obj_node, "nonexistent") == NULL);

        /* Object lookup on non-object node */
        assert(nk_json_obj_get(str_node, "key") == NULL);

        nk_json_free(root);
    }

    printf("[HOSTILE_TEST] nk_json scalar extraction and query tests PASSED!\n");
    fflush(stdout);
}


/* Audit 2026-11-17 (F-9060630f, F-d41e7038, F-8163dca6, F-02d33f36):
 * nk_iso_extract_file resolves its path through the reader's lookup, so it
 * takes the reader's 512 KiB directory bound and record rules, refuses a path
 * that names a directory, and extracts a zero-length file as an empty file.
 * The reader's lookup fails on a damaged directory record instead of passing
 * over it to a later record of the same name. */
static void test_iso_extract_file_matches_reader(const char *test_dir) {
    printf("[HOSTILE_TEST] Testing nk_iso_extract_file against the reader's rules...\n");
    fflush(stdout);
    const char sep = nk_platform_path_separator();
    char path[700], out_file[800];
    snprintf(path, sizeof(path), "%s%cextract_contract.iso", test_dir, sep);
    snprintf(out_file, sizeof(out_file), "%s%cextract_contract.out", test_dir, sep);

    uint8_t *image = walk_image_new();
    size_t off = walk_dot_records(WALK_SECTOR(image, 17), 17, 17);
    off = append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)"PSP_GAME", 8,
                                 18, WALK_SECTOR_SIZE, true);
    off = append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)"EMPTY.BIN;1",
                                 11, 0, 0, false);
    size_t file_record = off;
    append_iso_record_test(WALK_SECTOR(image, 17), off, (const uint8_t *)"FILE.BIN;1", 10,
                           24, 5, false);
    memcpy(WALK_SECTOR(image, 24), "hello", 5);
    off = walk_dot_records(WALK_SECTOR(image, 18), 18, 17);
    append_iso_record_test(WALK_SECTOR(image, 18), off, (const uint8_t *)"SUB", 3,
                           19, WALK_SECTOR_SIZE, true);
    walk_dot_records(WALK_SECTOR(image, 19), 19, 18);
    write_test_file(path, image, WALK_TOTAL_SECTORS * WALK_SECTOR_SIZE);

    /* 1. A file extracts with its bytes. */
    remove(out_file);
    assert(nk_iso_extract_file(path, "FILE.BIN", out_file) == NK_OK);
    assert(host_file_holds(out_file, "hello"));

    /* 2. A zero-length file (ISO9660 records it at LBA 0) is an empty file, not
     * a missing one. */
    remove(out_file);
    assert(nk_iso_extract_file(path, "EMPTY.BIN", out_file) == NK_OK);
    assert(nk_platform_file_exists(out_file));
    assert(nk_platform_get_file_size(out_file) == 0);

    /* 3. A path naming a directory is not a file: its extent is never written
     * out as file bytes. */
    remove(out_file);
    assert(nk_iso_extract_file(path, "PSP_GAME", out_file) == NK_ERROR_FILE_NOT_FOUND);
    assert(!nk_platform_file_exists(out_file));
    assert(nk_iso_extract_file(path, "PSP_GAME/SUB", out_file) == NK_ERROR_FILE_NOT_FOUND);
    assert(!nk_platform_file_exists(out_file));
    assert(nk_iso_extract_file(path, "PSP_GAME/MISSING.BIN", out_file) ==
           NK_ERROR_FILE_NOT_FOUND);
    assert(!nk_platform_file_exists(out_file));

    /* 4. A record whose both-endian size disagrees, ahead of an intact record
     * of the same name, fails the lookup and the extraction. Both used to pass
     * over it and resolve the later record. */
    {
        uint8_t *damaged = (uint8_t *)malloc(WALK_TOTAL_SECTORS * WALK_SECTOR_SIZE);
        assert(damaged != NULL);
        memcpy(damaged, image, WALK_TOTAL_SECTORS * WALK_SECTOR_SIZE);
        size_t next = append_iso_record_test(WALK_SECTOR(damaged, 17), file_record,
                                             (const uint8_t *)"FILE.BIN;1", 10, 24, 5, false);
        append_iso_record_test(WALK_SECTOR(damaged, 17), next, (const uint8_t *)"FILE.BIN;1",
                               10, 24, 5, false);
        WALK_SECTOR(damaged, 17)[file_record + 17] = 6; /* big-endian size: 6, not 5 */
        char damaged_path[700];
        snprintf(damaged_path, sizeof(damaged_path), "%s%cextract_endian.iso", test_dir, sep);
        write_test_file(damaged_path, damaged, WALK_TOTAL_SECTORS * WALK_SECTOR_SIZE);
        free(damaged);
        NkIsoReader *reader = nk_iso_reader_open(damaged_path);
        assert(reader != NULL);
        uint32_t lba = 0, size = 0;
        bool is_dir = false;
        assert(nk_iso_reader_lookup(reader, "FILE.BIN", &lba, &size, &is_dir) == -1);
        nk_iso_reader_close(reader);
        remove(out_file);
        assert(nk_iso_extract_file(damaged_path, "FILE.BIN", out_file) == NK_ERROR_INVALID_ISO);
        assert(!nk_platform_file_exists(out_file));
        remove(damaged_path);
    }

    /* 5. A record that crosses a sector boundary ahead of the wanted name is a
     * damaged directory (ECMA-119 6.8.1.1), refused as the reader refuses it.
     * It used to be skipped and the name reported missing. */
    {
        uint8_t *crossing = walk_image_new();
        fill_dir_chain(WALK_SECTOR(crossing, 17), 2040);
        WALK_SECTOR(crossing, 17)[2040] = 34; /* 2040 + 34 > 2048 */
        char crossing_path[700];
        snprintf(crossing_path, sizeof(crossing_path), "%s%cextract_crossing.iso", test_dir, sep);
        write_test_file(crossing_path, crossing, WALK_TOTAL_SECTORS * WALK_SECTOR_SIZE);
        free(crossing);
        assert(nk_iso_extract_file(crossing_path, "FILE.BIN", out_file) == NK_ERROR_INVALID_ISO);
        assert(!nk_platform_file_exists(out_file));
        remove(crossing_path);
    }

    /* 6. A directory larger than NK_ISO_MAX_DIR_BYTES is refused, as every other
     * reader refuses it. The 4 MiB bound this route used to apply read it. */
    {
        const size_t big_dir_bytes = 600u * 1024u;
        const size_t sectors = 20u + big_dir_bytes / WALK_SECTOR_SIZE + 2u;
        uint8_t *big = (uint8_t *)calloc(sectors, WALK_SECTOR_SIZE);
        assert(big != NULL);
        memcpy(big, image, WALK_TOTAL_SECTORS * WALK_SECTOR_SIZE);
        assert(big_dir_bytes > 512u * 1024u); /* NK_ISO_MAX_DIR_BYTES */
        memset(WALK_SECTOR(big, 17), 0, WALK_SECTOR_SIZE);
        size_t at = walk_dot_records(WALK_SECTOR(big, 17), 17, 17);
        append_iso_record_test(WALK_SECTOR(big, 17), at, (const uint8_t *)"BIG", 3, 20,
                               (uint32_t)big_dir_bytes, true);
        memset(WALK_SECTOR(big, 20), 0, big_dir_bytes);
        walk_dot_records(WALK_SECTOR(big, 20), 20, 17);
        char big_path[700];
        snprintf(big_path, sizeof(big_path), "%s%cextract_big_dir.iso", test_dir, sep);
        write_test_file(big_path, big, sectors * WALK_SECTOR_SIZE);
        free(big);
        assert(nk_iso_extract_file(big_path, "BIG/X.BIN", out_file) == NK_ERROR_INVALID_ISO);
        assert(!nk_platform_file_exists(out_file));
        remove(big_path);
    }

    free(image);
    remove(path);
    printf("[HOSTILE_TEST] nk_iso_extract_file against the reader's rules PASSED!\n");
    fflush(stdout);
}

typedef struct {
    bool saw_plain_name;
    bool saw_trailing_dot;
} StageNameSeen;

static bool stage_record_member_names(const char *relative_path, uint64_t bytes_complete,
                                      uint64_t bytes_total, size_t files_complete,
                                      size_t total_files, void *userdata) {
    (void)bytes_complete; (void)bytes_total; (void)files_complete; (void)total_files;
    StageNameSeen *seen = (StageNameSeen *)userdata;
    size_t length = strlen(relative_path);
    if (strcmp(relative_path, "DATA/NOEXT") == 0) seen->saw_plain_name = true;
    if (length > 0 && relative_path[length - 1] == '.') seen->saw_trailing_dot = true;
    return true;
}

/* Audit 2026-11-17 (F-04109bea): an extensionless member keeps ECMA-119's
 * separator dot on the disc ("NOEXT.;1"). It stages as "NOEXT", the name
 * nk_iso_reader_list reports and Win32 stores, on every host. It used to stage
 * as "NOEXT.", a different file name on POSIX. */
static void test_iso_stage_drops_separator_dot(const char *test_dir) {
    printf("[HOSTILE_TEST] Testing staged names of extensionless members...\n");
    fflush(stdout);
    const char sep = nk_platform_path_separator();
    const char *roots[] = { "DATA" };
    char iso_path[700], host_root[700], probe[800];
    snprintf(iso_path, sizeof(iso_path), "%s%cstage_separator_dot.iso", test_dir, sep);
    snprintf(host_root, sizeof(host_root), "%s%cstage_separator_dot", test_dir, sep);
    build_stage_iso_test(iso_path, "NOEXT.;1", false, NULL, NULL);
    StageNameSeen seen;
    memset(&seen, 0, sizeof(seen));
    assert(nk_iso_extract_game(iso_path, host_root, roots, 1, stage_record_member_names,
                               &seen) == NK_OK);
    assert(seen.saw_plain_name);
    assert(!seen.saw_trailing_dot);
    snprintf(probe, sizeof(probe), "%s%cDATA%cNOEXT", host_root, sep, sep);
    assert(host_file_holds(probe, "payload"));
    remove(iso_path);
    printf("[HOSTILE_TEST] Staged names of extensionless members PASSED!\n");
    fflush(stdout);
}

/* Audit 2026-11-17 (F-dfb4592f): Win32 drops a trailing '.' or ' ', so the
 * content roots "DATA" and "DATA." (or "DATA ") stage into one host folder.
 * The overlap check compared their spellings and let both through; such a
 * root is now refused before the disc is read or anything is written. */
static void test_iso_stage_roots_refuse_win32_folded_names(const char *test_dir) {
    printf("[HOSTILE_TEST] Testing content roots that Win32 folds together...\n");
    fflush(stdout);
    const char sep = nk_platform_path_separator();
    char iso_path[700], host_root[700], probe[800];
    snprintf(iso_path, sizeof(iso_path), "%s%cstage_folded_roots.iso", test_dir, sep);
    build_stage_iso_test(iso_path, "MEMBER.BIN;1", false, NULL, NULL);
    static const char *const second_roots[] = { "DATA.", "DATA ", "DATA/SUB.", "DATA /SUB" };
    for (size_t i = 0; i < sizeof(second_roots) / sizeof(second_roots[0]); i++) {
        const char *roots[] = { "DATA", second_roots[i] };
        snprintf(host_root, sizeof(host_root), "%s%cstage_folded_roots_%zu", test_dir, sep, i);
        NkResult result = nk_iso_extract_game(iso_path, host_root, roots, 2, NULL, NULL);
        if (result != NK_ERROR_INVALID_ISO) {
            fprintf(stderr, "[HOSTILE_TEST] roots DATA and '%s' gave %d\n", second_roots[i],
                    (int)result);
        }
        assert(result == NK_ERROR_INVALID_ISO);
        snprintf(probe, sizeof(probe), "%s%cEBOOT.BIN", host_root, sep);
        assert(!nk_platform_file_exists(probe));
    }
    /* Control: "DATA" alone stages. */
    {
        const char *roots[] = { "DATA" };
        snprintf(host_root, sizeof(host_root), "%s%cstage_folded_roots_ok", test_dir, sep);
        assert(nk_iso_extract_game(iso_path, host_root, roots, 1, NULL, NULL) == NK_OK);
    }
    remove(iso_path);
    printf("[HOSTILE_TEST] Content roots that Win32 folds together PASSED!\n");
    fflush(stdout);
}

static bool json_refused_naming(const char *text, const char *named) {
    char err[256] = "";
    NkJsonNode *root = nk_json_parse(text, strlen(text), err, sizeof(err));
    if (root) {
        nk_json_free(root);
        fprintf(stderr, "[HOSTILE_TEST] JSON accepted: %s\n", text);
        return false;
    }
    if (named && strstr(err, named) == NULL) {
        fprintf(stderr, "[HOSTILE_TEST] JSON refused as '%s', expected '%s'\n", err, named);
        return false;
    }
    return true;
}

static bool json_accepted(const char *text) {
    char err[256] = "";
    NkJsonNode *root = nk_json_parse(text, strlen(text), err, sizeof(err));
    if (!root) {
        fprintf(stderr, "[HOSTILE_TEST] JSON refused: %s (%s)\n", text, err);
        return false;
    }
    nk_json_free(root);
    return true;
}

/* Audit 2026-11-17 (F-e31fe5c0, F-f07bcde4, F-09aceff2, F-e3b7fc81): numbers
 * with a leading zero are refused as Python's json refuses them; a number token
 * too long for the reader is refused, never cut to a different number; an object
 * key holding \u0000 is refused instead of colliding with or matching another
 * key; and a large object's duplicate-key check stays exact. */
static void test_json_strict_numbers_and_keys(void) {
    printf("[HOSTILE_TEST] Testing JSON number grammar and NUL keys...\n");
    fflush(stdout);

    /* Leading zeros. */
    assert(json_refused_naming("[01]", "leading zero"));
    assert(json_refused_naming("[-007]", "leading zero"));
    assert(json_refused_naming("{\"v\": 00}", "leading zero"));
    assert(json_refused_naming("[01.5]", "leading zero"));
    assert(json_accepted("[0]"));
    assert(json_accepted("[-0]"));
    assert(json_accepted("[0.5, -0.25, 0e1, 0E-2, 10, 100]"));

    /* A zero-padded value that the old 63-byte cut turned into 429: refused by
     * its leading zero, and a token that long is refused even without one. */
    char padded[200];
    size_t used = (size_t)snprintf(padded, sizeof(padded), "{\"load_address\": ");
    for (int i = 0; i < 60; i++) padded[used++] = '0';
    snprintf(padded + used, sizeof(padded) - used, "4294967296}");
    assert(json_refused_naming(padded, "leading zero"));

    char long_number[200];
    used = (size_t)snprintf(long_number, sizeof(long_number), "[1");
    for (int i = 0; i < 69; i++) long_number[used++] = '0';
    snprintf(long_number + used, sizeof(long_number) - used, "]");
    assert(json_refused_naming(long_number, "Number too long"));

    char long_fraction[200];
    used = (size_t)snprintf(long_fraction, sizeof(long_fraction), "[0.");
    for (int i = 0; i < 70; i++) long_fraction[used++] = '0';
    snprintf(long_fraction + used, sizeof(long_fraction) - used, "1e5]");
    assert(json_refused_naming(long_fraction, "Number too long"));

    /* 63 bytes is the longest token the reader holds; it parses exactly. */
    char longest[100];
    used = (size_t)snprintf(longest, sizeof(longest), "[0.");
    for (int i = 0; i < 60; i++) longest[used++] = '0';
    snprintf(longest + used, sizeof(longest) - used, "5]");
    assert(strlen(longest) == 2u + 63u);
    assert(json_accepted(longest));

    /* NUL in a key: refused by name, never a duplicate of "a" nor an alias of
     * "sha256". A NUL in a string value keeps the documented rule. */
    assert(json_refused_naming("{\"a\\u0000b\": 1, \"a\": 2}", "\\u0000"));
    assert(json_refused_naming("{\"sha256\\u0000x\": \"v\"}", "\\u0000"));
    {
        const char text[] = "{\"k\": \"a\\u0000b\"}";
        char err[256] = "";
        NkJsonNode *root = nk_json_parse(text, strlen(text), err, sizeof(err));
        assert(root != NULL);
        assert(strcmp(nk_json_get_string(nk_json_obj_get(root, "k")), "a") == 0);
        nk_json_free(root);
    }

    /* A large object: every key is found and a duplicate after them is named. */
    {
        enum { KEYS = 5000 };
        size_t capacity = (size_t)KEYS * 24u + 64u;
        char *text = (char *)malloc(capacity);
        assert(text != NULL);
        size_t at = 0;
        text[at++] = '{';
        for (int i = 0; i < KEYS; i++) {
            at += (size_t)snprintf(text + at, capacity - at, "%s\"key%d\": %d",
                                   i ? ", " : "", i, i);
        }
        snprintf(text + at, capacity - at, "}");
        char err[256] = "";
        NkJsonNode *root = nk_json_parse(text, strlen(text), err, sizeof(err));
        assert(root != NULL);
        assert(root->u.obj.count == KEYS);
        for (int i = 0; i < KEYS; i += 499) {
            char key[32];
            snprintf(key, sizeof(key), "key%d", i);
            int64_t value = -1;
            assert(nk_json_get_int64(nk_json_obj_get(root, key), &value));
            assert(value == i);
        }
        nk_json_free(root);
        snprintf(text + at, capacity - at, ", \"key1234\": 0}");
        assert(json_refused_naming(text, "duplicate JSON object key: 'key1234'"));
        free(text);
    }

    printf("[HOSTILE_TEST] JSON number grammar and NUL keys PASSED!\n");
    fflush(stdout);
}

int main(void) {
    test_nk_json_utf8_encode();
    test_nk_json_scalar_extraction_and_queries();
    native_test_create_root("parsers-hostile");
    native_test_isolate_user_data_roots();
    native_test_assert_cache_root_isolated();
    native_test_assert_config_root_isolated();

    char test_dir[512];
    assert(nk_platform_get_path(NK_PATH_CACHE, test_dir, sizeof(test_dir)));
    char hostile_dir[600];
    snprintf(hostile_dir, sizeof(hostile_dir), "%s%chostile_tests", test_dir, nk_platform_path_separator());
    assert(nk_platform_mkdir_p(hostile_dir));

    test_nk_json_validate_utf8_edge_cases();
    test_hostile_library_json(hostile_dir);
    test_library_json_string_escapes(hostile_dir);
    test_hostile_iso_parser(hostile_dir);
    test_hostile_pbp_package(hostile_dir);
    test_iso_executable_classification(hostile_dir);
    test_iso_walk_module_tree(hostile_dir);
    test_iso_reader_paths_and_damaged_records(hostile_dir);
    test_iso_inspect_root_extent_matches_reader(hostile_dir);
    test_iso_inspect_uses_reader_name_rules(hostile_dir);
    test_iso_stage_refuses_device_names(hostile_dir);
#if defined(_WIN32) || defined(_WIN64)
    test_iso_readers_refuse_device_paths(hostile_dir);
#else
    test_iso_readers_take_windows_device_names_on_posix(hostile_dir);
#endif
    test_iso_stage_refuses_dot_space_names(hostile_dir);
    test_iso_stage_keeps_semicolon_names(hostile_dir);
    test_iso_stage_refuses_the_extracted_folder(hostile_dir);
    test_iso_stage_deepest_folders_fit_a_small_stack(hostile_dir);
    test_iso_stage_collisions_by_content(hostile_dir);
    test_iso_stage_escapes_non_ascii_names(hostile_dir);
    test_iso_stage_refuses_xb_folder_names(hostile_dir);
    test_iso_stage_never_replaces_an_existing_file(hostile_dir);
#if defined(_WIN32) || defined(_WIN64)
    test_iso_stage_refuses_8dot3_alias(hostile_dir);
#endif
    test_iso_stage_bounds_duplicate_compares(hostile_dir);
    test_iso_stage_write_failures_are_named(hostile_dir);
    test_iso_extract_file_matches_reader(hostile_dir);
    test_iso_stage_drops_separator_dot(hostile_dir);
    test_iso_stage_roots_refuse_win32_folded_names(hostile_dir);
    test_json_strict_numbers_and_keys();
#if defined(_WIN32) || defined(_WIN64)
    test_invalid_utf8_path_is_refused(hostile_dir);
#endif

    printf("[HOSTILE_TEST] ALL HOSTILE/MALFORMED PARSER TESTS COMPLETED SUCCESSFULLY!\n");
    native_test_assert_real_config_untouched();
    return 0;
}
