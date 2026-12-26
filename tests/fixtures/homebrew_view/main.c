/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The homebrew folder probe (#2143). A PSP boots homebrew as
 * ms0:/PSP/GAME/<folder>/EBOOT.PBP, and PSPSDK's start-up code makes that folder the
 * program's working folder, so a program opens its own files by relative path. This
 * program does exactly that: it reads DATA.TXT beside itself, tries MISSING.TXT, which
 * the folder does not hold, writes WRITTEN.TXT beside itself, and records what it saw
 * in ms0:/NAKAGAWA_TEST/HOMEBREW_VIEW.TXT, the result tools/test_player_package_route.py
 * checks after importing, building and running it.
 *
 * It also keeps a score with the PSP's own save function (#5737): it loads the save, records
 * what it got, and saves one more, or FIRST_SCORE when there was no save to load. Each start
 * therefore proves which start before it wrote the save. */

#include <pspkernel.h>
#include <pspdisplay.h>
#include <psputility.h>
#include <psputility_savedata.h>
#include <stdio.h>
#include <string.h>

PSP_MODULE_INFO("NK_HOMEBREW_VIEW", 0, 1, 1);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER);

#define FIRST_SCORE 4210

/* One savedata request, run to its end. Returns the utility's result: 0 when it worked. */
static int save_request(PspUtilitySavedataMode mode, int *score) {
    static SceUtilitySavedataParam params;
    memset(&params, 0, sizeof(params));
    params.base.size = sizeof(params);
    params.base.language = PSP_SYSTEMPARAM_LANGUAGE_ENGLISH;
    params.base.buttonSwap = PSP_UTILITY_ACCEPT_CROSS;
    params.base.graphicsThread = 17;
    params.base.accessThread = 19;
    params.base.fontThread = 18;
    params.base.soundThread = 16;
    params.mode = mode;
    strcpy(params.gameName, "NKHBVIEW");
    strcpy(params.saveName, "SCORE");
    strcpy(params.fileName, "SCORE.BIN");
    params.dataBuf = score;
    params.dataBufSize = sizeof(*score);
    params.dataSize = sizeof(*score);
    strcpy(params.sfoParam.title, "Nakagawa Homebrew Folder Probe");
    strcpy(params.sfoParam.savedataTitle, "Score");
    strcpy(params.sfoParam.detail, "A source-owned test program.");
    int started = sceUtilitySavedataInitStart(&params);
    if (started < 0) return started;
    int shutdown_started = 0;
    for (;;) {
        int status = sceUtilitySavedataGetStatus();
        if (status == PSP_UTILITY_DIALOG_NONE) break;
        if (!shutdown_started && (status == PSP_UTILITY_DIALOG_FINISHED ||
                                  status == PSP_UTILITY_DIALOG_QUIT)) {
            sceUtilitySavedataShutdownStart();
            shutdown_started = 1;
        }
        sceUtilitySavedataUpdate(1);
        sceDisplayWaitVblankStart();
    }
    return params.base.result;
}

int main(int argc, char *argv[]) {
    char data[64];
    int data_bytes = -1;
    int missing_opened = 0;
    memset(data, 0, sizeof(data));

    FILE *own = fopen("DATA.TXT", "rb");
    if (own) {
        data_bytes = (int)fread(data, 1, sizeof(data) - 1, own);
        fclose(own);
    }
    FILE *missing = fopen("MISSING.TXT", "rb");
    if (missing) {
        missing_opened = 1;
        fclose(missing);
    }
    FILE *written = fopen("WRITTEN.TXT", "wb");
    if (written) {
        fputs("written by the program", written);
        fclose(written);
    }

    int score = 0;
    int load_result = save_request(PSP_UTILITY_SAVEDATA_AUTOLOAD, &score);
    int loaded_score = score;
    score = load_result == 0 ? score + 1 : FIRST_SCORE;
    int save_result = save_request(PSP_UTILITY_SAVEDATA_AUTOSAVE, &score);

    sceIoMkdir("ms0:/NAKAGAWA_TEST", 0777);
    FILE *result = fopen("ms0:/NAKAGAWA_TEST/HOMEBREW_VIEW.TXT", "wb");
    if (result) {
        fprintf(result, "ARGV0=%s\nDATA=%s\nDATA_BYTES=%d\nMISSING_OPENED=%d\n"
                "LOAD_RESULT=0x%08x\nLOADED_SCORE=%d\nSAVE_RESULT=0x%08x\n",
                argc > 0 ? argv[0] : "", data, data_bytes, missing_opened,
                (unsigned)load_result, loaded_score, (unsigned)save_result);
        fclose(result);
    }
    sceKernelExitGame();
    return 0;
}
