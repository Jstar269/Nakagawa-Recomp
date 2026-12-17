// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors
//
// Helper modules for CASE=hle-module-nostart (PSP-HLE-MODULE-NOSTART-001, probe_hle_measure.c,
// #3939). They are not probes: they never write a record and are only loaded by that case from
// host0. All three are linked without the SDK's crt0_prx (-nostartfiles) and with an ELF entry
// of 0xFFFFFFFF, so none has a module_start, a module_bootstart or a usable entry point, the
// way a plain library module on a game disc can be built:
//
//   CASE=hle-nostart-helper   (hle_nostart_helper.prx): exports only module_info.
//   CASE=hle-nostart-lib-helper (hle_nostart_lib_helper.prx, -DNK_HELPER_LIBRARY): module_info
//                             and one user library, NkNoStartHelper, with one function.
//   CASE=hle-stoponly-helper  (hle_stoponly_helper.prx, -DNK_HELPER_WITH_STOP): module_info and
//                             a module_stop, and no start routine.
//
// module_stop (the stop-only helper) reads the first word of its argument block as the address
// of the probe's 4-word marker buffer and, when the block holds at least 4 bytes and that word is
// not zero, writes the stop marker, the argument size and a call count there, then returns 0.
// Nothing else is touched. The module has no thread of its own and calls no import.

#include <pspkernel.h>
#include <stddef.h>
#include <stdint.h>

#if defined(NK_HELPER_WITH_STOP)
PSP_MODULE_INFO("PSP_HLE_STOPONLY", 0, 1, 0);
#elif defined(NK_HELPER_LIBRARY)
PSP_MODULE_INFO("PSP_HLE_NOSTARTLIB", 0, 1, 0);
#else
PSP_MODULE_INFO("PSP_HLE_NOSTART", 0, 1, 0);
#endif

#define NS_STOP_MARK 0x5E1F0013u

/* Code in the module's text segment (and the NkNoStartHelper export in the library variant). */
__attribute__((noinline, used)) int nk_nostart_value(void)
{
    return 0x5E1F0010;
}

#if defined(NK_HELPER_WITH_STOP)
static uint32_t ns_read_word(const volatile uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) | ((uint32_t)bytes[2] << 16) |
           ((uint32_t)bytes[3] << 24);
}

int module_stop(SceSize args, void *argp)
{
    if (args >= 4u && argp != NULL) {
        const uint32_t address = ns_read_word((const volatile uint8_t *)argp);
        volatile uint32_t *words = (volatile uint32_t *)(uintptr_t)address;
        if (words != NULL) {
            words[0] = NS_STOP_MARK;
            words[1] = (uint32_t)args;
            words[2] = words[2] + 1u;
        }
    }
    return 0;
}
#endif
