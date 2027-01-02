// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-11.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors

/* Modules: loading, starting and stopping modules, LoadExec and the exit callback. Extracted
 * from hle.c on 2026-10-31 (#307). */

#include "hle_internal.h"
#include "nk_port.h"
#include "../core/nk_shared_helpers.h" /* the output relay (#3750) */
#include "state_direct.h" /* direct save states: the loaded modules (#2146) */
#if defined(__3DS__) && defined(SR_LITE_COMPACT_MEMORY)
#include "../platform/n3ds/lite_log.h"
#endif
#include "ge_scene.h"
#include "cheats.h"            /* the cheats' end-of-run counts at sceKernelExitGame (#2639) */

/* The base of the resident image that holds `addr`, or 0. */
static uint32_t resident_image_base(uint32_t addr) {
    for (unsigned i = 0; i < s_prx_image_count; i++)
        if (addr >= s_prx_images[i].base && addr < s_prx_images[i].end) return s_prx_images[i].base;
    return 0u;
}

/* Register an export discovered while loading a PRX. The target is a guest address, never a
 * host function pointer. This makes module loading repeatable and keeps host ASLR out of
 * guest-visible state. Two resident images may export the same NID: each keeps its own entry,
 * the later one after the earlier, so a module that comes and goes never takes the other's
 * export with it (#5333). Any other entry for the NID is replaced. Returns 1 on success and 0
 * for an invalid/full registration. */
int sr_hle_register_late_import(uint32_t nid, uint32_t target) {
    if (!nid || !target || target == SR_HLE_LATE_BUILTIN) return 0;
    const uint32_t image = resident_image_base(target);
    hle_lock();
    unsigned lo = 0, hi = s_late_import_n;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        if (s_late_imports[mid].nid < nid) lo = mid + 1;
        else hi = mid;
    }
    /* Keep the entries other resident images own; drop the rest of this NID's. */
    unsigned end = lo, kept = lo;
    for (; end < s_late_import_n && s_late_imports[end].nid == nid; end++) {
        const uint32_t owner = resident_image_base(s_late_imports[end].target);
        if (owner && owner != image) s_late_imports[kept++] = s_late_imports[end];
    }
    if (kept != end) {
        memmove(&s_late_imports[kept], &s_late_imports[end],
                (s_late_import_n - end) * sizeof(s_late_imports[0]));
        s_late_import_n -= end - kept;
    }
    if (s_late_import_n == s_late_import_cap) {
        unsigned cap = s_late_import_cap ? s_late_import_cap * 2u : 256u;
        LateImportEntry *grown = cap > s_late_import_cap
            ? (LateImportEntry *)realloc(s_late_imports, (size_t)cap * sizeof(*grown))
            : NULL;
        if (!grown) { hle_unlock(); return 0; }
        s_late_imports = grown;
        s_late_import_cap = cap;
    }
    memmove(&s_late_imports[kept + 1], &s_late_imports[kept],
            (s_late_import_n - kept) * sizeof(s_late_imports[0]));
    s_late_imports[kept] = (LateImportEntry){nid, target};
    s_late_import_n++;
    hle_unlinked_import_forget_locked(nid);
    hle_unlock();
    return 1;
}
/* The extra PRXs are compiled into the native dispatch table, but their data segments are not
 * part of hst_image.bin. Read the PSP ELF module/export headers at load time and publish the
 * relocated guest entry points. PSP resident-library entries contain one combined table:
 * function NIDs, variable NIDs, function addresses, variable addresses. */
typedef struct { uint32_t type, off, va, pa, filesz, memsz, flags, align; } SrElfPhdr;

static uint32_t elf_vaddr_to_file(const SrElfPhdr *ph, unsigned n, uint32_t va, size_t file_len) {
    for (unsigned i = 0; i < n; i++) {
        if (ph[i].type != 1 || va < ph[i].va || va - ph[i].va >= ph[i].filesz) continue;
        uint64_t off = (uint64_t)ph[i].off + (va - ph[i].va);
        if (off <= UINT32_MAX && off <= file_len && file_len - (size_t)off >= 1u)
            return (uint32_t)off;
    }
    return UINT32_MAX;
}

/* Module-info pointers in a relocatable PRX can already be rebased by the loader
 * contract, while the export walker also accepts the base-relative form used by
 * older public fixtures. Keep both representations anchored to the ELF segments. */
static uint32_t prx_vaddr_to_file(const SrElfPhdr *ph, unsigned n, uint32_t va,
                                 uint32_t base, size_t file_len) {
    uint32_t off = elf_vaddr_to_file(ph, n, va, file_len);
    if (off == UINT32_MAX && base != 0u && va >= base)
        off = elf_vaddr_to_file(ph, n, va - base, file_len);
    return off;
}

/* A 32-bit byte offset must be representable as this host's long for fseek.
 * The limit travels as a parameter rather than being written inline so that a
 * host whose long is wider than 32 bits (LP64) still takes the comparison
 * instead of a tautology the compiler rejects. On Windows, where long is
 * 32-bit, this is exactly `(uint64_t)off <= (uint64_t)LONG_MAX`. */
static int sr_off_fits_long(uint32_t off, long limit) {
    return (uint64_t)off <= (uint64_t)limit;
}

static int valid_module_info(const uint8_t *mi, const SrElfPhdr *ph, unsigned phnum,
                             uint32_t base, size_t file_len) {
    uint32_t gp, ent_top, ent_end, stub_top, stub_end;
    uint16_t attributes; uint8_t major, minor;
    memcpy(&attributes, mi, 2); major = mi[2]; minor = mi[3];
    if (major > 10 || minor > 10) return 0;

    if (!mi[4]) return 0;
    char first = (char)mi[4];
    if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') || first == '_')) return 0;
    int has_null = 0;
    for (unsigned i = 4; i < 32; i++) {
        if (mi[i] == 0) { has_null = 1; break; }
        char ch = (char)mi[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.'))
            return 0;
    }
    if (!has_null) return 0;

    memcpy(&gp, mi + 32, 4);
    memcpy(&ent_top, mi + 36, 4);
    memcpy(&ent_end, mi + 40, 4);
    memcpy(&stub_top, mi + 44, 4);
    memcpy(&stub_end, mi + 48, 4);

    if (ent_top % 4 != 0 || ent_end % 4 != 0 || stub_top % 4 != 0 || stub_end % 4 != 0) return 0;
    if (ent_top == 0 || ent_end <= ent_top || ent_end - ent_top > 0x10000u) return 0;
    if (stub_end < stub_top || stub_end - stub_top > 0x10000u) return 0;

    return prx_vaddr_to_file(ph, phnum, ent_top, base, file_len) != UINT32_MAX;
}

/* Most stripped PRXs put the PspModuleInfo file offset in the executable PT_LOAD p_paddr.
 * A few Sony modules instead use that field for another resident-data address. Fall back to
 * the same conservative aligned scan used by the codegen analyzer, rather than interpreting
 * an export/NID table as module-info and silently publishing nothing. Pass 0 reads the one
 * 52-byte record at p_paddr; pass 1 scans the segment, read in windows that each hold every
 * candidate starting in them, not with a seek and a read per 4-byte step. */
static uint32_t find_module_info(FILE *f, const SrElfPhdr *ph, unsigned phnum,
                                 uint32_t base, size_t file_len, uint8_t mi[52]) {
    uint8_t window[4096];
    for (unsigned pass = 0; pass < 2; pass++) {
        for (unsigned i = 0; i < phnum; i++) {
            if (ph[i].type != 1 || !(ph[i].flags & 1) || !ph[i].filesz) continue;
            uint64_t begin64 = pass == 0 ? ph[i].pa : ph[i].off;
            uint64_t end64 = pass == 0 ? begin64 + 52u : (uint64_t)ph[i].off + ph[i].filesz;
            if (begin64 > UINT32_MAX || end64 > file_len || end64 < begin64) continue;
            uint32_t begin = (uint32_t)begin64;
            uint32_t end = (uint32_t)end64;
            if (pass == 0 && !begin) continue;
            uint32_t win_off = 0u, win_len = 0u;
            for (uint32_t off = begin; off <= end && end - off >= 52u; ) {
                if (win_len < 52u || off - win_off > win_len - 52u) {
                    uint32_t want = end - off;
                    if (want > (uint32_t)sizeof(window)) want = (uint32_t)sizeof(window);
                    if (!sr_off_fits_long(off, LONG_MAX) || fseek(f, (long)off, SEEK_SET) ||
                        fread(window, 1, want, f) != want) break;
                    win_off = off;
                    win_len = want;
                }
                const uint8_t *candidate = window + (off - win_off);
                if (valid_module_info(candidate, ph, phnum, base, file_len)) {
                    memcpy(mi, candidate, 52);
                    return off;
                }
                if (UINT32_MAX - off < 4u) break;
                off += 4u;
            }
        }
    }
    return UINT32_MAX;
}

/* Append new policies to keep the values in saved states. */
typedef enum {
    MODULE_START_ALLOW_ALL,
    MODULE_START_DEFAULT,
    MODULE_START_NONE,
    MODULE_START_OWN
} ModuleStartPolicy;

static ModuleStartPolicy module_start_policy(void) {
    const char *e = getenv("SR_REAL_MODULE_START");
    if (e == NULL || e[0] == '\0') return MODULE_START_DEFAULT;
    if (strcmp(e, "1") == 0) return MODULE_START_ALLOW_ALL;
    if (strcmp(e, "0") == 0) return MODULE_START_NONE;
    if (strcmp(e, "own") == 0) return MODULE_START_OWN;
    static int s_logged_bad_value = 0;
    if (!s_logged_bad_value) {
        s_logged_bad_value = 1;
        fprintf(stderr, "SR_REAL_MODULE_START: unsupported value \"%s\"; using the default "
                        "(translated libfont and guest-placed module startup)\n", e);
    }
    return MODULE_START_DEFAULT;
}

/* A module-name test, not a substring test: the match has to be a whole path
 * element, so a path such as mylibfont.prx.bak cannot take a module's behavioural
 * path. The element is compared without regard to ASCII case, as the PSP's file
 * systems compare names: a title that loads disc0:/.../MODULE/LIBFONT.PRX loads the
 * same libfont as one that spells it libfont.prx. `name` is lower case. */
static int module_path_is(const char *path, const char *name) {
    size_t span;
    if (!path || !name) return 0;
    span = strlen(name);
    for (const char *hit = path; *hit; hit++) {
        size_t i;
        if (hit != path && hit[-1] != '/' && hit[-1] != '\\') continue;
        for (i = 0; i < span; i++) {
            char c = hit[i];
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            if (c != name[i]) break;
        }
        if (i == span && (hit[span] == '\0' || hit[span] == '/' || hit[span] == '\\')) return 1;
    }
    return 0;
}

/* A path on device, which is lower case and ends in ':'. Device names are
 * case-insensitive. */
static int module_path_on_device(const char *path, const char *device) {
    for (size_t i = 0; device[i]; i++) {
        char c = path ? path[i] : '\0';
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != device[i]) return 0;
    }
    return 1;
}

/* The path names a device that a PSP does not have: a name before the first ':' that is none of its
 * filesystems and block devices, with or without a unit number. */
static int module_path_device_unknown(const char *path) {
    static const char *const k_devices[] = {"disc", "umd", "isofs", "ms", "fatms", "msstor", "msstor0p", "host",
                                            "flash", "flashfat", "lflash", "ef", "fatef", "eflash"};
    const char *colon = path ? strchr(path, ':') : NULL;
    if (!colon) return 0;
    size_t length = (size_t)(colon - path);
    while (length > 0u && path[length - 1u] >= '0' && path[length - 1u] <= '9') length--;
    for (size_t i = 0; i < sizeof(k_devices) / sizeof(k_devices[0]); ++i)
        if (strlen(k_devices[i]) == length && module_path_on_device(path, k_devices[i])) return 0;
    return 1;
}

/* The running program came from the disc: the program the last sceKernelLoadExec booted, or
 * before any LoadExec the boot path the driver seeds, names disc0: or umd0:. */
static int module_program_from_disc(void) {
    const char *program = s_loadexec_program_path[0] ? s_loadexec_program_path
                                                     : getenv("SR_BOOT_PATH");
    return module_path_on_device(program, "disc0:") || module_path_on_device(program, "umd0:");
}

/* Text/data/bss sizes of a PRX image as the kernel's loader sums them (uOFW
 * src/kd/loadcore/loadelf.c): with a section table, CheckElfSectionPRX -- PROGBITS sections
 * flagged exactly ALLOC|EXECINSTR or ALLOC are text, WRITE|ALLOC data, NOBITS WRITE|ALLOC
 * bss; without one, CheckElfSection -- PT_LOAD file bytes are text when executable and data
 * otherwise, memory past the file bytes bss. Returns 0 when the headers are malformed. */
static int prx_text_data_bss(const unsigned char *elf, size_t len, uint32_t *text,
                             uint32_t *data, uint32_t *bss) {
    uint64_t t = 0, d = 0, b = 0;
    if (!elf || len < 52u || memcmp(elf, "\177ELF\1\1", 6) != 0) return 0;
    uint32_t phoff, shoff; uint16_t phentsize, phnum, shentsize, shnum, shstrndx;
    memcpy(&phoff, elf + 28, 4); memcpy(&shoff, elf + 32, 4);
    memcpy(&phentsize, elf + 42, 2); memcpy(&phnum, elf + 44, 2);
    memcpy(&shentsize, elf + 46, 2); memcpy(&shnum, elf + 48, 2); memcpy(&shstrndx, elf + 50, 2);
    if (shoff > 0u) {
        if (shnum == 0u || shstrndx >= shnum || shentsize < 40u ||
            (uint64_t)shoff + (uint64_t)shentsize * shnum > len)
            return 0;
        for (uint32_t i = 0; i < shnum; i++) {
            const unsigned char *sh = elf + shoff + (size_t)i * shentsize;
            uint32_t type, flags, size;
            memcpy(&type, sh + 4, 4); memcpy(&flags, sh + 8, 4); memcpy(&size, sh + 20, 4);
            if (type == 1u) {                                   /* SHT_PROGBITS */
                if (flags == 6u || flags == 2u) t += size;      /* ALLOC|EXECINSTR, ALLOC */
                else if (flags == 3u) d += size;                /* WRITE|ALLOC */
            } else if (type == 8u && flags == 3u) {             /* SHT_NOBITS, WRITE|ALLOC */
                b += size;
            }
        }
    } else {
        if (phentsize < 32u || (uint64_t)phoff + (uint64_t)phentsize * phnum > len) return 0;
        for (uint32_t i = 0; i < phnum; i++) {
            const unsigned char *ph = elf + phoff + (size_t)i * phentsize;
            uint32_t type, filesz, memsz, flags;
            memcpy(&type, ph, 4); memcpy(&filesz, ph + 16, 4); memcpy(&memsz, ph + 20, 4);
            memcpy(&flags, ph + 24, 4);
            if (type != 1u) continue;
            if (flags & 1u) t += filesz; else d += filesz;
            if (filesz < memsz) b += memsz - filesz;
        }
    }
    if (t > UINT32_MAX || d > UINT32_MAX || b > UINT32_MAX) return 0;
    *text = (uint32_t)t; *data = (uint32_t)d; *bss = (uint32_t)b;
    return 1;
}
static int hle_loadexec_dialog_busy(void);

#define SR_LOAD_EXEC_MAX_ARGS (64u * 1024u)
SrLoadExecRequest s_loadexec_request;
int s_loadexec_pending;

/* The thread a module entry (module_start or module_stop) runs on. A stop entry takes the
 * module-init priority and the default stack unless the caller's SceKernelSMOption says
 * otherwise; module_start_thread() builds the start entry's. */
typedef struct ModuleEntryThread {
    int priority;
    uint32_t stack_size;
    uint32_t attr;
    int self_stop;
} ModuleEntryThread;
#define MODULE_STOP_THREAD_DEFAULT ((ModuleEntryThread){SCE_KERNEL_MODULE_INIT_PRIORITY, 0u, 0u, 0})
#define SCE_KERNEL_TH_USER_DEFAULT_STACK   0x40000u
#define SCE_KERNEL_TH_USER_MODE            0x80000000u
/* The system library's module_start_thread_parameter variable (tools/codegen.py
 * MODULE_START_THREAD_PARAMETER_NID reads the main module's). */
#define SR_PRX_NID_MODULE_START_THREAD_PARAM 0x0F7C276Cu

/* The two module-manager entries, as their diagnostics name them. */
typedef struct ModuleEntryKind {
    const char *tag;          /* START or STOP, in the line names */
    const char *kind;         /* start or stop */
    const char *entry;        /* module_start or module_stop */
    const char *thread_name;  /* the name the entry thread is created with */
    const char *pending;      /* the state a caller leaves while the entry still runs */
} ModuleEntryKind;
/* PSP-MODULE-START-001 measures the start thread's name. The stop thread's name is this
 * runtime's own (uOFW names it SceKernelModmgrStop; not measured). */
static const ModuleEntryKind k_module_start_entry = {
    "START", "start", "module_start", "SceModmgrStart", "starting"};
static const ModuleEntryKind k_module_stop_entry = {
    "STOP", "stop", "module_stop", "module_stop", "stopping"};

/* The attributes a SceKernelSMOption may ask for: NO_FILLSTACK, CLEAR_STACK, LOW_STACK, the
 * unnamed 0x00800000, USE_VFPU and NEVERUSE_FPU (uOFW THREAD_SM_LEGAL_ATTR). */
#define MODULE_SM_LEGAL_ATTR 0x00f06000u
#define MODULE_SM_OPTION_SIZE 20u
#define GUEST_MODULE_PARTITION_USER 2u
/* The module manager's answer to an address it won't read, not the 0x80000103 of other libraries:
 * PSP-HLE-MODULE-CALLS-001 mc-id-no-module and -002 me-args-kernel. */
#define MODULE_MGR_ILLEGAL_ADDR 0x800200d3u
#define GUEST_MODULE_PARTITION_LAST 6u

/* Only 9 was measured for a partition or a position that does not exist; any other says so. */
static void module_option_note(const char *what, uint32_t value) {
    if (value != 9u)
        fprintf(stderr, "PRX_MODULE_OPTION_UNMEASURED: %s %u is refused as 9 is, which a PSP was asked for\n",
                what, (unsigned)value);
}

/* A load or start option whose size is not the structure's 20 bytes. */
static void module_option_size_note(const char *kind, uint32_t size, uint32_t sdk, int refused) {
    fprintf(stderr, "PRX_MODULE_OPTION_SIZE: %s option of size %u, not 20, with SDK version 0x%08x: %s\n", kind,
            (unsigned)size, (unsigned)sdk, refused ? "refused with 0x800201bc" : "taken");
}

/* A buffer the module manager takes from a user program: neither its address, its size nor its end
 * has bit 31 set (uOFW f7b0623168842f02cddbdbf9437ac0c2380c51c8 include/common/registers.h,
 * pspK1DynBufOk), and it is guest memory. sr_guest_span_readable alone would take the kernel's
 * alias of a user address. uOFW-read, not PSP-measured. */
static int module_user_buffer(uint32_t addr, uint32_t size) {
    return !((addr | size | (addr + size)) & 0x80000000u) && sr_guest_span_readable(addr, size);
}

/* What refuses a load, start or stop option of `size` bytes, or 0 (uOFW
 * src/kd/modulemgr/loadModuleChecks_inline.h, _checkLMOptionConditions and
 * _checkSMOptionConditions). A wrong size is refused with SDK 6.06 declared and taken with no SDK
 * version: measured (PSP-HLE-MODULE-CALLS-003, and -001 mc-load-opt-size-0, -16). That it is refused
 * from 2.08 on, and the answer to an address, are uOFW-read, not PSP-measured. */
static uint32_t module_option_error(const char *kind, uint32_t option, uint32_t size) {
    if (!module_user_buffer(option, size)) return MODULE_MGR_ILLEGAL_ADDR;
    const uint32_t declared = MEM_R32(option), sdk = sr_sdkver_get(&g_sdk_version);
    if (declared == size) return 0u;
    const int refused = (sdk & 0xffff0000u) >= 0x02080000u;
    module_option_size_note(kind, declared, sdk, refused);
    return refused ? SCE_KERNEL_ERROR_ILLEGAL_SIZE : 0u;
}

/* Apply a SceKernelSMOption {size, mpIdStack, stackSize, priority, attribute}, as the module
 * manager reads it (uOFW src/kd/modulemgr/loadModuleChecks_inline.h, _checkSMOptionConditions,
 * and modulemgr.c, _StopModule and _PrologueModule): a size from SDK 2.08 on, legal attributes,
 * and a zero priority or stack size leaving the default in place. The option's attribute is
 * stored in thread->attr. Only the user partition is modelled for the stack, so another one is
 * refused by name. */
static uint32_t read_module_sm_option(uint32_t option, ModuleEntryThread *thread,
                                      const ModuleEntryKind *k) {
    if (!option) return 0u;
    const uint32_t error = module_option_error(k->kind, option, MODULE_SM_OPTION_SIZE);
    if (error) return error;
    const uint32_t mpid = MEM_R32(option + 4u), stack_size = MEM_R32(option + 8u);
    const uint32_t priority = MEM_R32(option + 12u), attr = MEM_R32(option + 16u);
    if (attr & ~MODULE_SM_LEGAL_ATTR) return 0x80020001u; /* SCE_KERNEL_ERROR_ERROR */
    if (mpid > GUEST_MODULE_PARTITION_LAST) { /* PSP-HLE-MODULE-CALLS-001 mc-start-opt-partition-9 */
        module_option_note("partition", mpid);
        return SCE_KERNEL_ERROR_PARTITION_MISMATCH;
    }
    if (mpid != 0u && mpid != GUEST_MODULE_PARTITION_USER) {
        fprintf(stderr, "SEMANTIC_BOUNDARY: MODULE_%s_PARTITION_UNSUPPORTED: %s thread stack "
                        "in partition %u; only the user partition is modelled; refusing\n",
                k->tag, k->kind, (unsigned)mpid);
        return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;
    }
    if (priority != 0u) thread->priority = (int)priority;
    if (stack_size != 0u) thread->stack_size = stack_size;
    thread->attr = attr;
    return 0u;
}

/* The thread module_start runs on, as the module manager creates it (uOFW
 * src/kd/modulemgr/modulemgr.c, _PrologueModule; PSP-MODULE-START-001 measures the defaults):
 * the option's priority and stack size when non-zero, else the module's declared
 * module_start_thread_parameter, else the module-init priority 32 and the 256 KiB user stack.
 * The attribute is the declared one plus the option's legal bits, with the top nibble cleared
 * and the user-mode bit set. Returns the option's error, before any thread exists. */
static uint32_t module_start_thread(const LoadedModule *mod, uint32_t option,
                                    ModuleEntryThread *thread) {
    int priority = SCE_KERNEL_MODULE_INIT_PRIORITY;
    uint32_t stack_size = 0u, declared_attr = 0u;
    if (mod->info.has_start_thread_param) {
        priority = (int)mod->info.start_thread_priority;
        stack_size = mod->info.start_thread_stack_size;
        declared_attr = mod->info.start_thread_attr;
    }
    ModuleEntryThread t = {priority, stack_size, 0u, 0};
    uint32_t error = read_module_sm_option(option, &t, &k_module_start_entry);
    if (error != 0u) return error;
    if (t.stack_size == 0u) t.stack_size = SCE_KERNEL_TH_USER_DEFAULT_STACK;
    t.attr = ((declared_attr | t.attr) & ~0xf0000000u) | SCE_KERNEL_TH_USER_MODE;
    *thread = t;
    return 0u;
}

/* PSP-HLE-MODULE-SELF-001 (hle-module-self-live, boot 454): module_stop gets a stack copy.
 * The word past RAM is zero. For a short source, keep the readable bytes and zero the rest
 * in the argument slot sched_start_thread uses, just below the 0x100-byte k0 block. */
static int self_stop_args(uint32_t uid, uint32_t len, uint32_t *argp) {
    SrThreadInfo info;
    if (sched_thread_info(uid, &info) != 0 || info.stackSize < 0x100u ||
        len > info.stackSize - 0x100u || !sr_guest_span_writable(info.stack, info.stackSize))
        return 0;
    if (*argp && sr_guest_span_readable(*argp, len)) return 1;
    uint32_t dst = info.stack + info.stackSize - 0x100u - ((len + 15u) & ~15u);
    if (dst < info.stack || !sr_guest_span_writable(dst, len)) return 0;
    for (uint32_t i = 0; i < len; ++i)
        MEM_W8(dst + i, *argp && sr_guest_span_readable(*argp + i, 1u) ? MEM_R8(*argp + i) : 0u);
    *argp = dst;
    return 1;
}

/* module_start and module_stop are module-manager entries, so each runs in a guest thread of
 * its own (uOFW modulemgr.c, _StartModule and _StopModule). The scheduler copies argp to the
 * entry thread's stack before starting it, then this caller joins and deletes the temporary
 * thread, and the entry's status is that thread's exit status. *running_out is set when the
 * call fails with the entry still running on its thread: the module is then in neither state,
 * and the caller leaves it STARTING or STOPPING so no second call runs the entry beside the
 * first. */
static uint32_t module_entry_thread_invoke(CpuState *caller, const LoadedModule *mod,
                                           uint32_t entry, const ModuleEntryKind *k,
                                           ModuleEntryThread thread, uint32_t arglen,
                                           uint32_t argp, uint32_t *status_out,
                                           int *running_out) {
    *running_out = 0;
    if (!caller || !mod || !entry || sched_current_uid() == 0u) {
        fprintf(stderr, "PRX_MODULE_%s_THREAD_UNAVAILABLE_SYNTHETIC: no running guest "
                        "thread or %s entry; refusing inline execution\n", k->tag, k->kind);
        return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;
    }
    /* uOFW start-stopModule.c checks the block only when argp is not NULL; a NULL block with
     * a length starts the thread with no argument, as sched_start_thread models it. */
    if (argp != 0u && arglen != 0u && (((argp | arglen | (argp + arglen)) & 0x80000000u) != 0u ||
                                       (!thread.self_stop && !sr_guest_span_readable(argp, arglen))))
        return MODULE_MGR_ILLEGAL_ADDR;
    /* The module manager creates the entry thread with sceKernelCreateThread (uOFW
     * modulemgr.c, _PrologueModule and _StopModule), whose user-thread priority range is
     * 8..0x77 and whose smallest stack is 0x200 bytes; anything else is that call's error, no entry
     * runs and the module stays loaded (PSP-HLE-MODULE-CALLS-001 mc-start-opt-priority-5, -0x7f and
     * mc-start-opt-stack-0x10; for a stop, inferred). */
    if (thread.priority < 0x08 || thread.priority > 0x77) {
        fprintf(stderr, "PRX_MODULE_%s_THREAD_PRIORITY: %s thread priority 0x%x is outside "
                        "8..0x77; refusing with ILLEGAL_PRIORITY\n", k->tag, k->kind,
                (unsigned)thread.priority);
        return SCE_KERNEL_ERROR_ILLEGAL_PRIORITY;
    }
    if (thread.stack_size != 0u && thread.stack_size < 0x200u)
        return 0x80020194u; /* SCE_KERNEL_ERROR_ILLEGAL_STACK_SIZE */
    /* With dispatch or interrupts suspended the join below cannot wait. Refuse before the entry
     * thread exists, or the entry would run later behind a module still reported in its old
     * state. The result is the wait's own; the PSP's return here is unmeasured. */
    if (!sched_wait_permitted()) {
        fprintf(stderr, "PRX_MODULE_%s_THREAD_CAN_NOT_WAIT: dispatch or interrupts are "
                        "suspended, so the caller cannot join a %s thread; refusing before "
                        "%s starts\n", k->tag, k->kind, k->entry);
        return SCE_KERNEL_ERROR_CAN_NOT_WAIT;
    }

    uint32_t thread_uid = sched_create_thread_ex(entry, thread.priority, thread.stack_size,
                                                 thread.attr, k->thread_name);
    if (!thread_uid) return SCE_KERNEL_ERROR_NO_MEMORY;
    /* A module's own entry runs with its own $gp: the value its module info records, relocated
     * by the loader, wherever the module was placed. A fixed-address module that records none
     * keeps the caller's. */
    uint32_t gp = (mod->runtime_placed || mod->gp != 0u) ? mod->gp : caller->r[28];
    if (sched_thread_set_gp(thread_uid, gp) != 0) {
        (void)sched_delete_thread(thread_uid);
        fprintf(stderr, "PRX_MODULE_%s_THREAD_GP_SYNTHETIC: failed to seed $gp; refusing\n",
                k->tag);
        return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;
    }
    if (thread.self_stop && argp && arglen && !self_stop_args(thread_uid, arglen, &argp)) {
        (void)sched_delete_thread(thread_uid);
        fprintf(stderr, "PRX_SELFSTOP_ARG_COPY: cannot fit %u bytes on the stop stack\n", arglen);
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }
    uint32_t rc = sched_start_thread(thread_uid, arglen, argp);
    if (rc != 0u) {
        (void)sched_delete_thread(thread_uid);
        return rc;
    }

    caller->r[4] = thread_uid;
    caller->r[5] = 0u;
    const uint32_t module_uid = mod->uid;
    LoadedModule *running = find_loaded_module(module_uid);
    if (running) {
        running->entry_thread = thread_uid;
        running->entry_caller = sched_current_uid();
    }
    uint32_t join_rc = h_WaitThreadEnd_impl(caller, 0);
    /* No thread runs between here and the caller's new state for the module. */
    running = find_loaded_module(module_uid);
    if (running) running->entry_thread = running->entry_caller = 0u;
    sched_wake(module_uid);
    /* The module's status is the entry thread's exit status, not the join's result: a join
     * another thread released (ReleaseWaitThread) ends without the entry thread ending. Whether
     * the entry thread still runs is read from its state, never from that status: the entry
     * may return any value, NOT_DORMANT (0x800201A4) among them. */
    SrThreadInfo entry_info;
    if (sched_thread_info(thread_uid, &entry_info) != 0) {
        /* The entry thread is gone: it ended with sceKernelExitDeleteThread. It has ended, and
         * its status is the join's result, as uOFW _StartModule takes it from
         * sceKernelWaitThreadEnd and ignores sceKernelDeleteThread's result. uOFW-read, not
         * PSP-measured. */
        if (status_out) *status_out = join_rc;
        return 0u;
    }
    if (!sched_is_dormant(thread_uid)) {
        *running_out = 1;
        fprintf(stderr, "PRX_MODULE_%s_THREAD_JOIN_INTERRUPTED: the join on %s thread "
                        "uid=0x%x ended with 0x%08x while %s still runs; the module "
                        "stays %s\n", k->tag, k->kind, thread_uid, join_rc, k->entry,
                k->pending);
        return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;
    }
    uint32_t module_status = sched_thread_exit_status(thread_uid);
    uint32_t delete_rc = sched_delete_thread(thread_uid);
    if (delete_rc != 0u) {
        fprintf(stderr, "PRX_MODULE_%s_THREAD_JOIN_SYNTHETIC: %s thread uid=0x%x "
                        "did not become deletable (0x%08x); refusing module transition\n",
                k->tag, k->kind, thread_uid, delete_rc);
        return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;
    }
    if (status_out) *status_out = module_status;
    return 0u;
}

static uint32_t module_stop_thread_invoke(CpuState *caller, const LoadedModule *mod,
                                          ModuleEntryThread thread, uint32_t arglen, uint32_t argp,
                                          uint32_t *status_out, int *running_out) {
    return module_entry_thread_invoke(caller, mod, mod ? mod->module_stop : 0u,
                                      &k_module_stop_entry, thread, arglen, argp, status_out,
                                      running_out);
}

/* Claim a module record, reusing a slot a previous unload released before growing the
 * table. Returns NULL only when all slots hold live modules. */
LoadedModule *alloc_loaded_module_slot(void) {
    for (int i = 0; i < s_nloaded_modules; i++) {
        if (!s_loaded_modules[i].in_use) {
            /* A released record still holds the dead module's uid, path and entry
             * addresses. Clear it and claim it here, so the caller cannot install a
             * module that find_loaded_module() and retire_loaded_module() both refuse
             * to see because in_use was never set. */
            LoadedModule *reused = &s_loaded_modules[i];
            memset(reused, 0, sizeof(*reused));
            reused->in_use = 1;
            return reused;
        }
    }
    if (s_nloaded_modules >= (int)(sizeof(s_loaded_modules) / sizeof(s_loaded_modules[0])))
        return NULL;
    LoadedModule *mod = &s_loaded_modules[s_nloaded_modules++];
    memset(mod, 0, sizeof(*mod));
    mod->in_use = 1;
    return mod;
}

uint32_t s_last_prx_entry = 0;
uint32_t s_last_prx_stop = 0;
uint32_t s_last_prx_base = 0;
/* A host-served export outside the selected libraries wins in either order. */
static ModuleExports s_last_prx_exports;
/* The $gp of the image load_prx_image last staged or found resident, as its module info
 * records it after relocation. */
static uint32_t s_last_prx_gp = 0;

static int guest_module_owns_library(const char *lib);
static const char *var_export_add(const char *lib, uint32_t nid, uint32_t addr, uint32_t owner);

/* host_path is the module as staged (guest_module_path(): <SR_MODULE_DIR>/<file>), UTF-8. A path
 * that does not open is a missing module, reported by name; the same name under another
 * directory is never taken in its place. */
unsigned register_prx_exports(const char *host_path, uint32_t base) {
    const int own = module_start_policy() == MODULE_START_OWN;
    s_last_prx_exports = MODULE_EXPORTS_OTHER;
    FILE *f = sr_fopen_utf8(host_path, L"rb");
    uint8_t eh[52], mi[52];
    SrElfPhdr ph[16];
    unsigned registered = 0;
    size_t file_len = 0;
    if (!f) {
        fprintf(stderr, "register_prx_exports: FAILED to open %s (errno=%d)\n", host_path, errno);
        goto out;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fprintf(stderr, "register_prx_exports: FAILED to seek %s\n", host_path);
        goto out;
    }
    long file_size = ftell(f);
    if (file_size < 0 || (uint64_t)file_size > SIZE_MAX || fseek(f, 0, SEEK_SET) != 0) {
        fprintf(stderr, "register_prx_exports: FAILED to size %s\n", host_path);
        goto out;
    }
    file_len = (size_t)file_size;
    if (file_len < sizeof(eh)) {
        fprintf(stderr, "register_prx_exports: truncated ELF header in %s\n", host_path);
        goto out;
    }
    if (fread(eh, 1, sizeof(eh), f) != sizeof(eh)) {
        fprintf(stderr, "register_prx_exports: FAILED to read ELF header from %s\n", host_path);
        goto out;
    }
    if (memcmp(eh, "\177ELF\1\1", 6)) {
        fprintf(stderr, "register_prx_exports: INVALID ELF magic in %s\n", host_path);
        goto out;
    }
    uint32_t phoff; uint16_t phentsz, phnum;
    memcpy(&phoff, eh + 28, 4); memcpy(&phentsz, eh + 42, 2); memcpy(&phnum, eh + 44, 2);
    uint32_t e_entry = 0;
    memcpy(&e_entry, eh + 24, 4);
    /* An entry of 0 is the module's first address. 0xFFFFFFFF declares no entry at all: a
     * library module such as a retail libfont has no start routine, and its first function
     * is not one (#363). */
    if (e_entry != 0xFFFFFFFFu && e_entry <= UINT32_MAX - base) {
        s_last_prx_entry = base + e_entry;
    }
    uint64_t ph_bytes = (uint64_t)phentsz * phnum;
    if (phentsz != 32 || !phnum || phnum > 16 || ph_bytes > file_len || phoff > file_len - (size_t)ph_bytes ||
        phoff > (uint32_t)LONG_MAX || fseek(f, (long)phoff, SEEK_SET)) {
        fprintf(stderr, "register_prx_exports: INVALID phdr params in %s (phentsz=%u, phnum=%u, phoff=%u)\n",
                host_path, phentsz, phnum, phoff);
        goto out;
    }
    if (fread(ph, sizeof(ph[0]), phnum, f) != phnum) {
        fprintf(stderr, "register_prx_exports: FAILED to read phdrs from %s\n", host_path);
        goto out;
    }

    uint32_t mioff = find_module_info(f, ph, phnum, base, file_len, mi);
    if (mioff == UINT32_MAX) {
        fprintf(stderr, "register_prx_exports: FAILED to find module info in %s\n", host_path);
        goto out;
    }
    uint32_t ent_top, ent_end;
    memcpy(&ent_top, mi + 36, 4); memcpy(&ent_end, mi + 40, 4);
    if (ent_end < ent_top || ent_end - ent_top > 0x10000u) {
        fprintf(stderr, "register_prx_exports: INVALID export range in %s (0x%x - 0x%x)\n",
                host_path, ent_top, ent_end);
        goto out;
    }

    for (uint32_t ent = ent_top; ent <= ent_end && ent_end - ent >= 16u;) {
        uint8_t e[16];
        uint32_t off = prx_vaddr_to_file(ph, phnum, ent, base, file_len);
        if (off == UINT32_MAX || (uint64_t)off + sizeof(e) > file_len || off > (uint32_t)LONG_MAX ||
            fseek(f, (long)off, SEEK_SET) || fread(e, 1, sizeof(e), f) != sizeof(e)) break;
        unsigned words = e[8], nvars = e[9]; uint16_t nfuncs; uint32_t table;
        memcpy(&nfuncs, e + 10, 2); memcpy(&table, e + 12, 4);
        unsigned count = (unsigned)nfuncs + nvars;
        if (words < 4 || words > 0x40 || count > 1024) break;
        uint32_t toff = prx_vaddr_to_file(ph, phnum, table, base, file_len);
        if (toff != UINT32_MAX && count) {
            uint64_t pair_bytes = (uint64_t)count * 2u * sizeof(uint32_t);
            if (pair_bytes > SIZE_MAX || pair_bytes > file_len || (uint64_t)toff + pair_bytes > file_len || toff > (uint32_t)LONG_MAX)
                break;
            uint32_t *pairs = (uint32_t *)malloc((size_t)pair_bytes);
            if (!pairs) break;
            if (!fseek(f, (long)toff, SEEK_SET) && fread(pairs, sizeof(uint32_t), count * 2u, f) == count * 2u) {
                /* A named library's variables: importers waiting for them link now (#308).
                 * The image is owned by its load base, so its unload unlinks them. */
                uint32_t name_ptr;
                memcpy(&name_ptr, e, 4);
                char lib[SR_PRX_LIBNAME_LEN] = "";
                uint32_t name_off = (nvars || own) && name_ptr
                    ? prx_vaddr_to_file(ph, phnum, name_ptr, base, file_len) : UINT32_MAX;
                if (name_off != UINT32_MAX && name_off <= (uint32_t)LONG_MAX &&
                    !fseek(f, (long)name_off, SEEK_SET)) {
                    size_t got = fread(lib, 1, sizeof(lib) - 1u, f);
                    lib[got < sizeof(lib) ? got : sizeof(lib) - 1u] = '\0';
                }
                for (unsigned j = 0; lib[0] != '\0' && j < nvars; j++) {
                    uint32_t target = pairs[count + nfuncs + j];
                    const char *why = target <= UINT32_MAX - base
                        ? var_export_add(lib, pairs[nfuncs + j], base + target, base) : NULL;
                    if (why) {
                        nk_guest_log("SEMANTIC_BOUNDARY: VARIABLE_IMPORT_INVALID: %s exports %s "
                                        "0x%08x, but %s\n", host_path, lib, pairs[nfuncs + j], why);
                        fflush(stderr);
                        exit(1);
                    }
                }
                int media = own && guest_module_owns_library(lib);
                if (media && nfuncs && s_last_prx_exports != MODULE_EXPORTS_HOST)
                    s_last_prx_exports = MODULE_EXPORTS_MEDIA;
                for (unsigned i = 0; i < nfuncs; i++) {
                    uint32_t target = pairs[count + i];
                    /* Export targets are PRX-relative virtual addresses.  Zero is a
                     * valid relative entry point when the module is loaded at a
                     * nonzero base; only reject the final absolute-address wrap. */
                    if (target <= UINT32_MAX - base &&
                        sr_hle_register_late_import(pairs[i], base + target)) registered++;
                    if (!media && hle_find(pairs[i])) s_last_prx_exports = MODULE_EXPORTS_HOST;
                    if (target <= UINT32_MAX - base) {
                        if (pairs[i] == 0xd632acdbu) {
                            s_last_prx_entry = base + target;
                        } else if (pairs[i] == SR_PRX_NID_MODULE_STOP) {
                            s_last_prx_stop = base + target;
                        }
                    }
                }
            }
            free(pairs);
        }
        uint32_t advance = (uint32_t)words * 4u;
        if (advance == 0 || UINT32_MAX - ent < advance) break;
        ent += advance;
    }
out:
    if (f) fclose(f);
    if (registered) fprintf(stderr, "HLE: registered %u late imports from %s at 0x%08x\n",
                            registered, host_path, base);
    return registered;
}

#ifdef SR_HLE_THREAD_SELFTEST
/* Keep the synthetic PRX fixture on the same parser and publication path as production.
 * This symbol is compiled only into hle-thread-selftest; normal runtime builds cannot depend
 * on test-only loader entry points. */
unsigned sr_hle_test_register_prx_exports(const char *host_path, uint32_t base) {
    return register_prx_exports(host_path, base);
}
int sr_hle_test_last_prx_host_served(void) { return s_last_prx_exports == MODULE_EXPORTS_HOST; }
#endif

/* The staged path of a guest module, <root>/<file>, as UTF-8. The root is SR_MODULE_DIR, read
 * through the wide environment on Windows, so a directory with characters outside the ANSI code
 * page (a Japanese profile folder) is the directory the files are opened in; unset or empty, it
 * is the default extraction folder. Returns 0 when the variable cannot be read or the path does
 * not fit. */
static int guest_module_path(char *out, size_t size, const char *file) {
    char *configured = NULL;
    int present = 0;
    if (!size) return 0;
    out[0] = '\0';
    if (!file || !file[0] || !sr_utf8_env_alloc(L"SR_MODULE_DIR", &configured, &present)) {
        free(configured);
        return 0;
    }
    const char *root = present && configured && configured[0]
                           ? configured : "place_game_here/EXTRACTED/decrypted";
    int written = snprintf(out, size, "%s/%s", root, file);
    free(configured);
    if (written <= 0 || (size_t)written >= size) {
        out[0] = '\0';
        return 0;
    }
    return 1;
}

/* ---- Late-module image load (L4) ----
 * The recompiler translates a late module's code ahead of time at its manifest base,
 * but the module's initialised data (.data/.rodata, relocated pointer tables, strings)
 * only exists in guest RAM if the loader puts it there. The clean-room loader
 * (prx_loader.c) relocates the image; its only guest access is sr_prx_guest_write,
 * which this runtime implements as a host staging buffer so nothing touches guest RAM
 * until the module's exact range [base, end) has been reserved in the user partition. */
static uint8_t *s_prx_stage;
uint32_t s_prx_stage_base, s_prx_stage_len, s_prx_stage_cap;
int s_prx_staging;

int sr_prx_guest_write(uint32_t guest_addr, const void *src, uint32_t n) {
    if (!s_prx_staging || guest_addr < s_prx_stage_base || (n && !src)) return 1;
    uint64_t off = (uint64_t)guest_addr - s_prx_stage_base;
    uint64_t end = off + n;
    if (end > 0x04000000u) return 1;            /* larger than all of user RAM */
    if (end > s_prx_stage_cap) {
        uint64_t cap = s_prx_stage_cap ? s_prx_stage_cap : 0x10000u;
        while (cap < end) cap *= 2u;
        uint8_t *grown = (uint8_t *)realloc(s_prx_stage, (size_t)cap);
        if (!grown) return 1;
        memset(grown + s_prx_stage_cap, 0, (size_t)(cap - s_prx_stage_cap));
        s_prx_stage = grown;
        s_prx_stage_cap = (uint32_t)cap;
    }
    if (n) memcpy(s_prx_stage + off, src, n);
    if (end > s_prx_stage_len) s_prx_stage_len = (uint32_t)end;
    return 0;
}

void mark_module_started(uint32_t entry) {
    for (unsigned i = 0; i < s_prx_image_count; i++) {
        if (entry >= s_prx_images[i].base && entry < s_prx_images[i].end && !s_prx_images[i].started) {
            s_prx_images[i].started = 1;
            atomic_fetch_add_explicit(&s_prx_started_count, 1, memory_order_release);
            sr_import_module_started(hle_cosim_export);
        }
    }
}

/* The next record after `after` (NULL: the first) of another image of `code` (#3974), or NULL. */
static const LoadedModule *next_module_instance(const SrModuleCode *code, const LoadedModule *after) {
    const LoadedModule *end = s_loaded_modules + s_nloaded_modules;
    for (const LoadedModule *mod = after ? after + 1 : s_loaded_modules; code && mod < end; mod++)
        if (mod->in_use && mod->code == code) return mod;
    return NULL;
}

/* The other instance of `mod`'s module that has its libraries registered, or NULL. The module
 * manager registers them before it runs module_start and releases them after module_stop. The
 * loader core refuses a name that is registered already, and the module stays loaded; a weak
 * library is passed over instead, and the module starts without it (uOFW
 * f7b0623168842f02cddbdbf9437ac0c2380c51c8 src/kd/modulemgr/modulemgr.c, ModuleRegisterLibraries
 * and _EpilogueModule; src/kd/loadcore/loadcore.c, doRegisterLibrary). uOFW-read, not
 * PSP-measured; PPSSPP has no such check. Two different modules with one library name are not
 * held to it (#5333). */
static const LoadedModule *module_library_holder(const LoadedModule *mod) {
    const LoadedModule *other = NULL;
    if (mod->library == MODULE_LIBRARY_NONE) return NULL;
    while ((other = next_module_instance(mod->code, other)) != NULL)
        if (other != mod && !other->library_passed_over &&
            (other->state == MODULE_STATE_STARTING || other->state == MODULE_STATE_STARTED ||
             other->state == MODULE_STATE_STOPPING))
            return other;
    return NULL;
}

/* `mod` has started at `entry`: its exports answer imports, and no longer those of a stopped
 * instance of the same module, which kept them until now. */
static void link_started_module(const LoadedModule *mod, uint32_t entry) {
    if (mod->library_passed_over) return;
    const LoadedModule *other = NULL;
    while ((other = next_module_instance(mod->code, other)) != NULL) {
        if (other == mod || other->state != MODULE_STATE_STOPPED) continue;
        for (unsigned i = 0; i < s_prx_image_count; i++) {
            if (s_prx_images[i].base != other->image_base || !s_prx_images[i].started) continue;
            s_prx_images[i].started = 0;
            atomic_fetch_sub_explicit(&s_prx_started_count, 1, memory_order_release);
        }
    }
    mark_module_started(entry);
}

/* Variable imports (#308). A module that imports a variable from another module's library
 * reaches it through words its loader patches with the variable's address: the whole word,
 * or the immediates of the lui/addiu (HI16/LO16) pair that forms the address. Behaviour of
 * uOFW loadcore (github.com/uofw/uofw, src/kd/loadcore/loadcore.c, aLinkVariableStub_sub and
 * aVariableLinkApply), no source copied: a 32-bit reference adds the address; a LO16 adds it
 * to its own sign-extended immediate and keeps the low half; a run of HI16 references takes
 * the high half of (its immediate << 16) + the following LO16's sign-extended immediate + the
 * address, rounded for the signed low half, computed before that LO16 is patched. Unlinking
 * subtracts the same address. The imports link when the importer loads and its exporter is
 * loaded, or when the exporter registers its library later; the exporter's unload unlinks
 * them again in every importer still loaded (PPSSPP Core/HLE/sceKernelModule.cpp
 * ImportVarSymbol, ExportVarSymbol and UnexportVarSymbol model the same order). Generated
 * code reads every patched immediate from memory, so the linked address reaches it. */
#define SR_VAR_OWNER_MAIN 0xFFFFFFFFu  /* the main image; no module image starts there */

/* NULL when every reference of `imp` can be patched at `base`, else why not (the first bad
 * site in *bad_site). Nothing is written before every site checks. */
static const char *var_import_check(const SrVarImport *imp, uint32_t base, uint32_t *bad_site) {
    for (uint32_t i = 0; i < imp->nrefs; i++) {
        const SrVarImportRef *ref = &imp->refs[i];
        const uint32_t site = base + ref->site;
        *bad_site = site;
        if (ref->kind != SR_VAR_REF_WORD32 && ref->kind != SR_VAR_REF_HI16 &&
            ref->kind != SR_VAR_REF_LO16)
            return "a reference that is not a 32-bit, HI16 or LO16 reference";
        if ((site & 3u) != 0u || !sr_guest_span_writable(site, 4u))
            return "a reference site outside writable guest memory";
        if (ref->kind == SR_VAR_REF_HI16) {
            uint32_t end = i;
            while (end < imp->nrefs && imp->refs[end].kind == SR_VAR_REF_HI16) end++;
            if (end == imp->nrefs || imp->refs[end].kind != SR_VAR_REF_LO16)
                return "a HI16 reference with no LO16 after its run";
        }
    }
    return NULL;
}

/* The loaded exporter of a variable that came first, which keeps the library while it is loaded. */
const SrVarExport *var_export_find(const char *lib, uint32_t nid) {
    for (unsigned i = 0; i < s_var_export_count; i++)
        if (s_var_exports[i].nid == nid && strcmp(s_var_exports[i].lib, lib) == 0)
            return &s_var_exports[i];
    return NULL;
}

void var_link_one(SrVarLink *link, const SrVarExport *e) {
    var_import_patch(link->imp, link->base, e->addr);
    link->value = e->addr;
    link->exporter = e->owner;
    link->linked = 1;
    nk_guest_log("VAR_IMPORT: linked %s 0x%08x at 0x%08x (%u reference(s))\n",
            link->imp->library, link->imp->nid, e->addr, link->imp->nrefs);
}

/* Record `imp` (sites at `base`) for its importer; link it now when its exporter is loaded.
 * NULL on success, else why it cannot be patched (nothing is written then). */
static const char *var_import_add(const SrVarImport *imp, uint32_t base, uint32_t owner,
                                  uint32_t *bad_site) {
    const char *why = var_import_check(imp, base, bad_site);
    if (why) return why;
    if (s_var_link_count == SR_VAR_LINK_MAX) return "more variable imports than the linker holds";
    SrVarLink *link = &s_var_links[s_var_link_count++];
    *link = (SrVarLink){imp, base, owner, 0u, 0u, 0};
    const SrVarExport *e = var_export_find(imp->library, imp->nid);
    if (e) var_link_one(link, e);
    return NULL;
}

/* Register an exported variable and link every import still waiting for it. None waits while an
 * earlier exporter is loaded; its unload passes them on (var_owner_remove). */
static const char *var_export_add(const char *lib, uint32_t nid, uint32_t addr, uint32_t owner) {
    /* A fixed-address module loaded again shares its one image and registers it once more. */
    for (unsigned i = 0; i < s_var_export_count; i++)
        if (s_var_exports[i].owner == owner && s_var_exports[i].nid == nid &&
            strcmp(s_var_exports[i].lib, lib) == 0) return NULL;
    if (s_var_export_count == SR_VAR_EXPORT_MAX) return "more exported variables than the linker holds";
    SrVarExport *e = &s_var_exports[s_var_export_count++];
    snprintf(e->lib, sizeof(e->lib), "%s", lib);
    e->nid = nid;
    e->addr = addr;
    e->owner = owner;
    for (unsigned i = 0; i < s_var_link_count; i++) {
        SrVarLink *link = &s_var_links[i];
        if (link->linked || link->imp->nid != nid || strcmp(link->imp->library, lib) != 0)
            continue;
        uint32_t bad_site = 0u;
        const char *why = var_import_check(link->imp, link->base, &bad_site);
        if (why) {
            /* Checked when the importer loaded; its image is still loaded, so this is a fault. */
            nk_guest_log("SEMANTIC_BOUNDARY: VARIABLE_IMPORT_INVALID: the import of %s "
                            "0x%08x has %s (0x%08x); refusing to link it\n",
                    lib, nid, why, bad_site);
            return why;
        }
        var_link_one(link, e);
    }
    return NULL;
}

static const SrVarImport *s_main_var_imports;   /* for hle_module_state_walk */
static uint32_t s_main_var_import_count;

void sr_main_var_imports_register(const SrVarImport *imports, uint32_t count) {
    s_main_var_imports = imports;
    s_main_var_import_count = count;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t bad_site = 0u;
        const char *why = var_import_add(&imports[i], 0u, SR_VAR_OWNER_MAIN, &bad_site);
        if (!why) continue;
        nk_guest_log("SEMANTIC_BOUNDARY: VARIABLE_IMPORT_INVALID: the executable's import of "
                        "%s 0x%08x has %s (0x%08x); refusing to run it unlinked\n",
                imports[i].library, imports[i].nid, why, bad_site);
        fflush(stderr);
        exit(1);
    }
}

void sr_main_var_exports_register(const SrVarExportDecl *exports, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        const char *why = var_export_add(exports[i].library, exports[i].nid, exports[i].addr,
                                         SR_VAR_OWNER_MAIN);
        if (!why) continue;
        nk_guest_log("SEMANTIC_BOUNDARY: VARIABLE_IMPORT_INVALID: the executable exports %s "
                        "0x%08x, but %s\n", exports[i].library, exports[i].nid, why);
        fflush(stderr);
        exit(1);
    }
}

#define SR_VAR_FIXED_TABLE_MAX 64u
static struct {
    const char *module;
    const SrVarImport *imports;
    uint32_t count;
} s_var_fixed_tables[SR_VAR_FIXED_TABLE_MAX];
static unsigned s_var_fixed_table_count;

void sr_fixed_var_imports_register(const char *module, const SrVarImport *imports,
                                   uint32_t count) {
    if (s_var_fixed_table_count == SR_VAR_FIXED_TABLE_MAX) {
        fprintf(stderr, "SEMANTIC_BOUNDARY: VARIABLE_IMPORT_INVALID: more fixed-base modules "
                        "import variables than the linker holds (%s)\n", module);
        fflush(stderr);
        exit(1);
    }
    s_var_fixed_tables[s_var_fixed_table_count].module = module;
    s_var_fixed_tables[s_var_fixed_table_count].imports = imports;
    s_var_fixed_tables[s_var_fixed_table_count].count = count;
    s_var_fixed_table_count++;
}

/* The variable imports codegen recorded for the fixed-base module `name` (its file name;
 * a manifest path may carry directories), or NULL. */
static const char *var_fixed_basename(const char *name) {
    const char *base = name;
    for (const char *p = name; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    return base;
}

/* Link a fixed-base module's own variable imports when it loads at `base` (its owner). NULL on
 * success, else why one cannot be patched (the importer's own links are dropped again). */
static const char *var_fixed_imports_link(const char *name, uint32_t base, uint32_t *bad_site,
                                          const SrVarImport **bad) {
    const char *file = var_fixed_basename(name);
    for (unsigned t = 0; t < s_var_fixed_table_count; t++) {
        if (sr_vfs_strnicmp(s_var_fixed_tables[t].module, file, strlen(file) + 1u) != 0) continue;
        for (uint32_t i = 0; i < s_var_fixed_tables[t].count; i++) {
            const SrVarImport *imp = &s_var_fixed_tables[t].imports[i];
            const char *why = var_import_add(imp, 0u, base, bad_site);
            if (why) {
                *bad = imp;
                var_owner_remove(base);
                return why;
            }
        }
    }
    return NULL;
}
#ifdef SR_HLE_THREAD_SELFTEST
const char *sr_hle_test_var_import_add(const SrVarImport *imp, uint32_t base, uint32_t owner) {
    uint32_t bad_site = 0u;
    return var_import_add(imp, base, owner, &bad_site);
}
const char *sr_hle_test_var_export_add(const char *lib, uint32_t nid, uint32_t addr, uint32_t owner) {
    return var_export_add(lib, nid, addr, owner);
}
const char *sr_hle_test_var_fixed_link(const char *name, uint32_t base) {
    uint32_t bad_site = 0u;
    const SrVarImport *bad = NULL;
    return var_fixed_imports_link(name, base, &bad_site, &bad);
}
void sr_hle_test_var_fixed_reset(void) { s_var_fixed_table_count = 0; }
#endif

int prx_image_bounds(uint32_t base, uint32_t *start_out, uint32_t *end_out) {
    for (unsigned i = 0; i < s_prx_image_count; i++) {
        if (s_prx_images[i].base != base) continue;
        if (start_out) *start_out = s_prx_images[i].base;
        if (end_out) *end_out = s_prx_images[i].end;
        return 1;
    }
    return 0;
}

/* The build of the scePsmfPlayer library the title loaded, as that module records it: the
 * module_sdk_version variable (system library NID 0x11B97506) of a module whose module info
 * names the player library.  scePsmfPlayerGetPsmfInfo's width/height outputs exist only in
 * build 0x03090510 (#279).  Names and rule follow PPSSPP Core/HLE/sceKernelModule.cpp
 * (3f40ddc8), which takes the version from the ~PSP header when there is one; a plain ELF
 * module such as LocoRoco 2's has only the export.  0 until such a module is placed. */
#define PRX_NID_MODULE_SDK_VERSION 0x11B97506u

static int is_psmfplayer_module_name(const char name[SR_PRX_MODNAME_LEN]) {
    static const char *const names[] = {
        "scePsmfP_library", "scePsmfPlayer", "libpsmfplayer", "psmf_jk", "jkPsmfP_library",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (strncmp(name, names[i], SR_PRX_MODNAME_LEN) == 0) return 1;
    return 0;
}

static void note_psmfplayer_lib_version(const SrPrxImage *img) {
    if (!is_psmfplayer_module_name(img->modname)) return;
    s_psmfplayer_lib_version = 0u;
    for (uint32_t i = 0; i < img->nexp; i++) {
        const SrPrxExport *e = &img->exps[i];
        if (e->is_func || e->lib[0] != '\0' || e->nid != PRX_NID_MODULE_SDK_VERSION) continue;
        if (sr_guest_span_readable(e->addr, 4u)) s_psmfplayer_lib_version = MEM_R32(e->addr);
        break;
    }
}

static unsigned char *read_guest_module_file(const char *path, size_t *size_out, int *unreadable);
static uint32_t guest_module_boundary(const char *boundary, const char *file, const char *detail);

/* The module's start-thread parameters: the system library's first
 * module_start_thread_parameter variable, {count, priority, stack size, attribute}, as the
 * module manager reads it (uOFW src/kd/modulemgr/modulemgr.c, _ProcessModuleExportEnt;
 * tools/codegen.py reads the main module's the same way). The image is in guest memory at
 * [base, base + span). Returns 0, with *bad_addr the variable's address, when the image does not
 * hold the declaration; the load is then refused rather than start the module on guessed values. */
static int module_start_param_read(const SrPrxImage *img, uint32_t base, uint32_t span,
                                   SrMainModuleRecord *info, uint32_t *bad_addr) {
    for (uint32_t i = 0; i < img->nexp; i++) {
        const SrPrxExport *e = &img->exps[i];
        if (e->is_func || e->lib[0] != '\0' || e->nid != SR_PRX_NID_MODULE_START_THREAD_PARAM)
            continue;
        if (e->addr < base || span < 16u || e->addr - base > span - 16u) {
            *bad_addr = e->addr;
            return 0;
        }
        info->has_start_thread_param = 1u;
        info->start_thread_priority = MEM_R32(e->addr + 4u);
        info->start_thread_stack_size = MEM_R32(e->addr + 8u);
        info->start_thread_attr = MEM_R32(e->addr + 12u);
        break;
    }
    return 1;
}

/* What sceKernelQueryModuleInfo answers for a module placed at `base`, from the loader's
 * relocated image and the ELF's section sizes. The start-thread fields are not touched. */
static void module_info_fill(SrMainModuleRecord *info, const SrPrxImage *img, uint32_t base,
                             uint32_t text_size, uint32_t data_size, uint32_t bss_size) {
    info->nsegment = img->nseg;
    for (uint32_t i = 0; i < img->nseg; i++) {
        info->segment_addr[i] = img->segs[i].guest_addr;
        info->segment_size[i] = img->segs[i].mem_size;
    }
    info->entry_addr = img->entry;
    info->gp_value = img->gp;
    info->text_addr = base;
    info->text_size = text_size;
    info->data_size = data_size;
    info->bss_size = bss_size;
    info->attribute = img->attr;
    info->version[0] = img->version[0];
    info->version[1] = img->version[1];
    memcpy(info->name, img->modname, sizeof(info->name));
}

/* Give a module record the kernel's record of the fixed-address image it names. A second load of
 * a resident image gets the same one. */
void module_info_from_image(LoadedModule *mod) {
    for (unsigned i = 0; i < s_prx_image_count; i++) {
        if (s_prx_images[i].base != mod->image_base) continue;
        mod->info = s_prx_images[i].info;
        mod->has_info = s_prx_images[i].has_info;
        return;
    }
}

int load_prx_image(const char *host_path, uint32_t base, const char *name) {
    for (unsigned i = 0; i < s_prx_image_count; i++) {
        if (s_prx_images[i].base != base) continue;
        /* The image is already resident and is not re-staged over a running module's
         * live data, but this load still depends on it. Report the base so the new
         * record references that image; recording image_base == 0 would leave it
         * holding module_start/module_stop addresses into a range the image owner
         * frees on its own unload, and unload would never know to keep it alive. */
        s_last_prx_base = base;
        s_last_prx_gp = s_prx_images[i].gp;
        return 1;
    }
    if (s_prx_image_count >= sizeof(s_prx_images) / sizeof(s_prx_images[0])) return 0;

    SrPrxImage img;
    char err[160] = "";
    memset(&img, 0, sizeof(img));
    /* The bytes are read here through the UTF-8 path layer and handed to the loader, which
     * opens nothing itself: a module root outside the ANSI code page loads the same way. */
    size_t file_size = 0u;
    int unreadable = 0;
    unsigned char *bytes = read_guest_module_file(host_path, &file_size, &unreadable);
    if (!bytes) {
        fprintf(stderr, "PRX image: %s at 0x%08x: load failed: %s\n", host_path, base,
                unreadable ? "cannot read input file" : "cannot open input file");
        return 0;
    }
    if (s_prx_stage && s_prx_stage_cap) memset(s_prx_stage, 0, s_prx_stage_cap);
    s_prx_stage_base = base;
    s_prx_stage_len = 0;
    s_prx_staging = 1;
    int rc = sr_prx_load_from_memory(bytes, file_size, base, &img, err, sizeof(err));
    s_prx_staging = 0;
    uint32_t text_size = 0, data_size = 0, bss_size = 0;
    const int sized = rc == 0 &&
                      prx_text_data_bss(bytes, file_size, &text_size, &data_size, &bss_size);
    free(bytes);
    if (rc != 0) {
        fprintf(stderr, "PRX image: %s at 0x%08x: load failed: %s\n", host_path, base, err);
        return 0;
    }
    uint32_t size = (img.end > base && img.end - base > s_prx_stage_len) ? img.end - base
                                                                         : s_prx_stage_len;
    uint32_t alloc_uid = 0xFFFFFFFFu;
    int ok = 0;
    if (size == 0 || img.start != base) {
        fprintf(stderr, "PRX image: %s: unexpected span [0x%08x,0x%08x) for base 0x%08x\n",
                host_path, img.start, img.end, base);
    } else if ((alloc_uid = sr_alloc_block_at(base, size, name)) == 0xFFFFFFFFu) {
        fprintf(stderr,
                "GUEST_MODULE_LOAD_ADDRESS_COLLISION: %s: declared range "
                "[0x%08x,0x%08x) is not free in the user partition; "
                "refusing to relocate\n",
                host_path, base, base + size);
    } else if (!sr_guest_span_writable(base, size)) {
        /* The reservation is already taken, so hand it straight back rather than
         * leaking a partition range this image will never occupy. */
        free_block(alloc_uid);
        fprintf(stderr, "PRX image: %s: range [0x%08x,0x%08x) not writable guest memory\n",
                host_path, base, base + size);
    } else {
        memcpy(SR_HOST(base), s_prx_stage, s_prx_stage_len);
        if (size > s_prx_stage_len) memset(SR_HOST(base + s_prx_stage_len), 0, size - s_prx_stage_len);
        SrMainModuleRecord info;
        memset(&info, 0, sizeof(info));
        uint32_t bad_param = 0u;
        if (!module_start_param_read(&img, base, size, &info, &bad_param)) {
            char detail[128];
            snprintf(detail, sizeof(detail), "module_start_thread_parameter at 0x%08x is not "
                     "inside the image [0x%08x,0x%08x)", bad_param, base, base + size);
            (void)guest_module_boundary("guest-module-start-thread-parameter-refused", name, detail);
            free_block(alloc_uid);
            sr_prx_image_free(&img);
            return 0;
        }
        uint32_t bad_site = 0u;
        const SrVarImport *bad = NULL;
        const char *why = var_fixed_imports_link(name, base, &bad_site, &bad);
        if (why) {
            free_block(alloc_uid);
            nk_guest_log("GUEST_MODULE_BOUNDARY: guest-module-variable-import-refused module=%s: "
                            "variable import %s 0x%08x has %s (0x%08x)\n",
                    name, bad->library, bad->nid, why, bad_site);
            sr_prx_image_free(&img);
            return 0;
        }
        const int has_info = sized && img.nseg <= 4u;
        if (has_info) module_info_fill(&info, &img, base, text_size, data_size, bss_size);
        s_prx_images[s_prx_image_count] = (PrxImage){base, base + size, alloc_uid, 0, NULL,
                                                     img.gp, has_info, info};
        s_prx_image_count++;
        s_last_prx_gp = img.gp;
        s_last_prx_base = base;
        note_psmfplayer_lib_version(&img);
        fprintf(stderr, "PRX image: %s -> [0x%08x,0x%08x) %u exports, %u import stubs\n",
                img.modname, base, base + size, img.nexp, img.nimp);
        ok = 1;
    }
    sr_prx_image_free(&img);
    return ok;
}

/* Load one manifest-declared guest module's image and register its exports at its
 * manifest base (the same base the recompiler used, from the title manifest's modules[]
 * list). */
static int populate_guest_module(const char *file, uint32_t base, int required) {
    s_last_prx_entry = 0;
    s_last_prx_stop = 0;
    s_last_prx_base = 0;
    s_last_prx_gp = 0;
    char image_path[1024];
    if (!guest_module_path(image_path, sizeof(image_path), file)) {
        fprintf(stderr, "GUEST_MODULE_LOAD_FAILED: manifest module path exceeds the runtime limit "
                        "or SR_MODULE_DIR cannot be read\n");
        return 0;
    }
    FILE *image = sr_fopen_utf8(image_path, L"rb");
    if (!image) {
        if (required) {
            fprintf(stderr,
                    "GUEST_MODULE_INPUT_MISSING: required module is absent from SR_MODULE_DIR; "
                    "refusing load at its manifest address\n");
            return 0;
        }
    } else {
        fclose(image);
        if (!load_prx_image(image_path, base, file)) return 0;
    }
    (void)register_prx_exports(image_path, base);
    return 1;
}

/* ---- Guest-placed modules (#704) ----
 * A module the title manifest places at run time was translated ahead of time without a
 * load address (tools/codegen.py, position-independent in its link space). When the game
 * loads it, the module gets memory from the user partition by the Low policy the
 * kernel's loader uses by default, or by the High policy when the load option asks for
 * position 1; the project's PRX loader (prx_loader.c) relocates the image to that address,
 * and the translation is bound there (sr_module_code_bind). Unload unbinds it and returns
 * the memory, so overlays that never fit together run one after another.
 *
 * A module that is loaded already loads again as a second instance: a new UID and an image
 * of its own, to which the same translation is bound (recomp.h, "Several images of one
 * translation", #3974). One whose attribute allows a single load does not.
 *
 * What this loader cannot reproduce faithfully is refused by name and fails closed with
 * SCE_KERNEL_ERROR_NOTIMP: a module the build did not translate, a file that is not the
 * one that was translated, a second instance of a module with a fixed link address, a
 * partition other than the user partition, a placement position other than Low or High,
 * and High placement of a relocatable image in a user partition based below the runtime's
 * stacks (partition_high_modelled in hle.c). */

/* SceKernelLMOption, from the public PSPSDK pspmodulemgr.h: size, mpidtext, mpiddata,
 * flags, position, access, reserved[2]. Fields past `size` are absent and default. */
#define GUEST_MODULE_OPTION_BYTES 20u
#define GUEST_MODULE_POSITION_LOW 0u
#define GUEST_MODULE_POSITION_HIGH 1u
#define GUEST_MODULE_POSITION_LAST 4u /* Addr, LowAligned and HighAligned are the others */
#define GUEST_MODULE_ATTR_SINGLE_LOAD 0x0002u
/* The user partition hands out 256-byte slots (alloc_block). */
#define GUEST_MODULE_PARTITION_GRANULE 0x100u

typedef struct {
    uint32_t mpidtext;
    uint32_t mpiddata;
    uint32_t position;
} GuestModuleLoadOption;

static uint32_t guest_module_boundary(const char *boundary, const char *file, const char *detail) {
    nk_guest_log("GUEST_MODULE_BOUNDARY: %s module=%s: %s\n",
            boundary, file, detail);
    return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;
}

/* Libfont's readiness belongs to its own module_start (#299). When that cannot run -- the
 * build did not translate it, its image was refused, it records no entry, or the operator's
 * SR_REAL_MODULE_START=0 kill switch keeps module_start off -- the game waits for readiness
 * nothing will ever set. The runtime never synthesizes it, so the run stops by name: one
 * semantic-boundary line in SR_BOOT_EVENT_FILE (the shape the dispatcher and the
 * unsupported-import stop write), which the player turns into its stopped-early card
 * instead of a frozen game, then its own exit status. The selftest harness counts the stop
 * and returns the named refusal, so a test can assert it. */
#define HLE_LIBFONT_STARTUP_STOP_EXIT 11
#define HLE_LIBFONT_STARTUP_BOUNDARY "libfont-startup-unavailable"
#ifdef SR_HLE_THREAD_SELFTEST
static uint32_t s_hle_libfont_startup_stops;
uint32_t sr_hle_test_libfont_startup_stops(void) { return s_hle_libfont_startup_stops; }
#endif
static uint32_t hle_libfont_startup_stop(const char *reason) {
    fprintf(stderr, "LIBFONT_STARTUP_UNAVAILABLE: %s; translated guest libfont startup is not "
                    "supported yet on this route; refusing to synthesize readiness, so the run "
                    "stops at %s\n", reason, HLE_LIBFONT_STARTUP_BOUNDARY);
    const char *path = getenv("SR_BOOT_EVENT_FILE");
    if (nk_shared_output_relayed_env()) {
        nk_shared_relayed_stop(HLE_LIBFONT_STARTUP_BOUNDARY, 0u);
    } else if (path && path[0]) {
        FILE *events = fopen(path, "ab");
        if (events) {
            fprintf(events,
                    "BOOT_EVENT phase=stop reason=semantic-boundary boundary=%s\n",
                    HLE_LIBFONT_STARTUP_BOUNDARY);
            fclose(events);
        }
    }
#ifdef SR_HLE_THREAD_SELFTEST
    s_hle_libfont_startup_stops++;
    return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;
#else
    sr_hit_hle = 1;
    if (sr_sched_on) sr_run_end(HLE_LIBFONT_STARTUP_STOP_EXIT, "libfont_startup_stop", "the libfont start-up stop");
    longjmp(g_hle_jmp, 1);
#endif
}

/* The fields of an option the load call has checked (module_load_call_error). A program from before
 * SDK 2.08 may declare a smaller size; the fields past it keep their defaults. */
static void read_guest_module_option(uint32_t option, GuestModuleLoadOption *out) {
    memset(out, 0, sizeof(*out));
    if (!option) return;
    uint32_t declared = MEM_R32(option);
    uint32_t span = declared < GUEST_MODULE_OPTION_BYTES ? declared : GUEST_MODULE_OPTION_BYTES;
    if (span >= 8u) out->mpidtext = MEM_R32(option + 4u);
    if (span >= 12u) out->mpiddata = MEM_R32(option + 8u);
    if (span >= 17u) out->position = MEM_R8(option + 16u);
}

/* Read a staged module file whole. Returns 0 when it is absent; a file that exists but
 * cannot be read completely is reported through *unreadable. */
static unsigned char *read_guest_module_file(const char *path, size_t *size_out, int *unreadable) {
    *size_out = 0;
    *unreadable = 0;
    FILE *f = sr_fopen_utf8(path, L"rb");
    if (!f) return NULL;
    unsigned char *bytes = NULL;
    long length = -1;
    if (fseek(f, 0, SEEK_END) == 0) length = ftell(f);
    if (length <= 0 || (uint64_t)length > 0x04000000u || fseek(f, 0, SEEK_SET) != 0 ||
        !(bytes = (unsigned char *)malloc((size_t)length)) ||
        fread(bytes, 1, (size_t)length, f) != (size_t)length) {
        free(bytes);
        fclose(f);
        *unreadable = 1;
        return NULL;
    }
    fclose(f);
    *size_out = (size_t)length;
    return bytes;
}

void sr_module_code_sha256(const void *bytes, size_t size, char out[65]) {
    static const char hex[] = "0123456789abcdef";
    uint8_t digest[32];
    sr_vfpu_sha256((const uint8_t *)bytes, size, digest);
    for (size_t i = 0u; i < sizeof(digest); i++) {
        out[i * 2u] = hex[digest[i] >> 4];
        out[i * 2u + 1u] = hex[digest[i] & 15u];
    }
    out[64] = '\0';
}

/* Whether a file of this size and SHA-256 is the one the build translated. */
static int module_identity_is_translated(const SrModuleCode *code, size_t size,
                                         const char digest[65]) {
    return (uint64_t)size == code->file_size && code->file_sha256 &&
           strcmp(digest, code->file_sha256) == 0;
}

/* Whether these are the exact bytes the build translated. digest is filled either way. */
static int module_file_is_translated(const SrModuleCode *code, const void *bytes, size_t size,
                                     char digest[65]) {
    sr_module_code_sha256(bytes, size, digest);
    return module_identity_is_translated(code, size, digest);
}

/* The module the build translated from exactly these bytes, or NULL. A code overlay is not a
 * module the loader places (SrModuleCode.overlay_check_len). digest is filled either way. */
static const SrModuleCode *module_code_for_bytes(const void *bytes, size_t size, char digest[65]) {
    sr_module_code_sha256(bytes, size, digest);
    for (unsigned i = 0; i < sr_module_code_count(); i++) {
        const SrModuleCode *code = sr_module_code_at(i);
        if (!code->overlay_check_len && module_identity_is_translated(code, size, digest))
            return code;
    }
    return NULL;
}

int loadexec_module_file_matches_translation(const char *file) {
    if (!file || !file[0]) return 0;
    const SrModuleCode *code = sr_module_code_find(file);
    if (!code || code->unsupported_reason) return 0;
    char path[1024];
    if (!guest_module_path(path, sizeof(path), file)) return 0;
    size_t size = 0u;
    int unreadable = 0;
    unsigned char *bytes = read_guest_module_file(path, &size, &unreadable);
    if (!bytes) return 0;
    char digest[65];
    int matches = module_file_is_translated(code, bytes, size, digest);
    free(bytes);
    return matches;
}

/* Libraries a title ships as its own module, for which host HLE only stands in. When the
 * title's copy is staged and translated, its exports are the library (LLE first, AGENTS.md
 * section 6): the module is not host-served, so it starts as any guest-placed module does
 * and its exports take over the host handlers once it has started. The host handlers stay
 * for a title that does not stage the module and for the public synthetic fixtures (#286).
 * scePsmfPlayer is the SDK's libpsmfplayer.prx: user-mode code over sceMpeg, scePsmf and
 * the kernel, all of which stay reachable beneath it. sceMpeg is the disc mpeg.prx:
 * user-mode code over the Media Engine boundary (sceVideocodec, sceMpegbase, sceAudiocodec
 * in hle_videocodec.c) and the kernel; titles that load the firmware copy keep the host
 * sceMpeg handlers. */
static int guest_module_owns_library(const char *lib) {
    if (strcmp(lib, "scePsmf") == 0) return module_start_policy() == MODULE_START_OWN;
    static const char *const owned[] = { "scePsmfPlayer", "sceMpeg" };
    for (size_t i = 0; i < sizeof(owned) / sizeof(owned[0]); i++)
        if (strcmp(lib, owned[i]) == 0) return 1;
    return 0;
}

/* Read a load option and refuse by name what the loader cannot place. `file` names the module
 * in the refusal. */
static uint32_t check_guest_module_option(const char *file, uint32_t option,
                                          GuestModuleLoadOption *opt) {
    char detail[192];
    read_guest_module_option(option, opt);
    /* A partition and a position that do not exist (PSP-HLE-MODULE-CALLS-001 mc-load-opt-partition-9,
     * mc-load-opt-position-9). */
    if (opt->mpidtext > GUEST_MODULE_PARTITION_LAST || opt->mpiddata > GUEST_MODULE_PARTITION_LAST) {
        module_option_note("partition",
                           opt->mpidtext > GUEST_MODULE_PARTITION_LAST ? opt->mpidtext : opt->mpiddata);
        return SCE_KERNEL_ERROR_PARTITION_MISMATCH;
    }
    if (opt->position > GUEST_MODULE_POSITION_LAST) {
        module_option_note("position", opt->position);
        return 0x800200d8u; /* ILLEGAL_MEMBLOCKTYPE */
    }
    if ((opt->mpidtext && opt->mpidtext != GUEST_MODULE_PARTITION_USER) ||
        (opt->mpiddata && opt->mpiddata != GUEST_MODULE_PARTITION_USER)) {
        snprintf(detail, sizeof(detail), "requested partitions text=%u data=%u; only the user "
                 "partition is modelled", opt->mpidtext, opt->mpiddata);
        return guest_module_boundary("guest-module-partition-unsupported", file, detail);
    }
    if (opt->position != GUEST_MODULE_POSITION_LOW && opt->position != GUEST_MODULE_POSITION_HIGH) {
        snprintf(detail, sizeof(detail), "requested placement position %u; only Low and High "
                 "placement are modelled", opt->position);
        return guest_module_boundary("guest-module-placement-unsupported", file, detail);
    }
    return 0;
}

static uint32_t place_guest_module(const char *file, const SrModuleCode *code,
                                   unsigned char *bytes, size_t size, uint32_t position,
                                   LoadedModule *mod);

/* Load the staged file of a guest-placed module. On success `mod` holds the module's entry
 * points, image and $gp, and 0 is returned; otherwise the guest-visible error is returned and
 * nothing the attempt reserved stays reserved. */
static uint32_t load_guest_placed_module(const char *file, int required, uint32_t option,
                                         LoadedModule *mod) {
    char detail[192];
    GuestModuleLoadOption opt;
    uint32_t error = check_guest_module_option(file, option, &opt);
    if (error) return error;

    char image_path[1024];
    if (!guest_module_path(image_path, sizeof(image_path), file))
        return guest_module_boundary("guest-module-path-too-long", file,
                                     "the staged module path exceeds the runtime limit, or "
                                     "SR_MODULE_DIR cannot be read");
    size_t size = 0;
    int unreadable = 0;
    unsigned char *bytes = read_guest_module_file(image_path, &size, &unreadable);
    if (!bytes && !unreadable) {
        if (required) {
            fprintf(stderr, "GUEST_MODULE_INPUT_MISSING: required module %s is absent from "
                            "SR_MODULE_DIR; refusing load\n", file);
            return SCE_KERNEL_ERROR_NO_MEMORY;
        }
        /* An optional module that is not staged is served by host HLE, as an optional
         * fixed-address module is: the record exists, no image and no translation. */
        mod->runtime_placed = 1;
        fprintf(stderr, "GUEST_MODULE_HOST_SERVED: optional module %s is not staged; host "
                        "HLE serves its imports\n", file);
        return 0;
    }
    if (!bytes)
        return guest_module_boundary("guest-module-input-unreadable", file,
                                     "the staged module file could not be read");

    const SrModuleCode *code = sr_module_code_find(file);
    if (!code) {
        free(bytes);
        return guest_module_boundary("guest-module-untranslated", file,
                                     "the build did not translate this module");
    }
    char digest[65];
    if (!module_file_is_translated(code, bytes, size, digest)) {
        free(bytes);
        snprintf(detail, sizeof(detail), "the staged file (0x%x bytes, SHA-256 %.16s) is "
                 "not the file the build translated (0x%x bytes, SHA-256 %.16s)",
                 (unsigned)size, digest, code->file_size,
                 code->file_sha256 ? code->file_sha256 : "none");
        return guest_module_boundary("guest-module-identity-mismatch", file, detail);
    }
    return place_guest_module(file, code, bytes, size, opt.position, mod);
}

/* Lay out `bytes`, the exact file `code` was translated from, and bind the translation there.
 * The result is load_guest_placed_module's. Takes `bytes` over and frees them. */
static uint32_t place_guest_module(const char *file, const SrModuleCode *code,
                                   unsigned char *bytes, size_t size, uint32_t position,
                                   LoadedModule *mod) {
    char detail[192];
    uint32_t base = 0;
    if (code->unsupported_reason) {
        free(bytes);
        return guest_module_boundary("guest-module-translation-unsupported", file,
                                     code->unsupported_reason);
    }
    /* A PSP loads the same file a second time and gives it a UID of its own (PSP-HLE-MODULE-NOSTART-001,
     * PSP-HLE-MODULE-RESULT-001). What this refuses is the runtime's own limit, not a PSP answer. */
    if (!sr_module_code_admits_image(code)) {
        free(bytes);
        (void)sr_module_code_is_bound(code, &base);
        snprintf(detail, sizeof(detail), "one instance is already live at 0x%08x, and %s",
                 base + code->link_low,
                 code->relocatable ? "no more modules can be loaded twice in one run"
                                   : "a fixed-address module has no second address");
        return guest_module_boundary("guest-module-second-instance", file, detail);
    }
    uint32_t span = code->link_high - code->link_low;
    uint32_t align = code->alignment > GUEST_MODULE_PARTITION_GRANULE
                         ? code->alignment : GUEST_MODULE_PARTITION_GRANULE;
    if (code->link_high <= code->link_low || (align & (align - 1u)) != 0u ||
        span > UINT32_MAX - (align - GUEST_MODULE_PARTITION_GRANULE)) {
        free(bytes);
        snprintf(detail, sizeof(detail), "image extent [0x%08x,0x%08x) alignment 0x%x",
                 code->link_low, code->link_high, code->alignment);
        return guest_module_boundary("guest-module-layout-unsupported", file, detail);
    }
    if (s_prx_image_count >= sizeof(s_prx_images) / sizeof(s_prx_images[0])) {
        free(bytes);
        return guest_module_boundary("guest-module-table-full", file,
                                     "every resident-image slot is live");
    }

    /* Memory, as the kernel's loader takes it: for a relocatable module, the lowest free
     * user-partition range that holds the whole image (PSP_SMEM_Low), or with load option
     * position 1 the highest (PSP_SMEM_High, alloc_block_high); uOFW src/kd/modulemgr/modulemgr.c
     * (MIT) allocates a PRX body with the option's position as the block type. A relocatable
     * image is aligned inside its block, which carries the slack an alignment above the
     * partition granule needs; where inside that block the PSP's aligned High variant puts the
     * image is not measured. A fixed-address image owns exactly its link range whatever the
     * position, as uOFW's ELF path allocates by address. The status the guest sees when the
     * partition cannot hold the image is SCE_KERNEL_ERROR_NO_MEMORY (unmeasured). */
    uint32_t alloc_uid;
    uint32_t image = 0;
    if (code->relocatable) {
        uint32_t padded = span + (align - GUEST_MODULE_PARTITION_GRANULE);
        if (position == GUEST_MODULE_POSITION_HIGH && !partition_high_modelled()) {
            free(bytes);
            return guest_module_boundary("guest-module-placement-unsupported", file,
                                         "High placement in a partition based below the runtime "
                                         "stacks is not modelled");
        }
        alloc_uid = position == GUEST_MODULE_POSITION_HIGH ? alloc_block_high(padded)
                                                           : alloc_block(padded);
        if (alloc_uid != 0xFFFFFFFFu) {
            uint32_t block = block_addr(alloc_uid);
            image = (block + align - 1u) & ~(align - 1u);
            base = image - code->link_low;
        }
    } else {
        alloc_uid = sr_alloc_block_at(code->link_low, span, file);
        image = code->link_low;
        base = 0;
    }
    if (alloc_uid == 0xFFFFFFFFu) {
        free(bytes);
        fprintf(stderr, "GUEST_MODULE_LOAD_NO_MEMORY: %s needs 0x%x bytes%s; the user "
                        "partition cannot hold it now\n", file, span,
                code->relocatable ? "" : " at its fixed link address");
        return SCE_KERNEL_ERROR_NO_MEMORY;
    }

    /* Relocate into the host staging buffer; guest memory is written only once the
     * loader has accepted the whole image. */
    SrPrxImage img;
    char err[160] = "";
    memset(&img, 0, sizeof(img));
    if (s_prx_stage && s_prx_stage_cap) memset(s_prx_stage, 0, s_prx_stage_cap);
    s_prx_stage_base = image;
    s_prx_stage_len = 0;
    s_prx_staging = 1;
    int rc = sr_prx_load_from_memory(bytes, size, base, &img, err, sizeof(err));
    s_prx_staging = 0;
    uint32_t text_size = 0, data_size = 0, bss_size = 0;
    const int sized = rc == 0 && prx_text_data_bss(bytes, size, &text_size, &data_size, &bss_size);
    free(bytes);
    const char *refusal = NULL;
    if (rc != 0) {
        refusal = err;
    } else if (img.start != image || img.end > image + span || s_prx_stage_len > span) {
        snprintf(detail, sizeof(detail), "the loader laid the image out at [0x%08x,0x%08x), "
                 "not inside [0x%08x,0x%08x)", img.start, img.end, image, image + span);
        refusal = detail;
    } else if (!sr_guest_span_writable(image, span)) {
        refusal = "the allocated range is not writable guest memory";
    }
    if (refusal) {
        char reason[192];
        snprintf(reason, sizeof(reason), "%s", refusal);
        sr_prx_image_free(&img);
        free_block(alloc_uid);
        return guest_module_boundary("guest-module-image-refused", file, reason);
    }
    /* The loader core refuses a module when a loaded one has its internal name and an attribute that
     * allows a single load and nothing else (uOFW f7b0623168842f02cddbdbf9437ac0c2380c51c8
     * src/kd/loadcore/module.c, sceKernelAssignModule; PSPSDK pspmoduleinfo.h,
     * PSP_MODULE_SINGLE_LOAD). uOFW-read, not PSP-measured. */
    for (int i = 0; i < s_nloaded_modules; i++) {
        const LoadedModule *loaded = &s_loaded_modules[i];
        if (!loaded->in_use || loaded->info.attribute != GUEST_MODULE_ATTR_SINGLE_LOAD ||
            strncmp((const char *)loaded->info.name, img.modname, sizeof(loaded->info.name))) continue;
        sr_prx_image_free(&img);
        free_block(alloc_uid);
        nk_guest_log("GUEST_MODULE_SINGLE_LOAD: module=%s is loaded as uid=0x%x and its attribute "
                     "0x%04x allows one load; refusing another with 0x%08x (uOFW-read, not "
                     "PSP-measured)\n", file, loaded->uid, (unsigned)loaded->info.attribute,
                     SCE_KERNEL_ERROR_EXCLUSIVE_LOAD);
        return SCE_KERNEL_ERROR_EXCLUSIVE_LOAD;
    }
    /* The variable linker's table is the runtime's own limit, not the PSP's memory: a module it has
     * no room for is refused by name (#4614), before anything of it is published. */
    unsigned variables = 0;
    for (uint32_t i = 0; i < img.nexp; i++)
        if (!img.exps[i].is_func && img.exps[i].lib[0]) variables++;
    if (variables > SR_VAR_EXPORT_MAX - s_var_export_count) {
        sr_prx_image_free(&img);
        free_block(alloc_uid);
        snprintf(detail, sizeof(detail), "it exports %u variables, and the linker has room for %u",
                 variables, SR_VAR_EXPORT_MAX - s_var_export_count);
        return guest_module_boundary("guest-module-variable-export-refused", file, detail);
    }
    memcpy(SR_HOST(image), s_prx_stage, s_prx_stage_len);
    if (span > s_prx_stage_len) memset(SR_HOST(image + s_prx_stage_len), 0, span - s_prx_stage_len);

    memset(&mod->info, 0, sizeof(mod->info));
    uint32_t bad_param = 0u;
    if (!module_start_param_read(&img, image, span, &mod->info, &bad_param)) {
        snprintf(detail, sizeof(detail), "module_start_thread_parameter at 0x%08x is not "
                 "inside the image [0x%08x,0x%08x)", bad_param, image, image + span);
        sr_prx_image_free(&img);
        free_block(alloc_uid);
        return guest_module_boundary("guest-module-start-thread-parameter-refused", file, detail);
    }

    /* The module's own variable imports link now, while it loads, and before the bind
     * records its words (a patched word is a loaded word, not a later overwrite). */
    for (uint32_t i = 0; code && i < code->nvar_imports; i++) {
        uint32_t bad_site = 0u;
        const char *why = var_import_add(&code->var_imports[i], base, image, &bad_site);
        if (!why) continue;
        var_owner_remove(image);
        snprintf(detail, sizeof(detail), "variable import %s 0x%08x has %s (0x%08x)",
                 code->var_imports[i].library, code->var_imports[i].nid, why, bad_site);
        sr_prx_image_free(&img);
        free_block(alloc_uid);
        return guest_module_boundary("guest-module-variable-import-refused", file, detail);
    }

    SrModuleBindDetail bind_detail;
    SrModuleBindResult bound = sr_module_code_bind(code, base, &bind_detail);
    if (bound != SR_MODULE_BIND_OK) {
        snprintf(detail, sizeof(detail), "%s at 0x%08x", sr_module_bind_result_name(bound),
                 bind_detail.address);
        var_owner_remove(image);
        sr_prx_image_free(&img);
        free_block(alloc_uid);
        return guest_module_boundary("guest-module-bind-refused", file, detail);
    }
    s_prx_images[s_prx_image_count++] = (PrxImage){image, image + span, alloc_uid, 0, code,
                                                   img.gp, 0, {0}};

    /* Exports: the named libraries' functions become link targets for importers once the
     * module has started (started_module_export); the system library supplies the stop
     * entry. A named export host HLE also implements marks the module host-served. */
    uint32_t module_stop = 0;
    unsigned exported = 0;
    mod->library = MODULE_LIBRARY_NONE;
    for (uint32_t i = 0; i < img.nexp; i++) {
        const SrPrxExport *e = &img.exps[i];
        if (e->lib[0] != '\0' && (e->lib_attr & SR_PRX_LIB_AUTO_EXPORT) != 0u &&
            mod->library != MODULE_LIBRARY_STRONG)
            mod->library = (e->lib_attr & SR_PRX_LIB_WEAK_EXPORT) != 0u ? MODULE_LIBRARY_WEAK
                                                                        : MODULE_LIBRARY_STRONG;
        if (!e->is_func) {
            /* A named library's variable: importers waiting for it link now (#308). */
            const char *why = e->lib[0] != '\0'
                ? var_export_add(e->lib, e->nid, e->addr, image) : NULL;
            if (why) {
                snprintf(detail, sizeof(detail), "%s 0x%08x: %s", e->lib, e->nid, why);
                unload_prx_image(image);
                sr_prx_image_free(&img);
                return guest_module_boundary("guest-module-variable-export-refused", file, detail);
            }
            continue;
        }
        if (e->lib[0] == '\0') {
            if (e->nid == SR_PRX_NID_MODULE_STOP) module_stop = e->addr;
            continue;
        }
        /* An entry with no NID or no address names nothing an importer could link. */
        if (e->nid != 0u && e->addr != 0u && e->addr != SR_HLE_LATE_BUILTIN) {
            if (!sr_hle_register_late_import(e->nid, e->addr)) {
                unload_prx_image(image);
                sr_prx_image_free(&img);
                return guest_module_boundary("guest-module-export-table-full", file,
                                             "the host has no memory for its exports");
            }
            exported++;
        }
        if (hle_find(e->nid) && !guest_module_owns_library(e->lib)) mod->exports = MODULE_EXPORTS_HOST;
    }
    note_psmfplayer_lib_version(&img);
    mod->runtime_placed = 1;
    mod->code = code;
    mod->gp = img.gp;
    /* The start routine is the system library's module_start, else its module_bootstart
     * (the loader reports either as mod_start), else the ELF entry -- when
     * that lies in the image. A library module that declares neither (an entry of
     * 0xFFFFFFFF, which the loader reports one byte below the image) has no start
     * routine at all: 0. */
    if (img.has_mod_start)
        mod->module_start = img.mod_start;
    else if (img.entry >= image && img.entry < image + span)
        mod->module_start = img.entry;
    else
        mod->module_start = 0;
    mod->module_stop = module_stop;
    mod->image_base = image;
    mod->image_end = image + span;
    /* The attribute, the name and the start-thread fields are kept whether or not the rest of the
     * record is complete (has_info): a second load and sceKernelStartModule read them. */
    mod->info.attribute = img.attr;
    memcpy(mod->info.name, img.modname, sizeof(mod->info.name));
    mod->has_info = sized && img.nseg <= 4u;
    if (mod->has_info)
        module_info_fill(&mod->info, &img, image, text_size, data_size, bss_size);
    sr_flight_prx_load(image, 0u, mod->module_start, img.nimp, exported);
    sr_prx_image_free(&img);
    NK_PORT_EVENT(NK_PORT_MODULE_LOADED, image, span, code->name);
    return 0;
}

static uint32_t module_load_error(const char *api, uint32_t error) {
    nk_guest_log("%s -> 0x%08x\n", api, error);
    return error;
}

/* What a load call refuses before it opens a file or reads a byte of the module, in the module
 * manager's order: a call from an interrupt handler, a pointer a user program may not pass, and a
 * bad option (uOFW f7b0623168842f02cddbdbf9437ac0c2380c51c8 src/kd/modulemgr/loadModule.c).
 * uOFW-read, not PSP-measured. */
static uint32_t module_load_call_error(const char *api, int pointer_ok, uint32_t option) {
    uint32_t error = 0u;
    if (sched_is_intr_context()) error = SCE_KERNEL_ERROR_ILLEGAL_CONTEXT;
    else if (!pointer_ok) error = MODULE_MGR_ILLEGAL_ADDR;
    else if (option) error = module_option_error("load", option, GUEST_MODULE_OPTION_BYTES);
    return error ? module_load_error(api, error) : 0u;
}

/* A guest-placed module whose load `api` refused leaves no record. A named boundary that
 * refused libfont's translated image means its module_start can never run, so the run stops
 * by name rather than leave the game waiting. */
static uint32_t refuse_guest_module_load(LoadedModule *mod, const char *api, const char *path,
                                         uint32_t error) {
    retire_loaded_module(mod);
    nk_guest_log("%s(\"%s\") -> 0x%08x\n", api, path, error);
    if (error == HLE_KERNEL_ERROR_NOT_IMPLEMENTED && module_path_is(path, "libfont.prx"))
        return hle_libfont_startup_stop("the translated libfont image was refused at load");
    return error;
}

static ModuleBrings module_file_brings(const char *path);

/* A module `api` loaded gets its UID, and its record the path later calls name it by. */
static uint32_t admit_loaded_module(LoadedModule *mod, const char *api, const char *path,
                                    const char *file) {
    uint32_t uid = sr_alloc_uid();
    nk_guest_log("%s(\"%s\") -> uid=0x%x\n", api, path, uid);
    mod->uid = uid;
    snprintf(mod->path, sizeof(mod->path), "%s", path);
    mod->state = MODULE_STATE_LOADED;
    if (!mod->image_base) mod->brings = module_file_brings(path);
    if (mod->code) {
        fprintf(stderr, "GUEST_MODULE_PLACED: %s uid=0x%x image=[0x%08x,0x%08x) gp=0x%08x "
                        "start=0x%08x stop=0x%08x%s\n",
                file, uid, mod->image_base,
                mod->image_base + (mod->code->link_high - mod->code->link_low), mod->gp,
                mod->module_start, mod->module_stop,
                mod->exports == MODULE_EXPORTS_HOST ? " host-served" : "");
    }
    return uid;
}

/* sceKernelLoadModule's work for one guest path. Only modules the title manifest
 * declares (by guest_path) were translated; any other path gets a record whose start
 * the host bypass serves. */
uint32_t load_module_by_guest_path(const char *path, uint32_t option) {
    /* A title may spell a raw sector extent several ways; the manifest declares one. */
    char extent[64];
    if (iso_sector_extent_path(path, extent, sizeof(extent))) path = extent;
    const char *file = NULL;
    uint32_t base = 0;
    int required = 0;
    SrGuestModulePlacement placement = SR_GUEST_MODULE_FIXED;
    int declared = sr_title_config_guest_module(path, &file, &base, &required, &placement);
    LoadedModule *mod = alloc_loaded_module_slot();
    if (!mod)
        return guest_module_boundary("guest-module-table-full", path, "every module record is in use");
    s_last_prx_entry = 0;
    s_last_prx_stop = 0;
    s_last_prx_base = 0;
    s_last_prx_exports = MODULE_EXPORTS_OTHER;
    s_last_prx_gp = 0;
    if (declared && placement == SR_GUEST_MODULE_RUNTIME) {
        uint32_t error = load_guest_placed_module(file, required, option, mod);
        if (error) return refuse_guest_module_load(mod, "sceKernelLoadModule", path, error);
    } else if (declared && !populate_guest_module(file, base, required)) {
        retire_loaded_module(mod);
        nk_guest_log(
                "sceKernelLoadModule(\"%s\") failed closed at its manifest address\n",
                path);
        return SCE_KERNEL_ERROR_NO_MEMORY;
    } else {
        mod->module_start = s_last_prx_entry;
        mod->module_stop = s_last_prx_stop;
        mod->image_base = s_last_prx_base;
        mod->exports = s_last_prx_exports;
        mod->gp = s_last_prx_gp;
        (void)prx_image_bounds(mod->image_base, NULL, &mod->image_end);
        module_info_from_image(mod);
    }
    return admit_loaded_module(mod, "sceKernelLoadModule", path, file);
}

static const char *module_state_name(LoadedModuleState state) {
    switch (state) {
    case MODULE_STATE_LOADED: return "loaded";
    case MODULE_STATE_STARTING: return "starting";
    case MODULE_STATE_STARTED: return "started";
    case MODULE_STATE_STOPPING: return "stopping";
    case MODULE_STATE_STOPPED: return "stopped";
    case MODULE_STATE_UNLOADED: return "unloaded";
    default: return "invalid";
    }
}

static uint32_t reject_module_transition(const char *operation, uint32_t uid,
                                         const LoadedModule *mod, uint32_t error) {
    fprintf(stderr, "PRX_MODULE_INVALID_TRANSITION: %s uid=0x%x state=%s error=0x%08x\n",
            operation, uid, module_state_name(mod->state), error);
    return error;
}

/* Host path helpers defined with the rest of the host-path layer below. */
static int sr_exit_artifact_path_alloc(const wchar_t *name, char **out);

/* LoadExecForUser_362A956B(): reads the registered exit callback's common argument as a block
 * { int mode; ExitParams *params; int common; }, its address being the argument + 8, and on
 * success clears params->unk1 and sets params->unk2 to -1 (the first word, a size, is kept).
 * pspautotests threads/callbacks/exit.expected (rev 1a9e6c31, recorded on a PSP, compiled SDK
 * 3.95): no live exit callback is 0x800201a1; a callback whose argument is NULL is 0x800200d3;
 * mode 0..3 with a params size of 12 or more (including a negative one, read as unsigned) is 0
 * and writes (0, -1); mode 4 or above (including -1) is 0x800200d2; a size below 12 is
 * 0x800201bc with the block untouched.  A params pointer or block the guest cannot read or write
 * is not measured and stops by name.  Also unmeasured: which of the mode and size checks comes
 * first when both fail (the mode is checked first here), and the result under a compiled SDK
 * version other than 3.95's (the same here). */
static uint32_t h_LoadExecForUser_362A956B(CpuState *s) {
    (void)s;
    int idx = s_exit_cb_uid ? sr_callback_find_in_table(s_exit_cb_uid) : -1;
    if (idx < 0) return 0x800201a1u;                      /* UNKNOWN_CBID */
    const uint32_t arg = s_callbacks[idx].arg;
    if (arg < 8u || !sr_guest_span_readable(arg - 8u, 8u)) return 0x800200d3u; /* ILLEGAL_ADDR */
    const uint32_t mode = MEM_R32(arg - 8u), params = MEM_R32(arg - 4u);
    if (mode >= 4u) return 0x800200d2u;                   /* ILLEGAL_ARGUMENT */
    if (!params || !sr_guest_span_readable(params, 12u) || !sr_guest_span_writable(params + 4u, 8u))
        return hle_unmodelled_stop("LoadExecForUser_362A956B", "with an unusable parameter block 0x%08x is not measured", params);
    if (MEM_R32(params) < 12u) return 0x800201bcu;        /* ILLEGAL_SIZE */
    MEM_W32(params + 4u, 0u);
    MEM_W32(params + 8u, 0xffffffffu);
    return 0;
}

#ifdef SR_LITE_COMPACT_MEMORY
/* Diagnostics may see an SP or PC at the end of a guest window. A missing
 * word is printable even though executing a guest read there would stop. */
static void exit_print_word(uint32_t base, uint32_t offset) {
    uint32_t address, word;
    if (sr_size_add_ok(base, offset, &address) && sr_guest_copy_in(&word, address, sizeof word))
        fprintf(stderr, "%08x", word);
    else
        fputs("<unmapped>", stderr);
}
#endif

/* sceKernelExitGame terminates the guest process in thread and interrupt contexts. */
static uint32_t h_ExitGame(CpuState *s) {
#if defined(__3DS__) && defined(SR_LITE_COMPACT_MEMORY)
    nk_lite_exit_reason("sceKernelExitGame", 0);
#endif
    sched_auto_load_quit();
    /* sceKernelExitGame takes no argument (PSPSDK psploadexec.h declares
     * `void sceKernelExitGame(void)`; PPSSPP registers NID 0x05572a5f with the
     * empty argument signature, and PSPAutotests tests/modules/loadexec-imports.S
     * imports it as an export distinct from sceKernelExitGameWithStatus
     * 0x2ac9954b, which takes no status either, whatever its name says: uOFW
     * include/loadexec_user.h). $a0 therefore holds
     * whatever the caller last left in it and must never become the host process
     * result -- a caller with a stale register would otherwise pick the runtime
     * exit status. Guest termination is unconditionally a successful host exit. */
    const int code = 0;
    int cur = sched_current_uid();
    fprintf(stderr, "GAMELOG: Guest requested exit (sceKernelExitGame()) uid=0x%x ra=0x%08x pc=0x%08x sp=0x%08x\n",
            cur, s->r[31], s->pc, s->r[29]);
    fprintf(stderr, "  regs: gp=%08x fp=%08x s0=%08x s1=%08x s2=%08x s3=%08x s4=%08x s5=%08x s6=%08x s7=%08x\n",
            s->r[28], s->r[30], s->r[16], s->r[17], s->r[18], s->r[19], s->r[20], s->r[21], s->r[22], s->r[23]);
    fprintf(stderr, "  stack[%08x..%08x]:", s->r[29], s->r[29] + 0x3cu);
    for (uint32_t off = 0; off < 0x40; off += 4) {
        if ((off & 0x0f) == 0) fprintf(stderr, "\n    +%02x:", off);
#ifdef SR_LITE_COMPACT_MEMORY
        fputc(' ', stderr);
        exit_print_word(s->r[29], off);
#else
        fprintf(stderr, " %08x", MEM_R32(s->r[29] + off));
#endif
    }
    fputc('\n', stderr);
    fflush(stderr);
    sr_flight_exit(0u);
    sched_host_thread_end();    /* as sr_run_end: the finalizers run outside the MMCSS task (#4275) */
    sr_cheats_run_end();        /* the counts behind the cheats' hold lines (cheats.h) */
    sr_texdump_exit_finish();   /* the texture dump's files land and its exit line prints */
    (void)sr_videorec_finish_status("the game exited (sceKernelExitGame)", code);

    /* Terminal on hardware in every context.  Do not park the calling thread to keep the
     * runtime observable; that legacy diagnostic path allowed execution after ExitGame. */
    sr_trace_close();

    /* Write crash dump and exit flag for tools/mem_debug.py to trap and trace. They go
     * beside the executable that produced them, where tools/mem_debug.py
     * build_artifact_dir looks, so each title writes its own dump. The folder is
     * resolved at run time, never compiled in: a packaged game writes beside its own
     * executable, and the compiled object carries no build path (#1306). The dump holds
     * guest memory (CpuState and 64 KiB of the guest stack), a private capture, so both
     * files are written only when the operator opts in with SR_EXIT_DUMP; a normal exit
     * leaves nothing beside the executable. */
    char *sr_dump_path = NULL, *sr_flag_path = NULL;
    if (getenv("SR_EXIT_DUMP")) {
        sr_exit_artifact_path_alloc(L"crash_dump.bin", &sr_dump_path);
        sr_exit_artifact_path_alloc(L"exited.flag", &sr_flag_path);
    }
    FILE *f_dump = sr_dump_path ? sr_fopen_utf8(sr_dump_path, L"wb") : NULL;
    if (f_dump) {
        /* Versioned header so tools/mem_debug.py can reject dumps written by a
         * different CpuState ABI instead of misreading them:
         * "SRCD", format, ABI version, sizeof(CpuState), stack base, stack bytes. */
        uint32_t sp_base = s->r[29] & 0xFFFF0000u;
#ifdef SR_LITE_COMPACT_MEMORY
        uint32_t stack_len = sr_guest_span_prefix(sp_base, 0x10000u);
#else
        uint32_t stack_len = sr_inrange(sp_base) ? 0x10000u : 0u;
#endif
        uint32_t hdr[6] = { 0x44435253u, 1u, SR_CPUSTATE_ABI_VERSION,
                            (uint32_t)sizeof(CpuState), sp_base, stack_len };
        fwrite(hdr, 1, sizeof hdr, f_dump);
        fwrite(s, 1, sizeof(CpuState), f_dump);
#ifdef SR_LITE_COMPACT_MEMORY
        /* A swizzled view is contiguous in guest order only within each run. */
        for (uint32_t pos = 0; pos < stack_len; ) {
            uint32_t addr = sp_base + pos;
            uint32_t run = sr_guest_host_run(addr, stack_len - pos);
            sr_guest_vram_read_prepare_bytes(addr, run);
            if (fwrite(SR_HOST(addr), 1, run, f_dump) != run) break;
            pos += run;
        }
#else
        if (stack_len) {
            fwrite(SR_HOST(sp_base), 1, stack_len, f_dump);
        }
#endif
        fclose(f_dump);
    }
    FILE *f_flag = sr_flag_path ? sr_fopen_utf8(sr_flag_path, L"w") : NULL;
    if (f_flag) {
        fprintf(f_flag, "1\n");
        fclose(f_flag);
    }
    free(sr_dump_path);
    free(sr_flag_path);

    fflush(NULL);
    if (cur == 0) {
        /* Interrupt context (PSP kernel callback chain). Hard-stop the host process: this
         * matches hardware (the kernel never returns to the caller once ExitGame fires).
         * A clean Crt exit lets the operator see the last 0.5 MB of trace before the
         * window disappears. */
        fprintf(stderr, "  pc=0x%08x ra=0x%08x sp=0x%08x gp=0x%08x v0=0x%08x a0=0x%08x a1=0x%08x\n",
                s->pc, s->r[31], s->r[29], s->r[28], s->r[2], s->r[4], s->r[5]);
#ifdef SR_LITE_COMPACT_MEMORY
        fputs("  insn[vblank-cb-begin]=", stderr);
        exit_print_word(s->pc, 0u);
        fputs(" insn[vblank-cb-next]=", stderr);
        exit_print_word(s->pc, 4u);
        fputc('\n', stderr);
#else
        fprintf(stderr, "  insn[vblank-cb-begin]=0x%08x insn[vblank-cb-next]=0x%08x\n",
                s->pc ? MEM_R32(s->pc) : 0, s->pc ? MEM_R32(s->pc + 4) : 0);
#endif
        fflush(stderr);
        exit(code);
    }
    exit(code);
    return code; /* unreachable, keeps the handler signature honest */
}
/* Module identity by address (#1385). A live module record owns its image
 * [image_base, image_end); the program the host loader placed is the main module and
 * owns [sr_loaded_base(), sr_loaded_end()) at the address it is linked at (sr_loaded_alias).
 * A program LoadExec booted is itself a module record. The main module's UID comes from the
 * shared pool the first time a guest asks for it, so it never aliases another kernel object
 * (a constant would: 0x112, for one, is the third UID the pool hands out, which a thread or
 * semaphore also receives). */
uint32_t s_main_module_uid;

static uint32_t main_module_uid(void) {
    if (!s_main_module_uid) s_main_module_uid = sr_alloc_uid();
    return s_main_module_uid;
}

static uint32_t module_uid_at(uint32_t addr) {
    for (int i = 0; i < s_nloaded_modules; i++) {
        const LoadedModule *mod = &s_loaded_modules[i];
        if (!mod->in_use || mod->state == MODULE_STATE_UNUSED ||
            mod->state == MODULE_STATE_UNLOADED)
            continue;
        if (mod->image_base < mod->image_end && addr >= mod->image_base &&
            addr < mod->image_end)
            return mod->uid;
    }
    const uint32_t base = sr_loaded_base(), end = sr_loaded_end(), alias = sr_loaded_alias();
    return base < end && addr >= base + alias && addr < end + alias ? main_module_uid() : 0u;
}

/* An address no live module owns -- unmapped, or the range of a module since unloaded -- is
 * UNKNOWN_MODULE, and one of the kernel's half of the address space ILLEGAL_ADDR
 * (PSP-HLE-MODULE-CALLS-001 mc-id-no-module, mc-id-by-address, mc-unload-loaded). */
static uint32_t h_GetModuleIdByAddress(CpuState *s) {
    if (A0 & 0x80000000u) return MODULE_MGR_ILLEGAL_ADDR;
    uint32_t uid = module_uid_at(A0);
    return uid ? uid : SCE_KERNEL_ERROR_UNKNOWN_MODULE;
}

/* Whether the main program's code left this return address, whichever alias of its image it ran
 * through. */
static int main_image_called(uint32_t ra) {
    return SR_PHYS(ra) >= sr_loaded_base() && SR_PHYS(ra) < sr_loaded_end();
}

/* The calling module: the one whose code issued the call, found by the return address
 * the caller left in $ra. */
static uint32_t h_GetModuleId(CpuState *s) {
    const uint32_t uid = module_uid_at(s->r[31]);
    if (uid) return uid;
    return main_image_called(s->r[31]) ? main_module_uid() : SCE_KERNEL_ERROR_UNKNOWN_MODULE;
}

/* sceKernelGetModuleIdList(SceUID *ids, SceSize size, int *count): size is in bytes, whole entries
 * are written (ceil(size / 4), never more than there are modules, so a size of 5 writes two) and
 * count receives the number of modules, not the number written.  pspautotests
 * tests/modules/idlist/idlist.expected at 774dfddc467ae0cbb7d3d8b22fc271f74135cd38, a third-party
 * recording made on a PSP: a size of 0 writes nothing and returns 0; sizes 1..8 return 0; a
 * negative size, or a NULL buffer even with size 0, returns 0x800200d3 and leaves count
 * untouched; a NULL count returns 0x800200d3 (line 14), and so do a count pointer and a buffer in
 * the kernel segment, at 0x88000000 (lines 15 and 16), the count pointer leaving the buffer
 * untouched; the caller's own module is in the list.  The runtime refuses every pointer whose
 * address, end or size has bit 31 set, the kernel's check on a user caller's pointers (uOFW
 * src/kd/modulemgr/queryModule.c at f7b0623168842f02cddbdbf9437ac0c2380c51c8, MIT, read as a
 * behaviour reference: both pointers are checked before anything is written).  Guest addresses
 * lose their segment bits here (SR_PHYS), so without the check such a pointer is written through.
 * A PSP lists its firmware modules too; the runtime lists the ones it holds: the main module
 * first, then the loaded ones in load order.  The order is not measured.  A count pointer or
 * buffer that passes the check and is not guest memory has no recorded cell and stops the run by
 * name, before anything is written. */
static uint32_t h_GetModuleIdList(CpuState *s) {
    const uint32_t ids = A0, size = A1, count_ptr = A2;
    if (!ids || !count_ptr ||
        (((ids + size) | ids | size | (count_ptr + 4u) | count_ptr) & 0x80000000u) != 0u)
        return 0x800200d3u;             /* ILLEGAL_ADDR (module manager's) */
    if (!sr_guest_span_writable(count_ptr, 4u))
        return hle_unmodelled_stop("sceKernelGetModuleIdList",
                                   "with a count pointer 0x%08x outside guest memory is not measured",
                                   count_ptr);
    uint32_t list[sizeof(s_loaded_modules) / sizeof(s_loaded_modules[0]) + 1u];
    uint32_t total = 0u;
    if (sr_loaded_base() < sr_loaded_end()) {
        list[total++] = main_module_uid();
    }
    for (int i = 0; i < s_nloaded_modules; i++) {
        const LoadedModule *mod = &s_loaded_modules[i];
        if (!mod->in_use || mod->state == MODULE_STATE_UNUSED || mod->state == MODULE_STATE_UNLOADED)
            continue;
        list[total++] = mod->uid;
    }
    uint32_t n = (size + 3u) / 4u;   /* size is below 0x80000000 here */
    if (n > total) n = total;
    if (n && !sr_guest_span_writable(ids, n * 4u))
        return hle_unmodelled_stop("sceKernelGetModuleIdList",
                                   "with a buffer 0x%08x outside guest memory is not measured",
                                   ids);
    for (uint32_t i = 0; i < n; i++) MEM_W32(ids + 4u * i, list[i]);
    MEM_W32(count_ptr, total);
    return 0;
}

/* The main module's kernel record, registered by the generated sr_register_all() when the
 * ELF has a SceModuleInfo (tools/codegen.py main_module_record). NULL when it has none, and
 * again after LoadExec replaces the program. */
const SrMainModuleRecord *s_main_module_record;

/* pspautotests modules/selfunload. Check both addresses before looking up the owner. */
static uint32_t h_GetModuleGPByAddress(CpuState *s) {
    if (!A1 || ((A0 | A1) & 0x80000000u) || !sr_guest_span_writable(A1, 4u))
        return MODULE_MGR_ILLEGAL_ADDR;
    const uint32_t uid = module_uid_at(A0);
    if (!uid) return SCE_KERNEL_ERROR_UNKNOWN_MODULE;
    const LoadedModule *mod = find_loaded_module(uid);
    if (!mod && (uid != s_main_module_uid || !s_main_module_record))
        return hle_unmodelled_stop("sceKernelGetModuleGPByAddress", "the module has no GP record");
    MEM_W32(A1, mod ? mod->gp : s_main_module_record->gp_value);
    return 0;
}

#define SCE_MODULE_PRIVILEGE_LEVELS        0x1e00u   /* MS|USB_WLAN|APP|VSH|KERNEL */

/* The module manager creates the module-start thread from the record (uOFW
 * src/kd/modulemgr/modulemgr.c, _StartModule): the declared module_start_thread_parameter
 * priority, stack size and attribute, or the module-init priority 32 and the 256 KiB user
 * stack when the module declares none; the attribute's top nibble is cleared and the
 * user-mode bit set, and the thread is named "SceModmgrStart" and runs with the module's gp.
 * A game's main module is a user module: the loader refuses to boot one whose privilege
 * level is not user (uOFW src/kd/loadcore/loadelf.c, sceKernelProbeExecutableObject). */
void sr_main_module_register(const SrMainModuleRecord *record) {
    s_main_module_record = record;
    if (!record) return;
    int priority = SCE_KERNEL_MODULE_INIT_PRIORITY;
    uint32_t stack_size = 0u, attr = 0u;
    if (record->has_start_thread_param) {
        priority = (int)record->start_thread_priority;
        stack_size = record->start_thread_stack_size;
        attr = record->start_thread_attr;
    }
    if (stack_size == 0u) stack_size = SCE_KERNEL_TH_USER_DEFAULT_STACK;
    attr = (attr & ~0xf0000000u) | SCE_KERNEL_TH_USER_MODE;
    sched_set_module_start_thread(priority, stack_size, attr, "SceModmgrStart",
                                  record->gp_value);
}
static uint32_t h_QueryModuleInfo(CpuState *s) {
    const uint32_t uid = A0, info = A1;
    if (sched_is_intr_context()) return 0x80020064u;      /* CANNOT_BE_CALLED_FROM_INTERRUPT */
    if (info == 0u || !sr_guest_span_writable(info, 96u)) return 0x800200d3u; /* ILLEGAL_ADDR */
    const uint32_t size = MEM_R32(info);
    if ((sr_sdkver_get(&g_sdk_version) & 0xffff0000u) >= 0x02080000u && size != 64u && size != 96u)
        return 0x800201bcu;                               /* ILLEGAL_SIZE */
    const int is_main = uid != 0u && uid == s_main_module_uid &&
                        sr_loaded_base() < sr_loaded_end();
    const SrMainModuleRecord *r = s_main_module_record;
    if (!is_main) {
        const LoadedModule *mod = find_loaded_module(uid);
        if (!mod) return SCE_KERNEL_ERROR_UNKNOWN_MODULE;
        if (mod->has_info) {
            r = &mod->info;
            goto answer;
        }
        fprintf(stderr, "SEMANTIC_BOUNDARY: MODULE_INFO_RECORD_UNAVAILABLE: sceKernelQueryModuleInfo "
                        "uid=0x%x is a module with no complete record: its image is not loaded, or its headers "
                        "give no segment table or sizes; refusing (0x80020002)\n", uid);
        return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;
    }
    if (!r) {
        fprintf(stderr, "SEMANTIC_BOUNDARY: MODULE_INFO_RECORD_UNAVAILABLE: sceKernelQueryModuleInfo "
                        "uid=0x%x is the main module, but this build carries no record of it (the "
                        "ELF has no SceModuleInfo); refusing (0x80020002)\n", uid);
        return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;
    }
answer:
    MEM_W8(info + 4u, (uint8_t)r->nsegment);
    for (uint32_t i = 0; i < 4u; i++) {
        MEM_W32(info + 8u + 4u * i, r->segment_addr[i]);
        MEM_W32(info + 24u + 4u * i, r->segment_size[i]);
    }
    MEM_W32(info + 40u, r->entry_addr);
    MEM_W32(info + 44u, r->gp_value);
    MEM_W32(info + 48u, r->text_addr);
    MEM_W32(info + 52u, r->text_size);
    MEM_W32(info + 56u, r->data_size);
    MEM_W32(info + 60u, r->bss_size);
    if (size == 96u) {
        MEM_W16(info + 64u, (uint16_t)(r->attribute & ~SCE_MODULE_PRIVILEGE_LEVELS));
        MEM_W8(info + 66u, r->version[0]);
        MEM_W8(info + 67u, r->version[1]);
        int ended = 0;                                    /* strncpy: copy, then NUL pad */
        for (uint32_t i = 0; i < 27u; i++) {
            if (!ended && r->name[i] == 0u) ended = 1;
            MEM_W8(info + 68u + i, ended ? 0u : r->name[i]);
        }
        MEM_W8(info + 95u, 0u);
    }
    return 0;
}

/* What module_start or module_stop returned, as the module manager sees it: the exit status of
 * the entry's thread, where a negative value reads SCE_KERNEL_ERROR_ILLEGAL_ARGUMENT (pspautotests
 * tests/modules/startresult/startresult.expected, recorded on a PSP: -1 and 0x80001234; a PSP-3000 gave
 * the same, PSP-HLE-MODULE-RESULT-001). */
static uint32_t module_entry_result(uint32_t status) {
    return (int32_t)status < 0 ? SCE_KERNEL_ERROR_ILLEGAL_ARGUMENT : status;
}

/* What a stop answers for that value (startresult.expected): 0 stops the module; 1 is
 * CAN_NOT_STOP; anything else is answered as it is. After a value other than 0 the module keeps
 * running and can be stopped again. */
static uint32_t module_stop_answer(uint32_t result) {
    return result == 1u ? SCE_KERNEL_ERROR_CAN_NOT_STOP : result;
}

static uint32_t h_StopModule_Trace(CpuState *s) {
    const uint32_t refused = hle_wait_refused();
    if (refused) return refused;
    uint32_t modid = A0;
    LoadedModule *mod = find_loaded_module(modid);
    /* Libfont and opted-in movie libraries need a real stop. A trace alone leaves
     * the module STARTED and prevents unload. */
    const ModuleStartPolicy stop_policy = module_start_policy();
    if (stop_policy != MODULE_START_ALLOW_ALL && mod &&
        !(stop_policy == MODULE_START_OWN && mod->exports == MODULE_EXPORTS_MEDIA) &&
        !mod->runtime_placed && !module_path_is(mod->path, "libfont.prx") &&
        mod->state == MODULE_STATE_STARTED && mod->start_entry_ran && mod->module_stop != 0) {
        uint32_t uid = sched_current_uid();
        fprintf(stderr, "TRACE_STOPMODULE: uid=0x%x pc=0x%08x ra=0x%08x modid=0x%08x\n",
                uid, s->pc, s->r[31], s->r[4]);
        fflush(stderr);
        return 0;
    }

    uint32_t arglen = A1;
    uint32_t argp = A2;
    uint32_t status_ptr = A3;
    fprintf(stderr, "sceKernelStopModule(modid=0x%x, arglen=%u, argp=0x%x)\n", modid, arglen, argp);

    if (!mod) {
        return SCE_KERNEL_ERROR_UNKNOWN_MODULE; /* pspautotests startresult.expected */
    }
    switch (mod->state) {
    case MODULE_STATE_STARTED:
        break;
    case MODULE_STATE_LOADED:
        return reject_module_transition("sceKernelStopModule", modid, mod,
                                        SCE_KERNEL_ERROR_NOT_STARTED);
    case MODULE_STATE_STOPPED:
        return reject_module_transition("sceKernelStopModule", modid, mod,
                                        SCE_KERNEL_ERROR_ALREADY_STOPPED);
    case MODULE_STATE_STOPPING:
        return reject_module_transition("sceKernelStopModule", modid, mod,
                                        SCE_KERNEL_ERROR_ALREADY_STOPPING);
    case MODULE_STATE_STARTING:
        return reject_module_transition("sceKernelStopModule", modid, mod,
                                        SCE_KERNEL_ERROR_MODULE_MGR_BUSY);
    default:
        return SCE_KERNEL_ERROR_UNKNOWN_MODULE;
    }

    ModuleEntryThread stop_thread = MODULE_STOP_THREAD_DEFAULT;
    uint32_t option_error = read_module_sm_option(stack_arg(s, 0), &stop_thread,
                                                  &k_module_stop_entry);
    if (option_error != 0u) return option_error;

    if (!mod->start_entry_ran) {
        fprintf(stderr, "PRX_MODULE_HOST_SKIPPED_STOP: sceKernelStopModule uid=0x%x "
                        "start entry was host-skipped; stop entry not called\n",
                modid);
        mod->state = MODULE_STATE_STOPPED;
        return 0;
    }
    if (mod->module_stop == 0) {
        /* A missing module_stop entry is not the module attribute that forbids stopping: the
         * stop returns 0 and writes no status. Measured for a module with no module_start
         * either (PSP-HLE-MODULE-NOSTART-001 nostart-unload-started-stop and
         * nostart-stop-unload, PSP-3000 6.61). A module that has a module_start and no
         * module_stop gets the same answer by inference from those cells; that case is
         * hardware-unmeasured. */
        fprintf(stderr, "PRX_MODULE_STOP_NO_ENTRY: sceKernelStopModule uid=0x%x "
                        "has no declared module_stop entry; stopped with no entry run (%s)\n",
                modid,
                mod->module_start == 0
                    ? "as PSP-HLE-MODULE-NOSTART-001 measured"
                    : "inferred from PSP-HLE-MODULE-NOSTART-001; hardware-unmeasured with a "
                      "module_start");
        mod->state = MODULE_STATE_STOPPED;
        return 0;
    }
    if (sr_lookup(mod->module_stop) == NULL) {
        fprintf(stderr, "PRX_MODULE_STOP_UNAVAILABLE: sceKernelStopModule uid=0x%x "
                        "module_stop=0x%08x is untranslated\n",
                modid, mod->module_stop);
        return SCE_KERNEL_ERROR_CAN_NOT_STOP;
    }
    mod->state = MODULE_STATE_STOPPING;
    uint32_t rv = 0u;
    int stop_running = 0;
    uint32_t call_rc = module_stop_thread_invoke(s, mod, stop_thread, arglen, argp, &rv,
                                                 &stop_running);
    /* Other threads ran meanwhile, and a module that unloads moves the records behind it. */
    mod = find_loaded_module(modid);
    if (!mod) return SCE_KERNEL_ERROR_UNKNOWN_MODULE;
    if (call_rc != 0u) {
        if (!stop_running) mod->state = MODULE_STATE_STARTED;
        return call_rc;
    }
    rv = module_entry_result(rv);
    if (status_ptr && sr_guest_span_writable(status_ptr, 4u)) {
        MEM_W32(status_ptr, rv);
    }
    mod->state = rv == 0u ? MODULE_STATE_STOPPED : MODULE_STATE_STARTED;
    return module_stop_answer(rv);
}

/* sceKernelUnloadModule while another thread is inside the module's module_start or module_stop waits
 * until that has ended (PSP-HLE-MODULE-CALLS-002 me-busy-start and me-busy-stop, PSP-3000 6.61: an
 * unload 10 ms into an entry of 60 ms came back after 62 ms). The entry's own thread can't wait for
 * itself, and an entry whose caller stopped waiting (a released join, or that thread was terminated) has
 * nobody to end the state: both keep the refusals below, which are not measured. Returns 0, or why the caller may not wait. */
static uint32_t module_wait_for_entry(uint32_t uid) {
    for (;;) {
        const LoadedModule *mod = find_loaded_module(uid);
        if (!mod || mod->entry_thread == 0u || mod->entry_thread == sched_current_uid()) return 0u;
        const uint32_t refused = hle_wait_refused();
        if (refused) return refused;
        if (sched_current_uid() == 0u) return 0u;
        sched_block_on(uid);
        uint32_t woken = 0u;
        if (sched_take_wake_result(&woken) && woken != 0u) return woken; /* ReleaseWaitThread */
    }
}

/* `thread_uid` was terminated. When it was waiting for a module's entry, nobody ends that module's state
 * any more: whoever waits for the entry goes on, and gets the refusal. */
void module_entry_caller_gone(uint32_t thread_uid) {
    for (int i = 0; i < s_nloaded_modules; ++i) {
        LoadedModule *mod = &s_loaded_modules[i];
        if (!mod->in_use || mod->entry_caller != thread_uid || thread_uid == 0u) continue;
        mod->entry_thread = mod->entry_caller = 0u;
        sched_wake(mod->uid);
    }
}

/* A library that a title brings on its disc and whose handles live in the library's own data. */
typedef struct {
    ModuleBrings brings;
    uint32_t nid;       /* a function that only this library exports */
    int (*named)(const char name[SR_PRX_MODNAME_LEN]);
    const char *file;   /* the SDK's file name */
} DiscLibrary;
#define PSMF_PLAYER_CREATE_NID 0x235d8787u
static const DiscLibrary k_psmf_player = {MODULE_BRINGS_PSMF_PLAYER, PSMF_PLAYER_CREATE_NID, is_psmfplayer_module_name,
                                          "libpsmfplayer.prx"};
/* The name is the one PPSSPP knows the library by (hrydgard/ppsspp caa91b54b53585811b0fd84405ea04aec72a952b,
 * Core/HLE/sceKernelModule.cpp). */
static int is_mpeg_module_name(const char name[SR_PRX_MODNAME_LEN]) {
    return strncmp(name, "sceMpeg_library", SR_PRX_MODNAME_LEN) == 0;
}
static const DiscLibrary k_mpeg = {MODULE_BRINGS_MPEG, NID_SCE_MPEG_INIT, is_mpeg_module_name, "mpeg.prx"};

/* The file that `path` names is `name`, without regard to ASCII case. A folder of that name doesn't count. */
static int module_file_is(const char *path, const char *name) {
    const char *file = path;
    for (const char *c = path; *c; c++)
        if (*c == '/' || *c == '\\') file = c + 1;
    return nk_ascii_casecmp(file, name) == 0;
}

/* What the module at `path` brings: the file on the disc has the library's module name (in the clear in a ~PSP
 * header, also behind a ~SCE one) or, without such a header (a plain ELF, or a file that isn't on the disc), the
 * SDK's file name. UNKNOWN when the lookup fails or the file's header can't be read. */
#define PSP_HEADER_MODNAME_OFFSET 0x0au
static ModuleBrings module_file_brings(const char *path) {
    uint8_t h[PSP_HEADER_MODNAME_OFFSET + SR_PRX_MODNAME_LEN];
    uint32_t lba, size, at = 0;
    const char *name = NULL;
    const int missed = iso_lookup(path, &lba, &size);
    if (missed == ISO_LOOKUP_FAILED) return MODULE_BRINGS_UNKNOWN;
    while (!missed) {
        if (size - at < sizeof(h) || iso_read(lba, at, h, sizeof(h)) != (int)sizeof(h)) return MODULE_BRINGS_UNKNOWN;
        if (memcmp(h, "~SCE", 4) != 0) {
            if (memcmp(h, "~PSP", 4) == 0) name = (const char *)h + PSP_HEADER_MODNAME_OFFSET;
            else if (memcmp(h, "\177ELF", 4) != 0) return MODULE_BRINGS_UNKNOWN;
            break;
        }
        const uint32_t skip = h[4] | (uint32_t)h[5] << 8 | (uint32_t)h[6] << 16 | (uint32_t)h[7] << 24;
        if (skip < 8u || skip >= size - at) return MODULE_BRINGS_UNKNOWN;
        at += skip;
    }
    const DiscLibrary *const libraries[] = {&k_mpeg, &k_psmf_player};
    for (size_t i = 0; i < sizeof(libraries) / sizeof(libraries[0]); i++)
        if (name ? libraries[i]->named(name) : module_file_is(path, libraries[i]->file)) return libraries[i]->brings;
    return MODULE_BRINGS_NONE;
}

/* Whether `mod` is a copy of `library`: its image exports the function, or, for a module without an image here, its
 * file said so when it was loaded. -1 when that is unknown, also now: then nothing is reset, whether `mod` goes or
 * stays. */
static int module_brings(const LoadedModule *mod, const DiscLibrary *library) {
    if (mod->image_base) return hle_image_exports(mod->image_base, mod->image_end, library->nid);
    const ModuleBrings brings = mod->brings ? mod->brings : module_file_brings(mod->path);
    return brings ? brings == library->brings : -1;
}

/* Whether the library's data goes with `mod`: no other copy that has been started stays. */
static int library_goes_with(const LoadedModule *mod, const DiscLibrary *library) {
    if (mod && module_brings(mod, library) != 1) return 0;
    for (int i = 0; i < s_nloaded_modules; i++) {
        const LoadedModule *other = &s_loaded_modules[i];
        if (other != mod && other->in_use && other->state > MODULE_STATE_LOADED &&
            other->state < MODULE_STATE_UNLOADED && module_brings(other, library)) return 0;
    }
    return 1;
}

/* NULL means the utility copy. Only the last owner releases the handles (inferred). */
void hle_mpeg_module_unloaded(const LoadedModule *mod) {
    if (!hle_utility_mpeg_loaded() && library_goes_with(mod, &k_mpeg)) mpeg_reset();
}

/* The player lives in the library's own data, which goes with the module.  Without this, a title that loads the
 * library for each movie and unloads it without scePsmfPlayerDelete could never create a second player: there is
 * one at a time (#6094).  Unmeasured on a PSP. */
static void close_psmf_players_with_module(const LoadedModule *mod) {
    const unsigned live = psmf_live_players();
    if (live == 0u || !library_goes_with(mod, &k_psmf_player)) return;
    fprintf(stderr, "PSMF_PLAYER: the module with the movie player was unloaded; %u player(s) it left are closed\n", live);
    for (size_t i = 0; i < sizeof(s_psmf_players) / sizeof(s_psmf_players[0]); i++)
        psmf_player_release(&s_psmf_players[i]);
}

/* Ordinary unload and deferred self-unload both retire the image on its last handle.
 * A ready or running thread keeps the image and its player alive (#1106). */
int hle_module_release(LoadedModule *mod) {
    if (mod->image_base && mod->image_end > mod->image_base &&
        sched_module_range_busy(mod->image_base, mod->image_end, 0u))
        return 0;
    if (mod->code) {
        fprintf(stderr, "GUEST_MODULE_UNLOADED: %s uid=0x%x image=[0x%08x,0x%08x)\n",
                mod->code->name, mod->uid, mod->image_base,
                mod->image_base + (mod->code->link_high - mod->code->link_low));
    }
    mod->state = MODULE_STATE_UNLOADED;
    if (!mod->image_base || !another_record_references_image(mod)) {
        close_psmf_players_with_module(mod);   /* before the exports go */
        hle_mpeg_module_unloaded(mod);
        /* Stop leaves the image resident. Only the last unload retires its exports. */
        if (mod->image_base) {
            unload_prx_image(mod->image_base);
            if (mod->code)
                NK_PORT_EVENT(NK_PORT_MODULE_UNLOADED, mod->image_base, mod->image_end - mod->image_base,
                              mod->code->name);
        }
    }
    retire_loaded_module(mod);
    return 1;
}

static uint32_t h_UnloadModule_Trace(CpuState *s) {
    uint32_t modid = A0;
    fprintf(stderr, "sceKernelUnloadModule(modid=0x%x)\n", modid);
    const uint32_t refused = module_wait_for_entry(modid);
    if (refused) return refused;
    LoadedModule *mod = find_loaded_module(modid);

    /* pspautotests tests/modules/startresult/startresult.expected (recorded on a PSP): a stop
     * and an unload of a module that is gone both answer 0x8002012e. */
    if (!mod) {
        return SCE_KERNEL_ERROR_UNKNOWN_MODULE;
    }
    /* A loaded module that never started, and a stopped one, unload. A started module is
     * refused with NOT_REMOVABLE and stays loaded, with or without a module_stop, which the
     * refusal does not run. Measured for modules with no module_start
     * (PSP-HLE-MODULE-NOSTART-001 nostart-unload-started, nostart-lib-unload-started and
     * stoponly-unload-started, PSP-3000 6.61), and for one that has a module_start
     * (PSP-HLE-MODULE-CALLS-002 me-unload-own and me-busy-start). */
    switch (mod->state) {
    case MODULE_STATE_LOADED:
    case MODULE_STATE_STOPPED:
        break;
    case MODULE_STATE_STARTED:
        return reject_module_transition("sceKernelUnloadModule", modid, mod,
                                        SCE_KERNEL_ERROR_NOT_REMOVABLE);
    case MODULE_STATE_STARTING:
        return reject_module_transition("sceKernelUnloadModule", modid, mod,
                                        SCE_KERNEL_ERROR_MODULE_MGR_BUSY);
    case MODULE_STATE_STOPPING:
        return reject_module_transition("sceKernelUnloadModule", modid, mod,
                                        SCE_KERNEL_ERROR_ALREADY_STOPPING);
    default:
        return SCE_KERNEL_ERROR_UNKNOWN_MODULE;
    }
    if (!hle_module_release(mod)) {
        fprintf(stderr, "PRX_MODULE_UNLOAD_ACTIVE_THREAD_SYNTHETIC: uid=0x%x image="
                        "[0x%08x,0x%08x) has a ready/running continuation; refusing "
                        "with NOT_IMPLEMENTED (active-thread unload result unmeasured)\n",
                modid, mod->image_base, mod->image_end);
        return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;
    }
    /* The UID, not 0 (PSP-HLE-MODULE-NOSTART-001, PSP-3000 6.61: modules with no module_start, after a
     * stop and never started; PSP-HLE-MODULE-CALLS-002 me-live-thread and me-busy-stop: one that has a
     * module_start and a module_stop, with a sleeping thread of its own left behind). */
    return modid;
}

/* The loaded module whose code issued the call, found as sceKernelGetModuleId finds it: by $ra.
 * pc shows where the thread's last slice ended, which can be a module it has left, so it decides
 * only when $ra lies in no module and not in the main program either. */
static LoadedModule *module_for_guest_pc(const CpuState *s) {
    if (!s) return NULL;
    LoadedModule *by_pc = NULL;
    for (int i = 0; i < s_nloaded_modules; i++) {
        LoadedModule *mod = &s_loaded_modules[i];
        if (!mod->in_use || mod->state == MODULE_STATE_UNLOADED ||
            mod->image_end <= mod->image_base) continue;
        if (s->r[31] >= mod->image_base && s->r[31] < mod->image_end) return mod;
        if (!by_pc && s->pc >= mod->image_base && s->pc < mod->image_end) by_pc = mod;
    }
    return main_image_called(s->r[31]) ? NULL : by_pc;
}

/* The part sceKernelSelfStopUnloadModule and sceKernelStopUnloadSelfModuleWithStatus share: run
 * module_stop, and when it returns 0 end the calling thread with `status` and unload its module.
 * pspautotests tests/modules/selfunload/selfunload.expected (recorded on a PSP, the call made by
 * module code on a thread the main program created): the call does not return, a join on the
 * thread gives the status (0x1234; -1 reads 0x800200d2), *status_ptr is what module_stop returned
 * and the module is gone. When module_stop returns 1 the call returns 0x80020136, when it returns
 * 2 it returns 0x80020138, and the module keeps running. uOFW (start-stopModule.c and modulemgr.c)
 * shows why: a negative stop answer is returned, any other goes on to the unload, which a module
 * still started refuses. A negative module_stop result follows from that; it is not recorded. */
static uint32_t self_stop_unload(CpuState *s, LoadedModule *mod, uint32_t status, uint32_t arglen,
                                 uint32_t argp, uint32_t status_ptr,
                                 ModuleEntryThread stop_thread) {
    const uint32_t modid = mod->uid, thread_uid = sched_current_uid();
    stop_thread.self_stop = 1;
    if (mod->module_stop != 0u) {
        if (sr_lookup(mod->module_stop) == NULL)
            return SCE_KERNEL_ERROR_CAN_NOT_STOP;
        mod->state = MODULE_STATE_STOPPING;
        uint32_t result = 0u;
        int stop_running = 0;
        uint32_t rc = module_stop_thread_invoke(s, mod, stop_thread, arglen, argp, &result,
                                                &stop_running);
        /* Other threads ran meanwhile, and a module that unloads moves the records behind it. */
        mod = find_loaded_module(modid);
        if (!mod) return SCE_KERNEL_ERROR_UNKNOWN_MODULE;
        if (rc != 0u) {
            if (!stop_running) mod->state = MODULE_STATE_STARTED;
            return rc;
        }
        result = module_entry_result(result);
        if (status_ptr) MEM_W32(status_ptr, result);
        if (result != 0u) {
            mod->state = MODULE_STATE_STARTED;
            const uint32_t answer = module_stop_answer(result);
            return (int32_t)answer < 0 ? answer : SCE_KERNEL_ERROR_NOT_REMOVABLE;
        }
    } else {
        fprintf(stderr, "PRX_SELFSTOP_NO_ENTRY_SYNTHETIC: uid=0x%x has no module_stop; "
                        "treating stop as a no-op\n", modid);
    }
    mod->state = MODULE_STATE_STOPPED;
    s_deferred_self_stop_uid = modid;
    s_deferred_self_stop_thread_uid = thread_uid;
    /* The caller is executing from the image being retired. Delete its thread, as uOFW does with
     * sceKernelExitDeleteThread; the scheduler exit hook releases the image only after this guest
     * frame is no longer runnable. */
    sched_exit_current_delete((int32_t)module_entry_result(status));
    return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;
}

/* sceKernelSelfStopUnloadModule(status, arglen, argp). PSPSDK declares the first argument unnamed;
 * it is the status the calling thread ends with (selfunload.expected). PSP-HLE-SELFSTOP-001
 * (docs/HARDWARE_ORACLE.md, 2026-11-08, PSP-3000) measured (0, 0, NULL), (1, 0, NULL) and (0, 4,
 * argp past RAM) from a helper module's own thread: each runs module_stop once, unloads the module
 * and never returns. */
static uint32_t h_SelfStopUnloadModule(CpuState *s) {
    LoadedModule *mod = module_for_guest_pc(s);
    uint32_t current_uid = sched_current_uid();
    if (!mod || current_uid == 0u || !mod->start_entry_ran ||
        mod->state != MODULE_STATE_STARTED) {
        nk_guest_log("PRX_SELFSTOP_UNAVAILABLE_SYNTHETIC: status=0x%x module=%s "
                        "thread=0x%x; refusing unsupported caller state\n",
                A0, mod ? mod->path : "none", current_uid);
        return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;
    }
    if (mod->image_end > mod->image_base &&
        sched_module_range_busy(mod->image_base, mod->image_end, current_uid)) {
        fprintf(stderr, "PRX_SELFSTOP_SIBLING_THREAD_SYNTHETIC: uid=0x%x has another "
                        "ready/running continuation; refusing module-wide teardown\n",
                mod->uid);
        return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;
    }
    return self_stop_unload(s, mod, A0, A1, A2, 0u, MODULE_STOP_THREAD_DEFAULT);
}

static int loadexec_manifest_file_safe(const char *file) {
    if (!file || !file[0] || file[0] == '/' || file[0] == '\\' || strchr(file, ':'))
        return 0;
    const char *part = file;
    for (const char *p = file;; p++) {
        if (*p != '/' && *p != '\\' && *p != '\0') continue;
        size_t n = (size_t)(p - part);
        if (n == 0u || (n == 1u && part[0] == '.') ||
            (n == 2u && part[0] == '.' && part[1] == '.')) return 0;
        if (*p == '\0') break;
        part = p + 1;
    }
    return 1;
}

static int loadexec_path_on_disc(const char *path) {
    return module_path_on_device(path, "disc0:") || module_path_on_device(path, "umd0:");
}

/* The program a sceKernelLoadExec path names: a required, runtime-placed module the package
 * declares on ms0: or on the game's own disc. disc0: and umd0: name the same disc, so a program
 * declared under one is found under the other. On success `declared` holds the path as the
 * package declares it, apart from letter case, and *file_out its module file. */
int loadexec_declared_program(const char *guest_path, char *declared, size_t size,
                              const char **file_out) {
    const int on_disc = loadexec_path_on_disc(guest_path);
    if (!on_disc && !module_path_on_device(guest_path, "ms0:")) return 0;
    const char *other = module_path_on_device(guest_path, "umd0:") ? "disc0" : "umd0";
    for (int alias = 0; alias <= on_disc; alias++) {
        const char *file = NULL;
        int required = 0;
        SrGuestModulePlacement placement = SR_GUEST_MODULE_FIXED;
        int n = snprintf(declared, size, "%s%s", alias ? other : "",
                         alias ? strchr(guest_path, ':') : guest_path);
        if (n < 0 || (size_t)n >= size) return 0;
        if (!sr_title_config_guest_module(declared, &file, NULL, &required, &placement)) continue;
        if (!required || placement != SR_GUEST_MODULE_RUNTIME || !loadexec_manifest_file_safe(file))
            return 0;
        *file_out = file;
        return 1;
    }
    return 0;
}

/* The last component of a guest path (after the last '/', '\\' or device ':'). */
static const char *loadexec_path_basename(const char *path) {
    const char *base = path;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\' || *p == ':') base = p + 1;
    return base;
}

/* How a refusal names the program: its whole path on the game's disc, which says which of the
 * disc's programs is missing (#3519), and otherwise, or past what the message holds, its file. */
static const char *loadexec_refused_name(const char *path) {
    return loadexec_path_on_disc(path) && strlen(path) <= 72u ? path : loadexec_path_basename(path);
}

/* The game's disc is mounted and holds no file of this name. Without a disc image, or when the
 * open fails for another reason, nothing says the program is missing. */
static int loadexec_missing_on_disc(const char *path) {
    uint32_t sectors = 0u;
    return loadexec_path_on_disc(path) && iso_sector_count(&sectors) == 0 && sectors != 0u &&
           hle_io_probe_open(path) == 0x80010002u;
}

static uint32_t h_LoadExec(CpuState *s) {
    char guest_path[sizeof(s_loadexec_request.guest_path)];
    char program[sizeof(s_loadexec_request.guest_path)];
    if (!A0 || !guest_cstr(A0, guest_path, sizeof(guest_path)))
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;

    /* A program this package cannot run has no PSP result to give back: on a PSP a LoadExec that
     * is accepted never returns, and the refused program here is one the PSP would have started.
     * Returning an error let a title retry forever on a black screen (Mega Man: Maverick Hunter X,
     * ULUS10068, choosing its bundled second program: 12,638 refusals), so both refusals stop the
     * run by name, once, with the program's name (AGENTS.md section 6). */
    const char *file = NULL;
    if (!loadexec_declared_program(guest_path, program, sizeof(program), &file)) {
        /* A program the disc does not have is the title's own wrong path, and a title that tries
         * several goes on to the next. PPSSPP-derived, not PSP-measured: hrydgard/ppsspp
         * 29f0a23d470b160606fe0c25f0f663baa3b8d226, Core/HLE/sceKernelModule.cpp
         * sceKernelLoadExec. */
        if (loadexec_missing_on_disc(guest_path)) {
            static atomic_flag reported = ATOMIC_FLAG_INIT;
            if (!atomic_flag_test_and_set(&reported))
                fprintf(stderr, "LOAD_EXEC_PROGRAM_NOT_ON_DISC: the first sceKernelLoadExec of a "
                                "missing program, '%.72s', returns 0x%08x (PPSSPP-derived, not "
                                "PSP-measured)\n",
                        loadexec_refused_name(guest_path), SCE_KERNEL_ERROR_NOFILE);
            nk_guest_log("sceKernelLoadExec(\"%s\") -> 0x%08x (not on the disc)\n", guest_path,
                         SCE_KERNEL_ERROR_NOFILE);
            return SCE_KERNEL_ERROR_NOFILE;
        }
        return hle_unmodelled_stop(hle_import_name(sr_last_nid),
                                   "LOAD_EXEC_PACKAGE_PATH_REFUSED: program '%.72s' is not a required "
                                   "runtime program this package declares",
                                   loadexec_refused_name(guest_path));
    }
    if (!loadexec_module_file_matches_translation(file)) {
        return hle_unmodelled_stop(hle_import_name(sr_last_nid),
                                   "LOAD_EXEC_PROGRAM_SOURCE_REFUSED: program '%.72s' is missing, "
                                   "untranslated, or differs from the built module identity",
                                   loadexec_refused_name(guest_path));
    }
    if (hle_loadexec_dialog_busy()) {
        fprintf(stderr, "LOAD_EXEC_DIALOG_ACTIVE_SYNTHETIC: refusing program replacement "
                        "while a utility dialog is active\n");
        return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;
    }
    if (!sched_guest_thread_running()) {
        fprintf(stderr, "LOAD_EXEC_SCHEDULER_UNAVAILABLE: sceKernelLoadExec requires the "
                        "cooperative guest scheduler\n");
        return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;
    }
    if (s_loadexec_pending) return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;

    uint32_t arglen = 0u;
    uint32_t argp = 0u;
    if (A1 != 0u) {
        if (!sr_guest_span_readable(A1, 12u)) return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
        uint32_t params_size = MEM_R32(A1);
        if (params_size < 12u) {
            fprintf(stderr, "LOAD_EXEC_PARAMETER_SIZE_SYNTHETIC: parameter block is "
                            "smaller than the documented arg fields; refusing\n");
            return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;
        }
        arglen = MEM_R32(A1 + 4u);
        argp = MEM_R32(A1 + 8u);
        if (arglen > SR_LOAD_EXEC_MAX_ARGS) {
            fprintf(stderr, "LOAD_EXEC_ARGUMENT_LIMIT_SYNTHETIC: %u bytes exceeds the "
                            "bounded 64 KiB argument block\n", arglen);
            return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;
        }
        if (arglen != 0u && (!argp || !sr_guest_span_readable(argp, arglen)))
            return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }

    /* A late program that is itself a loaded module gets its stop entry before
     * replacement. The primary package program has no late-module record; its
     * current thread is terminated below and the driver resets the process. */
    LoadedModule *current_module = module_for_guest_pc(s);
    if (current_module) {
        if (current_module->state != MODULE_STATE_STARTED) {
            fprintf(stderr, "LOAD_EXEC_CURRENT_MODULE_STATE_SYNTHETIC: module uid=0x%x "
                            "is not in a stable started state; refusing replacement\n",
                    current_module->uid);
            return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;
        }
        const uint32_t current_uid = current_module->uid;
        if (current_module->module_stop != 0u) {
            if (sr_lookup(current_module->module_stop) == NULL)
                return SCE_KERNEL_ERROR_CAN_NOT_STOP;
            uint32_t stop_status = 0u;
            current_module->state = MODULE_STATE_STOPPING;
            int stop_running = 0;
            uint32_t stop_rc = module_stop_thread_invoke(s, current_module,
                                                         MODULE_STOP_THREAD_DEFAULT, 0u, 0u,
                                                         &stop_status, &stop_running);
            /* Other threads ran meanwhile, and a module that unloads moves the records behind
             * it. The record itself stays: a stopping module cannot be unloaded. */
            current_module = find_loaded_module(current_uid);
            if (stop_rc != 0u) {
                if (!stop_running && current_module) current_module->state = MODULE_STATE_STARTED;
                return stop_rc;
            }
            if (current_module) current_module->state = MODULE_STATE_STOPPED;
        } else {
            fprintf(stderr, "LOAD_EXEC_CURRENT_MODULE_NO_STOP_SYNTHETIC: uid=0x%x "
                            "has no module_stop entry; continuing replacement\n",
                    current_uid);
            current_module->state = MODULE_STATE_STOPPED;
        }
    }

    uint8_t *args = NULL;
    if (arglen != 0u) {
        args = (uint8_t *)malloc(arglen);
        if (!args) return SCE_KERNEL_ERROR_NO_MEMORY;
        for (uint32_t i = 0; i < arglen; i++) args[i] = MEM_R8(argp + i);
    }
    memset(&s_loadexec_request, 0, sizeof(s_loadexec_request));
    snprintf(s_loadexec_request.guest_path, sizeof(s_loadexec_request.guest_path), "%s",
             program);
    s_loadexec_request.arglen = arglen;
    s_loadexec_request.args = args;
    s_loadexec_pending = 1;
    fprintf(stderr, "LOAD_EXEC_REQUEST: package program path accepted, arglen=%u; "
                    "stopping guest state before restart\n", arglen);
    sched_request_guest_reset();
    sched_exit_current_delete(0);
    return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;
}
uint32_t s_exit_cb_uid;

static uint32_t h_RegisterExitCallback(CpuState *s) {
    uint32_t cb_uid = A0;
    if (!sr_callback_is_valid(cb_uid)) {
        /* PSP hardware changed validation in SDK 3.95. Before that, invalid callback
         * IDs were accepted with a success return; 3.95+ reports ILLEGAL_ARGUMENT. */
        return g_sdk_version >= 0x03090510u ? 0x800200D2u : 0u;
    }
    s_exit_cb_uid = cb_uid;
    if (getenv("SR_CBLOG"))
        fprintf(stderr, "CBLOG: registered external-exit callback uid=0x%x\n", cb_uid);
    return 0;
}
/* The program that runs: the boot program, which has no module record, or the one the last
 * sceKernelLoadExec booted, which has one. Any other record is a module a call loaded. */
static int module_is_main_program(const LoadedModule *mod) {
    return !mod || (s_loadexec_program_path[0] && strcmp(mod->path, s_loadexec_program_path) == 0);
}

/* pspautotests modules/selfunload. The four-argument form ends the caller with 0. It is the WithStatus form
 * without a status (uOFW start-stopModule.c, _StopUnloadSelfModuleWithStatus), so only a kernel address refuses
 * the argument block: self_stop_args() makes module_stop's copy of one that crosses the end of RAM. */
static uint32_t h_StopUnloadSelfModule(CpuState *s) {
    if (sched_is_intr_context()) return SCE_KERNEL_ERROR_ILLEGAL_CONTEXT;
    if ((A1 && ((A1 | A0 | (A1 + A0)) & 0x80000000u)) ||
        (A2 && ((A2 & 0x80000000u) || !sr_guest_span_writable(A2, 4u))))
        return MODULE_MGR_ILLEGAL_ADDR;
    ModuleEntryThread thread = MODULE_STOP_THREAD_DEFAULT;
    uint32_t error = read_module_sm_option(A3, &thread, &k_module_stop_entry);
    if (error) return error;
    LoadedModule *mod = module_for_guest_pc(s);
    if (!sched_current_uid() || module_is_main_program(mod) || !mod->start_entry_ran ||
        mod->state != MODULE_STATE_STARTED || !mod->module_stop)
        return hle_unmodelled_stop("sceKernelStopUnloadSelfModule", "no running module with a stop entry");
    return self_stop_unload(s, mod, 0, A0, A1, A2, thread);
}

/* sceKernelStopUnloadSelfModuleWithStatus(status, arglen, argp, int *stop_status, option).
 *
 * From a module that a call loaded and that is running, it is self_stop_unload() above, after the
 * checks selfunload.expected and uOFW give: a status pointer in the kernel segment answers
 * 0x800200d3 before module_stop runs. PSP-HLE-MODULE-SELF-001: the module goes and a sleeping
 * sibling stays asleep. A ready or running sibling is unmeasured. The exit hook keeps the image.
 *
 * From the main program, only the CALLING thread ends, with the given status: on hardware the
 * kernel stops the program and control never returns to the caller, but a title's main module
 * calls this while its other threads must go on. That keeps the syscall's terminal contract for the
 * caller (returning 0 instead makes the guest panic, because it detects it is still alive after
 * self-destruct). A module_start or module_stop thread that calls it ends the same way, and its
 * status is that entry's result; a PSP's answer there is unmeasured. No thread or UID is a special
 * case. */
static uint32_t h_StopUnloadSelfModuleWithStatus(CpuState *s) {
    uint32_t uid = sched_current_uid();
    fprintf(stderr, "HLE: StopUnloadSelfModuleWithStatus uid=0x%x ra=0x%08x\n",
            uid, s->r[31]);
    fprintf(stderr, "TRACE_STOPUNLOADSELF: uid=0x%x pc=0x%08x ra=0x%08x ra2=0x%08x ra3=0x%08x\n",
            uid, s->pc, s->r[31],
            s->r[29] ? MEM_R32(s->r[29] + 0x0c) : 0,
            s->r[29] ? MEM_R32(s->r[29] + 0x10) : 0);
    fflush(stderr);
    LoadedModule *mod = module_for_guest_pc(s);
    if (uid && !module_is_main_program(mod) && mod->start_entry_ran &&
        mod->state == MODULE_STATE_STARTED) {
        const uint32_t status_ptr = A3;
        if (status_ptr && (((status_ptr | (status_ptr + 4u)) & 0x80000000u) != 0u ||
                           !sr_guest_span_writable(status_ptr, 4u)))
            return 0x800200d3u;   /* ILLEGAL_ADDR (module manager's) */
        ModuleEntryThread stop_thread = MODULE_STOP_THREAD_DEFAULT;
        uint32_t option_error = read_module_sm_option(stack_arg(s, 0), &stop_thread,
                                                      &k_module_stop_entry);
        if (option_error != 0u) return option_error;
        return self_stop_unload(s, mod, A0, A1, A2, status_ptr, stop_thread);
    }
    /* The main program's exit is a separate lifecycle contract.  Its status has not
     * been covered by the ThreadMan exit oracle, so preserve the caller value
     * rather than routing it through the measured ExitThread normalization. */
    sched_exit_current_unchecked((int32_t)A0);
    return 0;   /* unreachable in the calling thread: the raw exit switches away */
}

/* UTF-8 path of the file NAME beside this executable, for the ExitGame diagnostics.
 * Returns 0 and leaves *out NULL when the executable's folder cannot be resolved. */
static int sr_exit_artifact_path_alloc(const wchar_t *name, char **out) {
    wchar_t *dir = NULL, *joined = NULL;
    *out = NULL;
    int ok = sr_wide_module_dir_alloc(&dir) && sr_wide_join_alloc(dir, name, &joined) &&
             sr_wide_to_utf8_alloc(joined, out);
    free(dir);
    free(joined);
    return ok;
}
static int hle_loadexec_dialog_busy(void) {
    return utility_slot_busy();   /* any dialog holding the utility slot, until it is back at NONE */
}

/* ---- direct save states (state_direct.h) ----
 *
 * What a loaded module is besides its bytes in guest memory: where its translation is bound, its record,
 * its image, and what it exports and imports. The generated tables are the same in every process of one
 * build, so a pointer into them is held as its place there. No module_start or module_stop runs at a
 * save point: its caller waits in an import that no state describes. */

int hle_module_state_possible(char *why, size_t cap) {
    const SrModuleCode *twice = sr_module_shared_first();
    if (!twice) return 1;
    snprintf(why, cap, "%s was loaded a second time while it was loaded, and its images have no exporter", twice->name);
    return 0;
}

static void module_code_state(SrStateIo *io, const SrModuleCode **code) {
    uint32_t place = 0u;   /* 0 none, then its number in the generated table */
    for (unsigned i = 0; !io->loading && *code && i < sr_module_code_count(); i++)
        if (sr_module_code_at(i) == *code) place = i + 1u;
    SR_STATE_FIELD(io, place);
    if (io->failed || !io->loading) return;
    *code = place ? sr_module_code_at(place - 1u) : NULL;
    if (place && !*code) sr_state_fail(io, "a module names translation %u, which this build has not", place);
}

static const SrVarImport *var_import_table(uint32_t table, uint32_t *count) {
    if (table == 0u) {
        *count = s_main_var_import_count;
        return s_main_var_imports;
    }
    table--;
    if (table < s_var_fixed_table_count) {
        *count = s_var_fixed_tables[table].count;
        return s_var_fixed_tables[table].imports;
    }
    const SrModuleCode *code = sr_module_code_at(table - s_var_fixed_table_count);
    *count = code ? code->nvar_imports : 0u;
    return code ? code->var_imports : NULL;
}

static void var_link_state(SrStateIo *io, SrVarLink *link) {
    uint32_t table = 0u, index = 0u, count = 0u;
    const uint32_t tables = 1u + s_var_fixed_table_count + sr_module_code_count();
    if (!io->loading) {
        for (; table < tables; table++) {
            const SrVarImport *imports = var_import_table(table, &count);
            for (index = 0u; index < count && &imports[index] != link->imp; index++) { }
            if (index < count) break;
        }
        if (table == tables) sr_state_fail(io, "a variable import is in no generated table");
    }
    SR_STATE_FIELD(io, table);
    SR_STATE_FIELD(io, index);
    SR_STATE_FIELD(io, link->base);
    SR_STATE_FIELD(io, link->owner);
    SR_STATE_FIELD(io, link->value);
    SR_STATE_FIELD(io, link->exporter);
    SR_STATE_FIELD(io, link->linked);
    if (io->failed || !io->loading) return;
    const SrVarImport *imports = table < tables ? var_import_table(table, &count) : NULL;
    if (imports && index < count) link->imp = &imports[index];
    else sr_state_fail(io, "a variable import that this build has not");
}

void hle_module_state_walk(SrStateIo *io) {
    const uint8_t here = (uint8_t)module_start_policy();
    uint8_t policy = here;
    SR_STATE_FIELD(io, policy);
    if (!io->failed && policy != here) sr_state_fail(io, "SR_REAL_MODULE_START changed");
    const uint32_t codes = sr_module_code_count();
    uint32_t held = codes;
    SR_STATE_FIELD(io, held);
    if (!io->failed && held != codes) sr_state_fail(io, "%u translated modules, this build has %u", held, codes);
    for (unsigned i = 0; i < codes && !io->failed; i++) {
        const SrModuleCode *code = sr_module_code_at(i);
        uint32_t base = *code->base;   /* an unbound one keeps its last */
        uint8_t bound = sr_module_code_is_bound(code, NULL) != 0;
        SR_STATE_FIELD(io, base);
        SR_STATE_FIELD(io, bound);
        if (io->failed || !io->loading) continue;
        SrModuleBindDetail detail;
        if (sr_module_code_is_bound(code, NULL)) sr_module_code_unbind(code);
        *code->base = base;
        const SrModuleBindResult result = bound ? sr_module_code_bind(code, base, &detail) : SR_MODULE_BIND_OK;
        if (result != SR_MODULE_BIND_OK)
            sr_state_fail(io, "module %s cannot be bound at 0x%08x (%s)", code->name, base,
                          sr_module_bind_result_name(result));
    }

    SR_STATE_FIELD(io, s_nloaded_modules);
    if (!io->failed && (s_nloaded_modules < 0 || s_nloaded_modules > (int)HLE_MAX_LOADED_MODULES))
        sr_state_fail(io, "%d loaded modules", s_nloaded_modules);
    for (int i = 0; !io->failed && i < s_nloaded_modules; i++) {
        LoadedModule v = s_loaded_modules[i];
        const SrModuleCode *code = v.code;
        v.code = NULL;
        SR_STATE_FIELD(io, v);
        module_code_state(io, &code);
        if (io->failed) return;
        if ((uint32_t)v.state > MODULE_STATE_UNLOADED || memchr(v.path, 0, sizeof v.path) == NULL ||
            memchr(v.info.name, 0, sizeof v.info.name) == NULL || v.info.nsegment > 4u ||
            (uint32_t)v.brings > MODULE_BRINGS_PSMF_PLAYER) {
            sr_state_fail(io, "a loaded module's state, path, name or library is not one's");
            return;
        }
        v.code = code;
        if (io->loading) s_loaded_modules[i] = v;
    }

    SR_STATE_FIELD(io, s_prx_image_count);
    if (!io->failed && s_prx_image_count > HLE_MAX_LOADED_MODULES)
        sr_state_fail(io, "%u module images", s_prx_image_count);
    for (unsigned i = 0; !io->failed && i < s_prx_image_count; i++) {
        PrxImage *image = &s_prx_images[i];
        SR_STATE_FIELD(io, image->base);
        SR_STATE_FIELD(io, image->end);
        SR_STATE_FIELD(io, image->alloc_uid);
        SR_STATE_FIELD(io, image->started);
        SR_STATE_FIELD(io, image->gp);
        SR_STATE_FIELD(io, image->has_info);
        SR_STATE_FIELD(io, image->info);
        module_code_state(io, &image->code);
        if (!io->failed && (memchr(image->info.name, 0, sizeof image->info.name) == NULL || image->info.nsegment > 4u))
            sr_state_fail(io, "a module image's name or segments are not one's");
    }
    int started = atomic_load_explicit(&s_prx_started_count, memory_order_acquire);
    SR_STATE_FIELD(io, started);
    if (io->loading && !io->failed) atomic_store_explicit(&s_prx_started_count, started, memory_order_release);

    SR_STATE_FIELD(io, s_late_import_n);
    SR_STATE_FIELD(io, s_late_import_cap);
    if (io->failed) return;
    if (s_late_import_n > s_late_import_cap || s_late_import_cap > 0x100000u) {
        sr_state_fail(io, "%u exported functions", s_late_import_n);
        return;
    }
    if (io->loading) free(s_late_imports);
    s_late_imports = (LateImportEntry *)hle_state_array(io, s_late_imports, s_late_import_n, s_late_import_cap,
                                                        sizeof(*s_late_imports));
    for (unsigned i = 1; i < s_late_import_n && !io->failed; i++)
        if (s_late_imports[i - 1u].nid > s_late_imports[i].nid)
            sr_state_fail(io, "the exported functions are not in order");
    hle_unlinked_imports_state_walk(io);

    SR_STATE_FIELD(io, s_var_export_count);
    SR_STATE_FIELD(io, s_var_link_count);
    if (!io->failed && (s_var_export_count > SR_VAR_EXPORT_MAX || s_var_link_count > SR_VAR_LINK_MAX))
        sr_state_fail(io, "%u exported and %u imported variables", s_var_export_count, s_var_link_count);
    for (unsigned i = 0; !io->failed && i < s_var_export_count; i++) {
        SR_STATE_FIELD(io, s_var_exports[i]);
        if (!io->failed && memchr(s_var_exports[i].lib, 0, sizeof s_var_exports[i].lib) == NULL)
            sr_state_fail(io, "an exported variable's library name does not end");
    }
    for (unsigned i = 0; !io->failed && i < s_var_link_count; i++) var_link_state(io, &s_var_links[i]);

    SR_STATE_FIELD(io, s_last_prx_entry);
    SR_STATE_FIELD(io, s_last_prx_stop);
    SR_STATE_FIELD(io, s_last_prx_base);
    SR_STATE_FIELD(io, s_last_prx_exports);
    SR_STATE_FIELD(io, s_last_prx_gp);
    SR_STATE_FIELD(io, s_deferred_self_stop_uid);
    SR_STATE_FIELD(io, s_deferred_self_stop_thread_uid);
    SR_STATE_FIELD(io, s_psmfplayer_lib_version);
    SR_STATE_FIELD(io, s_main_module_uid);
    if (io->loading && !io->failed) sr_import_module_started(hle_cosim_export);
}

/* sceKernelLoadModule(path, flags, option). The PSP's module manager opens the path with
 * sceIoOpen in the caller's context (uofw src/kd/modulemgr/loadModule.c), so a relative
 * path names the file under the calling thread's current directory, as every file-manager
 * path does. The module is then the one the manifest declares by that full path: a title
 * that changes into its data directory and loads "Target/libfont.prx" loads the declared,
 * translated libfont, not an undeclared host-served record with no start entry (#299). */
static uint32_t h_LoadModule(CpuState *s) {
    static const char api[] = "sceKernelLoadModule";
    char resolved[512];
    uint32_t rc = module_load_call_error(api, A0 != 0u && (A0 & 0x80000000u) == 0u, A2);
    if (rc != 0u) return rc;
    /* An empty path names no file (PSP-HLE-MODULE-CALLS-001 mc-load-empty-path). */
    if (sr_guest_span_readable(A0, 1u) && MEM_R8(A0) == 0u) return 0x80010002u;
    rc = io_guest_path(A0, resolved, sizeof(resolved));
    /* An unreadable path string is the module manager's illegal address, not an I/O error. */
    if (rc == 0x80010016u) return module_load_error(api, MODULE_MGR_ILLEGAL_ADDR);
    if (rc != 0u) return rc;
    /* The module manager opens the file, then asks the device whether it may load a
     * module from it, before it reads a byte (uofw modulemgr, src/kd/modulemgr/loadModule.c,
     * sceKernelLoadModule). A path that opens nothing fails with the open's error. When the
     * running program came from the disc, the Memory Stick refuses to serve a module: the
     * device's check fails and the load fails with PROHIBIT_LOADMODULE_DEVICE. A program a
     * LoadExec booted from ms0: may load from it. Tekken 6 (ULUS10466) loads files on ms0:
     * and reads a load that succeeds, or fails on the file's format, as a copy running from
     * the Memory Stick. The refusal is the result the title's own check expects; it is
     * unmeasured on this project's PSP.
     * A module the manifest declares was staged by the build, and flash0: holds firmware
     * modules the runtime carries no file for, so neither is checked here. */
    if (!sr_title_config_guest_module(resolved, NULL, NULL, NULL, NULL) &&
        !module_path_on_device(resolved, "flash0:")) {
        rc = hle_io_probe_open(resolved);
        /* mc-load-no-device: a path that opens nothing on a device the PSP does not have. */
        if (rc == 0x80010002u && module_path_device_unknown(resolved)) rc = HLE_KERNEL_ERROR_NO_SUCH_DEVICE;
        if (rc == 0u && module_program_from_disc() &&
            (module_path_on_device(resolved, "ms0:") || module_path_on_device(resolved, "fatms0:")))
            rc = SCE_KERNEL_ERROR_PROHIBIT_LOADMODULE_DEVICE;
        if (rc != 0u) {
            nk_guest_log("sceKernelLoadModule(\"%s\") -> 0x%08x (%s)\n", resolved, rc,
                    rc == SCE_KERNEL_ERROR_PROHIBIT_LOADMODULE_DEVICE
                        ? "a disc title may not load from the Memory Stick"
                        : "the file does not open");
            return rc;
        }
    }
    return load_module_by_guest_path(resolved, A2);
}

static const char *hle_fd_guest_path(uint32_t fd);

/* sceKernelLoadModuleByID(fd, flags, option). The file was opened by path, and that path
 * names the module: it loads exactly as sceKernelLoadModule loads the same path, with a
 * module record its start/stop/unload can find -- guest-placed, fixed-address, or
 * (undeclared) host-served. A descriptor that names no recorded file (never opened, closed,
 * not a file, or a path too long to record) names no module, so no record can back a uid
 * for it. It refuses by name before any load. The old fallback populated every
 * fixed-address manifest module under a bare uid that sceKernelStartModule rejected with
 * the generic bad id, and it left those images and exports with no owner to unload (#280). */
static uint32_t h_LoadModuleByID(CpuState *s) {
    uint32_t error = module_load_call_error("sceKernelLoadModuleByID", 1, A2);
    if (error) return error;
    const char *opened = hle_fd_guest_path(A0);
    if (opened) return load_module_by_guest_path(opened, A2);
    fprintf(stderr, "GUEST_MODULE_BOUNDARY: guest-module-descriptor-unrecorded fd=0x%x: no "
                    "recorded file names this descriptor, so no module record can back a uid; "
                    "refusing before any load\n", A0);
    return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;  /* named refusal; the PSP return is unmeasured */
}

/* The guest path the title manifest declares for a translated module, or its file name. */
static const char *declared_guest_module_path(const SrModuleCode *code) {
    const char *name = NULL, *path = NULL;
    for (unsigned i = 0; sr_title_config_guest_module_at(i, &name, &path, NULL, NULL, NULL); i++)
        if (path[0] && sr_module_code_find(name) == code) return path;
    return code->name;
}

/* sceKernelLoadModuleBufferUsbWlan(bufsize, buf, flags, option) loads a module from guest memory:
 * a program sent by game sharing, which has no files, brings its modules this way. PPSSPP-derived,
 * not PSP-measured: hrydgard/ppsspp 65181eea1deb7361beb3be6062ea98e8427f2786,
 * Core/HLE/sceKernelModule.cpp, sceKernelLoadModuleBufferUsbWlan. The whole buffer is checked
 * before a byte of it is read, and one that is not guest memory is 0x800200d3; flags do nothing;
 * the module goes where the option asks, and the call answers its UID. jpcsp/jpcsp
 * 00ac4d6daedd89c0492093ae83fb0d3d819af414, ModuleMgrForUser.java, loads the buffer's module too.
 *
 * This runtime runs only code the build translated, so the buffer must hold exactly the bytes of
 * a module it translated, by size and SHA-256. That module then loads as its file would, through
 * the loader for modules placed at run time. Any other buffer is refused by name.
 *
 * The caller's permission is not checked. PSPSDK's pspmodulemgr.h and uOFW's loadModule.c
 * (f7b0623168842f02cddbdbf9437ac0c2380c51c8) allow only a Memory Stick or USB/WLAN program;
 * neither emulator checks it, and this runtime keeps no user level to check. */
static uint32_t h_LoadModuleBufferUsbWlan(CpuState *s) {
    static const char api[] = "sceKernelLoadModuleBufferUsbWlan";
    static int noted;
    const uint32_t size = A0, buf = A1, option = A3;
    if (!noted) {
        noted = 1;
        nk_guest_log("HLE: PPSSPP-derived, not PSP-measured: %s loads the translated module whose "
                     "bytes the buffer holds\n", api);
    }
    /* The runtime's arena starts at address 0, so NULL is told apart here. */
    uint32_t error = module_load_call_error(
        api, (size == 0u || buf != 0u) && module_user_buffer(buf, size), option);
    if (error) return error;
    char name[40], digest[65], detail[192];
    snprintf(name, sizeof(name), "buffer@0x%08x", buf);
    GuestModuleLoadOption opt;
    error = check_guest_module_option(name, option, &opt);
    if (error) return error;
    unsigned char *bytes = size ? (unsigned char *)malloc(size) : NULL;
    if (!bytes)
        return guest_module_boundary("guest-module-input-unreadable", name,
                                     size ? "the host has no memory for the buffer's bytes"
                                          : "the buffer is empty");
    if (!sr_guest_copy_in(bytes, buf, size)) {
        free(bytes);
        return module_load_error(api, MODULE_MGR_ILLEGAL_ADDR);
    }
    const SrModuleCode *code = module_code_for_bytes(bytes, size, digest);
    if (!code) {
        free(bytes);
        snprintf(detail, sizeof(detail), "the build translated no module from these 0x%x bytes "
                 "(SHA-256 %.16s)", size, digest);
        return guest_module_boundary("guest-module-buffer-untranslated", name, detail);
    }
    LoadedModule *mod = alloc_loaded_module_slot();
    if (!mod) {
        free(bytes);
        return guest_module_boundary("guest-module-table-full", name, "every module record is in use");
    }
    const char *path = declared_guest_module_path(code);
    error = place_guest_module(code->name, code, bytes, size, opt.position, mod);
    if (error) return refuse_guest_module_load(mod, api, path, error);
    return admit_loaded_module(mod, api, path, code->name);
}

#ifdef SR_HLE_THREAD_SELFTEST
/* The start routine the fixed-address path records for an image, and for a manifest module. */
uint32_t sr_hle_test_prx_start_entry(const char *host_path, uint32_t base) {
    s_last_prx_entry = 0;
    (void)register_prx_exports(host_path, base);
    return s_last_prx_entry;
}
uint32_t sr_hle_test_populated_start_entry(const char *file, uint32_t base) {
    return populate_guest_module(file, base, 0) ? s_last_prx_entry : UINT32_MAX;
}
int sr_hle_test_set_fixed_module_image(uint32_t uid, uint32_t base, uint32_t end) {
    LoadedModule *mod = find_loaded_module(uid);
    if (!mod || base >= end) return 0;
    mod->image_base = base;
    mod->image_end = end;
    return 1;
}
#endif

/* Whether sceKernelStartModule may run this module's module_start under the
 * SR_REAL_MODULE_START gate (module_start_policy). A guest-placed module is the game's own
 * code laid out by the guest allocator: its module_start runs by default, as libfont's does,
 * unless host HLE implements one of its exports -- then the host keeps serving them and the
 * guest init is bypassed like every other host-served module's. An export of a library the
 * guest owns (guest_module_owns_library) never makes its module host-served.
 * At a manifest address only libfont starts by default. "own" adds movie libraries. */
static int module_start_entry_allowed(const LoadedModule *mod, ModuleStartPolicy policy) {
    if (policy == MODULE_START_ALLOW_ALL) return 1;
    if (policy == MODULE_START_NONE) return 0;
    if (module_path_is(mod->path, "libfont.prx")) return 1;
    if (mod->runtime_placed) return mod->code && mod->exports != MODULE_EXPORTS_HOST;
    return policy == MODULE_START_OWN && mod->image_base && mod->exports == MODULE_EXPORTS_MEDIA;
}

/* sceKernelStartModule answers a start with the started module's UID, not 0. Measured on a
 * PSP-3000 (PSP-HLE-SELFSTOP-001, boot 165): in each of the three forms the call returned the
 * UID sceKernelLoadModule had returned for that module. Titles test it: Persona 3 Portable
 * (ULUS10512) loads a module, takes a start result of 0 or less as a failure, unloads the module
 * and tries again. A refusal returns its error.
 *
 * module_start decides whether its module stays (pspautotests
 * tests/modules/startresult/startresult.expected, recorded on a PSP): 0 keeps it and answers the
 * UID. Any other result unloads it without running module_stop, and a later stop or unload of the
 * UID finds no module; the answer is 0 for 1 ("do not keep me"), 0x800200d2 for a negative result
 * and the result itself otherwise. The status word holds the result, 0x800200d2 when negative. A
 * PSP-3000 gave the same (PSP-HLE-MODULE-RESULT-001), and a call the game then still makes into the
 * module answers 0x8002013a there and here (hle_module_release_failed_start). A start the host
 * skipped returned no value, so it always keeps the module. */
static uint32_t h_StartModule(CpuState *s) {
    const uint32_t refused = hle_wait_refused();
    if (refused) return refused;
    uint32_t uid = A0;
    uint32_t arglen = A1;
    uint32_t argp = A2;
    uint32_t status_ptr = A3;
    fprintf(stderr, "sceKernelStartModule(uid=0x%x, arglen=%u, argp=0x%x)\n", uid, arglen, argp);

    LoadedModule *mod = find_loaded_module(uid);
    if (!mod) {
        fprintf(stderr, "sceKernelStartModule(uid=0x%x) -> unknown or unloaded module\n", uid);
        /* PSP-HLE-MODULE-CALLS-002 me-busy-stop: a start of an unloaded module, status unwritten. */
        return SCE_KERNEL_ERROR_UNKNOWN_MODULE;
    }
    const char *path = mod->path;
    switch (mod->state) {
    case MODULE_STATE_LOADED:
        break;
    case MODULE_STATE_STOPPED:
        /* A stopped module can only be unloaded: startresult.expected "Start after stop"
         * answers SCE_KERNEL_ERROR_ERROR, runs no module_start and writes no status. */
        return reject_module_transition("sceKernelStartModule", uid, mod,
                                        SCE_KERNEL_ERROR_ERROR);
    case MODULE_STATE_STARTED:
        /* A start the host skipped (startup unavailable, or the module is host-HLE'd)
         * ran no guest code, and titles retry an unavailable startup: take the same
         * nonfatal host-skip path again rather than refusing it. */
        if (!mod->start_entry_ran) break;
        /* A second start answers SCE_KERNEL_ERROR_ERROR, runs no module_start and leaves the status
         * word unwritten, for a module with no start routine (PSP-HLE-MODULE-NOSTART-001
         * nostart-start-twice) and for one that has it (PSP-HLE-MODULE-CALLS-002 me-start-own,
         * PSP-3000 6.61). */
        nk_guest_log("sceKernelStartModule(uid=0x%x, path='%s') -> already started, "
                        "refusing re-entry\n", uid, mod->path);
        return reject_module_transition("sceKernelStartModule", uid, mod,
                                        SCE_KERNEL_ERROR_ERROR);
    case MODULE_STATE_STARTING:
        return reject_module_transition("sceKernelStartModule", uid, mod,
                                        SCE_KERNEL_ERROR_MODULE_MGR_BUSY);
    case MODULE_STATE_STOPPING:
        return reject_module_transition("sceKernelStartModule", uid, mod,
                                        SCE_KERNEL_ERROR_ALREADY_STOPPING);
    default:
        return SCE_KERNEL_ERROR_UNKNOWN_MODULE;
    }
    LoadedModuleState previous_state = mod->state;
    /* The module manager checks the SceKernelSMOption before it starts anything (uOFW
     * start-stopModule.c, sceKernelStartModule), as sceKernelStopModule does here. */
    ModuleEntryThread start_thread;
    uint32_t option_error = module_start_thread(mod, stack_arg(s, 0), &start_thread);
    if (option_error != 0u) return option_error;
    const LoadedModule *holder = module_library_holder(mod);
    if (holder) {
        const int refused = mod->library == MODULE_LIBRARY_STRONG;
        nk_guest_log("sceKernelStartModule(uid=0x%x, path='%s') -> its library is registered by "
                        "the instance uid=0x%x; %s (uOFW-read, not PSP-measured)\n",
                uid, path, holder->uid, refused ? "start refused" : "it is weak and stays there");
        if (refused)
            return reject_module_transition("sceKernelStartModule", uid, mod,
                                            SCE_KERNEL_ERROR_LIBRARY_FOUND);
    }
    mod->library_passed_over = holder != NULL;
    mod->start_entry_ran = 0;

    int is_libfont = module_path_is(path, "libfont.prx");
    ModuleStartPolicy policy = module_start_policy();
    int allow_entry = module_start_entry_allowed(mod, policy);
    /* A libfont module under the kill switch does not return here: startup is
     * unavailable, so it reaches the fail-closed startup boundary below. */
    int refuse_unavailable_libfont = policy == MODULE_START_NONE && is_libfont;

    /* Identify a host-served module by its exports, never a path substring (#1385). */
    if (!allow_entry && !refuse_unavailable_libfont) {
        if (policy == MODULE_START_NONE) {
            nk_guest_log("sceKernelStartModule(uid=0x%x, path='%s') -> "
                            "SR_REAL_MODULE_START=0, module_start not executed\n",
                    uid, path ? path : "");
        } else if (mod->runtime_placed) {
            nk_guest_log("sceKernelStartModule(uid=0x%x, path='%s') -> host HLE serves "
                            "this module's exports; module_start not executed\n", uid, path);
        } else if (mod->exports == MODULE_EXPORTS_HOST) {
            nk_guest_log("sceKernelStartModule(uid=0x%x, path='%s') -> host HLE serves this "
                            "module's exports; module_start not executed\n", uid, path ? path : "");
        } else {
            fprintf(stderr, "sceKernelStartModule(uid=0x%x) -> unknown module path, skipping entry\n", uid);
        }
        mod->state = MODULE_STATE_STARTED;
        return uid;
    }

    if (allow_entry && mod->module_start == 0 &&
        (mod->runtime_placed ? mod->code != NULL : mod->image_base != 0u)) {
        /* A module whose image is in place and that declares no start routine starts by
         * making its exports linkable; no guest code runs. Its stop entry, if any, runs at
         * stop. The status word reads 0 (PSP-HLE-MODULE-NOSTART-001 nostart-start and
         * nostart-lib-load-start, PSP-3000 6.61). */
        nk_guest_log("sceKernelStartModule(uid=0x%x, path='%s') -> module declares no "
                        "start routine; exports linked\n", uid, mod->path);
        if (status_ptr && sr_guest_span_writable(status_ptr, 4u)) {
            MEM_W32(status_ptr, 0u);
        }
        link_started_module(mod, mod->image_base);
        mod->start_entry_ran = 1;
        mod->state = MODULE_STATE_STARTED;
        return uid;
    }

    if (allow_entry && mod->runtime_placed && mod->code &&
        sr_lookup(mod->module_start) == NULL) {
        /* The translation was bound, so an entry it has no body for is a build gap, not
         * a module without startup: refuse it rather than report a start that never ran. */
        char detail[96];
        snprintf(detail, sizeof(detail), "module_start 0x%08x has no translated body",
                 mod->module_start);
        mod->state = previous_state;
        uint32_t refused = guest_module_boundary("guest-module-start-untranslated",
                                                 mod->code->name, detail);
        return is_libfont ? hle_libfont_startup_stop("entry untranslated") : refused;
    }

    if (allow_entry && mod->module_start != 0 && sr_lookup(mod->module_start) != NULL) {
        mod->state = MODULE_STATE_STARTING;
        nk_guest_log("sceKernelStartModule(uid=0x%x, path='%s', entry=0x%08x): executing module_start\n",
                uid, mod->path, mod->module_start);
        /* module_start runs on a SceModmgrStart thread of its own, which the caller joins and
         * deletes; the status is that thread's exit status (PSP-MODULE-START-001). */
        uint32_t rv = 0u;
        int start_running = 0;
        uint32_t call_rc = module_entry_thread_invoke(s, mod, mod->module_start,
                                                      &k_module_start_entry, start_thread,
                                                      arglen, argp, &rv, &start_running);
        /* Other threads ran meanwhile, and a module that unloads moves the records behind it. */
        mod = find_loaded_module(uid);
        if (!mod) return SCE_KERNEL_ERROR_UNKNOWN_MODULE;
        if (call_rc != 0u) {
            if (!start_running) mod->state = previous_state;
            return call_rc;
        }
        rv = module_entry_result(rv);
        if (status_ptr && sr_guest_span_writable(status_ptr, 4u)) {
            MEM_W32(status_ptr, rv);
        }
        if (rv != 0u) {
            nk_guest_log("sceKernelStartModule(uid=0x%x, path='%s') -> module_start returned "
                            "0x%x; unloading the module\n", uid, mod->path, rv);
            mod->start_entry_ran = 1;
            mod->state = MODULE_STATE_STOPPED;
            if (!hle_module_release_failed_start(mod))
                fprintf(stderr, "PRX_MODULE_START_UNLOAD_ACTIVE_THREAD_SYNTHETIC: uid=0x%x "
                                "module_start returned 0x%x but left a ready/running thread in "
                                "the image; keeping it in memory, stopped\n", uid, rv);
            return rv == 1u ? 0u : rv;
        }
        link_started_module(mod, mod->module_start);
        mod->start_entry_ran = 1;
        mod->state = MODULE_STATE_STARTED;
        return uid;
    }

    /* Guest startup is unavailable: the entry is not translated, the image recorded none,
     * or the operator disabled module_start. Libfont readiness belongs to guest code and is
     * never synthesized, so the run stops by name (hle_libfont_startup_stop); the module
     * keeps its previous state for a harness that observes the refusal. */
    if (is_libfont) {
        const char *reason = !allow_entry ? "SR_REAL_MODULE_START=0 disabled guest startup"
                         : (mod->module_start == 0) ? "no module_start entry recorded"
                                                    : "entry untranslated";
        mod->state = previous_state;
        return hle_libfont_startup_stop(reason);
    }

    /* Every module whose module_start never ran is named on each such start, not only the
     * first one in a run: a second untranslated module marked STARTED with no line would
     * hide its missing entry. */
    if (mod->exports == MODULE_EXPORTS_HOST) {
        nk_guest_log("sceKernelStartModule(uid=0x%x, path='%s', entry=0x%08x) -> host HLE "
                        "serves this module's exports; module_start not executed\n",
                uid, mod->path, mod->module_start);
    } else {
        nk_guest_log("sceKernelStartModule(uid=0x%x, path='%s', entry=0x%08x) -> unknown or "
                        "untranslated entry; module_start not executed\n",
                uid, mod->path, mod->module_start);
    }
    mod->state = MODULE_STATE_STARTED;
    return uid;
}
#ifdef SR_HLE_THREAD_SELFTEST

/* Test-build-only call-throughs to the production handlers. */
/* Through sr_syscall, which runs a direct test call on a guest thread: module_start runs on a
 * thread of its own, which only a guest thread can join. */
uint32_t sr_hle_test_start_module(CpuState *s) { return sr_syscall(s, 0x50f0c1ecu); }
/* A StartModule of this uid creates a start thread: the gate lets its translated
 * module_start run. Only such a call needs a guest thread to join from. */
int sr_hle_test_start_runs_entry(uint32_t uid) {
    const LoadedModule *mod = find_loaded_module(uid);
    return mod && mod->module_start != 0u && sr_lookup(mod->module_start) != NULL &&
           module_start_entry_allowed(mod, module_start_policy());
}
uint32_t sr_hle_test_unload_module(CpuState *s) { return h_UnloadModule_Trace(s); }
/* Forget the program a test LoadExec booted, so the boot path decides again. */
void sr_hle_test_loadexec_program_reset(void) {
    s_loadexec_program_path[0] = '\0';
    s_loadexec_boot_uid = 0u;
}
#endif
static const char *hle_fd_guest_path(uint32_t fd) {
    if (fd >= (uint32_t)(sizeof(s_fds) / sizeof(s_fds[0])) || !s_fds[fd].used ||
        s_fds[fd].kind != FD_KIND_FILE || !s_fds[fd].guest_path[0])
        return NULL;
    return s_fds[fd].guest_path;
}

void hle_register_exit_game_handler(void) {
    sr_hle_register(0x05572a5f, "sceKernelExitGame", h_ExitGame);
    sr_hle_register(0x2ac9954bu, "sceKernelExitGameWithStatus", h_ExitGame);
}

int sr_hle_loadexec_take(SrLoadExecRequest *out) {
    if (!out || !s_loadexec_pending) return 0;
    *out = s_loadexec_request;
    memset(&s_loadexec_request, 0, sizeof(s_loadexec_request));
    s_loadexec_pending = 0;
    return 1;
}

/* Registration runs of the shared helpers in hle.c (#307). Each holds one run of this file's
 * registrations, in their order, and is called from the helper where the run stood. */

/* From hle_register_kernel_import_sweep_handlers(). */
void hle_register_kernel_import_sweep_kernel_module(void) {
    sr_hle_register(0xbd2f1094, "sceKernelLoadExec", h_LoadExec);
}

/* From hle_register_kernel_module_handlers(). */
void hle_register_module_lifecycle_handlers(void) {
    sr_hle_register(0xf9275d98, "sceKernelLoadModuleBufferUsbWlan", h_LoadModuleBufferUsbWlan);
    sr_hle_register(0x977de386, "sceKernelLoadModule", h_LoadModule);
    sr_hle_register(0xb7f46618, "sceKernelLoadModuleByID", h_LoadModuleByID);
    sr_hle_register(0x50f0c1ec, "sceKernelStartModule", h_StartModule);
    sr_hle_register(0xf0a26395, "sceKernelGetModuleId", h_GetModuleId);
    sr_hle_register(0x644395e2, "sceKernelGetModuleIdList", h_GetModuleIdList);
    sr_hle_register(0xd2fbc957u, "sceKernelGetModuleGPByAddress", h_GetModuleGPByAddress);
    sr_hle_register(0xd8b73127, "sceKernelGetModuleIdByAddress", h_GetModuleIdByAddress);
    sr_hle_register(0x748cbed9, "sceKernelQueryModuleInfo", h_QueryModuleInfo);
    sr_hle_register(0xd1ff982a, "sceKernelStopModule", h_StopModule_Trace);
    sr_hle_register(0x2e0911aa, "sceKernelUnloadModule", h_UnloadModule_Trace);
    sr_hle_register(0xcc1d3699u, "sceKernelStopUnloadSelfModule", h_StopUnloadSelfModule);
    sr_hle_register(0x8f2df740, "sceKernelStopUnloadSelfModuleWithStatus", h_StopUnloadSelfModuleWithStatus);
    sr_hle_register(0xd675ebb8, "sceKernelSelfStopUnloadModule", h_SelfStopUnloadModule);
}

/* From hle_register_selftest_oracle_handlers(). */
void hle_register_selftest_oracle_kernel_module(void) {
    sr_hle_register(0x4ac57943, "sceKernelRegisterExitCallback", h_RegisterExitCallback);
    sr_hle_register(0x362a956b, "LoadExecForUser_362A956B", h_LoadExecForUser_362A956B);
}
