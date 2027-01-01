// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-11.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors

/* Utility dialogs and modules: sceUtility and sceImpose. Extracted from hle.c on 2026-10-31
 * (#307). */

#include "hle_internal.h"
#include "replay_checkpoint.h" /* a recording keeps the dialogs' answers (#4969) */
#include "../ui/nk_ui_text.h"
#include "state_direct.h" /* direct save states: the utility modules loaded (#2146) */

static uint32_t h_GetSystemParamInt(CpuState *s) {
    uint32_t id = A0, out = A1;
    /* Measured on the PSP-3000 oracle (2026-10-10, hle-sysparam): ids 2 to 10 answer; any other id
     * (0 and 64 were tried) returns PSP_SYSTEMPARAM_RETVAL_FAIL and leaves the output word untouched. */
    if (id < 2u || id > 10u) return 0x80110103u;
    /* Read through the virtual system registry, so a setting a game wrote there is what this
     * getter reports: the two surfaces share one value per modeled key. */
    uint32_t v = sreg_systemparam_int(id);
    /* The failure of the string call below: a result that can't be stored isn't a success. */
    if (out && ((out & 3u) || !sr_guest_span_writable(out, 4u))) {
        static int noted;
        if (!noted) {
            noted = 1;
            fprintf(stderr, "HLE: sceUtilityGetSystemParamInt: invalid output pointer (0x80110103)\n");
        }
        return 0x80110103u;
    }
    if (out) MEM_W32(out, v);
    if (hle_log_on()) fprintf(stderr, "sceUtilityGetSystemParamInt: id=%u -> %u\n", id, v);
    return 0;
}

/* sceUtilityGetSystemParamString(int id, char *str, int len) (PSPSDK psputility_sysparam.h): 0 on
 * success, PSP_SYSTEMPARAM_RETVAL_FAIL (0x80110103) on failure. The nickname is id 1 and reads the
 * registry's /CONFIG/SYSTEM/owner_name value (#2197): the nickname the user chose in the player
 * (SR_NICKNAME), or a value a game wrote there. The default is empty for VSH or "Player" for games. The
 * nickname is never derived from the operating system. len is the buffer length. Measured on the
 * PSP-3000 oracle (2026-10-10, hle-sysparam): a buffer that cannot hold the string and its NUL
 * fails with 0x80110102 and writes nothing; a large enough buffer receives the string and its NUL
 * and the call returns 0, and nothing past that NUL is written (the extent of the write is the
 * string and its NUL, not the whole 128-byte field). Other string ids, a null buffer and len <= 0
 * fail with 0x80110103. */
#define SYSPARAM_RETVAL_FAIL 0x80110103u
#define SYSPARAM_RETVAL_BUFSIZE 0x80110102u
#define SYSPARAM_STRING_NICKNAME 1u
static uint32_t h_GetSystemParamString(CpuState *s) {
    uint32_t id = A0, out = A1;
    int32_t len = (int32_t)A2;
    uint32_t count = 0u;
    int node;
    SregNode *n;
    if (id != SYSPARAM_STRING_NICKNAME || !out || len <= 0) return SYSPARAM_RETVAL_FAIL;
    sreg_ensure_loaded();
    node = sreg_find_path("/CONFIG/SYSTEM/owner_name");
    if (node < 0) return SYSPARAM_RETVAL_FAIL;
    n = &s_sreg_nodes[node];
    if (n->type != SREG_TYPE_STR) return SYSPARAM_RETVAL_FAIL;
    while (count < n->size && n->value[count]) count++;
    if (count + 1u > (uint32_t)len) return SYSPARAM_RETVAL_BUFSIZE;
    if (!sr_guest_span_writable(out, count + 1u)) return SYSPARAM_RETVAL_FAIL;
    sreg_note_placeholder_read(node, "sceUtilityGetSystemParamString");
    for (uint32_t i = 0; i < count; i++) MEM_W8(out + i, n->value[i]);
    MEM_W8(out + count, 0u);
    return 0u;
}

/* sceImpose: the impose language and confirm-button mode. The game sets this once during boot and
 * the impose surface (plus any dialog that follows the system convention) must agree with it, so
 * this is retained state, not an h_ok fake success.
 *
 * Contract (public reference model: PPSSPP Core/HLE/sceImpose.cpp; the NIDs below are the same
 * ones already carried by src/rt/nid_names.h):
 *   sceImposeSetLanguageMode(language, buttonConfirm) stores BOTH values and returns 0. The
 *     reference also stores a language that differs from the system language -- it logs a warning
 *     and still returns 0 -- so a mismatch must not become an error here.
 *   sceImposeGetLanguageMode(int *language, int *buttonConfirm) writes both back and returns 0.
 *     Either out-pointer is optional in the wrapper ('xx'), so each is written only when the guest
 *     supplied a writable 4-byte span.
 * Defaults come from the same source as sceUtilityGetSystemParamInt (the system registry over the
 * system-param table), so the two surfaces cannot disagree before the game's first set. The
 * numeric convention for the confirm button is whatever that source reports for id 9; it is
 * deliberately not reinterpreted here. */
static uint32_t s_impose_language;
static uint32_t s_impose_button;
static int s_impose_inited;

/* PSPSDK pspimpose.h. Initial values are PPSSPP-derived, not PSP-measured.
 * hrydgard/ppsspp 5116eb3416142fde2efa8252701d5e893cb9bbe8, sceImpose.cpp, __ImposeInit. */
static uint32_t s_impose_popup, s_impose_timer;
static uint32_t h_ImposeGetUMDPopup(CpuState *s) {
    static int noted;
    (void)s;
    if (!noted) {
        noted = 1;
        fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceImposeGetUMDPopup starts off\n");
    }
    return s_impose_popup;
}
static uint32_t h_ImposeSetUMDPopup(CpuState *s) {
    if (A0 > 1) return hle_unmodelled_stop("sceImposeSetUMDPopup", "unknown mode %u", A0);
    s_impose_popup = A0;
    return 0;
}
static uint32_t h_ImposeGetBacklightOffTime(CpuState *s) {
    static int noted;
    (void)s;
    if (!noted) {
        noted = 1;
        fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceImposeGetBacklightOffTime starts at zero\n");
    }
    return s_impose_timer;
}
static uint32_t h_ImposeSetBacklightOffTime(CpuState *s) {
    if ((int32_t)A0 < 30) return hle_unmodelled_stop("sceImposeSetBacklightOffTime", "unknown time %d", (int32_t)A0);
    s_impose_timer = A0;
    return 0;
}
/* PPSSPP-derived, not PSP-measured: a program that sceKernelLoadExec starts finds both at their initial values.
 * hrydgard/ppsspp 5116eb3416142fde2efa8252701d5e893cb9bbe8, sceKernelModule.cpp and sceKernel.cpp, where a LoadExec
 * runs __KernelInit and so __ImposeInit. The language and the button stay as they were (unmeasured). */
static void impose_loadexec_reset(void) {
    static int noted;
    if (!noted && (s_impose_popup || s_impose_timer)) {
        noted = 1;
        fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceKernelLoadExec puts sceImpose's UMD popup and "
                        "backlight time back to their initial values\n");
    }
    s_impose_popup = s_impose_timer = 0u;
}

static void impose_init_once(void) {
    if (s_impose_inited) return;
    s_impose_inited = 1;
    s_impose_language = sreg_systemparam_int(8);  /* SCE_SYSTEMPARAM_ID_INT_LANGUAGE */
    s_impose_button = sreg_systemparam_int(9);    /* SCE_SYSTEMPARAM_ID_INT_BUTTON_PREFERENCE */
}

static uint32_t h_ImposeSetLanguageMode(CpuState *s) {
    (void)s;
    impose_init_once();
    s_impose_language = A0;
    s_impose_button = A1;
    if (hle_log_on())
        fprintf(stderr, "sceImposeSetLanguageMode: language=%u buttonConfirm=%u\n", A0, A1);
    return 0;
}

static uint32_t h_ImposeGetLanguageMode(CpuState *s) {
    (void)s;
    impose_init_once();
    if (A0 && sr_guest_span_writable(A0, 4u)) MEM_W32(A0, s_impose_language);
    if (A1 && sr_guest_span_writable(A1, 4u)) MEM_W32(A1, s_impose_button);
    if (hle_log_on())
        fprintf(stderr, "sceImposeGetLanguageMode: -> language=%u buttonConfirm=%u\n",
                s_impose_language, s_impose_button);
    return 0;
}

/* sceUtility */
/* AV module IDs are firmware utility IDs, not aliases for the title's private
 * libfont/PSMF PRXs.  Keep this state separate from the explicit PRX loader
 * (h_LoadModule/h_LoadModuleByID), which is the only path that knows a PRX's
 * concrete export table and load address. */
enum {
    PSP_AV_MODULE_AVCODEC = 0x300,
    PSP_AV_MODULE_SASCORE = 0x301,
    PSP_AV_MODULE_ATRAC3PLUS = 0x302,
    PSP_AV_MODULE_MPEGBASE = 0x303,
    PSP_AV_MODULE_MP3 = 0x304,
    PSP_AV_MODULE_VAUDIO = 0x305,
    PSP_AV_MODULE_AAC = 0x306,
    PSP_AV_MODULE_G729 = 0x307,
    PSP_AV_MODULE_MP4 = 0x308,
};
#define SCE_ERROR_MODULE_NOT_LOADED         0x80111103u
#define SCE_ERROR_AV_MODULE_BAD_ID         0x80110f01u
#define SCE_ERROR_AV_MODULE_ALREADY_LOADED 0x80110f02u
#define SCE_ERROR_AV_MODULE_NOT_LOADED     0x80110f03u
#define SCE_ERROR_AV_LIBRARY_NOT_FOUND      0x8002013cu

/* The firmware utility modules sceUtilityLoadModule knows, with the modules each one needs
 * loaded first.  IDs, names and dependencies follow PPSSPP Core/HLE/sceUtility.cpp moduleLoadInfo
 * (3f40ddc8); an ID outside the table is BAD_ID, and a dependency that is not loaded yet is
 * LIBRARY_NOT_FOUND (Kamen Rider Climax Heroes OOO relies on that error, per the same source).
 * Loading records module state only: the host HLE serves every library these modules provide,
 * and loading one never touches a network (the net libraries themselves stay fail-closed).  The
 * user-partition memory the real modules occupy is not reserved (unmeasured per module). */
typedef struct {
    uint16_t id;
    const char *name;
    uint16_t deps[5];
} UtilityModuleInfo;
enum { UTILITY_NET_COMMON = 0x100u, UTILITY_NET_INET = 0x102u, UTILITY_NP_COMMON = 0x400u };
static const UtilityModuleInfo s_utility_modules[] = {
    {UTILITY_NET_COMMON, "net_common", {0}},
    {0x101, "net_adhoc", {0}},
    {UTILITY_NET_INET, "net_inet", {0}},
    {0x103, "net_parse_uri", {0}},
    {0x104, "net_parse_http", {0}},
    {UTILITY_NET_HTTP, "net_http", {0x102, 0x103, 0x104, 0}},
    {UTILITY_NET_SSL, "net_ssl", {0x102, 0}},
    {0x107, "unk_0x107", {0}},
    {0x108, "usb_pspcm", {0x100, 0x102, 0x103, 0x104, 0x105}},
    {0x200, "usb_mic", {0}},
    {0x201, "usb_cam", {0}},
    {0x202, "usb_gps", {0}},
    {0x203, "usb_unk_0x203", {0}},
    {0x2ff, "unk_0x2ff", {0}},
    {PSP_AV_MODULE_AVCODEC, "av_avcodec", {0}},
    {PSP_AV_MODULE_SASCORE, "av_sascore", {0}},
    {PSP_AV_MODULE_ATRAC3PLUS, "av_atrac3plus", {PSP_AV_MODULE_AVCODEC, 0}},
    {PSP_AV_MODULE_MPEGBASE, "av_mpegbase", {PSP_AV_MODULE_AVCODEC, 0}},
    {PSP_AV_MODULE_MP3, "av_mp3", {0}},
    {PSP_AV_MODULE_VAUDIO, "av_vaudio", {0}},
    {PSP_AV_MODULE_AAC, "av_aac", {0}},
    {PSP_AV_MODULE_G729, "av_g729", {0}},
    {PSP_AV_MODULE_MP4, "av_mp4", {PSP_AV_MODULE_AVCODEC, 0}},
    {0x3fe, "me_stuff", {0}},
    {0x3ff, "me_core", {0}},
    {UTILITY_NP_COMMON, "np_common", {0}},
    {0x401, "np_service", {0}},
    {0x402, "np_matching2", {0}},
    {0x403, "np_unk_0x403", {0}},
    {0x500, "np_drm", {0}},
    {0x600, "irda", {0}},
    {0x601, "unk_0x601", {0}},
};
#define UTILITY_MODULE_COUNT (sizeof(s_utility_modules) / sizeof(s_utility_modules[0]))
/* A loaded NP_COMMON also records whether sceNpInit ran. Unload and LoadExec
 * clear the module byte. The USB bus shares the saved USB mask with modules 1 to 5. */
enum { MODULE_LOADED = 1, NP_INITIALIZED = 2, USB_BUS_STARTED = 1u << 5 };
static uint8_t s_utility_module_loaded[UTILITY_MODULE_COUNT];
static unsigned s_utility_usb_loaded;

static int utility_module_index(uint32_t module) {
    for (size_t i = 0; i < UTILITY_MODULE_COUNT; i++)
        if (s_utility_modules[i].id == module) return (int)i;
    return -1;
}

int hle_utility_inet_modules_loaded(void) {
    const int common = utility_module_index(UTILITY_NET_COMMON);
    const int inet = utility_module_index(UTILITY_NET_INET);
    return common >= 0 && inet >= 0 &&
           s_utility_module_loaded[common] && s_utility_module_loaded[inet];
}

int hle_utility_adhoc_modules_loaded(void) {
    const int common = utility_module_index(UTILITY_NET_COMMON);
    const int adhoc = utility_module_index(0x101u);
    return common >= 0 && adhoc >= 0 &&
           s_utility_module_loaded[common] && s_utility_module_loaded[adhoc];
}

static uint32_t utility_module_load(const char *api, uint32_t module, int av_api) {
    int index = utility_module_index(module);
    if (index < 0)
        return av_api ? SCE_ERROR_AV_MODULE_BAD_ID : SCE_ERROR_MODULE_BAD_ID;
    if (s_utility_module_loaded[index])
        return av_api ? SCE_ERROR_AV_MODULE_ALREADY_LOADED : SCE_ERROR_MODULE_ALREADY_LOADED;
    const UtilityModuleInfo *info = &s_utility_modules[index];
    for (size_t d = 0; d < sizeof(info->deps) / sizeof(info->deps[0]) && info->deps[d]; d++) {
        int dep = utility_module_index(info->deps[d]);
        if (dep < 0 || !s_utility_module_loaded[dep]) return SCE_ERROR_AV_LIBRARY_NOT_FOUND;
    }
    s_utility_module_loaded[index] = MODULE_LOADED;
    fprintf(stderr, "%s: recognized %s (utility module state loaded)\n", api, info->name);
    fflush(stderr);
    return 0;
}

static void reset_atrac_slots(void) {
    for (unsigned i = 0; i < sizeof(s_atrac) / sizeof(s_atrac[0]); i++) {
        atrac_release_decoder(&s_atrac[i]);
        atrac_stream_window_free(&s_atrac[i]);
        memset(&s_atrac[i], 0, sizeof(s_atrac[i]));
    }
    s_atrac_caps_configured = 0;
    memset(s_atrac_slot_codec, 0, sizeof(s_atrac_slot_codec));
}

static uint32_t utility_module_unload(const char *api, uint32_t module, int av_api) {
    int index = utility_module_index(module);
    if (index < 0)
        return av_api ? SCE_ERROR_AV_MODULE_BAD_ID : SCE_ERROR_MODULE_BAD_ID;
    if (!s_utility_module_loaded[index])
        return av_api ? SCE_ERROR_AV_MODULE_NOT_LOADED : SCE_ERROR_MODULE_NOT_LOADED;
    if ((module == UTILITY_NET_COMMON || module == UTILITY_NET_INET) && hle_net_inet_initialized())
        return hle_unmodelled_stop(api, "while sceNetInet is initialized (UNMEASURED teardown order)");
    s_utility_module_loaded[index] = 0u;
    /* Inferred: a reloaded library starts empty. The user partition survives. */
    if (module == PSP_AV_MODULE_ATRAC3PLUS) reset_atrac_slots();
    if (module == PSP_AV_MODULE_SASCORE) hle_sas_guest_reset();
    hle_net_module_unloaded(module);
    if (module == PSP_AV_MODULE_AVCODEC) hle_jpeg_guest_reset();
    fprintf(stderr, "%s: recognized %s (utility module state unloaded)\n", api,
            s_utility_modules[index].name);
    fflush(stderr);
    return 0;
}

/* Direct save states (state_direct.h). The registry's settings are the host's, as for any run. */
void hle_utility_module_state_walk(SrStateIo *io) {
    SR_STATE_FIELD(io, s_utility_module_loaded);
    SR_STATE_FIELD(io, s_utility_usb_loaded);
    SR_STATE_FIELD(io, s_impose_inited);
    SR_STATE_FIELD(io, s_impose_language);
    SR_STATE_FIELD(io, s_impose_button);
    SR_STATE_FIELD(io, s_impose_popup);
    SR_STATE_FIELD(io, s_impose_timer);
}

static uint32_t h_UtilityLoadModule(CpuState *s) {
    uint32_t module = s->r[4];
    fprintf(stderr, "sceUtilityLoadModule: module=0x%08x\n", module);
    fflush(stderr);
    /* Utility AV loads are host-side module-state notifications.  Do not run
     * the title's private PRX module_start here: those entry points assume a
     * PSP kernel and are intentionally skipped.  The private export tables
     * are registered only by the concrete kernel PRX loader below. */
    /* A bare low byte is not a valid reason to publish one of the private
     * title PRX tables. Those exports are registered by the concrete kernel
     * module-load path instead. */
    return utility_module_load("sceUtilityLoadModule", module, 0);
}
static uint32_t h_UtilityUnloadModule(CpuState *s) {
    return utility_module_unload("sceUtilityUnloadModule", s->r[4], 0);
}
static uint32_t h_UtilityLoadAvModule(CpuState *s) {
    uint32_t module = s->r[4];
    if (module > 7u) return SCE_ERROR_AV_MODULE_BAD_ID;
    return utility_module_load("sceUtilityLoadAvModule", PSP_AV_MODULE_AVCODEC + module, 1);
}
static uint32_t h_UtilityUnloadAvModule(CpuState *s) {
    uint32_t module = s->r[4];
    if (module > 7u) return SCE_ERROR_AV_MODULE_BAD_ID;
    return utility_module_unload("sceUtilityUnloadAvModule", PSP_AV_MODULE_AVCODEC + module, 1);
}
/* sceUtilityLoadNetModule(n) is the older form of loading a net module: PSPSDK's
 * psputility_netmodules.h numbers them 1 (COMMON) to 7 (SSL) in the order of the 0x100..0x106
 * utility IDs, and the state is shared with sceUtilityLoadModule.  The status codes for a bad
 * number or a repeated call are the generic module ones here; unmeasured on a PSP. */
static uint32_t h_UtilityLoadNetModule(CpuState *s) {
    uint32_t module = s->r[4];
    if (module < 1u || module > 7u) return SCE_ERROR_MODULE_BAD_ID;
    return utility_module_load("sceUtilityLoadNetModule", 0x100u + module - 1u, 0);
}
static uint32_t h_UtilityUnloadNetModule(CpuState *s) {
    uint32_t module = s->r[4];
    if (module < 1u || module > 7u) return SCE_ERROR_MODULE_BAD_ID;
    return utility_module_unload("sceUtilityUnloadNetModule", 0x100u + module - 1u, 0);
}

/* sceUtilityLoadUsbModule(n) numbers its modules 1 to 5 (PSPSDK psputility_usbmodules.h:
 * PSPCM, ACC, MIC, CAM, GPS), an order that does not follow the 0x108 and 0x2xx IDs of the
 * utility-module table above, and which table ID each loads is unmeasured, so their state is
 * kept here. Loading a module does not start the bus.
 * The error mapping is inferred from the generic utility-module API, not measured. */
static uint32_t utility_usb_module(uint32_t id, int load) {
    if (id < 1u || id > 5u) return SCE_ERROR_MODULE_BAD_ID;
    unsigned bit = 1u << (id - 1u);
    if (load) {
        if (s_utility_usb_loaded & bit) return SCE_ERROR_MODULE_ALREADY_LOADED;
        s_utility_usb_loaded |= bit;
    } else {
        if (!(s_utility_usb_loaded & bit)) return SCE_ERROR_MODULE_NOT_LOADED;
        s_utility_usb_loaded &= ~bit;
    }
    return 0;
}
static uint32_t h_UtilityLoadUsbModule(CpuState *s) { return utility_usb_module(A0, 1); }
static uint32_t h_UtilityUnloadUsbModule(CpuState *s) { return utility_usb_module(A0, 0); }

/* pspautotests 0db6fab6 net/npauth/ticketparam.expected records this first
 * call after loading COMMON, INET and NP_COMMON. It does not sign anyone in. */
static uint32_t h_NpInit(CpuState *s) {
    (void)s;
    const int np = utility_module_index(UTILITY_NP_COMMON);
    if (np < 0 || s_utility_module_loaded[np] != MODULE_LOADED || !hle_utility_inet_modules_loaded())
        return hle_unmodelled_stop("sceNpInit", "only the first call with all three modules loaded is recorded");
    s_utility_module_loaded[np] = NP_INITIALIZED;
    fprintf(stderr, "sceNpInit: initialized offline without signing in\n");
    return 0;
}

/* PSPSDK pspusb.h and samples/usb/storage/main.c start the bus separately
 * from any device driver. No cable or accessory is attached. The USB answers here and below
 * are PSPSDK-based, not PSP-measured. */
static int usb_bus_name(uint32_t addr) {
    char name[sizeof("USBBusDriver")];
    return !(addr & 0x80000000u) && guest_cstr(addr, name, sizeof name) && !strcmp(name, "USBBusDriver");
}

static uint32_t usb_bus_change(CpuState *s, int start) {
    const char *api = start ? "sceUsbStart" : "sceUsbStop";
    if (!usb_bus_name(A0) || A1 || A2)
        return hle_unmodelled_stop(api, "only USBBusDriver without arguments is supported");
    if (((s_utility_usb_loaded & USB_BUS_STARTED) != 0) == start)
        return hle_unmodelled_stop(api, "repeated bus request");
    if (start) s_utility_usb_loaded |= USB_BUS_STARTED;
    else s_utility_usb_loaded &= ~USB_BUS_STARTED;
    fprintf(stderr, "%s: USB bus %s without a cable (PSPSDK-based, not PSP-measured)\n", api,
            start ? "started" : "stopped");
    return 0;
}
static uint32_t h_UsbStart(CpuState *s) { return usb_bus_change(s, 1); }
static uint32_t h_UsbStop(CpuState *s) { return usb_bus_change(s, 0); }
static uint32_t h_UsbGetDrvState(CpuState *s) {
    if (!usb_bus_name(A0)) return hle_unmodelled_stop("sceUsbGetDrvState", "only USBBusDriver is supported");
    return (s_utility_usb_loaded & USB_BUS_STARTED) ? 1u : 2u;
}

/* PSPSDK pspusbacc.h: both queries return BUS_DRIVER_NOT_STARTED without
 * an accessory. GetInfo also checks its eight-byte user buffer. */
static uint32_t h_UsbAccGetAuthStat(CpuState *s) {
    return hle_controlled_refusal(s, 0x80243007u);
}
static uint32_t h_UsbAccGetInfo(CpuState *s) {
    if (!A0 || (A0 & 0x80000000u)) return hle_controlled_refusal(s, 0x80243002u);
    if (!sr_guest_span_writable(A0, 8u)) return hle_unmodelled_stop("sceUsbAccGetInfo", "invalid buffer");
    return hle_controlled_refusal(s, 0x80243007u);
}

/* sceUtilitySavedata: real persistence on a virtual memory stick (src/rt/savedata.c). */
uint32_t sr_savedata_execute_sized(uint32_t param, uint32_t size);
int sr_savedata_list_rows(uint32_t param, uint32_t size, uint32_t *mode_out, SaveListEntry *out,
                          int max, int *focus_out);
uint32_t sr_savedata_execute_list_choice(uint32_t param, uint32_t size, const char *name);

/* ---- the dialogs a person answers in the game window (#3389, dialog_ui.h) --------------------
 * A message dialog or a savedata list waits on a person only when the presenter says one is at
 * a visible window and it can draw the dialog (gui_dialog_host). Otherwise, in a hidden,
 * headless or automated run, every dialog keeps the answer it had before there was a UI, at its
 * first Update, so no test or route waits. The overlay's own host flag follows that answer.
 *
 * Whether a dialog opens and what ends it are the host's answers, so they go through the replay
 * module (replay_checkpoint.h): a recording keeps them, and a replay is served them and opens
 * no window. */
static int s_dialog_draw_failed;   /* the window could not draw the last dialog asked about */

static int dialog_ui_host_live(void) {
    const int host = !sr_dialog_ui_draw_failed() && gui_dialog_host() != 0;
    sr_msgdialog_overlay_set_host(host);
    if (host) return SR_DIALOG_HOST_SHOWN;
    return sr_dialog_ui_draw_failed() ? SR_DIALOG_HOST_FAILED : SR_DIALOG_HOST_NONE;
}

static int dialog_ui_host(void) {
    const int host = sr_replay_dialog_host(dialog_ui_host_live);
    s_dialog_draw_failed = host == SR_DIALOG_HOST_FAILED;
    return host == SR_DIALOG_HOST_SHOWN;
}

/* Open the message dialog after dialog_ui_host said there is a window for it. */
static int dialog_msg_open(const uint16_t *text, int error_mode, uint32_t error_code, uint32_t options,
                           int no_cancel) {
    return sr_replay_dialog_opened(sr_replay_dialog_served() ||
                                   sr_dialog_ui_msg_open(text, error_mode, error_code, options, no_cancel));
}

static int dialog_msg_poll_live(char *name, int cap) {
    (void)name;
    (void)cap;
    const int answer = sr_msgdialog_overlay_poll();
    if (answer) return answer;
    if (sr_msgdialog_overlay_active()) return SR_DIALOG_PENDING;
    return sr_dialog_ui_draw_failed() ? SR_DIALOG_LOST : SR_DIALOG_GONE;
}

static int dialog_list_poll_live(char *name, int cap) {
    const int answer = sr_savelist_overlay_poll(name, cap);
    if (answer) return answer;
    if (sr_savelist_overlay_active()) return SR_DIALOG_PENDING;
    return sr_dialog_ui_draw_failed() ? SR_DIALOG_LOST : SR_DIALOG_GONE;
}

/* The open dialog's answer: SR_DIALOG_PENDING, 1 or 2 as the overlays give it, or 0 when it
 * closed without one. */
static int dialog_poll(char *name, int cap, SrReplayDialogLive live) {
    const int answer = sr_replay_dialog_poll(name, cap, live);
    if (answer != SR_DIALOG_LOST) return answer;
    s_dialog_draw_failed = 1;
    return 0;
}

/* One utility dialog slot (#1386). Savedata, message, netconf, gamedata-install, game-sharing
 * and the OSK share it: only one utility dialog runs at a time. InitStart takes the slot only
 * while the dialog holding it is back at NONE, and the type that took it keeps it after it
 * winds down, so that type's own GetStatus then reports NONE (0) rather than WRONG_TYPE: a
 * game spinning "while (sceUtilityOskGetStatus() != 0)" after name entry would otherwise wait
 * forever. A call for any other type returns WRONG_TYPE (0x80110005), the OSK's PSP-measured
 * result with no keyboard (#363). With no dialog ever started, a PSP-3000 6.61 answers it to
 * every GetStatus, Update and ShutdownStart of savedata, the message dialog, netconf, gamedata
 * install and game sharing too (PSP-HLE-UTILITY-NONE-001, 2026-11-04). An
 * InitStart while the holder is still active returns INVALID_STATUS (0x80110001) and changes
 * nothing: the code the #1386 contract names, and the OSK's measured code for a call in the
 * wrong state. What a PSP returns for a second InitStart is UNMEASURED (the 2026-11-12 captures
 * started one dialog at a time), so the slot fails closed rather than let a new dialog replace
 * one that is still running. */
#define SCE_ERROR_UTILITY_INVALID_STATUS 0x80110001u
#define SCE_ERROR_UTILITY_WRONG_TYPE     0x80110005u
static int utility_slot_active_locked(void);    /* fwd: asks the holder's own state machine */
/* The vblank count when the holder's start-up (InitStart) or shutdown (ShutdownStart) began.
 * The install takes several frames (utility_slot_settle_locked).
 * One value serves every type, as only the slot's holder has a step in progress. Written under
 * dialog_lock. */
static uint32_t s_utility_step_vcount;
/* The web browser's notice in the window gives way to a dialog that starts, whatever its kind
 * (h_HtmlViewerInit). The browser is outside the slot, so one can start beside it, and the window
 * shows one thing: with the notice still there a save list would not open, and the game would
 * save over the row it marked as if nobody were at the window. Every InitStart that took the slot
 * calls it. */
static void html_viewer_notice_gives_way(void);
/* Take the slot for `type`, or refuse while its holder is active. Caller holds dialog_lock. */
static uint32_t utility_slot_claim_locked(int type) {
    if (utility_slot_active_locked()) {
        if (getenv("SR_DLGLOG"))
            fprintf(stderr, "utility InitStart (type %d) refused: type %d holds the active slot\n",
                    type, s_utility_slot);
        return SCE_ERROR_UTILITY_INVALID_STATUS;
    }
    s_utility_slot = type;
    return 0;
}
/* A busy slot is reported before the parameter block is looked at: on a PSP a game-sharing
 * InitStart with a bad size returns INVALID_STATUS while a savedata dialog is starting, and
 * INVALID_PARAM_SIZE once nothing is active (PSPAutotests tests/utility/dialog/status.expected,
 * hrydgard/pspautotests master). A refused block never takes the slot: every type still reports
 * WRONG_TYPE after it. Measured for game sharing; the other dialogs share the one slot and are
 * checked in the same order (UNMEASURED for them). */
int utility_slot_busy(void) {
    dialog_lock();
    const int busy = utility_slot_active_locked();
    dialog_unlock();
    return busy;
}
/* The block's first word is its size, one of `count` versioned sizes; the whole block must be
 * readable and writable (PSPAutotests tests/utility/dialog/sizes.expected).
 *
 * Nested ranges, per dialog (#1386): the common result word (+0x1c) and the message dialog's
 * buttonPressed (+0x240, only from the 0x244 version on) lie inside the block this proves, and
 * so do the install outputs through +0x587 (+0x597 for the longer block).
 * None writes through a pointer out of the block. Netconf reads its ad hoc
 * parameter's group name through one, a span it checks first (netconf_begin). The savedata
 * operation does follow pointers (its buffers, lists and size info) and checks each as a
 * complete span before it writes (src/rt/savedata.c). The OSK's field array and strings are
 * checked in osk_collect. */
static int utility_param_size_ok(uint32_t param, const uint32_t *sizes, size_t count) {
    if (!param || !sr_guest_span_readable(param, 4u)) return 0;
    const uint32_t size = MEM_R32(param);
    for (size_t i = 0; i < count; i++)
        if (size && size == sizes[i])
            return sr_guest_span_readable(param, size) && sr_guest_span_writable(param, size);
    return 0;
}
/* InitStart and the state reader accept the same parameter versions. */
static const uint32_t dialog_sizes[][3] = {
    [UTILITY_SLOT_SAVEDATA] = {0x5c8u, 0x5dcu, 0x600u},
    [UTILITY_SLOT_MSG] = {0x23cu, 0x244u, 0x2c4u},
    [UTILITY_SLOT_NETCONF] = {0x38u, 0x40u, 0x44u},
    [UTILITY_SLOT_GAMEDATA] = {0x590u, 0x598u},
    [UTILITY_SLOT_GAMESHARING] = {0x50u, 0x54u, 0x64u},
};

uint32_t s_dlg_param = 0, s_dlg_param_size = 0, s_dlg_result = 0, s_dlg_generation = 0;
unsigned s_dlg_work_started, s_dlg_work_done;
/* The savedata dialog's list is open in the window and the person's answer has not been taken
 * yet: the dialog stays RUNNING and its operation has not run. It is cleared, under the lock,
 * by the Update that takes the answer, before the operation runs: a chosen SAVE can hand the
 * CPU to a stronger thread (savedata_preempt_point), and that thread's Update must find a
 * dialog whose work is in flight, not a list to poll again. Written under dialog_lock. */
static unsigned s_dlg_list_waiting;     /* mode of the open list, or zero */
static SaveListEntry s_dlg_list_rows[SAVELIST_ROWS_MAX];

/* Open the in-window list for a LISTLOAD, LISTSAVE, LISTDELETE or LISTALLDELETE dialog. Returns
 * SAVEDATA_LIST_OPEN, with the dialog's mode in *shown, when a person can now choose a row;
 * SAVEDATA_LIST_NONE when the operation should run as it always has (no person, no list, no row:
 * sr_savedata_list_rows); and SAVEDATA_LIST_UNSEEN when a person is there but the host cannot show
 * them the list (the window or device draws no dialogs, or drawing failed): nobody chose a row, so
 * the dialog is cancelled and nothing is loaded, saved or deleted on the row the cursor starts on.
 * *shown is zero unless a list opened. */
enum { SAVEDATA_LIST_NONE = 0, SAVEDATA_LIST_OPEN, SAVEDATA_LIST_UNSEEN };
static int savedata_list_open(uint32_t param, uint32_t size, unsigned *shown) {
    uint32_t mode = 0;
    int focus = 0;
    *shown = 0u;
    if (!dialog_ui_host()) {
        if (!s_dialog_draw_failed) return SAVEDATA_LIST_NONE;
        return sr_savedata_list_rows(param, size, &mode, s_dlg_list_rows, SAVELIST_ROWS_MAX, &focus) > 0
                   ? SAVEDATA_LIST_UNSEEN : SAVEDATA_LIST_NONE;
    }
    const int count = sr_savedata_list_rows(param, size, &mode, s_dlg_list_rows, SAVELIST_ROWS_MAX,
                                            &focus);
    if (count <= 0) return sr_replay_dialog_opened(0);
    const SaveListMode list_mode = mode == 4u ? SAVELIST_MODE_LOAD
                                 : mode == 5u ? SAVELIST_MODE_SAVE : SAVELIST_MODE_DELETE;
    const int opened = sr_replay_dialog_opened(
        sr_replay_dialog_served() || sr_savelist_overlay_open_request(list_mode, s_dlg_list_rows, count, focus));
    if (opened) *shown = mode;
    return opened;
}
static uint32_t h_SavedataInitStart(CpuState *s) {
    /* The block's first word is its size: the 0x5c8, 0x5dc and 0x600-byte versions are
     * accepted and any other size is refused (pspautotests e2d098fc), after the busy check. */
    if (utility_slot_busy()) return SCE_ERROR_UTILITY_INVALID_STATUS;
    if (!utility_param_size_ok(A0, dialog_sizes[UTILITY_SLOT_SAVEDATA], 3)) return 0x80110004u;
    const uint32_t size = MEM_R32(A0);
    dialog_lock();
    const uint32_t claim = utility_slot_claim_locked(UTILITY_SLOT_SAVEDATA);
    if (claim) {
        dialog_unlock();
        return claim;
    }
    s_dlg_param = A0; s_dlg_param_size = size; s_dlg_status = 1;
    s_utility_step_vcount = sr_display_vcount();
    s_dlg_work_started = s_dlg_work_done = 0;
    s_dlg_list_waiting = 0;
    s_dlg_generation++;
    s_dlg_result = 0;
    MEM_W32(A0 + 0x1c, 0);
    dialog_unlock();
    sr_replay_dialog_abandon(sr_savelist_overlay_abandon);   /* the slot was free: a list still open is nobody's */
    html_viewer_notice_gives_way();
    if (getenv("SR_DLGLOG")) { static int n=0; fprintf(stderr, "** SavedataInitStart #%d **\n", ++n);
        uint32_t p = A0;
        char gn[16], sn[24];
        if (!guest_cstr(p+0x3c, gn, sizeof(gn))) gn[0] = '\0';
        if (!guest_cstr(p+0x4c, sn, sizeof(sn))) sn[0] = '\0';
        nk_guest_log("SavedataInitStart param=0x%08x size=%u mode=%d gameName='%s' saveName='%s' result=0x%08x\n",
            p, MEM_R32(p+0), (int)MEM_R32(p+0x30), gn, sn, s_dlg_result);
    }
    return 0;
}
static uint32_t h_DlgGetStatus(CpuState *s) {
    (void)s;
    dialog_lock();
    if (s_utility_slot != UTILITY_SLOT_SAVEDATA) {
        dialog_unlock();
        return SCE_ERROR_UTILITY_WRONG_TYPE;
    }
    utility_slot_settle_locked();
    const int ret = s_dlg_status;
    if (getenv("SR_DLGLOG")) {                            /* log transitions only (unbounded) */
        static int last = -1;
        if (ret != last) {
            fprintf(stderr, "DlgGetStatus: status=%d (result=0x%08x)\n", ret, s_dlg_result);
            last = ret;
        }
    }
    dialog_unlock();
    return (uint32_t)ret;
}
/* The saves claims record (#2744) names a game only for a save it wrote: the gameName
 * (char[13] at +0x3c) of a mode that writes (+0x30: AUTOSAVE 1, SAVE 3, LISTSAVE 5,
 * MAKEDATASECURE 13, MAKEDATA 14, WRITEDATASECURE 17, WRITEDATA 18, as savedata.c's SD_*
 * modes), and only when the write succeeded. A game that only reads, lists or sizes
 * another game's save never becomes its owner, so Remove with saves never deletes it
 * (#3375 review finding 11). Both fields lie inside the block InitStart proved; the caller
 * reads them before the call, whether it runs now or from the person's choice on the list,
 * and recording never changes the call's result. Fills `game_name` and returns whether the
 * mode writes. */
static bool savedata_claims_name(uint32_t param, char game_name[14]) {
    const uint32_t mode = MEM_R32(param + 0x30u);
    size_t length = 0u;
    while (length < 13u && (game_name[length] = (char)MEM_R8(param + 0x3cu + length)) != '\0')
        length++;
    game_name[length] = '\0';
    return mode == 1u || mode == 3u || mode == 5u || mode == 13u || mode == 14u || mode == 17u ||
           mode == 18u;
}
static uint32_t h_SavedataUpdate(CpuState *s) {
    (void)s;
    uint32_t param = 0, size = 0, generation = 0;
    int list_poll = 0;                     /* the in-window list is open: poll the person */
    dialog_lock();
    if (s_utility_slot != UTILITY_SLOT_SAVEDATA) {
        dialog_unlock();
        return SCE_ERROR_UTILITY_WRONG_TYPE;
    }
    utility_slot_settle_locked();
    if (s_dlg_status == 0 || s_dlg_status == 1) { /* NONE and INIT reject Update (#1386) */
        dialog_unlock();
        return SCE_ERROR_UTILITY_INVALID_STATUS;
    }
    if (s_dlg_status == 2 && !s_dlg_work_started) {
        s_dlg_work_started = 1;
        param = s_dlg_param;
        size = s_dlg_param_size;
        generation = s_dlg_generation;
    } else if (s_dlg_status == 2 && s_dlg_list_waiting) {
        /* The list a person is choosing from keeps the dialog RUNNING; each Update polls the
         * choice (#3389). */
        param = s_dlg_param;
        size = s_dlg_param_size;
        generation = s_dlg_generation;
        list_poll = 1;
    } else if (s_dlg_status == 2 && s_dlg_work_done) {
        /* The work completed: FINISHED on the next Update. The Update count is a model and
         * UNMEASURED: the 2026-11-12 captures (mode 22 GETSIZE on a save that does not exist,
         * not acceptance-eligible) record 4 Updates in two runs and 116 in a third on boot 204,
         * and the same shape on boot 206, each run ending with the common result 0x80110327, the
         * value src/rt/savedata.c writes for that mode. */
        s_dlg_status = 3;
        if (s_dlg_param) MEM_W32(s_dlg_param + 0x1c, s_dlg_result);
        if (getenv("SR_DLGLOG")) fprintf(stderr, "SavedataUpdate: FINISHED result=0x%08x written to 0x%08x\n",
                                         s_dlg_result, s_dlg_param + 0x1c);
    }
    dialog_unlock();
    if (param && list_poll) {
        char name[SAVELIST_NAME_MAX];
        const int answer = dialog_poll(name, (int)sizeof(name), dialog_list_poll_live);
        if (answer == SR_DIALOG_PENDING) return 0;      /* still choosing */
        dialog_lock();
        const unsigned mode = generation == s_dlg_generation ? s_dlg_list_waiting : 0u;
        if (mode) s_dlg_list_waiting = 0;
        dialog_unlock();
        if (!mode) return 0;
        /* The row the person chose, with any overwrite or delete confirmed on the list, carried
         * out from the list as it was opened (savedata.c). An already-open list that went away
         * without an answer (for example, abandoned after a dialog draw failure, #3507) finishes
         * as CANCELLED (result 1) so nothing is loaded, saved or deleted that nobody chose. A
         * fresh list a person cannot be shown is cancelled the same way below; only a run with
         * nobody there (sr_savedata_execute_sized) acts on the focused row. */
        char game_name[14];
        const bool writes = answer == 1 && savedata_claims_name(param, game_name);
        const uint32_t result = sr_savedata_execute_list_choice(param, size, answer == 1 ? name : NULL);
        if (writes && result == 0u) sr_saves_claims_game_name(game_name);
        /* Mode 7 returns to a fresh list after each confirmed delete. Circle cancels and
         * deleting the last save finishes the operation. PSP results are UNMEASURED. */
        unsigned reopened = 0u;
        if (mode == 7u && result == 0u) (void)savedata_list_open(param, size, &reopened);
        dialog_lock();
        if (generation == s_dlg_generation) {
            s_dlg_result = result;
            s_dlg_list_waiting = reopened;
            s_dlg_work_done = !reopened;
        }
        dialog_unlock();
        return 0;
    }
    if (param) {
        /* A list-mode dialog with a person at the window: the list opens and the operation
         * waits for their choice. Any other dialog runs its operation now. */
        unsigned mode = 0u;
        const int list = savedata_list_open(param, size, &mode);
        if (list == SAVEDATA_LIST_OPEN) {
            dialog_lock();
            if (generation == s_dlg_generation) s_dlg_list_waiting = mode;
            dialog_unlock();
            return 0;
        }
        char game_name[14];
        const bool writes = list == SAVEDATA_LIST_NONE && savedata_claims_name(param, game_name);
        uint32_t result;
        if (list == SAVEDATA_LIST_UNSEEN) {
            /* The result a game gets when the player backs out of the list (CANCELLED, as
             * Circle gives above). */
            fprintf(stderr, "sceUtilitySavedata: the window could not show the save list; cancelled, "
                            "nothing loaded, saved or deleted\n");
            result = sr_savedata_execute_list_choice(param, size, NULL);
        } else {
            result = sr_savedata_execute_sized(param, size);
        }
        if (writes && result == 0u) sr_saves_claims_game_name(game_name);
        dialog_lock();
        if (generation == s_dlg_generation) {
            s_dlg_result = result;
            s_dlg_work_done = 1;
        }
        dialog_unlock();
    }
    return 0;
}
/* A savedata shutdown ends on a priority-0x20 thread, whatever the dialog's own thread
 * priorities (PSPAutotests tests/utility/savedata/shutdownstatus.expected, SIZES on a save
 * that exists and on one that does not): a caller at 0x20 keeps the CPU, so its next GetStatus
 * reports SHUTDOWN and a later one NONE, while a caller at 0x21-0x24 or 0x6F is preempted until
 * the shutdown is over and sees only NONE. Such a caller can therefore start the next dialog
 * straight after ShutdownStart. A caller better than 0x20 is UNMEASURED and sees SHUTDOWN, as
 * one at 0x20 does. Only a shutdown from FINISHED is accepted: ShutdownStart during INIT or
 * RUNNING returns INVALID_STATUS and changes nothing (utility_shutdown_refused). */
#define UTILITY_SAVEDATA_SHUTDOWN_PRIORITY 0x20
/* ShutdownStart outside FINISHED (#1386). A message dialog refuses it during INIT and while
 * RUNNING with INVALID_STATUS (PSPAutotests tests/utility/dialog/status.expected, measured).
 * PSP-3000 captures only (docs/HARDWARE_ORACLE.md, PSP-HLE-UTILITY-DIALOG-001 and -002):
 * while RUNNING, savedata and netconf on boot 204, savedata and gamedata install on boot 206
 * and Game Sharing on boot 211 returned 0x80110001. On boot 276 netconf ShutdownStart never
 * returned and the PSP powered itself off. The runtime uses the message dialog's refusal for
 * all four types while RUNNING and during INIT (unmeasured). Netconf and Game Sharing refuse
 * ShutdownStart at SHUTDOWN and NONE and accept it at FINISHED (measured, -003 and -004).
 * Caller holds dialog_lock. */
static int utility_shutdown_refused(int type, int status, uint32_t generation) {
    if (status == 0 || status == 4) return 1;  /* at NONE, and again once shutdown has begun */
    if (status == 3) return 0;                 /* FINISHED */
    /* The message dialog's refusal is measured. For the other types it is UNMEASURED or captured
     * only, and a game that ignores it and waits for NONE without calling Update would wait for
     * ever, so it is named on stderr, once per dialog. */
    static uint32_t named[UTILITY_SLOT_GAMESHARING + 1];
    const int unmeasured = type != UTILITY_SLOT_MSG;
    const int once = unmeasured && type >= 0 && type <= UTILITY_SLOT_GAMESHARING &&
                     named[type] != generation;
    if (once) named[type] = generation;
    if (once || getenv("SR_DLGLOG"))
        fprintf(stderr, "utility ShutdownStart (type %d) refused in %s: INVALID_STATUS%s\n", type,
                status == 1 ? "INIT" : "RUNNING",
                unmeasured ? " (UNMEASURED for this type and state, or captured only, "
                             "PSP-HLE-UTILITY-DIALOG-001; the dialog keeps running until Update "
                             "finishes it)" : "");
    return 1;
}
static uint32_t h_DlgShutdown(CpuState *s) {
    (void)s;
    const int caller_priority = sched_current_priority();
    dialog_lock();
    if (s_utility_slot != UTILITY_SLOT_SAVEDATA) {
        dialog_unlock();
        return SCE_ERROR_UTILITY_WRONG_TYPE;
    }
    utility_slot_settle_locked();
    /* PSPAutotests tests/utility/dialog/status.expected: repeated shutdown and
     * shutdown after NONE return INVALID_STATUS; so do INIT and RUNNING (utility_shutdown_refused). */
    if (utility_shutdown_refused(UTILITY_SLOT_SAVEDATA, s_dlg_status, s_dlg_generation)) {
        dialog_unlock();
        return SCE_ERROR_UTILITY_INVALID_STATUS;
    }
    if (caller_priority > UTILITY_SAVEDATA_SHUTDOWN_PRIORITY)  /* FINISHED, the only state left */
        s_dlg_status = 0;                /* the shutdown ran before the caller got the CPU back */
    else {
        s_dlg_status = 4;                /* NONE on the next vblank (utility_slot_settle_locked) */
        s_utility_step_vcount = sr_display_vcount();
    }
    dialog_unlock();
    if (getenv("SR_DLGLOG")) fprintf(stderr, "DlgShutdownStart\n");
    return 0;
}
/* The common-block result an aborted dialog finishes with (see utility_dialog_abort): UNMEASURED.
 * The name and number are from PPSSPP's Core/Dialog/PSPDialog.h. */
#define UTILITY_DIALOG_RESULT_ABORT 2u
/* The first Update that finishes an aborted message dialog (see utility_dialog_abort). */
#define MSG_DIALOG_ABORT_UPDATE 8u
/* The common-block result of a dialog that ended without an answer (PSPSDK
 * PSP_UTILITY_DIALOG_RESULT_CANCEL). The OSK writes it for a parameter block it cannot use
 * (osk_collect); that a PSP answers such a block this way is UNMEASURED. */
#define UTILITY_DIALOG_RESULT_CANCEL 1u
enum {  /* a dialog's kind is the slot type it claims */
    UTILITY_MSG = UTILITY_SLOT_MSG, UTILITY_NETCONF = UTILITY_SLOT_NETCONF,
    UTILITY_GAMEDATA = UTILITY_SLOT_GAMEDATA, UTILITY_GAMESHARING = UTILITY_SLOT_GAMESHARING
};
UtilityDialog s_msg_dialog = {.kind = UTILITY_MSG};
UtilityDialog s_net_dialog = {.kind = UTILITY_NETCONF};
UtilityDialog s_gamedata_dialog = {.kind = UTILITY_GAMEDATA};
UtilityDialog s_sharing_dialog = {.kind = UTILITY_GAMESHARING};

/* `param` has passed its type's size check, which follows the busy check (utility_slot_busy). */
static uint32_t utility_dialog_init(UtilityDialog *d, uint32_t param) {
    if (!param) return 0x80110004u; /* SCE_ERROR_UTILITY_INVALID_PARAM */
    dialog_lock();
    const uint32_t claim = utility_slot_claim_locked((int)d->kind);
    if (claim) {
        dialog_unlock();
        return claim;
    }
    if (d->kind == UTILITY_GAMEDATA) hle_gamedata_reset_locked();
    d->param = param;
    d->param_size = MEM_R32(param);      /* the version the caller's size check just proved */
    d->result = 0;
    d->default_answer = 0;
    d->generation++;
    d->status = 1;
    d->work_started = d->work_done = d->aborted = d->updates = d->adhoc_pending = 0;
    s_utility_step_vcount = sr_display_vcount();
    if (d->kind == UTILITY_GAMEDATA) {
        if (MEM_R32(param + 0x30) <= 1u) MEM_W32(param + 0x55c, 0);
    } else MEM_W32(param + 0x1c, 0);
    dialog_unlock();
    html_viewer_notice_gives_way();
    return 0;
}
/* With nobody at a visible window (a hidden, headless or automated run), the runtime presses
 * the button the cursor starts on, as if the person pressed Cross. PSPSDK
 * psputility_msgdialog.h: options bit 0x10 asks for
 * YES/NO buttons and bit 0x100 puts the cursor on NO; buttonPressed reads 1 for YES (and OK) and
 * 2 for NO. A "delete this save? (default No)" prompt is therefore answered No, never Yes. */
#define MSG_DIALOG_OPTION_YESNO      0x10u
#define MSG_DIALOG_OPTION_DEFAULT_NO 0x100u
static uint32_t msg_dialog_default_answer(uint32_t options) {
    const int no = (options & MSG_DIALOG_OPTION_YESNO) && (options & MSG_DIALOG_OPTION_DEFAULT_NO);
    fprintf(stderr, "sceUtilityMsgDialog: nobody at the window to answer; the answer will be %s, "
            "the default button (options 0x%08" PRIx32 ")\n", no ? "NO" : "YES/OK", options);
    return no ? 2u : 1u;
}

/* The message as UTF-16 units for the in-window dialog (msgdialog_overlay.h). PSPSDK
 * psputility_msgdialog.h declares `char message[512]` between errorValue (+0x38) and options
 * (+0x23c), so the field is [+0x3c, +0x23c) and a message with no terminator ends at the
 * field's end, never in the options word after it (the bound is Alessio Giacobbe's, pataport
 * 8c47d59a, set there for its own reader). Reading the bytes as UTF-8 is a project choice, UNMEASURED on a PSP: the
 * SDK says only `char`. A byte sequence that is not UTF-8, or that the field's end cuts short,
 * reads as U+FFFD. `max` units with the terminator. */
#define MSG_DIALOG_MESSAGE_AT    0x3cu
#define MSG_DIALOG_MESSAGE_BYTES 0x200u
static void dialog_read_text(uint32_t addr, uint32_t bytes, uint16_t *out, int max) {
    int n = 0;
    uint32_t i = 0;
    while (i < bytes && n < max - 1) {
        const uint32_t c = MEM_R8(addr + i);
        if (!c) break;
        uint32_t more = c < 0x80u ? 0u : (c & 0xE0u) == 0xC0u ? 1u
                      : (c & 0xF0u) == 0xE0u ? 2u : (c & 0xF8u) == 0xF0u ? 3u : 4u;
        uint32_t cp = more == 0u ? c : more == 1u ? (c & 0x1Fu) : more == 2u ? (c & 0x0Fu) : (c & 0x07u);
        int whole = more != 4u && more < bytes - i;
        for (uint32_t j = 1; whole && j <= more; j++) {
            const uint32_t t = MEM_R8(addr + i + j);
            if ((t & 0xC0u) != 0x80u) whole = 0;
            else cp = (cp << 6) | (t & 0x3Fu);
        }
        if (!whole || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
            cp = 0xFFFDu;
            more = 0u;                               /* resume at the next byte */
        }
        if (cp >= 0x10000u) {
            if (n + 2 > max - 1) break;
            out[n++] = (uint16_t)(0xD800u | ((cp - 0x10000u) >> 10));
            out[n++] = (uint16_t)(0xDC00u | ((cp - 0x10000u) & 0x3FFu));
        } else {
            out[n++] = (uint16_t)cp;
        }
        i += more + 1u;
    }
    out[n] = 0;
}

/* Open the in-window dialog for this message. Returns 1 when a person can now answer it. The
 * block is the size InitStart proved: a V1 block has no options word, so it is an OK dialog.
 * PSPSDK psputility_msgdialog.h: mode at +0x34 with PSP_UTILITY_MSGDIALOG_MODE_ERROR 0, and
 * errorValue at +0x38; showing the code as "Game error 0x..." is a project choice (what a PSP
 * shows for an error code is UNMEASURED). Which button Circle answers is the overlay's choice
 * too (msgdialog_overlay.c, from pataport: No on a yes/no dialog, nothing on an OK dialog),
 * UNMEASURED on a PSP; the SDK also names a BACK answer (3) that this model never writes.
 *
 * Option bit 0x80 on a V3 block takes Circle away, so the person must choose a button.
 * PPSSPP-derived, not PSP-measured: PPSSPP 9e430c9729d2c0db6aeb0563d662a6f2c5a7a209,
 * Core/Dialog/PSPMsgDialog.cpp PSPMsgDialog::Init (SCE_UTILITY_MSGDIALOG_OPTION_NOCANCEL, read
 * only for SCE_UTILITY_MSGDIALOG_SIZE_V3). Its first use is logged once per run. */
#define MSG_DIALOG_OPTION_NOCANCEL 0x80u
static int msg_dialog_no_cancel(uint32_t param_size, uint32_t options) {
    return param_size == 0x2c4u && (options & MSG_DIALOG_OPTION_NOCANCEL) != 0u;
}

/* The answer of a dialog the window did not show. Where a person sits at a window that cannot draw
 * it, a question gets No, whatever button the game put the cursor on and whether or not it takes
 * Circle: nobody saw it, so nobody said Yes (#3714, #5899). No is a button of every such dialog.
 * That it is the answer is a host fallback, UNMEASURED on a PSP. The log names the question. */
static uint32_t msg_dialog_unshown_answer(uint32_t param) {
    const uint32_t options = MEM_R32(param + 0x23c);
    if (s_dialog_draw_failed && (options & MSG_DIALOG_OPTION_YESNO)) {
        char question[MSG_DIALOG_MESSAGE_BYTES + 1u];
        uint32_t n = 0;
        for (; n < MSG_DIALOG_MESSAGE_BYTES; n++) {
            const uint8_t c = MEM_R8(param + MSG_DIALOG_MESSAGE_AT + n);
            if (!c) break;
            question[n] = c < 0x20u || c == 0x7fu ? ' ' : (char)c;
        }
        question[n] = '\0';
        nk_guest_log("sceUtilityMsgDialog: the window could not show the question \"%s\"; the answer "
                     "will be NO (UNMEASURED)\n", question);
        return 2u;
    }
    return msg_dialog_default_answer(options);
}

static int msg_dialog_open_session(uint32_t param, uint32_t param_size) {
    uint16_t text[MSGDIALOG_TEXT_MAX];
    if (!dialog_ui_host()) return 0;
    const uint32_t options = param_size >= 0x244u ? MEM_R32(param + 0x23c) : 0u;
    const int error_mode = MEM_R32(param + 0x34) == 0u;
    const int no_cancel = msg_dialog_no_cancel(param_size, options);
    if (no_cancel) {
        static int s_no_cancel_logged;
        if (!s_no_cancel_logged) {
            s_no_cancel_logged = 1;
            fprintf(stderr, "sceUtilityMsgDialog: option 0x80 on a 708-byte block: Circle does not "
                            "cancel this dialog (PPSSPP-derived, not PSP-measured)\n");
        }
    }
    dialog_read_text(param + MSG_DIALOG_MESSAGE_AT, MSG_DIALOG_MESSAGE_BYTES, text, MSGDIALOG_TEXT_MAX);
    if (getenv("SR_DLGLOG"))
        fprintf(stderr, "MsgDialog: open in the window: type=%" PRIu32 " error=0x%08" PRIx32
                " options=0x%08" PRIx32 "\n", MEM_R32(param + 0x34), MEM_R32(param + 0x38), options);
    return dialog_msg_open(text, error_mode, MEM_R32(param + 0x38), options, no_cancel);
}

/* Unrecognized requests keep the named refusal. */
static const char k_gamedata_notice[] = NK_UI_STR(RUNTIME_DIALOG_INSTALL);
static int gamedata_install_decline(void) {
    uint16_t text[MSGDIALOG_TEXT_MAX];
    size_t n = 0;
    for (; k_gamedata_notice[n] && n + 1u < MSGDIALOG_TEXT_MAX; n++)
        text[n] = (uint16_t)(unsigned char)k_gamedata_notice[n];
    text[n] = 0;
    const int host = dialog_ui_host();
    const int shown = host && dialog_msg_open(text, 0, 0u, 0u, 0);
    fprintf(stderr, "GAMEDATA_INSTALL_UNMEASURED: sceUtilityGamedataInstallUpdate declined the "
            "install of PSP_GAME/INSDIR to the Memory Stick: nothing was copied and the dialog "
            "finishes CANCELLED (result %u), so the game is told the install was cancelled; %s "
            "(#3387)\n", (unsigned)UTILITY_DIALOG_RESULT_CANCEL,
            shown ? "the window tells the player"
            : host ? "the window could not open the notice (another dialog is open), no notice shown"
                   : "nobody at the window to tell, no notice shown");
    return shown;
}

/* #3387, PSP-3000 6.61 (comment 8195154905). The INSDIR route was reported by
 * pataport (Alessio Giacobbe, 6d8eae1a). The PSP copied about 2.1 MB/s.
 * Model one 32 KiB cluster per Update and estimate the time left at 60 Updates/s. */
#define INSTALL_SOURCE "disc0:/PSP_GAME/INSDIR"
#define INSTALL_ACCESS_UNMEASURED 0x80110385u
#define INSTALL_FULL_UNMEASURED   0x80110383u
uint32_t sr_savedata_install_begin(uint32_t param, const IsoDirEntry *files, unsigned count,
                                   char game[17], int (*read_disc)(uint32_t, uint32_t, void *, uint32_t));
uint32_t sr_savedata_install_write(const uint8_t *bytes, uint32_t n);

static struct {
    enum { INSTALL_START, INSTALL_ASK, INSTALL_COPY, INSTALL_CLOSE, INSTALL_ABORT } phase;
    IsoDirEntry files[99]; /* savedata file list capacity */
    char game[17];
    unsigned count, index;
    uint32_t offset, aborted_at;
    uint64_t total, copied;
    int visible;
} s_gdi;

void hle_gamedata_reset_locked(void) {
    sr_savedata_install_cancel();
    memset(&s_gdi, 0, sizeof(s_gdi));
}

static uint32_t gamedata_begin(uint32_t p) {
    IsoDirEntry file;
    int listed;
    while ((listed = iso_list(INSTALL_SOURCE, s_gdi.count, &file)) == 1) {
        if (file.is_dir || file.is_symlink || file.incomplete ||
            s_gdi.count == sizeof(s_gdi.files) / sizeof(s_gdi.files[0]))
            return INSTALL_ACCESS_UNMEASURED;
        char path[sizeof(INSTALL_SOURCE) + sizeof(file.name)];
        snprintf(path, sizeof(path), INSTALL_SOURCE "/%s", file.name);
        uint32_t size;
        /* iso_list gives a physical sector. A split file needs its lookup token. */
        if (iso_lookup(path, &file.lba, &size) || file.size != size) return INSTALL_ACCESS_UNMEASURED;
        s_gdi.files[s_gdi.count++] = file;
        s_gdi.total += size;
    }
    if (listed || !s_gdi.total) return INSTALL_ACCESS_UNMEASURED;
    return sr_savedata_install_begin(p, s_gdi.files, s_gdi.count, s_gdi.game, iso_read);
}

static uint32_t gamedata_copy(uint32_t p, uint32_t size) {
    static uint8_t buf[32768];
    IsoDirEntry *file = &s_gdi.files[s_gdi.index];
    uint32_t n = file->size - s_gdi.offset;
    if (n > sizeof(buf)) n = sizeof(buf);
    if (n && iso_read(file->lba, s_gdi.offset, buf, n) != (int)n) return INSTALL_ACCESS_UNMEASURED;
    uint32_t error = sr_savedata_install_write(buf, n);
    if (error) return error;
    s_gdi.copied += n;
    s_gdi.offset += n;
    if (s_gdi.offset == file->size) {
        s_gdi.index++;
        s_gdi.offset = 0;
    }
    uint64_t left = s_gdi.total - s_gdi.copied;
    uint64_t us = left * 1000000u / (60u * sizeof(buf));
    uint32_t percent = (uint32_t)(100u * s_gdi.copied / s_gdi.total);
    if (s_gdi.index == s_gdi.count) {
        if (size == 0x598u) MEM_W32(p + 0x594, s_gdi.count);
        sr_saves_claims_game_name(s_gdi.game);
        fprintf(stderr, "sceUtilityGamedataInstall: finished with %u files. Generated PARAM.SFO lacks PSP hashes.\n", s_gdi.count);
    } else if (percent == 100) percent = 99; /* empty files still to publish */
    MEM_W32(p + 0x55c, percent);
    MEM_W32(p + 0x560, (uint32_t)us);
    MEM_W32(p + 0x564, (uint32_t)(us >> 32));
    if (s_gdi.visible && percent < 100) {
        char line[96];
        if (us) snprintf(line, sizeof(line), NK_UI_STR(RUNTIME_DIALOG_INSTALL_PROGRESS),
                         (unsigned)percent, (unsigned)((us + 59999999u) / 60000000u));
        else snprintf(line, sizeof(line), "%u%%", (unsigned)percent);
        sr_dialog_ui_progress(line, percent);
    }
    return 0;
}

static int gamedata_window(uint32_t param, const char *words, int question) {
    uint16_t text[MSGDIALOG_TEXT_MAX] = {0};
    if (question) dialog_read_text(param + 0x58, 128, text, MSGDIALOG_TEXT_MAX);
    unsigned n = 0;
    while (text[n]) n++;
    if (n) text[n++] = '\n';
    while (*words && n + 1 < MSGDIALOG_TEXT_MAX) text[n++] = (unsigned char)*words++;
    text[n] = 0;
    return dialog_msg_open(text, 0, 0, question ? MSG_DIALOG_OPTION_YESNO : 0, 0);
}

/* Guest thread, outside dialog_lock. A window that cannot ask never consents. */
static int gamedata_step(uint32_t p, uint32_t size, uint32_t *result) {
    if (s_gdi.phase == INSTALL_START) {
        uint32_t mode = MEM_R32(p + 0x30);
        if (mode > 1 || !MEM_R8(p + 0x34)) {
            *result = UTILITY_DIALOG_RESULT_CANCEL;
            s_gdi.phase = INSTALL_CLOSE;
            return !gamedata_install_decline();
        }
        if (mode == 1) {
            if (!dialog_ui_host() || !gamedata_window(p, NK_UI_STR(RUNTIME_DIALOG_INSTALL_ASK), 1)) {
                fprintf(stderr, "sceUtilityGamedataInstall: no confirmation window. Install cancelled.\n");
                *result = UTILITY_DIALOG_RESULT_CANCEL;
                return 1;
            }
            s_gdi.phase = INSTALL_ASK;
            return 0;
        }
        s_gdi.phase = INSTALL_COPY;
    }
    if (s_gdi.phase == INSTALL_ASK || s_gdi.phase == INSTALL_CLOSE) {
        int answer = dialog_poll(NULL, 0, dialog_msg_poll_live);
        if (answer == SR_DIALOG_PENDING) return 0;
        if (s_gdi.phase == INSTALL_CLOSE) return 1;
        if (answer != 1) {
            *result = UTILITY_DIALOG_RESULT_CANCEL;
            return 1;
        }
        s_gdi.phase = INSTALL_COPY;
        s_gdi.visible = gamedata_window(p, "0%", 0);
        if (s_gdi.visible) sr_dialog_ui_progress("0%", 0);
        return 0;
    }
    if (s_gdi.phase == INSTALL_ABORT) {
        *result = UTILITY_DIALOG_RESULT_CANCEL;
        return sr_display_vcount() - s_gdi.aborted_at >= 30;
    }
    if (!s_gdi.count) *result = gamedata_begin(p);
    if (!*result) *result = gamedata_copy(p, size);
    if (!*result && s_gdi.index < s_gdi.count) return 0;
    if (*result) {
        sr_savedata_install_cancel();
        if (*result == UTILITY_DIALOG_RESULT_CANCEL) {
            if (s_gdi.visible) sr_replay_dialog_abandon(sr_msgdialog_overlay_abandon);
            s_gdi.phase = INSTALL_CLOSE;
            return !gamedata_install_decline();
        }
        fprintf(stderr, "sceUtilityGamedataInstall: %s (0x%08" PRIx32 ", UNMEASURED)\n",
                *result == INSTALL_FULL_UNMEASURED ? "MEMSTICK_FULL" : "INSDIR_ACCESS_ERROR", *result);
    }
    if (!s_gdi.visible) return 1;
    sr_replay_dialog_abandon(sr_msgdialog_overlay_abandon);
    s_gdi.phase = INSTALL_CLOSE;
    return !gamedata_window(p, *result ? NK_UI_STR(UPDATE_TITLE_INSTALL_FAILED) : NK_UI_STR(LIBRARY_DONE), 0);
}

static uint32_t h_GamedataDialogAbort(CpuState *s) {
    (void)s;
    dialog_lock();
    utility_slot_settle_locked();
    uint32_t error = s_utility_slot != UTILITY_GAMEDATA ? SCE_ERROR_UTILITY_WRONG_TYPE :
        s_gamedata_dialog.status != 2 || s_gamedata_dialog.work_done || s_gdi.phase == INSTALL_CLOSE
            ? SCE_ERROR_UTILITY_INVALID_STATUS : 0;
    dialog_unlock();
    if (error) {
        fprintf(stderr, "sceUtilityGamedataInstallAbort: wrong state (0x%08" PRIx32 ", UNMEASURED)\n", error);
        return error;
    }
    if (s_gdi.phase == INSTALL_ASK || s_gdi.visible)
        sr_replay_dialog_abandon(sr_msgdialog_overlay_abandon);
    sr_savedata_install_cancel();
    s_gdi.phase = INSTALL_ABORT;
    s_gdi.aborted_at = sr_display_vcount();
    return 0;
}

/* sceUtilityNetconf's block (PSPSDK psputility_netconf.h, pspUtilityNetconfData): the action at
 * +0x30 and the address of its ad hoc parameter at +0x34, both inside every accepted version
 * (0x38 and up). The ad hoc parameter (pspUtilityNetconfAdhoc) is the 8-byte group name, not
 * NUL-terminated when all 8 bytes are used, then a timeout word. Actions 0 to 2 are PSPSDK's
 * (CONNECTAP, DISPLAYSTATUS, CONNECT_ADHOC), 3 to 5 PPSSPP's (CONNECT_APNET_LAST, CREATE_ADHOC,
 * JOIN_ADHOC; rev 3bc60270, Core/Dialog/PSPNetconfDialog.cpp:39-44). The timeout word is not
 * used: PPSSPP at that revision ignores it as well, and what a PSP does with it is UNMEASURED
 * (Hot Shots Tennis leaves its ad hoc handler's id there, #3365). */
#define NETCONF_ACTION_OFFSET    0x30u
#define NETCONF_ADHOC_OFFSET     0x34u
#define NETCONF_ADHOC_PARAM_SIZE 12u

static const char *netconf_action_name(uint32_t action) {
    switch (action) {
    case 0u: return "access point connection";
    case 1u: return "access point status";
    case 3u: return "connection to the last access point";
    case HLE_NETCONF_ADHOC_CONNECT: return "connect";
    case HLE_NETCONF_ADHOC_CREATE: return "create";
    case HLE_NETCONF_ADHOC_JOIN: return "join";
    default: return "unknown action";
    }
}

/* The group name at `addr` (8 bytes, ended early by a NUL) as printable text, for the log. */
static void netconf_group_text(uint32_t addr, char out[9]) {
    size_t n = 0;
    if (addr && sr_guest_span_readable(addr, 8u)) {
        for (; n < 8u; n++) {
            const uint8_t c = MEM_R8(addr + (uint32_t)n);
            if (c == 0u) break;
            out[n] = c >= 0x20u && c < 0x7fu ? (char)c : '?';
        }
    }
    out[n] = '\0';
}

/* sceUtilityGameSharing's own result word, and what a PSP-3000 wrote there and in the common result
 * word (+0x1c) when the dialog found no receiver (PSP-HLE-UTILITY-DIALOG-004, 2026-12-01). */
#define GAMESHARING_RESULT_OFFSET      0x4cu
#define GAMESHARING_RESULT_NO_RECEIVER 0x80110703u

/* The first Update of a netconf dialog (outside dialog_lock). Returns 1 when an ad hoc action
 * runs on the online tier and later Updates follow it (*action and *group set), 0 when the dialog
 * finishes with *result. Nakagawa has no infrastructure network (docs/ONLINE_FEATURES.md, "Never"),
 * so an access point action never connects; an ad hoc action connects only while Online play or
 * Local play is on, through the ad hoc control library the game started
 * (hle_net_netconf_adhoc_step). Every refusal is named on stderr and finishes the dialog the way a
 * person backing out of it does, CANCEL, never 0, which a caller reads as a connection that was
 * made. That is what a PSP wrote for an access point action when the person pressed Circle
 * (PSP-HLE-UTILITY-DIALOG-003, 2026-12-01: result 1). For every other action it is UNMEASURED. */
static int netconf_begin(uint32_t param, uint32_t *result, int *action_out, uint32_t *group_out) {
    const uint32_t action = MEM_R32(param + NETCONF_ACTION_OFFSET);
    const uint32_t adhoc = MEM_R32(param + NETCONF_ADHOC_OFFSET);
    const char *what = netconf_action_name(action);
    *result = UTILITY_DIALOG_RESULT_CANCEL;
    if (action != HLE_NETCONF_ADHOC_CONNECT && action != HLE_NETCONF_ADHOC_CREATE &&
        action != HLE_NETCONF_ADHOC_JOIN) {
        fprintf(stderr, "sceUtilityNetconf: %s (action %" PRIu32 ") refused: %s; the dialog "
                "finishes CANCELLED (result %u%s)\n", what, action,
                action <= 1u || action == 3u ? "Nakagawa has no infrastructure network"
                                             : "not a PSP netconf action",
                (unsigned)*result, action == 0u ? "" : ", UNMEASURED");
        return 0;
    }
    const int readable = adhoc && sr_guest_span_readable(adhoc, NETCONF_ADHOC_PARAM_SIZE);
    char group[9];
    netconf_group_text(readable ? adhoc : 0u, group);
    if (!hle_net_online_play()) {
        fprintf(stderr, "sceUtilityNetconf: ad hoc %s of group \"%s\" refused: "
                "Online play and Local play are both off; the dialog finishes CANCELLED "
                "(result %u, UNMEASURED)\n", what, group, (unsigned)*result);
        return 0;
    }
    if (!readable) {
        fprintf(stderr, "sceUtilityNetconf: ad hoc %s refused: its ad hoc parameter 0x%08" PRIx32
                " is not 12 readable bytes; the dialog finishes CANCELLED (result %u, UNMEASURED)\n",
                what, adhoc, (unsigned)*result);
        return 0;
    }
    static int logged;
    if (!logged) {
        logged = 1;
        fprintf(stderr, "sceUtilityNetconf: ad hoc actions run the ad hoc control library "
                "(PPSSPP-derived, not PSP-measured; rev 3bc60270, Core/Dialog/PSPNetconfDialog.cpp)\n");
    }
    *action_out = (int)action;
    *group_out = adhoc;    /* the group name is the parameter's first 8 bytes */
    return 1;
}

/* One step of a running ad hoc action: 1 when the dialog finishes with *result, 0 while it
 * keeps running. In the group: result 0, as PPSSPP's dialog finishes once the library is
 * CONNECTED. A request that failed: CANCEL, named. */
static int netconf_adhoc_poll(int action, uint32_t group, int *phase, uint32_t *result) {
    uint32_t error = 0u;
    const int step = hle_net_netconf_adhoc_step(action, group, phase, &error);
    if (step == HLE_NETCONF_ADHOC_WAITING) return 0;
    const char *what = netconf_action_name((uint32_t)action);
    char name[9];
    netconf_group_text(group, name);
    if (step == HLE_NETCONF_ADHOC_IN_GROUP) {
        *result = 0u;
        fprintf(stderr, "sceUtilityNetconf: ad hoc %s: in group \"%s\"; the dialog finishes with "
                "result 0 (PPSSPP-derived, not PSP-measured)\n", what, name);
        return 1;
    }
    *result = UTILITY_DIALOG_RESULT_CANCEL;
    if (error)
        fprintf(stderr, "sceUtilityNetconf: ad hoc %s of group \"%s\" failed (0x%08" PRIx32 "); the "
                "dialog finishes CANCELLED (result %u, UNMEASURED)\n", what, name, error,
                (unsigned)*result);
    else
        fprintf(stderr, "sceUtilityNetconf: ad hoc %s of group \"%s\" ended without the console in "
                "the group; the dialog finishes CANCELLED (result %u, UNMEASURED)\n", what, name,
                (unsigned)*result);
    return 1;
}

static uint32_t utility_dialog_update(UtilityDialog *d) {
    uint32_t param = 0, param_size = 0, generation = 0, result = 0, adhoc_group = 0;
    uint32_t default_answer = 0;
    unsigned kind = 0;
    int msg_poll = 0;                      /* a message dialog waiting on the person */
    int msg_waiting = 0;                   /* this Update opened that dialog */
    int adhoc = 0, adhoc_action = 0, adhoc_phase = 0;
    dialog_lock();
    if (s_utility_slot != (int)d->kind) {
        dialog_unlock();
        return SCE_ERROR_UTILITY_WRONG_TYPE;
    }
    utility_slot_settle_locked();
    /* Still starting up: Update does not move INIT (#1386). Back at NONE, the message dialog and
     * savedata refuse Update ("msg Update after done: INVALID_STATUS", "savedata Update after
     * done: INVALID_STATUS", PSPAutotests tests/utility/dialog/status.expected) and so does the
     * OSK (#363). Netconf, gamedata and sharing have no capture of their own; they follow every
     * measured type and refuse it too, rather than answer 0 to a call with nothing to update
     * (UNMEASURED for those three). */
    if (d->status == 1 || d->status == 0) {
        dialog_unlock();
        return SCE_ERROR_UTILITY_INVALID_STATUS;
    }
    if (d->status == 2 && d->updates < MSG_DIALOG_ABORT_UPDATE) d->updates++;
    if (d->kind == UTILITY_GAMEDATA && d->status == 2 && !d->work_done) {
        d->work_started = 1;
        generation = d->generation;
        param = d->param;
        param_size = d->param_size;
        result = d->result;
        dialog_unlock();
        int done = gamedata_step(param, param_size, &result);
        dialog_lock();
        if (generation == d->generation) {
            d->result = result;
            d->work_done = done;
            if (done && s_gdi.phase == INSTALL_ABORT) {
                d->status = 3;
                MEM_W32(param + 0x1c, result);
            }
            if (done) memset(&s_gdi, 0, sizeof(s_gdi));
        }
        dialog_unlock();
        return 0;
    }
    if (d->status == 2 && d->aborted) {
        if (d->updates == MSG_DIALOG_ABORT_UPDATE) {
            d->status = 3;
            if (d->param) {
                MEM_W32(d->param + 0x1c, UTILITY_DIALOG_RESULT_ABORT);
                MEM_W32(d->param + 0x30, 0u);        /* the message dialog's own result word */
            }
        }
    } else if (d->status == 2 && !d->work_started) {
        d->work_started = 1;
        param = d->param;
        param_size = d->param_size;
        generation = d->generation;
        kind = d->kind;
    } else if (d->status == 2 && d->kind == UTILITY_MSG && !d->work_done) {
        /* A message dialog the window shows stays RUNNING until the person answers; each
         * Update polls the answer (#3389; this branch and the poll below are copied from
         * pataport 8c47d59a, Danilo Civati's, with the calls renamed). On a
         * PSP a visible message dialog reports status 2 until it ends (pspautotests
         * tests/utility/msgdialog/abort.expected); how long that is with nobody pressing is
         * the person's doing, not a measured count. */
        param = d->param;
        param_size = d->param_size;
        generation = d->generation;
        kind = d->kind;
        msg_poll = 1;
    } else if (d->status == 2 && d->work_done) {  /* the work completed: FINISHED */
        d->status = 3;
        if (d->param) MEM_W32(d->param + 0x1c, d->result);
        /* Inside every version InitStart accepts: the shortest block is 0x50 bytes. */
        if (d->param && d->kind == UTILITY_GAMESHARING)
            MEM_W32(d->param + GAMESHARING_RESULT_OFFSET, d->result);
        if (d->param && d->default_answer) MEM_W32(d->param + 0x240, d->default_answer);
    } else if (d->status == 2 && d->adhoc_pending) {
        /* A netconf ad hoc action still running: this Update takes its next step, and another
         * Update meanwhile does not (adhoc_pending is set again below while it runs on). */
        d->adhoc_pending = 0;
        adhoc = 1;
        adhoc_action = d->adhoc_action;
        adhoc_phase = d->adhoc_phase;
        adhoc_group = d->adhoc_group;
        generation = d->generation;
    }
    dialog_unlock();

    if (param && msg_poll) {
        /* The person's answer, or the unshown one when the request went away without an answer.
         * A V1 block has no buttonPressed. */
        const int answer = dialog_poll(NULL, 0, dialog_msg_poll_live);
        if (answer == SR_DIALOG_PENDING) return 0;     /* still choosing */
        if (param_size >= 0x244u) {
            if (answer) MEM_W32(param + 0x240, (uint32_t)answer);
            else default_answer = msg_dialog_unshown_answer(param);
        }
        dialog_lock();
        if (generation == d->generation) {
            d->result = 0;
            d->default_answer = default_answer;
            d->work_done = 1;
        }
        dialog_unlock();
        return 0;
    }
    if (param) {
        /* Game Sharing sends a program from the game disc to another console, and Nakagawa never
         * shares anything built from a user's game (AGENTS.md section 5), so the dialog never
         * sends. It finishes as a PSP's did with no receiver: the dialog reported a communication
         * error, and both the common result word and the sharing result word at +0x4c read
         * 0x80110703 (PSP-HLE-UTILITY-DIALOG-004, 2026-12-01; the person pressed Circle to leave
         * it). Neither is 0 or 1, so no caller takes it for a program that was sent: Hot Shots
         * Tennis starts its disc file transfer when it reads 1 at +0x4c (#3365). */
        if (kind == UTILITY_GAMESHARING) {
            result = GAMESHARING_RESULT_NO_RECEIVER;
            fprintf(stderr, "sceUtilityGameSharing: refused: Game Sharing sends a program from the "
                    "game disc to another console, which Nakagawa never does; the dialog finishes "
                    "with 0x%08" PRIx32 ", as a PSP's did with no receiver\n", result);
        }
        else if (kind == UTILITY_NETCONF) {
            if (netconf_begin(param, &result, &adhoc_action, &adhoc_group)) adhoc = 1;
        }
        /* The message dialog's answer goes to buttonPressed at +0x240, which exists from the 580-byte (V2) parameter
         * block on; +0x23c is the caller's options word (YES/NO, default NO, ...) and is
         * input, never written (PPSSPP Core/Dialog/PSPMsgDialog.h pspMessageDialog: V1 ends
         * at 572 bytes, V2 adds options and buttonPressed, V3 is 708 bytes). Writing the
         * answer into options left buttonPressed 0, which a yes/no caller reads as "no". The
         * version is the size InitStart proved, never a re-read of the guest's size word. */
        else if (kind == UTILITY_MSG) {
            /* With a person at the window the dialog opens there and stays RUNNING: its answer
             * lands on a later Update (above). Otherwise the fallback answers now, and the
             * block gets that answer at FINISHED: an Abort before then leaves buttonPressed
             * as the game set it (utility_dialog_abort). */
            if (msg_dialog_open_session(param, param_size)) msg_waiting = 1;
            else if (param_size >= 0x244u) default_answer = msg_dialog_unshown_answer(param);
        }
    }
    if (param || adhoc) {
        /* An ad hoc action takes its first step in the Update that starts it. */
        const int done = !adhoc || netconf_adhoc_poll(adhoc_action, adhoc_group, &adhoc_phase, &result);
        dialog_lock();
        if (!msg_waiting && generation == d->generation) {
            if (done) {
                d->result = result;
                d->default_answer = default_answer;
                d->work_done = 1;
            } else {
                d->adhoc_pending = 1;
                d->adhoc_action = adhoc_action;
                d->adhoc_phase = adhoc_phase;
                d->adhoc_group = adhoc_group;
            }
        }
        dialog_unlock();
    }
    return 0;
}
static uint32_t utility_dialog_status(UtilityDialog *d) {
    dialog_lock();
    if (s_utility_slot != (int)d->kind) {
        dialog_unlock();
        return SCE_ERROR_UTILITY_WRONG_TYPE;
    }
    utility_slot_settle_locked();
    const uint32_t ret = (uint32_t)d->status;
    dialog_unlock();
    return ret;
}
static uint32_t utility_dialog_shutdown(UtilityDialog *d) {
    dialog_lock();
    if (s_utility_slot != (int)d->kind) {
        dialog_unlock();
        return SCE_ERROR_UTILITY_WRONG_TYPE;
    }
    utility_slot_settle_locked();
    /* Every dialog shuts down only from FINISHED (utility_shutdown_refused): a message dialog's
     * ShutdownStart during INIT, while RUNNING and again after it is INVALID_STATUS (PSPAutotests
     * tests/utility/dialog/status.expected); savedata (h_DlgShutdown) and the OSK (#363) refuse it
     * at NONE, and savedata again once the shutdown has begun ("savedata ShutdownStart again:
     * INVALID_STATUS"). Netconf and game sharing refuse it at SHUTDOWN and at NONE
     * (PSP-HLE-UTILITY-DIALOG-003 and -004); while RUNNING they and gamedata are captured only, and
     * the refusals during INIT, and gamedata's others, are UNMEASURED. */
    if (utility_shutdown_refused((int)d->kind, d->status, d->generation)) {
        dialog_unlock();
        return SCE_ERROR_UTILITY_INVALID_STATUS;
    }
    d->status = 4;                       /* utility_slot_settle_locked completes shutdown */
    s_utility_step_vcount = sr_display_vcount();
    dialog_unlock();
    /* Nobody is left to answer a request that is still open: a late answer is discarded (as
     * pataport 8c47d59a closes it here and on Abort). */
    if (d->kind == UTILITY_MSG) sr_replay_dialog_abandon(sr_msgdialog_overlay_abandon);
    return 0;
}
/* sceUtilityMsgDialogAbort(void). Measured on a PSP by pspautotests
 * tests/utility/msgdialog/abort.expected (rev 2ed7c9c5): before any InitStart it returns
 * 0x80110005; during INIT 0x80110001; while the dialog is visible 0, and again 0 a second time,
 * with GetStatus still 2; the next Update (60 came before the Abort) returns 0 and GetStatus then
 * reads 3 (FINISHED); a third
 * Abort, one during or after ShutdownStart, and one after the dialog is back to NONE all return
 * 0x80110001. Here the slot keeps its last type after a shutdown, so "never started" is the slot
 * held by no message dialog (WRONG_TYPE) and every other state but RUNNING is INVALID_STATUS.
 * Which Update finishes it is in tests/utility/dialog/abort.expected (rev 5c8d925c), one Update
 * per vblank: the dialog's 8th when Abort came after 0, 2 or 5 of them, whatever animSpeed is, and
 * the next one when it came after 10. The dialog's own result word (+0x30) then reads 0, and
 * buttonPressed (+0x240) is what the game put there.
 * The model counts Updates at any pace. That is UNMEASURED for other paces, and known to differ
 * for one Update every other vblank: abort.c notes 6 Updates there, with no recorded row and no
 * rule that gives both numbers.
 * Neither capture prints the common result (+0x1c), so it is UNMEASURED. This model writes 2, which
 * PPSSPP's Core/Dialog/PSPDialog.h names SCE_UTILITY_DIALOG_RESULT_ABORT; PPSSPP's message dialog
 * sets no common result on an abort (PSPMsgDialog.cpp, the same at 3bc60270 and v2.0). An answer given
 * before the Abort, by a person or by the No the presenter picks when its window stops drawing, stays
 * in buttonPressed (UNMEASURED).
 * An abort while the window shows the dialog closes it there and writes no answer (#3389). */
static uint32_t utility_dialog_abort(UtilityDialog *d) {
    dialog_lock();
    if (s_utility_slot != (int)d->kind) {
        dialog_unlock();
        return SCE_ERROR_UTILITY_WRONG_TYPE;
    }
    utility_slot_settle_locked();
    if (d->status != 2) {
        dialog_unlock();
        return SCE_ERROR_UTILITY_INVALID_STATUS;
    }
    d->aborted = 1;
    dialog_unlock();
    /* The aborted dialog finishes on a later Update; the request a person was answering is
     * closed now, so its answer is discarded. */
    if (d->kind == UTILITY_MSG) sr_replay_dialog_abandon(sr_msgdialog_overlay_abandon);
    return 0;
}
static uint32_t h_MsgDialogAbort(CpuState *s);
/* sceUtilityHtmlViewer*, the PSP's web browser. Nakagawa has none, so the viewer comes up, says in the
 * window that the page can't be shown, and ends as it does when a person closes it. Nothing connects
 * to the internet and the address the game gave is not used.
 *
 * PSPAutotests tests/utility/dialog/htmlviewer.expected (rev 49ed32cd, recorded on a PSP): InitStart takes the
 * sizes 0x70, 0x78, 0x80, 0x98, 0xA4 and 0xA8 and answers any other with INVALID_PARAM_SIZE; it takes 3.5 MB of
 * user memory, and 0x800200d9 when that isn't free; a refused viewer leaves every call WRONG_TYPE; and it has
 * a state of its own, so a message dialog doesn't make it busy. No recording has one that starts.
 * PPSSPP-derived, not PSP-measured, said once in the log (hrydgard/ppsspp
 * 6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655, Core/Dialog/PSPHtmlViewerDialog.cpp, PSPHtmlViewerDialog::Init,
 * Update and Shutdown, and HtmlViewerWorkSize): INVALID_STATUS for a call in the wrong state, 4.5 MB from size
 * 0x98 on with option 0x400, result 0 in the common result word (+0x1c) for a browser the person left, and
 * the memory given back at ShutdownStart. The steps follow this file's dialog model (one vblank from INIT
 * to RUNNING and from SHUTDOWN to NONE). */
#define HTML_VIEWER_OPTIONS        0x4cu
#define HTML_VIEWER_OPTION_MORE    0x400u
static struct {
    uint32_t param, memory, step_vcount;
    int status;          /* as the other dialogs: 0 NONE, 1 INIT, 2 RUNNING, 3 FINISHED, 4 SHUTDOWN */
    unsigned started : 1;   /* one has started since boot: until then every call is WRONG_TYPE */
    unsigned told : 1;      /* the first Update has run */
    unsigned notice : 1;    /* the window shows its notice, and the person has not closed it */
} s_html_viewer;
static const char k_html_viewer_notice[] =
    NK_UI_STR(RUNTIME_WEB_BROWSER_NOTICE);
void hle_htmlviewer_reset_locked(void) { memset(&s_html_viewer, 0, sizeof s_html_viewer); }
static void html_viewer_notice_gives_way(void) {
    if (!s_html_viewer.notice) return;
    s_html_viewer.notice = 0;            /* the viewer ends at its next Update, as closed */
    sr_msgdialog_overlay_abandon();
}
static void html_viewer_settle(void) {
    if (sr_display_vcount() == s_html_viewer.step_vcount) return;
    if (s_html_viewer.status == 1) s_html_viewer.status = 2;
    else if (s_html_viewer.status == 4) s_html_viewer.status = 0;
}
static uint32_t h_HtmlViewerInit(CpuState *s) {
    static const uint32_t sizes[] = { 0x70u, 0x78u, 0x80u, 0x98u, 0xa4u, 0xa8u };
    static int noted;
    html_viewer_settle();
    if (s_html_viewer.status != 0) return SCE_ERROR_UTILITY_INVALID_STATUS;
    if (!utility_param_size_ok(A0, sizes, sizeof(sizes) / sizeof(sizes[0]))) return 0x80110004u;
    const int more = MEM_R32(A0) >= 0x98u && (MEM_R32(A0 + HTML_VIEWER_OPTIONS) & HTML_VIEWER_OPTION_MORE);
    if (!partition_block_record_free())
        return hle_unmodelled_stop("sceUtilityHtmlViewerInitStart", "with every memory block record in use");
    const uint32_t memory = alloc_block(more ? 0x480000u : 0x380000u);
    if (memory == 0xffffffffu) return 0x800200d9u;   /* SCE_KERNEL_ERROR_MEMBLOCK_ALLOC_FAILED */
    hle_htmlviewer_reset_locked();
    s_html_viewer.param = A0;
    s_html_viewer.memory = memory;
    s_html_viewer.status = 1;
    s_html_viewer.started = 1;
    s_html_viewer.step_vcount = sr_display_vcount();
    if (!noted) {
        noted = 1;
        fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: what sceUtilityHtmlViewer answers from a valid "
                        "InitStart on\n");
    }
    return 0;
}
/* Tell the person once. 1 while the window shows it; 0 when nobody is there or another dialog, the
 * game's own included, has the window. */
static int html_viewer_open_notice(void) {
    uint16_t text[MSGDIALOG_TEXT_MAX];
    size_t n = 0;
    for (; k_html_viewer_notice[n] && n + 1u < MSGDIALOG_TEXT_MAX; n++)
        text[n] = (uint16_t)(unsigned char)k_html_viewer_notice[n];
    text[n] = 0;
    const int shown = !utility_slot_busy() && dialog_ui_host() && sr_dialog_ui_msg_open(text, 0, 0u, 0u, 0);
    fprintf(stderr, "HTML_VIEWER_UNAVAILABLE: the game asked for the PSP's web browser, which Nakagawa doesn't "
            "have; nothing was opened and it goes on as if the person had closed it (%s)\n",
            shown ? "the window tells the player" : "no notice shown");
    return shown;
}
static uint32_t h_HtmlViewerUpdate(CpuState *s) {
    (void)s;
    if (!s_html_viewer.started) return SCE_ERROR_UTILITY_WRONG_TYPE;
    html_viewer_settle();
    if (s_html_viewer.status != 2) return SCE_ERROR_UTILITY_INVALID_STATUS;
    if (!s_html_viewer.told) {
        s_html_viewer.told = 1;
        s_html_viewer.notice = html_viewer_open_notice() != 0;
        return 0;
    }
    if (s_html_viewer.notice && !sr_msgdialog_overlay_poll() && sr_msgdialog_overlay_active()) return 0;
    s_html_viewer.notice = 0;
    s_html_viewer.status = 3;
    if (sr_guest_span_writable(s_html_viewer.param, 0x20u)) MEM_W32(s_html_viewer.param + 0x1cu, 0u);
    return 0;
}
static uint32_t h_HtmlViewerStatus(CpuState *s) {
    (void)s;
    if (!s_html_viewer.started) return SCE_ERROR_UTILITY_WRONG_TYPE;
    html_viewer_settle();
    return (uint32_t)s_html_viewer.status;
}
static uint32_t h_HtmlViewerShutdown(CpuState *s) {
    (void)s;
    if (!s_html_viewer.started) return SCE_ERROR_UTILITY_WRONG_TYPE;
    html_viewer_settle();
    if (s_html_viewer.status != 3) return SCE_ERROR_UTILITY_INVALID_STATUS;
    (void)free_block(s_html_viewer.memory);
    s_html_viewer.memory = 0u;
    s_html_viewer.status = 4;
    s_html_viewer.step_vcount = sr_display_vcount();
    return 0;
}
/* PSPAutotests tests/utility/dialog/sizes.expected: the message dialog accepts the 0x23c (V1),
 * 0x244 (V2) and 0x2c4 (V3) blocks and every other size from 0 to 0x800 is INVALID_PARAM_SIZE;
 * larger sizes are UNMEASURED and refused the same way. */
static uint32_t h_MsgDialogInit(CpuState *s) {
    if (utility_slot_busy()) return SCE_ERROR_UTILITY_INVALID_STATUS;
    if (!utility_param_size_ok(A0, dialog_sizes[UTILITY_SLOT_MSG], 3)) return 0x80110004u;
    const uint32_t started = utility_dialog_init(&s_msg_dialog, A0);
    if (!started) sr_replay_dialog_abandon(sr_msgdialog_overlay_abandon);   /* the slot was free: an open request is nobody's */
    return started;
}
#define UTILITY_DIALOG_HANDLERS(prefix, slot) \
    static uint32_t prefix##Update(CpuState *s) { (void)s; return utility_dialog_update(&(slot)); } \
    static uint32_t prefix##Status(CpuState *s) { (void)s; return utility_dialog_status(&(slot)); } \
    static uint32_t prefix##Shutdown(CpuState *s) { (void)s; return utility_dialog_shutdown(&(slot)); }
UTILITY_DIALOG_HANDLERS(h_MsgDialog, s_msg_dialog)
static uint32_t h_MsgDialogAbort(CpuState *s) { (void)s; return utility_dialog_abort(&s_msg_dialog); }
/* PSPAutotests utility/dialog/sizes lists these netconf parameter versions. */
static uint32_t h_NetDialogInit(CpuState *s) {
    if (utility_slot_busy()) return SCE_ERROR_UTILITY_INVALID_STATUS;
    if (!utility_param_size_ok(A0, dialog_sizes[UTILITY_SLOT_NETCONF], 3)) return 0x80110004u;
    return utility_dialog_init(&s_net_dialog, A0);
}
UTILITY_DIALOG_HANDLERS(h_NetDialog, s_net_dialog)
/* PSPAutotests utility/dialog/sizes lists the storage dialog versions. */
static uint32_t utility_storage_init(UtilityDialog *d, uint32_t param) {
    if (utility_slot_busy()) return SCE_ERROR_UTILITY_INVALID_STATUS;
    if (!utility_param_size_ok(param, dialog_sizes[d->kind], 3))
        return 0x80110004u;
    return utility_dialog_init(d, param);
}
static uint32_t h_GamedataDialogInit(CpuState *s) { return utility_storage_init(&s_gamedata_dialog, A0); }
UTILITY_DIALOG_HANDLERS(h_GamedataDialog, s_gamedata_dialog)
/* pspautotests utility/dialog/sizes skips valid requests. Neither dialog can
 * take the slot here. Return only the measured size errors and idle status. */
static uint32_t utility_unavailable_init(const char *name, uint32_t param, int screenshot) {
    if (utility_slot_busy() || !param || (param & 0x80000000u) || !sr_guest_span_readable(param, 4))
        return hle_unmodelled_stop(name, "the slot is busy or the size is unreadable");
    const uint32_t size = MEM_R32(param);
    const int skipped = screenshot ? size == 0x1b4 || size == 0x3a0 || size == 0x3a4 : size == 0x40;
    if (size > 0x800 || skipped) return hle_unmodelled_stop(name, "this dialog is unavailable");
    return 0x80110004u;
}
static uint32_t h_ScreenshotInit(CpuState *s) {
    return utility_unavailable_init("sceUtilityScreenshotInitStart", A0, 1);
}
static uint32_t h_NpSigninInit(CpuState *s) {
    return utility_unavailable_init("sceUtilityNpSigninInitStart", A0, 0);
}
static uint32_t h_NpSigninStatus(CpuState *s) { (void)s; return SCE_ERROR_UTILITY_WRONG_TYPE; }

/* sceUtilityScreenshotGetStatus: a screenshot dialog never holds the slot.
 * pspautotests utility/dialog/status.expected and
 * htmlviewer.expected (rev 1a9e6c31, recorded on a PSP): "shot=WRONG_TYPE" at boot, while a message
 * dialog runs, and after it. */
static uint32_t h_ScreenshotStatus(CpuState *s) { (void)s; return SCE_ERROR_UTILITY_WRONG_TYPE; }

/* PPSSPP-derived, not PSP-measured: hrydgard/ppsspp 22ceb12c0a,
 * Core/HLE/sceUtility.cpp, the five calls below. Neither dialog can own the slot. */
static uint32_t h_InactiveDialog(CpuState *s) {
    (void)s;
    static uint32_t noted[5];
    for (unsigned i = 0; i < sizeof noted / sizeof noted[0]; ++i) {
        if (noted[i] == sr_import_nid) break;
        if (!noted[i]) {
            noted[i] = sr_import_nid;
            fprintf(stderr, "%s: WRONG_TYPE (PPSSPP-derived, not PSP-measured)\n", hle_import_name(sr_import_nid));
            break;
        }
    }
    return SCE_ERROR_UTILITY_WRONG_TYPE;
}
static uint32_t h_SharingDialogInit(CpuState *s) { return utility_storage_init(&s_sharing_dialog, A0); }
UTILITY_DIALOG_HANDLERS(h_SharingDialog, s_sharing_dialog)
uint32_t s_osk_param = 0;
int s_osk_field = 0;           /* the next field to answer */
static int s_osk_request_open = 0;    /* a person's answer to that field is pending */
/* The slot's holder is active from its InitStart until it is back at NONE: once a vblank has
 * been delivered after its ShutdownStart (utility_slot_settle_locked), or at once for a
 * savedata ShutdownStart from a caller worse than 0x20 (h_DlgShutdown). Only then may another
 * InitStart take the slot. Caller holds dialog_lock. */
static int utility_slot_active_locked(void) {
    utility_slot_settle_locked();
    switch (s_utility_slot) {
    case UTILITY_SLOT_SAVEDATA:    return s_dlg_status != 0;
    case UTILITY_SLOT_MSG:         return s_msg_dialog.status != 0;
    case UTILITY_SLOT_NETCONF:     return s_net_dialog.status != 0;
    case UTILITY_SLOT_GAMEDATA:    return s_gamedata_dialog.status != 0;
    case UTILITY_SLOT_GAMESHARING: return s_sharing_dialog.status != 0;
    case UTILITY_SLOT_OSK:         return s_osk_status != OSK_NONE;
    default:                       return 0;
    }
}
/* Startup and shutdown advance on vblank, even when the guest never polls (#1386).
 * Installs use the timing in #3387. Other dialogs still model one frame per step.
 * Caller holds dialog_lock. */
static void utility_dialog_settle(UtilityDialog *d) {
    if (d->status == 1) {
        d->status = 2;
    } else if (d->status == 4) {
        *d = (UtilityDialog){.kind = d->kind, .generation = d->generation};
    }
}
void utility_slot_settle_locked(void) {
    if (sr_display_vcount() == s_utility_step_vcount) return;
    switch (s_utility_slot) {
    case UTILITY_SLOT_SAVEDATA:
        if (s_dlg_status == 1) s_dlg_status = 2;
        else if (s_dlg_status == 4) s_dlg_status = 0;
        break;
    case UTILITY_SLOT_MSG:         utility_dialog_settle(&s_msg_dialog); break;
    case UTILITY_SLOT_NETCONF:     utility_dialog_settle(&s_net_dialog); break;
    case UTILITY_SLOT_GAMEDATA: {
        /* 0.78 s to RUNNING. SHUTDOWN was still visible on the next frame. */
        uint32_t elapsed = sr_display_vcount() - s_utility_step_vcount;
        if (elapsed >= (s_gamedata_dialog.status == 1 ? 47u : 3u))
            utility_dialog_settle(&s_gamedata_dialog);
        break;
    }
    case UTILITY_SLOT_GAMESHARING: utility_dialog_settle(&s_sharing_dialog); break;
    case UTILITY_SLOT_OSK:
        if (s_osk_status == OSK_INIT) {
            s_osk_status = OSK_VISIBLE;
        } else if (s_osk_status == OSK_FINISHED) {
            s_osk_status = OSK_NONE;
            s_osk_param = 0;
        }
        break;
    default:
        break;
    }
}

/* ---- Scripted answers, for automation. SR_OSK_SCRIPT=<file> supplies one answer per
 * field in order: the line's UTF-8 text, or the keyword CANCEL to answer that field as
 * cancelled. SR_OSK_TEXT=<text> answers every field with the same text (CANCEL cancels
 * every field). While either is set no native box is opened, because an automated route
 * that reaches an unanswered keyboard would block on host UI: a field the script does not
 * cover is answered CANCELLED and the shortfall is named on stderr. With neither set the
 * keyboard is answered by a person, exactly as before. */
#define OSK_SCRIPT_FIELDS 8
#define OSK_SCRIPT_BYTES  255
static char s_osk_answers[OSK_SCRIPT_FIELDS][OSK_SCRIPT_BYTES + 1];
static int s_osk_answer_count;
static const char *s_osk_repeat;                          /* SR_OSK_TEXT */
static int s_osk_script_read;

static int osk_answer_is_cancel(const char *t) {
    return (t[0] | 0x20) == 'c' && (t[1] | 0x20) == 'a' && (t[2] | 0x20) == 'n' &&
           (t[3] | 0x20) == 'c' && (t[4] | 0x20) == 'e' && (t[5] | 0x20) == 'l' && t[6] == '\0';
}

/* The script file is UTF-8; SceUtilityOskData.outtext holds UTF-16. A malformed byte becomes
 * U+FFFD so a bad script shows up in the guest's text instead of vanishing, and a character
 * that needs a surrogate pair is dropped rather than split when one unit of field is left. */
static void osk_decode_utf8(const char *text, wchar_t *out, int max) {
    const unsigned char *p = (const unsigned char *)text;
    int n = 0;
    while (*p && n < max) {
        unsigned cp;
        int extra;
        if (*p < 0x80)                 { cp = *p++; extra = 0; }
        else if ((*p & 0xe0) == 0xc0)  { cp = (unsigned)(*p++ & 0x1f); extra = 1; }
        else if ((*p & 0xf0) == 0xe0)  { cp = (unsigned)(*p++ & 0x0f); extra = 2; }
        else if ((*p & 0xf8) == 0xf0)  { cp = (unsigned)(*p++ & 0x07); extra = 3; }
        else                           { p++; cp = 0xfffdu; extra = 0; }
        while (extra-- > 0) {
            if ((*p & 0xc0) != 0x80) { cp = 0xfffdu; break; }
            cp = (cp << 6) | (unsigned)(*p++ & 0x3f);
        }
        if (cp < 0x10000u) {
            out[n++] = (wchar_t)cp;
        } else if (n + 1 < max) {
            cp -= 0x10000u;
            out[n++] = (wchar_t)(0xd800u + (cp >> 10));
            out[n++] = (wchar_t)(0xdc00u + (cp & 0x3ffu));
        } else {
            break;
        }
    }
    out[n] = 0;
}

static void osk_script_load(void) {
    const char *path = getenv("SR_OSK_SCRIPT");
    s_osk_script_read = 1;
    s_osk_answer_count = 0;
    s_osk_repeat = getenv("SR_OSK_TEXT");
    if (!path || !*path) return;
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "osk: SR_OSK_SCRIPT=%s cannot be read; every field is answered CANCEL\n",
                path);
        return;
    }
    char line[OSK_SCRIPT_BYTES + 2];
    int line_no = 0;
    while (s_osk_answer_count < OSK_SCRIPT_FIELDS && fgets(line, (int)sizeof(line), f)) {
        size_t n = strlen(line);
        int whole = n && line[n - 1] == '\n';
        line_no++;
        if (!whole) {                                      /* the buffer filled, or the file ended */
            const int c = fgetc(f);
            if (c == EOF || c == '\n') whole = 1;
            else ungetc(c, f);
        }
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (!whole || n > OSK_SCRIPT_BYTES) {
            /* An answer holds OSK_SCRIPT_BYTES bytes. A longer line is neither cut short nor
             * split into the next field's answer: the script ends before it, so its field and
             * the ones after it are answered as fields the script does not cover. */
            fprintf(stderr, "osk: SR_OSK_SCRIPT line %d is longer than %d bytes; the script "
                    "is read only up to it\n", line_no, OSK_SCRIPT_BYTES);
            break;
        }
        if (!n || line[0] == '#') continue;               /* blank and comment lines */
        memcpy(s_osk_answers[s_osk_answer_count++], line, n + 1);
    }
    fclose(f);
}

static int osk_script_configured(void) {
    const char *path = getenv("SR_OSK_SCRIPT");
    if (!s_osk_script_read) osk_script_load();
    return (path && *path) || s_osk_repeat;
}

/* Read a NUL-terminated UTF-16 string of at most max - 1 units. Returns 0 when a unit lies outside
 * guest memory: the units read so far stay in `out`, terminated, and the caller decides what the
 * field then means. A null address is an empty string. */
static int osk_read_utf16(uint32_t addr, wchar_t *out, int max) {
    int i = 0;
    int ok = 1;
    if (addr) for (; i < max - 1; i++) {
        const uint32_t unit = addr + (uint32_t)i * 2u;
        if (unit < addr || !sr_guest_span_readable(unit, 2u)) { ok = 0; break; }
        uint16_t c = MEM_R16(unit);
        if (!c) break;
        out[i] = (wchar_t)c;
    }
    out[i] = 0;
    return ok;
}

/* Nested ranges of the OSK parameter block. Only the block itself is proven by InitStart
 * (utility_param_size_ok); the field array it points to, each field's strings and each outtext
 * buffer are the guest's, and are proven here as complete spans before the first byte of that
 * range is read or written. A range that is not whole guest memory is never partly used. What a
 * PSP does with such a block is not captured (#363 measured states and return codes only), so
 * the answer here is the fail-closed one: the dialog ends CANCELLED, never CHANGED, the cause is
 * named on stderr, and nothing outside guest memory is touched. */
#define OSK_DATA_BYTES 0x34u

/* ---- a keyboard this host cannot show (#306) ---------------------------------------------------
 * A host with no in-window keyboard and no native input box (Linux or macOS without the SDL3
 * presenter's keyboard: no SDL3 build, a window that did not open, or a painter SDL refused)
 * cannot ask a person for the text. The field is then declined: it ends CANCELLED (result 1)
 * through osk_collect's cancel path, exactly as when a person cancels the keyboard, so the guest
 * learns that no text was entered. Nothing the person did not type is written: the outtext
 * buffer gets the guest's own initial text, as every cancelled field here does, and the common
 * result is 0, as for a person's cancel. Those values are this runtime's existing cancel model
 * (the field result names are the public PSPSDK SceUtilityOskResult ones); what a PSP writes on
 * a cancelled keyboard is UNMEASURED (#363 measured the states and return codes only). The
 * status sequence is the normal one: VISIBLE, QUIT, and FINISHED and NONE after ShutdownStart.
 *
 * Every declined field is named on stderr (OSK_HOST_UNAVAILABLE). When a person is at a window
 * that can draw the in-game message dialog (dialog_ui_host, the #3441 rules) the window also
 * says so, once per keyboard, and the keyboard stays VISIBLE until they close that notice; with
 * nobody there (a hidden, headless or automated run, or no window at all) no notice is shown and
 * the keyboard moves to QUIT on the poll that declined it, as a person's cancel does. */
enum { OSK_NOTICE_NONE = 0, OSK_NOTICE_DUE, OSK_NOTICE_OPEN, OSK_NOTICE_DONE };
static int s_osk_notice = OSK_NOTICE_NONE;  /* this keyboard's notice; scheduler thread */
static const char k_osk_notice[] =
    NK_UI_STR(RUNTIME_DIALOG_NO_KEYBOARD);

static void osk_decline_field(int field, int count) {
    fprintf(stderr, "OSK_HOST_UNAVAILABLE: sceUtilityOskGetStatus could not open a live on-screen "
                    "keyboard on this host; field %d of %d ends CANCELLED (result 1) with its "
                    "initial text, as when a person cancels: no text was entered\n",
            field, count);
    if (s_osk_notice == OSK_NOTICE_NONE) s_osk_notice = OSK_NOTICE_DUE;
}

/* Called by GetStatus outside the dialog lock (opening the notice may make the window's UI).
 * A notice that is due opens in the window when a person is there, or is skipped; an open one is
 * polled until the person closes it. Returns 1 while the notice holds the keyboard VISIBLE. */
static int osk_notice_step(void) {
    if (s_osk_notice == OSK_NOTICE_DUE) {
        uint16_t text[MSGDIALOG_TEXT_MAX];
        size_t n = 0;
        for (; k_osk_notice[n] && n + 1u < MSGDIALOG_TEXT_MAX; n++)
            text[n] = (uint16_t)(unsigned char)k_osk_notice[n];
        text[n] = 0;
        const int shown = dialog_ui_host() && dialog_msg_open(text, 0, 0u, 0u, 0);
        s_osk_notice = shown ? OSK_NOTICE_OPEN : OSK_NOTICE_DONE;
        fprintf(stderr, "OSK_HOST_UNAVAILABLE: %s\n",
                shown ? "the window tells the person; the keyboard stays VISIBLE until they "
                        "close the notice"
                      : "nobody at the window to tell, no notice shown");
    } else if (s_osk_notice == OSK_NOTICE_OPEN) {
        if (dialog_poll(NULL, 0, dialog_msg_poll_live) == SR_DIALOG_PENDING) return 1;
        s_osk_notice = OSK_NOTICE_DONE;
    }
    return s_osk_notice == OSK_NOTICE_OPEN;
}

/* Close a person's request the keyboard no longer wants (the title shut the keyboard down,
 * or started a new one, before it was answered); a late answer is discarded. A notice still
 * open goes with the keyboard. */
void osk_abandon_request(void) {
    if (s_osk_request_open) sr_osk_text_entry_abandon();
    s_osk_request_open = 0;
    if (s_osk_notice == OSK_NOTICE_OPEN) sr_replay_dialog_abandon(sr_msgdialog_overlay_abandon);
    s_osk_notice = OSK_NOTICE_NONE;
}

/* Answer the keyboard's fields in order, from the script or from a person. Returns 1 once
 * every field holds its answer, 0 while a person's answer is pending (that field and the
 * ones after it are left untouched until it arrives). A field no live host can answer is
 * declined as a cancel (osk_decline_field). */
static int osk_collect(void) {
    uint32_t p = s_osk_param;
    if (!p) return 1;
    int nf = (int)MEM_R32(p + 0x30);                       /* datacount */
    uint32_t fields = MEM_R32(p + 0x34);                   /* SceUtilityOskData[] */
    if (nf < 1 || nf > 8) {
        fprintf(stderr, "osk: %d fields at 0x%08" PRIx32 " cannot be shown (1 to 8 fields are "
                "taken); no field is read or written, the result words included, and the keyboard "
                "ends (unmeasured)\n", nf, fields);
        return 1;
    }
    if (!fields) {
        fprintf(stderr, "osk: no field array (field count %d); no field is read or written, the "
                "result words included, and the keyboard ends (unmeasured)\n", nf);
        return 1;
    }
    uint32_t array_bytes;
    if (!sr_size_mul_ok((uint32_t)nf, OSK_DATA_BYTES, &array_bytes) ||
        !sr_guest_span_readable(fields, array_bytes) || !sr_guest_span_writable(fields, array_bytes)) {
        fprintf(stderr, "osk: the %d-field array at 0x%08" PRIx32 " is not a complete guest span; "
                "no field is read or written and the keyboard ends CANCELLED (unmeasured)\n",
                nf, fields);
        MEM_W32(p + 0x1c, UTILITY_DIALOG_RESULT_CANCEL);
        return 1;
    }
    int scripted = osk_script_configured();
    for (; s_osk_field < nf; s_osk_field++) {
        int i = s_osk_field;
        uint32_t f = fields + (uint32_t)i * OSK_DATA_BYTES;
        uint32_t descA = MEM_R32(f + 0x1c), inA = MEM_R32(f + 0x20);
        uint32_t outLen = MEM_R32(f + 0x24), outA = MEM_R32(f + 0x28);
        uint32_t outLimit = MEM_R32(f + 0x30);
        wchar_t desc[128], intext[256], out[256];
        if (!osk_read_utf16(descA, desc, 128) || !osk_read_utf16(inA, intext, 256) ||
            (outA && !sr_guest_span_writable(outA, 2u))) {
            fprintf(stderr, "osk: field %d has a description, initial text or outtext buffer "
                    "outside guest memory; nothing is written to it and it ends CANCELLED "
                    "(unmeasured)\n", i);
            MEM_W32(f + 0x2c, 1u);                         /* result: CANCELLED */
            continue;
        }
        /* u16 units incl. terminator, clamped in unsigned arithmetic: both words are the
         * guest's, and one past INT_MAX must not become a negative capacity. */
        uint32_t ucap = outLen ? outLen : 256u;
        if (outLimit && outLimit < ucap - 1u) ucap = outLimit + 1u;
        if (ucap > 256u) ucap = 256u;
        const int cap = (int)ucap;                         /* 1..256 */
        wcscpy(out, intext);
        int ok;
        if (!scripted) {
            /* SceUtilityOskData.inputtype sits at +0x10 in the public PSPSDK layout. */
            uint32_t input_type = (uint32_t)MEM_R32(f + 0x10);
            int answer = sr_osk_text_entry_poll(desc, intext, out, cap, input_type);
            if (answer == SR_OSK_TEXT_PENDING) {
                s_osk_request_open = 1;
                return 0;
            }
            s_osk_request_open = 0;
            if (answer == SR_OSK_TEXT_UNAVAILABLE) osk_decline_field(i, nf);
            ok = answer == 1;
        } else {
            const char *ans = i < s_osk_answer_count ? s_osk_answers[i] : s_osk_repeat;
            if (ans) osk_decode_utf8(ans, out, cap - 1);
            ok = ans && !osk_answer_is_cancel(ans);
            if (!ans)
                fprintf(stderr, "osk: no scripted answer for field %d of %d; answered CANCEL\n",
                        i, nf);
        }
        if (outA) {
            const wchar_t *w = ok ? out : intext;
            int j = 0;
            while (w[j] && j < cap - 1) j++;
            uint32_t out_bytes;
            if (!sr_size_mul_ok((uint32_t)j + 1u, 2u, &out_bytes) ||
                !sr_guest_span_writable(outA, out_bytes)) {
                fprintf(stderr, "osk: field %d answer (%d units) does not fit guest memory at "
                        "0x%08" PRIx32 "; nothing is written and it ends CANCELLED "
                        "(unmeasured)\n", i, j, outA);
                ok = 0;
            } else {
                for (int u = 0; u < j; u++) MEM_W16(outA + (uint32_t)u * 2u, (uint16_t)w[u]);
                MEM_W16(outA + (uint32_t)j * 2u, 0);
            }
        }
        MEM_W32(f + 0x2c, ok ? 2u : 1u);                   /* result: CHANGED / CANCELLED */
        if (getenv("SR_DLGLOG"))
            nk_guest_log("osk: field %d desc='%ls' in='%ls' -> %s '%ls'\n",
                    i, desc, intext, ok ? "ok" : "cancel", ok ? out : intext);
    }
    MEM_W32(p + 0x1c, 0);                                  /* common result */
    return 1;
}

/* A keyboard, like every utility dialog, starts only while the slot's holder is at NONE: a
 * running keyboard or dialog keeps the slot, its open request included (#1386). */
static uint32_t h_OskInitStart(CpuState *s) {
    /* PSPAutotests utility/dialog/sizes: OSK has two versioned sizes. After the busy check
     * (utility_slot_busy), check the size word, then the entire version before retaining the
     * guest address. */
    static const uint32_t sizes[] = { 0x40u, 0x44u };
    if (utility_slot_busy()) return SCE_ERROR_UTILITY_INVALID_STATUS;
    if (!utility_param_size_ok(A0, sizes, sizeof(sizes) / sizeof(sizes[0]))) return 0x80110004u;
    dialog_lock();
    const uint32_t claim = utility_slot_claim_locked(UTILITY_SLOT_OSK);
    if (!claim) {
        s_osk_param = A0;
        s_osk_status = OSK_INIT;                           /* VISIBLE on the next vblank */
        s_utility_step_vcount = sr_display_vcount();
        s_osk_field = 0;
        s_osk_script_read = 0;                             /* a new keyboard re-reads its answers */
        s_osk_notice = OSK_NOTICE_NONE;                    /* and tells the person afresh */
    }
    dialog_unlock();
    if (!claim) html_viewer_notice_gives_way();
    return claim;
}

/* GetStatus with no OSK ever started (e.g. polled every boot frame while a savedata dialog
 * is up) is SCE_ERROR_UTILITY_WRONG_TYPE; once one has run NONE(0) is a real status. */
static uint32_t h_OskGetStatus(CpuState *s) {
    (void)s;
    if (s_utility_slot != UTILITY_SLOT_OSK) return SCE_ERROR_UTILITY_WRONG_TYPE;
    /* A declined field's notice (above) is settled first, outside the lock. */
    const int notice_open = osk_notice_step();
    /* VISIBLE moves to QUIT on the poll that finds every field answered and no notice due or
     * open; QUIT stands until ShutdownStart. The check and the move share one lock section, so
     * a ShutdownStart on another thread sees either VISIBLE or QUIT, never a keyboard between
     * the two. osk_collect neither yields nor takes the lock (osk_text_entry.c uses interlocked
     * state). */
    dialog_lock();
    utility_slot_settle_locked();
    const int ret = s_osk_status;
    const int collected = ret == OSK_VISIBLE ? osk_collect() : 0;
    if (collected == 1 && !notice_open && s_osk_notice != OSK_NOTICE_DUE) s_osk_status = OSK_QUIT;
    dialog_unlock();
    /* A field this poll declined: the notice is settled now, so with nobody to tell the keyboard
     * reaches QUIT on this poll, as a person's cancel does. */
    if (collected == 1 && s_osk_notice == OSK_NOTICE_DUE && !osk_notice_step()) {
        dialog_lock();
        if (s_osk_status == OSK_VISIBLE) s_osk_status = OSK_QUIT;
        dialog_unlock();
    }
    return (uint32_t)ret;
}
/* PSP-3000 measurements (#363): no keyboard returns WRONG_TYPE (0x80110005);
 * INIT, VISIBLE and NONE after use refuse shutdown with INVALID_STATUS (0x80110001).
 * QUIT accepts shutdown; GetStatus keeps the existing wind-down to NONE. */
static uint32_t h_OskShutdown(CpuState *s) {
    (void)s;
    if (s_utility_slot != UTILITY_SLOT_OSK) return SCE_ERROR_UTILITY_WRONG_TYPE;
    dialog_lock();
    utility_slot_settle_locked();
    const int status = s_osk_status;
    if (status == OSK_NONE || status == OSK_INIT || status == OSK_VISIBLE) {
        dialog_unlock();
        return 0x80110001u;
    }
    osk_abandon_request();
    if (status == OSK_QUIT) {                              /* then NONE on the next vblank */
        s_osk_status = OSK_FINISHED;
        s_utility_step_vcount = sr_display_vcount();
    }
    dialog_unlock();
    return 0;
}
/* PSP-3000 measurements (#363): Update succeeds in VISIBLE (speed 0 and 1),
 * returns WRONG_TYPE before a keyboard starts, and INVALID_STATUS in INIT, QUIT and NONE after use. */
static uint32_t h_OskUpdate(CpuState *s) {
    (void)s;
    if (s_utility_slot != UTILITY_SLOT_OSK) return SCE_ERROR_UTILITY_WRONG_TYPE;
    dialog_lock();
    utility_slot_settle_locked();
    const int status = s_osk_status;
    dialog_unlock();
    if (status == OSK_NONE || status == OSK_INIT || status == OSK_QUIT)
        return 0x80110001u;
    return 0;
}

/* Single definition, called by both registry branches, so the executable HLE harness
 * dispatches the same OSK mapping the game build does instead of carrying a second,
 * drifting test mapping. */
void hle_register_osk_handlers(void) {
    sr_hle_register(0xf3f76017, "sceUtilityOskGetStatus", h_OskGetStatus);
    sr_hle_register(0x3dfaeba9, "sceUtilityOskShutdownStart", h_OskShutdown);
    /* 0xf6269b82 is OskInitStart, NOT GetSystemParamString -- the old string handler wrote
     * A2 bytes through A1, both garbage for this signature. */
    sr_hle_register(0xf6269b82, "sceUtilityOskInitStart", h_OskInitStart);
}

/* The other utility dialogs share the OSK's slot (#1386); one definition for both registry
 * branches, so the executable HLE harness dispatches the mapping the game build does.
 * sceUtilitySavedataInitStart is registered with hle_register_partition_savedata_handlers(). */
void hle_register_utility_dialog_handlers(void) {
    sr_hle_register(0x9790b33c, "sceUtilitySavedataShutdownStart", h_DlgShutdown);
    sr_hle_register(0x8874dbe0, "sceUtilitySavedataGetStatus", h_DlgGetStatus);
    sr_hle_register(0xd4b95ffb, "sceUtilitySavedataUpdate", h_SavedataUpdate);
    sr_hle_register(0x2ad8e239, "sceUtilityMsgDialogInitStart", h_MsgDialogInit);
    sr_hle_register(0x95fc253b, "sceUtilityMsgDialogUpdate", h_MsgDialogUpdate);
    sr_hle_register(0x9a1c91d7, "sceUtilityMsgDialogGetStatus", h_MsgDialogStatus);
    sr_hle_register(0x67af3428, "sceUtilityMsgDialogShutdownStart", h_MsgDialogShutdown);
    sr_hle_register(0x4928bd96, "sceUtilityMsgDialogAbort", h_MsgDialogAbort);
    sr_hle_register(0x4db1e739, "sceUtilityNetconfInitStart", h_NetDialogInit);
    sr_hle_register(0x91e70e35, "sceUtilityNetconfUpdate", h_NetDialogUpdate);
    sr_hle_register(0x6332aa39, "sceUtilityNetconfGetStatus", h_NetDialogStatus);
    sr_hle_register(0xf88155f6, "sceUtilityNetconfShutdownStart", h_NetDialogShutdown);
    sr_hle_register(0x24ac31eb, "sceUtilityGamedataInstallInitStart", h_GamedataDialogInit);
    sr_hle_register(0x4aecd179, "sceUtilityGamedataInstallUpdate", h_GamedataDialogUpdate);
    sr_hle_register(0xb57e95d9, "sceUtilityGamedataInstallGetStatus", h_GamedataDialogStatus);
    sr_hle_register(0x180f7b62, "sceUtilityGamedataInstallAbort", h_GamedataDialogAbort);
    sr_hle_register(0x32e32dcb, "sceUtilityGamedataInstallShutdownStart", h_GamedataDialogShutdown);
    sr_hle_register(0xcdc3aa41u, "sceUtilityHtmlViewerInitStart", h_HtmlViewerInit);
    sr_hle_register(0xbda7d894, "sceUtilityHtmlViewerGetStatus", h_HtmlViewerStatus);
    sr_hle_register(0x05afb9e4u, "sceUtilityHtmlViewerUpdate", h_HtmlViewerUpdate);
    sr_hle_register(0xf5ce1134u, "sceUtilityHtmlViewerShutdownStart", h_HtmlViewerShutdown);
    sr_hle_register(0xf3fbc572u, "sceUtilityNpSigninUpdate", h_InactiveDialog);
    sr_hle_register(0xe19c97d6u, "sceUtilityNpSigninShutdownStart", h_InactiveDialog);
    sr_hle_register(0xab083ea9u, "sceUtilityScreenshotUpdate", h_InactiveDialog);
    sr_hle_register(0xf9e0008cu, "sceUtilityScreenshotShutdownStart", h_InactiveDialog);
    sr_hle_register(0x86a03a27u, "sceUtilityScreenshotContStart", h_InactiveDialog);
    sr_hle_register(0x16d02af0u, "sceUtilityNpSigninInitStart", h_NpSigninInit);
    sr_hle_register(0x86abdb1bu, "sceUtilityNpSigninGetStatus", h_NpSigninStatus);
    sr_hle_register(0x0251b134u, "sceUtilityScreenshotInitStart", h_ScreenshotInit);
    sr_hle_register(0xd81957b7, "sceUtilityScreenshotGetStatus", h_ScreenshotStatus);
    sr_hle_register(0xc492f751, "sceUtilityGameSharingInitStart", h_SharingDialogInit);
    sr_hle_register(0x7853182d, "sceUtilityGameSharingUpdate", h_SharingDialogUpdate);
    sr_hle_register(0x946963f3, "sceUtilityGameSharingGetStatus", h_SharingDialogStatus);
    sr_hle_register(0xefc6f80f, "sceUtilityGameSharingShutdownStart", h_SharingDialogShutdown);
}

void hle_register_utility_module_handlers(void) {
    sr_hle_register(0xc629af26, "sceUtilityLoadAvModule", h_UtilityLoadAvModule);
    sr_hle_register(0xf7d8d092, "sceUtilityUnloadAvModule", h_UtilityUnloadAvModule);
    sr_hle_register(0x2a2b3de0, "sceUtilityLoadModule", h_UtilityLoadModule);
    sr_hle_register(0xe49bfe92, "sceUtilityUnloadModule", h_UtilityUnloadModule);
    sr_hle_register(0x1579a159, "sceUtilityLoadNetModule", h_UtilityLoadNetModule);
    sr_hle_register(0x64d50c56, "sceUtilityUnloadNetModule", h_UtilityUnloadNetModule);
    sr_hle_register(0x857b47d3u, "sceNpInit", h_NpInit);
    sr_hle_register(0xae5de6afu, "sceUsbStart", h_UsbStart);
    sr_hle_register(0xc2464fa0u, "sceUsbStop", h_UsbStop);
    sr_hle_register(0x112cc951u, "sceUsbGetDrvState", h_UsbGetDrvState);
    sr_hle_register(0x79a1c743u, "sceUsbAccGetAuthStat", h_UsbAccGetAuthStat);
    sr_hle_register(0x0cd7d4aau, "sceUsbAccGetInfo", h_UsbAccGetInfo);
    sr_hle_register(0x0d5bc6d2, "sceUtilityLoadUsbModule", h_UtilityLoadUsbModule);
    sr_hle_register(0xf64910f0, "sceUtilityUnloadUsbModule", h_UtilityUnloadUsbModule);
    sr_hle_register(0x4b85c861, "sceUtilityOskUpdate", h_OskUpdate);
}

/* sceImpose language/confirm-button mode (see h_ImposeSetLanguageMode). One definition, called
 * by both registry branches, so the executable harness dispatches the production mapping. */
void hle_register_impose_handlers(void) {
    sr_hle_register(0x72189c48u, "sceImposeSetUMDPopup", h_ImposeSetUMDPopup);
    sr_hle_register(0xe0887bc8u, "sceImposeGetUMDPopup", h_ImposeGetUMDPopup);
    sr_hle_register(0x967f6d4au, "sceImposeSetBacklightOffTime", h_ImposeSetBacklightOffTime);
    sr_hle_register(0x8f6e3518u, "sceImposeGetBacklightOffTime", h_ImposeGetBacklightOffTime);
    sr_hle_register(0x36aa6e91, "sceImposeSetLanguageMode", h_ImposeSetLanguageMode);
    sr_hle_register(0x24fd7bcf, "sceImposeGetLanguageMode", h_ImposeGetLanguageMode);
}

void sr_hle_loadexec_reset_guest_state(void) {
    /* The host presenter survives LoadExec, but the registered update boundary belongs
     * to the retired image. A runtime-placed replacement has no primary startup. */
    sr_enhancement_register_updates(NULL);
    /* The replacement program is a module record of its own; the old main module's record
     * and module-start thread parameters no longer apply. */
    s_main_module_record = NULL;
    sched_set_module_start_thread(SCE_KERNEL_MODULE_INIT_PRIORITY, 0u, 0u, NULL, 0u);
    if (s_loadexec_request.args) free(s_loadexec_request.args);
    memset(&s_loadexec_request, 0, sizeof(s_loadexec_request));
    s_loadexec_pending = 0;
    /* Retire module code/export authority before resetting the allocator and RAM. */
    while (s_prx_image_count != 0u)
        unload_prx_image(s_prx_images[0].base);
    memset(s_loaded_modules, 0, sizeof(s_loaded_modules));
    s_nloaded_modules = 0;
    hle_unlinked_imports_reset();
    s_deferred_self_stop_uid = 0u;
    s_deferred_self_stop_thread_uid = 0u;
    s_last_prx_base = s_last_prx_entry = s_last_prx_stop = 0u;
    s_prx_stage_base = s_prx_stage_len = 0u;
    s_prx_staging = 0;
    s_psmfplayer_lib_version = 0u;
    atomic_store_explicit(&s_prx_started_count, 0, memory_order_release);
    ge_finish_masked_reset_for_loadexec();
    /* A list the old program left stalled or paused would stay the GE queue's head, and every
     * list the next program enqueued would wait behind it for good. */
    const unsigned ge_lists_dropped = ge_lists_reset();
    if (ge_lists_dropped)
        fprintf(stderr, "GE_LIST: %u lists the old program left on the GE dropped at LoadExec\n",
                ge_lists_dropped);
    /* The old program's sceGeSetCallback slots name its own code addresses; the next program
     * starts with every slot free, so its callback IDs start at 0 again. */
    memset(s_ge_cb, 0, sizeof(s_ge_cb));
    loadexec_reset_user_partition();

    fpl_table_reset();
    vpl_table_reset();
    tlspl_table_reset();
    for (int i = 0; i < MSG_PIPE_MAX; i++) {
        free(s_msg_pipes[i].data);
        free(s_msg_pipes[i].waiters);
    }
    memset(s_msg_pipes, 0, sizeof s_msg_pipes);
    memset(s_vtimers, 0, sizeof s_vtimers);
    s_vtimer_in_handler = 0u;
    hle_sync_reset();
    mbx_table_reset();
    mutex_reset_all();

    if (s_callbacks) free(s_callbacks);
    s_callbacks = NULL;
    s_callbacks_len = 0u;
    s_callbacks_cap = 0u;
    memset(s_memstick_callbacks, 0, sizeof(s_memstick_callbacks));
    s_memstick_callback_count = 0u;
    s_exit_cb_uid = 0u;
    s_rtc_cb_uid = UINT32_MAX;
    s_exit_request_pending = 0;
    s_exit_request_deadline_us = 0u;
    memset(s_utility_module_loaded, 0, sizeof(s_utility_module_loaded));
    s_utility_usb_loaded = 0u;
    hle_net_reset();                     /* the new program starts with network libraries uninitialized */
    hle_sysreg_loadexec_reset();         /* no sceReg handle of the old program */
    s_volatile_locked = 0;
    g_sdk_version = 0u;
    s_loadexec_boot_uid = 0u;
    s_main_module_uid = 0u;
    sr_hle_power_loadexec_reset();
    sr_hle_umd_loadexec_reset();         /* no UMD callback; the drive at its entry state */
    hle_display_loadexec_reset();
    impose_loadexec_reset();
    hle_font_loadexec_reset();           /* no sceFont library or font of the old program */

    hle_fd_init();
    memset(s_io_cwds, 0, sizeof(s_io_cwds));

    /* Media-player state owns host decoder/producer objects as well as guest
     * pointers. Close those objects before the next program reuses guest RAM. */
    for (size_t i = 0; i < sizeof(s_psmf_players) / sizeof(s_psmf_players[0]); i++) {
        psmf_player_release(&s_psmf_players[i]);
    }
    (void)mpeg_finish();
    reset_atrac_slots();
    hle_atrac_context_reset();        /* the ATRAC context table's block went with the partition */
    hle_audio_guest_reset();
    hle_mp3_guest_reset();            /* sceMp3 handles, their decoders and the resource flag */
    hle_sas_guest_reset();
    hle_jpeg_guest_reset();
    hle_videocodec_guest_reset();     /* sceVideocodec, sceAudiocodec and the ME RAM model */
    hle_mp4_guest_reset();            /* sceMp4 lifecycle state */

    /* Whichever dialog is open ends for a recording too, once, before the next program's first. */
    sr_replay_dialog_abandon(sr_msgdialog_overlay_abandon);
    sr_savelist_overlay_abandon();
    s_dlg_list_waiting = 0;
    osk_abandon_request();
    s_osk_status = OSK_NONE;
    s_osk_param = 0u;
    s_osk_field = 0;
    s_osk_request_open = 0;
    s_osk_answer_count = 0;
    s_osk_repeat = NULL;
    s_osk_script_read = 0;
    memset(s_osk_answers, 0, sizeof(s_osk_answers));
    dialog_lock();
    utility_dialogs_reset_locked();
    dialog_unlock();

    s_uid = 0x110u;
    fprintf(stderr, "LOAD_EXEC_GUEST_RESET_SYNTHETIC: memory, scheduler objects, callbacks, "
                    "module records and file descriptors will be rebuilt for the next program\n");
}

/* Registration runs of the shared helpers in hle.c (#307). Each holds one run of this file's
 * registrations, in their order, and is called from the helper where the run stood. */

/* ---- direct save states (state_direct.h): the dialogs ----
 *
 * A dialog is the one slot, its parameter block in guest memory and how far it is. While one waits for a
 * person's answer in the window, the question is the host's, so a state waits for the answer. A save in
 * progress is a thread inside its Update, which no state describes. The keyboard's calls are not held:
 * with it in the slot there is no state. */

int hle_dialog_state_quiet(char *why, size_t cap) {
    dialog_lock();
    const int waiting = s_dlg_list_waiting != 0u ||
        (s_msg_dialog.status == 2 && s_msg_dialog.work_started && !s_msg_dialog.work_done);
    const int installing = s_gamedata_dialog.status == 2 && !s_gamedata_dialog.work_done;
    const int network = s_net_dialog.adhoc_pending;
    dialog_unlock();
    if (waiting) snprintf(why, cap, "a dialog waits for an answer in the window");
    else if (installing) snprintf(why, cap, "a game data install is in progress");
    else if (network) snprintf(why, cap, "a dialog connects to other players");
    return !waiting && !installing && !network;
}

static int dialog_block_ok(int kind, int status, uint32_t param, uint32_t size) {
    if (status < 0 || status > 4 || (status && s_utility_slot != kind)) return 0;
    if (!param) return !status && !size;
    const uint32_t *versions = dialog_sizes[kind];
    return s_utility_slot != UTILITY_SLOT_NONE && size && (size == versions[0] || size == versions[1] ||
           size == versions[2]) && sr_guest_span_readable(param, size) && sr_guest_span_writable(param, size);
}

/* A message or game data install can be aborted before its first Update. */
static int dialog_progress_ok(const UtilityDialog *d) {
    if (d->adhoc_pending || d->adhoc_action || d->adhoc_phase || d->adhoc_group ||
        d->updates > MSG_DIALOG_ABORT_UPDATE || (d->work_done && !d->work_started)) return 0;
    if (!d->status) return !d->param && !d->work_started && !d->aborted && !d->updates &&
                           !d->result && !d->default_answer;
    if ((d->kind == UTILITY_GAMESHARING || d->kind == UTILITY_NETCONF) &&
        d->updates > (d->status == 2 ? 1u : 2u)) return 0;
    if (d->kind == UTILITY_MSG) {
        if (d->result || d->default_answer > 2 ||
            (d->default_answer && (!d->work_done || d->param_size < 0x244u))) return 0;
    } else if (d->kind == UTILITY_GAMEDATA) {
        if (d->aborted || d->default_answer || (d->result && (!d->work_done ||
            (d->result != UTILITY_DIALOG_RESULT_CANCEL && d->result != INSTALL_FULL_UNMEASURED &&
             d->result != INSTALL_ACCESS_UNMEASURED)))) return 0;
    } else {
        /* What the finished work leaves: no receiver for Game Sharing, cancelled for the others. */
        const uint32_t result = d->kind == UTILITY_GAMESHARING ? GAMESHARING_RESULT_NO_RECEIVER
                                                               : UTILITY_DIALOG_RESULT_CANCEL;
        if (d->aborted || d->default_answer || d->result != (d->work_done ? result : 0u)) return 0;
    }
    if (d->status == 1) return !d->work_started && !d->aborted && !d->updates;
    if (d->aborted) {
        if (d->work_started && !d->updates) return 0;
        if (d->status >= 3) return d->updates == MSG_DIALOG_ABORT_UPDATE;
        return d->work_started == d->work_done && (d->work_started || d->updates < MSG_DIALOG_ABORT_UPDATE);
    }
    if (d->work_started != d->work_done) return 0;
    if (!d->work_done) return d->status == 2 && !d->updates;
    if (d->kind == UTILITY_GAMEDATA && d->result == UTILITY_DIALOG_RESULT_CANCEL &&
        d->status >= 3 && d->updates == 1) return 1;
    return d->updates >= (d->status == 2 ? 1u : 2u);
}

static void utility_state_walk(SrStateIo *io, UtilityDialog *dialog, const char *name) {
    UtilityDialog v = *dialog;
    SR_STATE_FIELD(io, v);
    if (v.kind != dialog->kind || !dialog_block_ok(v.kind, v.status, v.param, v.param_size) ||
        !dialog_progress_ok(&v))
        sr_state_fail(io, "%s dialog has inconsistent progress", name);
    if (io->loading && !io->failed) *dialog = v;
}

void hle_dialog_state_walk(SrStateIo *io) {
    SR_STATE_FIELD(io, s_utility_slot);
    if (s_utility_slot == UTILITY_SLOT_OSK) sr_state_fail(io, "OSK dialog holds the slot");
    if (!io->failed && (s_utility_slot < UTILITY_SLOT_NONE || s_utility_slot >= UTILITY_SLOT_OSK))
        sr_state_fail(io, "dialog %d holds the slot", s_utility_slot);
    SR_STATE_FIELD(io, s_utility_step_vcount);
    SR_STATE_FIELD(io, s_dlg_status);
    SR_STATE_FIELD(io, s_dlg_param);
    SR_STATE_FIELD(io, s_dlg_param_size);
    SR_STATE_FIELD(io, s_dlg_result);
    SR_STATE_FIELD(io, s_dlg_generation);
    SR_STATE_FIELD(io, s_dlg_work_started);
    SR_STATE_FIELD(io, s_dlg_work_done);
    /* Savedata retains its completed block after shutdown, even after another kind starts. */
    if (!dialog_block_ok(UTILITY_SLOT_SAVEDATA, s_dlg_status, s_dlg_param, s_dlg_param_size) ||
        (s_utility_slot == UTILITY_SLOT_SAVEDATA && !s_dlg_param) ||
        s_dlg_work_started > 1 || s_dlg_work_started != s_dlg_work_done ||
        (!s_dlg_work_done && s_dlg_result) ||
        (s_dlg_status != 2 && s_dlg_work_done != (s_dlg_status >= 3 || (!s_dlg_status && s_dlg_param))))
        sr_state_fail(io, "savedata dialog has inconsistent progress");
    utility_state_walk(io, &s_msg_dialog, "message");
    utility_state_walk(io, &s_net_dialog, "netconf");
    utility_state_walk(io, &s_gamedata_dialog, "gamedata");
    utility_state_walk(io, &s_sharing_dialog, "game sharing");
}

/* From hle_register_partition_savedata_handlers(). */
void hle_register_partition_savedata_utility(void) {
    sr_hle_register(0x50c4cd57, "sceUtilitySavedataInitStart", h_SavedataInitStart);
}

/* From hle_register_sysreg_handlers(). */
void hle_register_sysreg_utility(void) {
    sr_hle_register(0xa5da2406, "sceUtilityGetSystemParamInt", h_GetSystemParamInt);
    sr_hle_register(0x34b78343, "sceUtilityGetSystemParamString", h_GetSystemParamString);
}

/* From hle_register_unregistered_import_batch(). */
void hle_register_unregistered_import_utility(void) {
    sr_hle_register_unsupported(0x8c943191u, "sceImposeGetBatteryIconStatus", 0x80010086u);
}
