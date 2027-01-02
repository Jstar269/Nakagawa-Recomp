/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* User-mode sceUtility imports for the utility probes. All cases declare the two
   system-parameter getters. Case 233 can change a setting through sceImpose. Library name
   and version word match the PSPSDK libpsputility.a stubs.

   The rules from threadman_user_imports.S apply: IMPORT_START emits a global
   __stub_module_sceUtility, so an SDK sceUtility stub that is still pulled lands in a
   second, non-adjacent stub run that psp-fixup-imports refuses. The PSPSDK CRT pulls one
   in every PRX: libcglue's __timezone_update, run by __libcglue_init, calls
   sceUtilityGetSystemParamInt. That is why the Get pair is declared for every case that
   links this file, not only for hle-sysparam.

   Case 104 (hle-savedata-getsize) and case 180 (hle-savedata-nodata) also declare the four
   savedata dialog calls, and case 140
   (hle-utility-none) the GetStatus, Update and ShutdownStart calls of five dialogs and no
   InitStart (as nkUtil* stubs, because PSPSDK headers declare some of them returning void
   while the calls return a status), each only under its own CASE_ID, which the Makefile passes to the assembler as -DPSP_ORACLE_CASE.
   Case 161 (hle-utility-dialogs) declares the InitStart, GetStatus, Update and ShutdownStart
   calls of savedata, netconf, game sharing and the gamedata install dialog, the message dialog's
   InitStart alone (the case only ever passes it a size-0 block, which no dialog accepts), and
   the net module load and unload pair; the dialog calls are nkUtil* stubs for the reason above.
   Case 166 (hle-utility-netconf-sharing) declares the same calls minus savedata and the gamedata
   install dialog: no savedata call and no gamedata install call can be linked into it.
   The attended cases declare one dialog type each and no message dialog call: case 189
   (hle-utility-attended-netconf) netconf's four calls and the net module pair, case 190
   (hle-utility-attended-sharing) game sharing's four calls and the net module pair, case 191
   (hle-utility-attended-gamedata) the gamedata install dialog's four calls.
   Case 308 (hle-gamedata-disc) declares the gamedata install dialog's four calls and its Abort.
   Case 664 (hle-savedata-shown) declares savedata's four calls.
   Case 204 (hle-adhocctl-switch) declares the net module pair and no dialog call.
   Case 207 (hle-adhoc-pdp) declares the same net module pair and no dialog call.
   Case 230 (hle-net-args) declares that pair too. Cases 231 (hle-user-misc) and 233
   (hle-impose-language) add no sceUtility calls. Case 233 supplies its own sceImpose stubs for
   the pinned PSPSDK. Case 232 (hle-utility-args) declares the four calls of all six dialogs
   and passes only sizes no dialog accepts. Case 234
   (hle-utility-busy) declares the same, and starts only savedata, in a mode that shows nothing.
   The Makefile pins each build to exactly its sceUtility set (--exact-library). Each NID
   is the first four bytes, little-endian, of SHA-1 of the export name, and each matches
   src/rt/nid_names.h. */

#include "pspimport.s"

    IMPORT_START "sceUtility", 0x40010000
    IMPORT_FUNC  "sceUtility", 0xA5DA2406, sceUtilityGetSystemParamInt
    IMPORT_FUNC  "sceUtility", 0x34B78343, sceUtilityGetSystemParamString
#if PSP_ORACLE_CASE == 104
    IMPORT_FUNC  "sceUtility", 0x50C4CD57, sceUtilitySavedataInitStart
    IMPORT_FUNC  "sceUtility", 0x8874DBE0, sceUtilitySavedataGetStatus
    IMPORT_FUNC  "sceUtility", 0xD4B95FFB, sceUtilitySavedataUpdate
    IMPORT_FUNC  "sceUtility", 0x9790B33C, sceUtilitySavedataShutdownStart
#endif
#if PSP_ORACLE_CASE == 180
    IMPORT_FUNC  "sceUtility", 0x50C4CD57, sceUtilitySavedataInitStart
    IMPORT_FUNC  "sceUtility", 0x8874DBE0, sceUtilitySavedataGetStatus
    IMPORT_FUNC  "sceUtility", 0xD4B95FFB, sceUtilitySavedataUpdate
    IMPORT_FUNC  "sceUtility", 0x9790B33C, sceUtilitySavedataShutdownStart
#endif
#if PSP_ORACLE_CASE == 140
    IMPORT_FUNC  "sceUtility", 0x8874DBE0, nkUtilSavedataGetStatus
    IMPORT_FUNC  "sceUtility", 0xD4B95FFB, nkUtilSavedataUpdate
    IMPORT_FUNC  "sceUtility", 0x9790B33C, nkUtilSavedataShutdownStart
    IMPORT_FUNC  "sceUtility", 0x9A1C91D7, nkUtilMsgDialogGetStatus
    IMPORT_FUNC  "sceUtility", 0x95FC253B, nkUtilMsgDialogUpdate
    IMPORT_FUNC  "sceUtility", 0x67AF3428, nkUtilMsgDialogShutdownStart
    IMPORT_FUNC  "sceUtility", 0x6332AA39, nkUtilNetconfGetStatus
    IMPORT_FUNC  "sceUtility", 0x91E70E35, nkUtilNetconfUpdate
    IMPORT_FUNC  "sceUtility", 0xF88155F6, nkUtilNetconfShutdownStart
    IMPORT_FUNC  "sceUtility", 0xB57E95D9, nkUtilGamedataInstallGetStatus
    IMPORT_FUNC  "sceUtility", 0x4AECD179, nkUtilGamedataInstallUpdate
    IMPORT_FUNC  "sceUtility", 0x32E32DCB, nkUtilGamedataInstallShutdownStart
    IMPORT_FUNC  "sceUtility", 0x946963F3, nkUtilGameSharingGetStatus
    IMPORT_FUNC  "sceUtility", 0x7853182D, nkUtilGameSharingUpdate
    IMPORT_FUNC  "sceUtility", 0xEFC6F80F, nkUtilGameSharingShutdownStart
#endif
#if PSP_ORACLE_CASE == 161
    IMPORT_FUNC  "sceUtility", 0x50C4CD57, nkUtilSavedataInitStart
    IMPORT_FUNC  "sceUtility", 0x8874DBE0, nkUtilSavedataGetStatus
    IMPORT_FUNC  "sceUtility", 0xD4B95FFB, nkUtilSavedataUpdate
    IMPORT_FUNC  "sceUtility", 0x9790B33C, nkUtilSavedataShutdownStart
    IMPORT_FUNC  "sceUtility", 0x2AD8E239, nkUtilMsgDialogInitStart
    IMPORT_FUNC  "sceUtility", 0x4DB1E739, nkUtilNetconfInitStart
    IMPORT_FUNC  "sceUtility", 0x6332AA39, nkUtilNetconfGetStatus
    IMPORT_FUNC  "sceUtility", 0x91E70E35, nkUtilNetconfUpdate
    IMPORT_FUNC  "sceUtility", 0xF88155F6, nkUtilNetconfShutdownStart
    IMPORT_FUNC  "sceUtility", 0x24AC31EB, nkUtilGamedataInstallInitStart
    IMPORT_FUNC  "sceUtility", 0xB57E95D9, nkUtilGamedataInstallGetStatus
    IMPORT_FUNC  "sceUtility", 0x4AECD179, nkUtilGamedataInstallUpdate
    IMPORT_FUNC  "sceUtility", 0x32E32DCB, nkUtilGamedataInstallShutdownStart
    IMPORT_FUNC  "sceUtility", 0xC492F751, nkUtilGameSharingInitStart
    IMPORT_FUNC  "sceUtility", 0x946963F3, nkUtilGameSharingGetStatus
    IMPORT_FUNC  "sceUtility", 0x7853182D, nkUtilGameSharingUpdate
    IMPORT_FUNC  "sceUtility", 0xEFC6F80F, nkUtilGameSharingShutdownStart
    IMPORT_FUNC  "sceUtility", 0x1579A159, sceUtilityLoadNetModule
    IMPORT_FUNC  "sceUtility", 0x64D50C56, sceUtilityUnloadNetModule
#endif
#if PSP_ORACLE_CASE == 166
    IMPORT_FUNC  "sceUtility", 0x2AD8E239, nkUtilMsgDialogInitStart
    IMPORT_FUNC  "sceUtility", 0x4DB1E739, nkUtilNetconfInitStart
    IMPORT_FUNC  "sceUtility", 0x6332AA39, nkUtilNetconfGetStatus
    IMPORT_FUNC  "sceUtility", 0x91E70E35, nkUtilNetconfUpdate
    IMPORT_FUNC  "sceUtility", 0xF88155F6, nkUtilNetconfShutdownStart
    IMPORT_FUNC  "sceUtility", 0xC492F751, nkUtilGameSharingInitStart
    IMPORT_FUNC  "sceUtility", 0x946963F3, nkUtilGameSharingGetStatus
    IMPORT_FUNC  "sceUtility", 0x7853182D, nkUtilGameSharingUpdate
    IMPORT_FUNC  "sceUtility", 0xEFC6F80F, nkUtilGameSharingShutdownStart
    IMPORT_FUNC  "sceUtility", 0x1579A159, sceUtilityLoadNetModule
    IMPORT_FUNC  "sceUtility", 0x64D50C56, sceUtilityUnloadNetModule
#endif
#if PSP_ORACLE_CASE == 189
    IMPORT_FUNC  "sceUtility", 0x4DB1E739, nkUtilNetconfInitStart
    IMPORT_FUNC  "sceUtility", 0x6332AA39, nkUtilNetconfGetStatus
    IMPORT_FUNC  "sceUtility", 0x91E70E35, nkUtilNetconfUpdate
    IMPORT_FUNC  "sceUtility", 0xF88155F6, nkUtilNetconfShutdownStart
    IMPORT_FUNC  "sceUtility", 0x1579A159, sceUtilityLoadNetModule
    IMPORT_FUNC  "sceUtility", 0x64D50C56, sceUtilityUnloadNetModule
#endif
#if PSP_ORACLE_CASE == 190
    IMPORT_FUNC  "sceUtility", 0xC492F751, nkUtilGameSharingInitStart
    IMPORT_FUNC  "sceUtility", 0x946963F3, nkUtilGameSharingGetStatus
    IMPORT_FUNC  "sceUtility", 0x7853182D, nkUtilGameSharingUpdate
    IMPORT_FUNC  "sceUtility", 0xEFC6F80F, nkUtilGameSharingShutdownStart
    IMPORT_FUNC  "sceUtility", 0x1579A159, sceUtilityLoadNetModule
    IMPORT_FUNC  "sceUtility", 0x64D50C56, sceUtilityUnloadNetModule
#endif
#if PSP_ORACLE_CASE == 191
    IMPORT_FUNC  "sceUtility", 0x24AC31EB, nkUtilGamedataInstallInitStart
    IMPORT_FUNC  "sceUtility", 0xB57E95D9, nkUtilGamedataInstallGetStatus
    IMPORT_FUNC  "sceUtility", 0x4AECD179, nkUtilGamedataInstallUpdate
    IMPORT_FUNC  "sceUtility", 0x32E32DCB, nkUtilGamedataInstallShutdownStart
#endif
#if PSP_ORACLE_CASE == 204
    IMPORT_FUNC  "sceUtility", 0x1579A159, sceUtilityLoadNetModule
    IMPORT_FUNC  "sceUtility", 0x64D50C56, sceUtilityUnloadNetModule
#endif
#if PSP_ORACLE_CASE == 207
    IMPORT_FUNC  "sceUtility", 0x1579A159, sceUtilityLoadNetModule
    IMPORT_FUNC  "sceUtility", 0x64D50C56, sceUtilityUnloadNetModule
#endif
#if PSP_ORACLE_CASE == 230
    IMPORT_FUNC  "sceUtility", 0x1579A159, sceUtilityLoadNetModule
    IMPORT_FUNC  "sceUtility", 0x64D50C56, sceUtilityUnloadNetModule
#endif
#if PSP_ORACLE_CASE == 232
    IMPORT_FUNC  "sceUtility", 0x50C4CD57, nkUtilSavedataInitStart
    IMPORT_FUNC  "sceUtility", 0x8874DBE0, nkUtilSavedataGetStatus
    IMPORT_FUNC  "sceUtility", 0xD4B95FFB, nkUtilSavedataUpdate
    IMPORT_FUNC  "sceUtility", 0x9790B33C, nkUtilSavedataShutdownStart
    IMPORT_FUNC  "sceUtility", 0x2AD8E239, nkUtilMsgDialogInitStart
    IMPORT_FUNC  "sceUtility", 0x9A1C91D7, nkUtilMsgDialogGetStatus
    IMPORT_FUNC  "sceUtility", 0x95FC253B, nkUtilMsgDialogUpdate
    IMPORT_FUNC  "sceUtility", 0x67AF3428, nkUtilMsgDialogShutdownStart
    IMPORT_FUNC  "sceUtility", 0xF6269B82, nkUtilOskInitStart
    IMPORT_FUNC  "sceUtility", 0xF3F76017, nkUtilOskGetStatus
    IMPORT_FUNC  "sceUtility", 0x4B85C861, nkUtilOskUpdate
    IMPORT_FUNC  "sceUtility", 0x3DFAEBA9, nkUtilOskShutdownStart
    IMPORT_FUNC  "sceUtility", 0x4DB1E739, nkUtilNetconfInitStart
    IMPORT_FUNC  "sceUtility", 0x6332AA39, nkUtilNetconfGetStatus
    IMPORT_FUNC  "sceUtility", 0x91E70E35, nkUtilNetconfUpdate
    IMPORT_FUNC  "sceUtility", 0xF88155F6, nkUtilNetconfShutdownStart
    IMPORT_FUNC  "sceUtility", 0x24AC31EB, nkUtilGamedataInstallInitStart
    IMPORT_FUNC  "sceUtility", 0xB57E95D9, nkUtilGamedataInstallGetStatus
    IMPORT_FUNC  "sceUtility", 0x4AECD179, nkUtilGamedataInstallUpdate
    IMPORT_FUNC  "sceUtility", 0x32E32DCB, nkUtilGamedataInstallShutdownStart
    IMPORT_FUNC  "sceUtility", 0xC492F751, nkUtilGameSharingInitStart
    IMPORT_FUNC  "sceUtility", 0x946963F3, nkUtilGameSharingGetStatus
    IMPORT_FUNC  "sceUtility", 0x7853182D, nkUtilGameSharingUpdate
    IMPORT_FUNC  "sceUtility", 0xEFC6F80F, nkUtilGameSharingShutdownStart
#endif
#if PSP_ORACLE_CASE == 234
    IMPORT_FUNC  "sceUtility", 0x50C4CD57, nkUtilSavedataInitStart
    IMPORT_FUNC  "sceUtility", 0x8874DBE0, nkUtilSavedataGetStatus
    IMPORT_FUNC  "sceUtility", 0xD4B95FFB, nkUtilSavedataUpdate
    IMPORT_FUNC  "sceUtility", 0x9790B33C, nkUtilSavedataShutdownStart
    IMPORT_FUNC  "sceUtility", 0x2AD8E239, nkUtilMsgDialogInitStart
    IMPORT_FUNC  "sceUtility", 0x9A1C91D7, nkUtilMsgDialogGetStatus
    IMPORT_FUNC  "sceUtility", 0x95FC253B, nkUtilMsgDialogUpdate
    IMPORT_FUNC  "sceUtility", 0x67AF3428, nkUtilMsgDialogShutdownStart
    IMPORT_FUNC  "sceUtility", 0xF6269B82, nkUtilOskInitStart
    IMPORT_FUNC  "sceUtility", 0xF3F76017, nkUtilOskGetStatus
    IMPORT_FUNC  "sceUtility", 0x4B85C861, nkUtilOskUpdate
    IMPORT_FUNC  "sceUtility", 0x3DFAEBA9, nkUtilOskShutdownStart
    IMPORT_FUNC  "sceUtility", 0x4DB1E739, nkUtilNetconfInitStart
    IMPORT_FUNC  "sceUtility", 0x6332AA39, nkUtilNetconfGetStatus
    IMPORT_FUNC  "sceUtility", 0x91E70E35, nkUtilNetconfUpdate
    IMPORT_FUNC  "sceUtility", 0xF88155F6, nkUtilNetconfShutdownStart
    IMPORT_FUNC  "sceUtility", 0x24AC31EB, nkUtilGamedataInstallInitStart
    IMPORT_FUNC  "sceUtility", 0xB57E95D9, nkUtilGamedataInstallGetStatus
    IMPORT_FUNC  "sceUtility", 0x4AECD179, nkUtilGamedataInstallUpdate
    IMPORT_FUNC  "sceUtility", 0x32E32DCB, nkUtilGamedataInstallShutdownStart
    IMPORT_FUNC  "sceUtility", 0xC492F751, nkUtilGameSharingInitStart
    IMPORT_FUNC  "sceUtility", 0x946963F3, nkUtilGameSharingGetStatus
    IMPORT_FUNC  "sceUtility", 0x7853182D, nkUtilGameSharingUpdate
    IMPORT_FUNC  "sceUtility", 0xEFC6F80F, nkUtilGameSharingShutdownStart
#endif
#if PSP_ORACLE_CASE == 308
    IMPORT_FUNC  "sceUtility", 0x24AC31EB, nkUtilGamedataInstallInitStart
    IMPORT_FUNC  "sceUtility", 0xB57E95D9, nkUtilGamedataInstallGetStatus
    IMPORT_FUNC  "sceUtility", 0x4AECD179, nkUtilGamedataInstallUpdate
    IMPORT_FUNC  "sceUtility", 0x32E32DCB, nkUtilGamedataInstallShutdownStart
    IMPORT_FUNC  "sceUtility", 0x180F7B62, nkUtilGamedataInstallAbort
#endif
#if PSP_ORACLE_CASE == 664
    IMPORT_FUNC  "sceUtility", 0x50C4CD57, nkUtilSavedataInitStart
    IMPORT_FUNC  "sceUtility", 0x8874DBE0, nkUtilSavedataGetStatus
    IMPORT_FUNC  "sceUtility", 0xD4B95FFB, nkUtilSavedataUpdate
    IMPORT_FUNC  "sceUtility", 0x9790B33C, nkUtilSavedataShutdownStart
#endif
#if PSP_ORACLE_CASE == 233

    IMPORT_START "sceImpose", 0x40010000
    IMPORT_FUNC  "sceImpose", 0x24FD7BCF, sceImposeGetLanguageMode
    IMPORT_FUNC  "sceImpose", 0x36AA6E91, sceImposeSetLanguageMode
#endif
