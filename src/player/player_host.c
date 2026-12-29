/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The player's host seam (player_host.h). Host tests live here and in the
 * src/core/nk_platform_*.c backends only; tools/test_platform_seam.py holds
 * every other player and core file to its recorded count. */

#include "player_host.h"
#include "player_state.h"
#include "setup_staging.h"
#include "nk_launch.h"
#include "nk_platform.h"
#include "nk_zip.h"
#include "nk_ui_widgets.h"

#if defined(__linux__) && !defined(__ANDROID__)
#include <sys/mman.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#endif
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#include <sddl.h>
#include <aclapi.h>
#include <shellapi.h>
#include <shobjidl.h>  /* SetCurrentProcessExplicitAppUserModelID */
#include <roapi.h>
#include <winstring.h>
#include <windows.gaming.input.h>
#endif

#if defined(__ANDROID__)
#include <android/log.h>
#include <android/native_window.h>
#include <dlfcn.h>
#include <jni.h>
#include <strings.h>
#include <sys/system_properties.h>
#include <unistd.h>
#include "nk_shared_helpers.h"
#include <SDL3/SDL_system.h>
#endif

void player_host_show_picker(PlayerHostPick what, SDL_Window *window,
                             const char *start_folder,
                             SDL_DialogFileCallback callback, void *userdata) {
    /* SDL keeps reading the filters until the dialog's callback runs, so they
       are static. */
    static const SDL_DialogFileFilter disc_filters[] = {
        { "PSP Disc Images and PSN Packages (*.iso, *.cso, *.zso, *.chd, EBOOT.PBP)",
          "iso;cso;zso;chd;pbp" },
        { "All Files (*.*)", "*" }
    };
    static const SDL_DialogFileFilter font_filters[] = {
        { "PSP fonts (*.pgf)", "pgf" }
    };
    static const SDL_DialogFileFilter cheat_db_filters[] = {
        { "CWCheat database (*.db, *.ini)", "db;ini" },
        { "All Files (*.*)", "*" }
    };
    static const SDL_DialogFileFilter apk_filters[] = {
        { "Android app (*.apk)", "apk" }
    };
    static const SDL_DialogFileFilter android_file_filters[] = {
        { "Android game files (*.nkandroid)", "nkandroid" },
        { "All Files (*.*)", "*" }
    };
    static const SDL_DialogFileFilter texpack_zip_filters[] = {
        { "Texture pack (*.zip)", "zip" },
        { "All Files (*.*)", "*" }
    };
    /* .elf and .prx have no type of their own on Android, so every file is offered. */
    static const SDL_DialogFileFilter input_files_filters[] = {
        { "All Files (*.*)", "*" }
    };
    /* The fonts import shows the .pgf files themselves, which a folder picker
       hides, so the user can see they are in the right folder. */
    if (what == PLAYER_HOST_PICK_SAVE || what == PLAYER_HOST_PICK_TEXPACK) {
        /* A save is a folder (SAVEDATA/<ID>), and so is a texture pack: the folder picker. */
        SDL_ShowOpenFolderDialog(callback, userdata, window, start_folder, false);
    } else if (what == PLAYER_HOST_PICK_FONTS) {
        SDL_ShowOpenFileDialog(callback, userdata, window, font_filters, 1,
                               start_folder, true);
    } else if (what == PLAYER_HOST_PICK_INPUT_FILES) {
        SDL_ShowOpenFileDialog(callback, userdata, window, input_files_filters, 1,
                               start_folder, true);
    } else if (what == PLAYER_HOST_PICK_CHEAT_DB) {
        SDL_ShowOpenFileDialog(callback, userdata, window, cheat_db_filters, 2,
                               start_folder, false);
    } else if (what == PLAYER_HOST_PICK_APK) {
        SDL_ShowOpenFileDialog(callback, userdata, window, apk_filters, 1,
                               start_folder, false);
    } else if (what == PLAYER_HOST_PICK_ANDROID_FILE) {
        SDL_ShowOpenFileDialog(callback, userdata, window, android_file_filters, 2,
                               start_folder, false);
    } else if (what == PLAYER_HOST_PICK_TEXPACK_ZIP) {
        SDL_ShowOpenFileDialog(callback, userdata, window, texpack_zip_filters, 2,
                               start_folder, false);
    } else {
        SDL_ShowOpenFileDialog(callback, userdata, window, disc_filters, 2,
                               start_folder, false);
    }
}

bool player_host_open_folder(const char *path) {
    if (!path || !path[0]) return false;
#if defined(_WIN32) || defined(_WIN64)
    /* The path is UTF-8: the ANSI ShellExecuteA would misread a non-ASCII one.
       A folder the shell cannot open is reported, so the player can say so
       (audit 2026-11-17). Only an existing folder is passed on, with a separator at
       its end to mark the path as a folder's; a missing one or a file is reported
       the same way. */
    WCHAR wide[NK_MAX_PATH + 1u];
    int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, NK_MAX_PATH);
    if (length <= 0) {
        return SDL_SetError("The folder path is not valid UTF-8 or is too long.");
    }
    if (length >= 2 && wide[length - 2] != L'\\' && wide[length - 2] != L'/') {
        wide[length - 1] = L'\\';
        wide[length] = L'\0';
    }
    INT_PTR shell = SE_ERR_PNF;
    if (nk_platform_dir_exists(path)) {
        if (player_host_dialogs_hidden()) {
            /* A test or agent run: no window opens on the owner's desktop. */
            char shown[NK_MAX_PATH * 3u];
            if (WideCharToMultiByte(CP_UTF8, 0, wide, -1, shown, (int)sizeof(shown), NULL,
                                    NULL) <= 0) shown[0] = '\0';
            fprintf(stderr, "[PLAYER] FOLDER_HIDDEN (SR_WINDOW_HIDDEN is set, so no window "
                            "opened): %s\n", shown);
            return true;
        }
        shell = (INT_PTR)ShellExecuteW(NULL, L"open", wide, NULL, NULL, SW_SHOWNORMAL);
    }
    if (shell <= 32) {
        return SDL_SetError("Windows could not open the folder (shell error %d).", (int)shell);
    }
    return true;
#else
    char url[NK_MAX_PATH * 3u];
    return player_file_url(path, url, sizeof(url)) && SDL_OpenURL(url);
#endif
}

bool player_host_dialogs_hidden(void) {
    const char *hidden = getenv("SR_WINDOW_HIDDEN");
    return hidden != NULL && hidden[0] != '\0' && strcmp(hidden, "0") != 0;
}

/* A box's text on one stderr line: a line break is written as \n, as the UI-test report
   writes the quit box's, and a carriage return is dropped. */
static void player_host_put_one_line(const char *text) {
    const char *rest = text != NULL ? text : "";
    while (*rest != '\0') {
        size_t run = strcspn(rest, "\r\n");
        (void)fwrite(rest, 1u, run, stderr);
        rest += run;
        if (*rest == '\n') fputs("\\n", stderr);
        if (*rest != '\0') ++rest;
    }
}

bool player_host_show_message_box(const SDL_MessageBoxData *dialog, int *button_id) {
    if (button_id != NULL) *button_id = -1;
    if (dialog == NULL) return SDL_InvalidParamError("dialog");
    if (!player_host_dialogs_hidden()) return SDL_ShowMessageBox(dialog, button_id);

    /* A test or agent run: a box would sit on the owner's desktop until someone clicked
       it. Answer it the way Escape or the close button does, which never quits, deletes
       or overwrites anything. */
    const SDL_MessageBoxButtonData *answer = NULL;
    for (int i = 0; dialog->buttons != NULL && i < dialog->numbuttons; ++i) {
        if ((dialog->buttons[i].flags & SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT) != 0) {
            answer = &dialog->buttons[i];
            break;
        }
    }
    if (button_id != NULL && answer != NULL) *button_id = answer->buttonID;
    fputs("[PLAYER] DIALOG_HIDDEN (SR_WINDOW_HIDDEN is set, so no box opened): ", stderr);
    player_host_put_one_line(dialog->title);
    fputs(": ", stderr);
    player_host_put_one_line(dialog->message);
    fputs(" [answered: ", stderr);
    player_host_put_one_line(answer != NULL ? answer->text : "closed, no button");
    fputs("]\n", stderr);
    fflush(stderr);
    return true;
}

void player_host_show_simple_message_box(SDL_MessageBoxFlags flags, const char *title,
                                         const char *message, SDL_Window *window) {
    const SDL_MessageBoxButtonData ok = {
        SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "OK"
    };
    const SDL_MessageBoxData dialog = { flags, window, title, message, 1, &ok, NULL };
    int button_id = -1;
    if (!player_host_show_message_box(&dialog, &button_id)) {
        fprintf(stderr, "[PLAYER] The message box \"%s\" could not be shown: %s\n",
                title != NULL ? title : "", SDL_GetError());
    }
}

void player_host_set_app_identity(void) {
#if defined(_WIN32) || defined(_WIN64)
    HRESULT hr = SetCurrentProcessExplicitAppUserModelID(L"" NK_APP_USER_MODEL_ID);
    if (FAILED(hr))
        fprintf(stderr, "[PLAYER] The taskbar app ID could not be set (HRESULT 0x%08lx).\n",
                (unsigned long)hr);
#endif
    if (!SDL_SetAppMetadata(NK_APP_NAME, NULL, NK_APP_DESKTOP_ID))
        fprintf(stderr, "[PLAYER] SDL app metadata could not be set: %s\n", SDL_GetError());
}

void player_host_set_window_icon(SDL_Window *window) {
#if defined(_WIN32) || defined(_WIN64)
    /* The executable carries the icon (assets/brand/nakagawa.rc) and SDL gives
       every window its sizes, where SDL_SetWindowIcon would stretch one bitmap
       to all. */
    (void)window;
#else
    /* The app icon (the N1 mark on its ink tile): 32 px, with larger copies SDL
       picks for high-density displays. */
    static const int sizes[] = { 32, 48, 64, 128, 256 };
    SDL_Surface *icon = NULL;
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        SDL_Surface *image = SDL_CreateSurface(sizes[i], sizes[i], SDL_PIXELFORMAT_RGBA32);
        if (!image || !nk_ui_app_icon_rgba(sizes[i], (unsigned char *)image->pixels,
                                           (size_t)image->pitch)) {
            SDL_DestroySurface(image);
            break;
        }
        if (!icon) {
            icon = image;
        } else {
            SDL_AddSurfaceAlternateImage(icon, image);
            SDL_DestroySurface(image);
        }
    }
    if (!icon || !SDL_SetWindowIcon(window, icon)) {
        fprintf(stderr, "The window icon was not set: %s\n", SDL_GetError());
    }
    SDL_DestroySurface(icon);
#endif
}

#if defined(NK_PLAYER_UI_REGRESSION_TEST)
/* The virtual XInput pad in player_ui_test.c. Windows takes two polls to list it. */
size_t player_host_controller_ids(uint16_t *vendors, uint16_t *products, size_t cap) {
    static unsigned polls;
    if (!cap || ++polls <= 2) return 0;
    vendors[0] = 0x045e;
    products[0] = 0x0b00;
    return 1;
}

void player_host_close_controllers(void) {}
#elif defined(_WIN32) || defined(_WIN64)
/* The first list can be empty. Keep the factory alive between reads, but get a
   fresh view every time. Only the thread running the event loop uses it. */
static HMODULE s_combase;
static void (WINAPI *s_ro_uninitialize)(void);
static __x_ABI_CWindows_CGaming_CInput_CIRawGameControllerStatics *s_controllers;

void player_host_close_controllers(void) {
    if (s_controllers) s_controllers->lpVtbl->Release(s_controllers);
    if (s_ro_uninitialize) s_ro_uninitialize();
    if (s_combase) FreeLibrary(s_combase);
    s_controllers = NULL;
    s_ro_uninitialize = NULL;
    s_combase = NULL;
}

/* Load WinRT only when needed so a host without it can still start. */
static bool player_host_combase_export(const char *name, void *out, size_t size) {
    FARPROC proc = GetProcAddress(s_combase, name);
    if (!proc || size != sizeof(proc)) return false;
    memcpy(out, &proc, size);
    return true;
}

static bool player_host_open_controllers(void) {
    /* IID_IRawGameControllerStatics from windows.gaming.input.h. */
    static const IID iid = {0xeb8d0792, 0xe95a, 0x4b19,
                            {0xaf, 0xc7, 0x0a, 0x59, 0xf8, 0xbf, 0x75, 0x9e}};
    static const WCHAR class_name[] = L"Windows.Gaming.Input.RawGameController";
    HRESULT (WINAPI *init)(RO_INIT_TYPE);
    void (WINAPI *uninit)(void);
    HRESULT (WINAPI *factory)(HSTRING, REFIID, void **);
    HRESULT (WINAPI *reference)(PCWSTR, UINT32, HSTRING_HEADER *, HSTRING *);
    HSTRING_HEADER header;
    HSTRING name = NULL;
    if (s_combase) return s_controllers != NULL;
    s_combase = LoadLibraryExW(L"combase.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!s_combase ||
        !player_host_combase_export("RoInitialize", &init, sizeof(init)) ||
        !player_host_combase_export("RoUninitialize", &uninit, sizeof(uninit)) ||
        !player_host_combase_export("RoGetActivationFactory", &factory, sizeof(factory)) ||
        !player_host_combase_export("WindowsCreateStringReference", &reference, sizeof(reference)))
        return false;
    /* Keep SDL's apartment and balance only our own initialization. */
    HRESULT result = init(RO_INIT_SINGLETHREADED);
    if (result == RPC_E_CHANGED_MODE) result = init(RO_INIT_MULTITHREADED);
    if (FAILED(result)) return false;
    s_ro_uninitialize = uninit;
    return SUCCEEDED(reference(class_name, ARRAYSIZE(class_name) - 1, &header, &name)) &&
           SUCCEEDED(factory(name, &iid, (void **)&s_controllers)) && s_controllers;
}

size_t player_host_controller_ids(uint16_t *vendors, uint16_t *products, size_t cap) {
    __FIVectorView_1_Windows__CGaming__CInput__CRawGameController *list = NULL;
    unsigned count = 0;
    if (!vendors || !products || !cap || !player_host_open_controllers()) return 0;
    if (FAILED(s_controllers->lpVtbl->get_RawGameControllers(s_controllers, &list)) || !list)
        return 0;
    /* A missing entry could be a second Microsoft pad. Never use a partial list. */
    if (FAILED(list->lpVtbl->get_Size(list, &count)) || count > cap) count = 0;
    for (unsigned i = 0; i < count; ++i) {
        __x_ABI_CWindows_CGaming_CInput_CIRawGameController *pad = NULL;
        if (FAILED(list->lpVtbl->GetAt(list, i, &pad)) || !pad) {
            count = 0;
            break;
        }
        if (FAILED(pad->lpVtbl->get_HardwareVendorId(pad, &vendors[i])) ||
            FAILED(pad->lpVtbl->get_HardwareProductId(pad, &products[i]))) count = 0;
        pad->lpVtbl->Release(pad);
    }
    list->lpVtbl->Release(list);
    return count;
}
#else
size_t player_host_controller_ids(uint16_t *vendors, uint16_t *products, size_t cap) {
    (void)vendors;
    (void)products;
    (void)cap;
    return 0;
}

void player_host_close_controllers(void) {}
#endif

bool player_host_save_screenshot(SDL_Renderer *renderer, const char *path) {
    if (!renderer || !path) return false;
    SDL_Surface *pixels = SDL_RenderReadPixels(renderer, NULL);
    if (!pixels) return false;
    bool saved = SDL_SaveBMP(pixels, path);
    SDL_DestroySurface(pixels);
    return saved;
}

PlayerSaveSelection player_host_save_folder(uint64_t request, PlayerSaveOperation operation,
                                             char *path, size_t capacity) {
#if defined(__ANDROID__)
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    if (!env || (*env)->PushLocalFrame(env, 4) != JNI_OK) {
        if (env) (*env)->ExceptionClear(env);
        return PLAYER_SAVE_UNAVAILABLE;
    }
    jobject activity = (jobject)SDL_GetAndroidActivity();
    jclass cls = activity ? (*env)->GetObjectClass(env, activity) : NULL;
    jmethodID method = cls ? (*env)->GetMethodID(env, cls, "saveFolder", "(JIIIJ)Ljava/lang/String;")
                           : NULL;
    jstring answer = method ? (jstring)(*env)->CallObjectMethod(
        env, activity, method, (jlong)request, (jint)operation, (jint)NK_ZIP_MAX_DEPTH,
        (jint)NK_ZIP_MAX_ENTRIES, (jlong)NK_ZIP_MAX_TOTAL_BYTES) : NULL;
    PlayerSaveSelection result = PLAYER_SAVE_UNAVAILABLE;
    if (method && !(*env)->ExceptionCheck(env)) {
        if (!answer) {
            result = PLAYER_SAVE_PENDING;
        } else {
            /* Status words are ASCII. A mod path needs UTF-8, not JNI's modified UTF-8. */
            const char *text = (*env)->GetStringUTFChars(env, answer, NULL);
            if (text) {
                if (strcmp(text, "cancelled") == 0) result = PLAYER_SAVE_CANCELLED;
                else if (strcmp(text, "unavailable") != 0) {
                    const char *check = strchr(text, ':');
                    result = PLAYER_SAVE_UNREADABLE;
                    if (path && capacity) {
                        (void)snprintf(path, capacity, "%s",
                                       text[0] != '/' && check ? check + 1 : "");
                    }
                    if (text[0] == '/' && path) {
                        jsize n = (*env)->GetStringLength(env, answer);
                        jchar units[NK_MAX_PATH];
                        if (n < NK_MAX_PATH) {
                            (*env)->GetStringRegion(env, answer, 0, n, units);
                            if (!(*env)->ExceptionCheck(env) && nk_utf16_to_utf8(units, (size_t)n, path, capacity))
                                result = PLAYER_SAVE_PREPARED;
                        }
                    }
                }
                (*env)->ReleaseStringUTFChars(env, answer, text);
            }
        }
    }
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->PopLocalFrame(env, NULL);
    return result;
#else
    (void)request;
    (void)operation;
    (void)path;
    (void)capacity;
    return PLAYER_SAVE_UNAVAILABLE;
#endif
}

#if defined(__ANDROID__)
static char *player_host_metadata_text(JNIEnv *env, jobjectArray metadata, jsize index) {
    jbyteArray bytes = (jbyteArray)(*env)->GetObjectArrayElement(env, metadata, index);
    if (!bytes) return NULL;
    jsize length = (*env)->GetArrayLength(env, bytes);
    char *text = (char *)malloc((size_t)length + 1u);
    if (text) {
        (*env)->GetByteArrayRegion(env, bytes, 0, length, (jbyte *)text);
        text[length] = '\0';
        if ((*env)->ExceptionCheck(env) || memchr(text, '\0', (size_t)length)) {
            free(text);
            text = NULL;
        }
    }
    (*env)->DeleteLocalRef(env, bytes);
    return text;
}

/* The name and size the document's provider gives, NULL and *size unchanged when it gives none.
 * *refused: 0, or why the address cannot be a Java string (EILSEQ or ENOMEM, as
 * nk_platform_android_new_string says), so nothing may pass it on to Java (#5130). */
static char *player_host_document_metadata(const char *uri, int64_t *size, int *refused) {
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    if (!env || (*env)->PushLocalFrame(env, 8) != JNI_OK) {
        if (env) (*env)->ExceptionClear(env);
        return NULL;
    }
    jobject activity = (jobject)SDL_GetAndroidActivity();
    jclass cls = activity ? (*env)->GetObjectClass(env, activity) : NULL;
    jmethodID query = cls ? (*env)->GetMethodID(env, cls, "queryImportMetadata", "(Ljava/lang/String;)[[B")
                          : NULL;
    /* SDL gave the address, as Java gave it to SDL. */
    jstring document = query ? (jstring)nk_platform_android_new_string(env, uri, "the document address", true)
                             : NULL;
    *refused = query && !document ? errno : 0;
    jobjectArray metadata = document
        ? (jobjectArray)(*env)->CallObjectMethod(env, activity, query, document) : NULL;
    char *name = NULL;
    if (!(*env)->ExceptionCheck(env) && metadata) {
        name = player_host_metadata_text(env, metadata, 0);
        if (!(*env)->ExceptionCheck(env)) {
            char *length = player_host_metadata_text(env, metadata, 1);
            if (length && *length) {
                char *end;
                errno = 0;
                long long bytes = strtoll(length, &end, 10);
                if (errno == 0 && *end == '\0' && bytes >= 0) *size = bytes;
            }
            free(length);
        }
    }
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->PopLocalFrame(env, NULL);
    return name;
}
#endif

typedef struct {
    SDL_IOStream *io;
    const PlayerStageImportOptions *options;
} PlayerHostImportStream;

static ptrdiff_t player_host_sdl_io_read(void *ctx, void *buf, size_t cap) {
    PlayerHostImportStream *stream = (PlayerHostImportStream *)ctx;
    const PlayerStageImportOptions *options = stream->options;
    if (options->cancelled && options->cancelled(options->callback_ctx)) return -1;
    size_t got = SDL_ReadIO(stream->io, buf, cap);
    if (options->cancelled && options->cancelled(options->callback_ctx)) return -1;
    if (got > 0) return (ptrdiff_t)got;
    return SDL_GetIOStatus(stream->io) == SDL_IO_STATUS_EOF ? 0 : -1;
}

#ifdef NK_PLAYER_UI_REGRESSION_TEST
/* A PC has no content:// provider. The regression run's documents are files in
   NK_UI_TEST_CONTENT_DIR, by name, and wait to open while the file NK_UI_TEST_CONTENT_HOLD
   names, or <document>.hold beside the document, is there, as a slow provider does. */
static SDL_IOStream *player_host_open_document(const char *uri, const char *name,
                                               const PlayerStageImportOptions *options) {
    const char *dir = getenv("NK_UI_TEST_CONTENT_DIR");
    const char *hold = getenv("NK_UI_TEST_CONTENT_HOLD");
    char path[NK_MAX_PATH];
    if (!dir || !player_stage_is_content_uri(uri)) return SDL_IOFromFile(uri, "rb");
    (void)snprintf(path, sizeof(path), "%s/%s.hold", dir, name);
    while (((hold && nk_platform_file_exists(hold)) || nk_platform_file_exists(path)) &&
           !(options->cancelled && options->cancelled(options->callback_ctx))) {
        SDL_Delay(10u);
    }
    (void)snprintf(path, sizeof(path), "%s/%s", dir, name);
    return SDL_IOFromFile(path, "rb");
}
#else
#define player_host_open_document(uri, name, options) SDL_IOFromFile((uri), "rb")
#endif

bool player_host_import_content_uri(const char *uri, const char *dest_dir, bool font,
                                    PlayerStageImportOptions options,
                                    char *out_path, size_t out_path_size, char out_sha256[65],
                                    char *out_name, size_t out_name_size,
                                    char *error, size_t error_size) {
    char filename[256];
    char *name = NULL;
    int64_t size = -1;
    if (out_name && out_name_size) out_name[0] = '\0';
#if defined(__ANDROID__)
    int refused = 0;
    name = player_host_document_metadata(uri, &size, &refused);
    if (refused) {   /* SDL_IOFromFile would hand the same text to Java */
        if (error && error_size) {
            snprintf(error, error_size, "Nakagawa could not open the picked file (%s).",
                     refused == ENOMEM ? "not enough memory" : "its address is not valid text");
        }
        return false;
    }
#endif
    bool named = player_stage_prepare_document(uri, name, size, font, &options,
                                                filename, sizeof(filename), error, error_size);
    if (out_name && out_name_size) {
        /* The name is known from here on, whatever happens to the copy: the one the
           document is imported under, else the one its provider reported. */
        if (named) player_stage_document_label(filename, out_name, out_name_size);
        else player_stage_document_label(name, out_name, out_name_size);
    }
    free(name);
    if (!named) return false;
    if (options.cancelled && options.cancelled(options.callback_ctx)) return false;

    SDL_IOStream *io = player_host_open_document(uri, filename, &options);
    if (!io) {
        if (error && error_size) {
            /* SDL's reason can quote the document's address, which no card or log shows. */
            const char *why = SDL_GetError();
            if (!why[0] || strstr(why, "content:")) {
                snprintf(error, error_size, "Nakagawa could not open the picked file.");
            } else {
                snprintf(error, error_size, "Nakagawa could not open the picked file (%s).", why);
            }
        }
        return false;
    }
    if (options.expected_bytes < 0) options.expected_bytes = SDL_GetIOSize(io);
    PlayerHostImportStream stream = { io, &options };
    bool ok = player_stage_import_stream_verified(player_host_sdl_io_read, &stream, dest_dir,
                                                  filename, &options, out_path, out_path_size,
                                                  out_sha256, error, error_size);
    SDL_CloseIO(io);
    return ok;
}

bool player_host_document_name(const char *uri, char *name, size_t name_size) {
    PlayerStageImportOptions options = {0};
    char *display = NULL;
    int64_t size = -1;
#if defined(__ANDROID__)
    int refused = 0;
    display = player_host_document_metadata(uri, &size, &refused);
    if (refused) return false;   /* the document can't be read under this address either (#5130) */
#endif
    bool named = player_stage_prepare_document(uri, display, size, false, &options, name, name_size,
                                               NULL, 0u);
    free(display);
    return named;
}

#if defined(__ANDROID__)
/* The launcher activity's method `name`, in a local frame of `capacity` references the caller
 * pops; NULL (with no frame left open) when there is no activity or no such method. */
static jmethodID player_host_launcher_method(JNIEnv *env, jint capacity, const char *name,
                                             const char *signature, jobject *activity) {
    if (!env || (*env)->PushLocalFrame(env, capacity) != JNI_OK) {
        if (env) (*env)->ExceptionClear(env);
        return NULL;
    }
    *activity = (jobject)SDL_GetAndroidActivity();
    jclass cls = *activity ? (*env)->GetObjectClass(env, *activity) : NULL;
    jmethodID method = cls ? (*env)->GetMethodID(env, cls, name, signature) : NULL;
    if (!method) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        (*env)->PopLocalFrame(env, NULL);
    }
    return method;
}
#endif

/* A single slot, never a queue. Keep it closed through the answer, even
 * if another process starts while the question is being drawn. */
enum { EMPTY, WRITING, READY, ASKING };
typedef struct {
    SDL_AtomicInt state;
    char text[NK_INVITE_CAP];
} InviteSlot;
static InviteSlot *slot;

#if defined(_WIN32)
static HANDLE invite_map;
#define SCHEME L"Software\\Classes\\nakagawa"
#define COMMAND SCHEME L"\\shell\\open\\command"
static bool invite_command(WCHAR *out, size_t count) {
    WCHAR exe[NK_MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, exe, NK_MAX_PATH);
    return n && n < NK_MAX_PATH && !wcschr(exe, L'%') &&
           swprintf(out, count, L"\"%ls\" --invite \"%%1\"", exe) > 0;
}

/* Only this token's user, even in a shared sign-in session. Check the
 * owner too, since another user could have created the name first. */
static bool invite_mapping(unsigned long long key, bool *first) {
    HANDLE token;
    union { TOKEN_USER user; BYTE bytes[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]; } u;
    DWORD n;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    bool ok = GetTokenInformation(token, TokenUser, &u, sizeof(u), &n) != 0;
    CloseHandle(token);
    LPWSTR sid;
    if (!ok || !ConvertSidToStringSidW(u.user.User.Sid, &sid)) return false;
    WCHAR name[64], acl[512];
    swprintf(name, 64, L"Local\\Nakagawa.Invite.%016llx", key);
    swprintf(acl, 512, L"O:%lsD:P(A;;GA;;;%ls)", sid, sid);
    LocalFree(sid);
    SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, FALSE};
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(acl, SDDL_REVISION_1,
                                                               &sa.lpSecurityDescriptor, NULL)) return false;
    invite_map = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, sizeof(*slot), name);
    *first = GetLastError() != ERROR_ALREADY_EXISTS;
    LocalFree(sa.lpSecurityDescriptor);
    if (!invite_map) return false;
    PSID owner;
    PSECURITY_DESCRIPTOR sd;
    if (GetSecurityInfo(invite_map, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner,
                        NULL, NULL, NULL, &sd) != ERROR_SUCCESS) return false;
    if (EqualSid(owner, u.user.User.Sid))
        slot = MapViewOfFile(invite_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(*slot));
    LocalFree(sd);
    return slot != NULL;
}
#elif defined(__linux__) && !defined(__ANDROID__)
static int invite_fd = -1;
static char invite_name[96]; /* prefix, decimal uid and 16 hex digits of the root hash */
static pid_t invite_owner;
static bool invite_mapping(unsigned long long key, bool *first) {
    snprintf(invite_name, sizeof(invite_name), "/nakagawa-%lu-%016llx", (unsigned long)geteuid(), key);
    invite_fd = shm_open(invite_name, O_RDWR | O_CREAT, 0600);
    struct stat st;
    if (invite_fd < 0 || fstat(invite_fd, &st) || st.st_uid != geteuid() ||
        !S_ISREG(st.st_mode) || (st.st_mode & 077) || st.st_nlink != 1) return false;
    *first = flock(invite_fd, LOCK_EX | LOCK_NB) == 0;
    if (!*first && errno != EWOULDBLOCK) return false;
    if (*first ? ftruncate(invite_fd, sizeof(*slot)) != 0 : st.st_size != sizeof(*slot)) return false;
    void *p = mmap(NULL, sizeof(*slot), PROT_READ | PROT_WRITE, MAP_SHARED, invite_fd, 0);
    if (p == MAP_FAILED) return false;
    slot = p;
    if (*first) invite_owner = getpid();
    return true;
}
#endif

bool player_host_handles_invites(void) {
#ifdef _WIN32
    WCHAR want[NK_MAX_PATH + 32], actual[NK_MAX_PATH + 32];
    DWORD bytes = sizeof(actual);
    return invite_command(want, NK_MAX_PATH + 32) &&
           RegGetValueW(HKEY_CURRENT_USER, COMMAND, NULL, RRF_RT_REG_SZ, NULL, actual, &bytes) == ERROR_SUCCESS &&
           !wcscmp(want, actual);
#else
    return false;
#endif
}

/* A ZIP can use the normal data folder too. Only offer an unclaimed
 * scheme or this copy's own opt-in entry. Setup names its entry. */
bool player_host_can_register_invites(void) {
#ifdef _WIN32
    HKEY key;
    LSTATUS status = RegOpenKeyExW(HKEY_CURRENT_USER, SCHEME, 0, KEY_QUERY_VALUE, &key);
    if (status == ERROR_FILE_NOT_FOUND) return true;
    if (status != ERROR_SUCCESS) return false;
    status = RegQueryValueExW(key, NULL, NULL, NULL, NULL, NULL);
    RegCloseKey(key);
    return status == ERROR_FILE_NOT_FOUND && player_host_handles_invites();
#else
    return false;
#endif
}

const char *player_host_register_invites(bool enable) {
#ifdef _WIN32
    if (!player_host_can_register_invites()) return "Another copy handles invite links.";
    if (!enable) {
        if (player_host_handles_invites() &&
            RegDeleteTreeW(HKEY_CURRENT_USER, SCHEME) == ERROR_SUCCESS) return "Invite links are off.";
    } else {
        WCHAR cmd[NK_MAX_PATH + 32];
        HKEY key;
        DWORD made;
        if (invite_command(cmd, NK_MAX_PATH + 32) &&
            RegCreateKeyExW(HKEY_CURRENT_USER, SCHEME, 0, NULL, 0, KEY_WRITE, NULL, &key, &made) == ERROR_SUCCESS) {
            bool ok = made == REG_CREATED_NEW_KEY &&
                      RegSetValueExW(key, L"URL Protocol", 0, REG_SZ, (BYTE *)L"", sizeof(WCHAR)) == ERROR_SUCCESS &&
                      RegSetKeyValueW(key, L"shell\\open\\command", NULL, REG_SZ, cmd,
                                      (DWORD)((wcslen(cmd) + 1) * sizeof(WCHAR))) == ERROR_SUCCESS;
            RegCloseKey(key);
            if (ok) return "Invite links are on.";
            if (made == REG_CREATED_NEW_KEY) RegDeleteTreeW(HKEY_CURRENT_USER, SCHEME);
        }
    }
#else
    (void)enable;
#endif
    return "Could not change how invite links open.";
}

bool player_host_invite_forward(const char *root, const char *text) {
    NkInvite checked;
    if (text && nk_invite_parse(text, &checked)) return true;
#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
    /* FNV-1a over the data root separates portable copies. */
    unsigned long long key = 14695981039346656037ULL;
    for (; *root; ++root) key = (key ^ (unsigned char)*root) * 1099511628211ULL;
    bool first;
    if (!invite_mapping(key, &first)) {
        fprintf(stderr, "[PLAYER] Invite handoff is unavailable.\n");
        return false;
    }
    if (first) {
        memset(slot, 0, sizeof(*slot));
        if (text) SDL_SetAtomicInt(&slot->state, ASKING);
    } else if (text) {
        if (SDL_CompareAndSwapAtomicInt(&slot->state, EMPTY, WRITING)) {
            SDL_strlcpy(slot->text, text, sizeof(slot->text));
            SDL_SetAtomicInt(&slot->state, READY);
        }
        return true;
    } else player_host_invite_close();
#else
    (void)root;
    (void)text;
#endif
    return false;
}

bool player_host_invite_take(char *text, bool busy) {
#ifdef __ANDROID__
    JNIEnv *env = SDL_GetAndroidJNIEnv();
    jobject activity;
    jmethodID method = player_host_launcher_method(env, 3, "takeInvite", "(Z)Ljava/lang/String;", &activity);
    if (!method) return false;
    jstring value = (*env)->CallObjectMethod(env, activity, method, (jboolean)busy);
    if (value) {
        jsize n = (*env)->GetStringLength(env, value);
        if (n >= NK_INVITE_CAP || (*env)->GetStringUTFLength(env, value) != n) n = 0;
        if (n) (*env)->GetStringUTFRegion(env, value, 0, n, text);
        text[n] = 0;
    }
    bool ok = value && !(*env)->ExceptionCheck(env);
    (*env)->ExceptionClear(env);
    (*env)->PopLocalFrame(env, NULL);
    return ok;
#else
    if (!slot) return false;
    if (busy) {
        SDL_CompareAndSwapAtomicInt(&slot->state, EMPTY, ASKING);
        SDL_CompareAndSwapAtomicInt(&slot->state, READY, ASKING);
    } else if (SDL_CompareAndSwapAtomicInt(&slot->state, READY, ASKING)) {
        memcpy(text, slot->text, NK_INVITE_CAP);
        if (!memchr(text, 0, NK_INVITE_CAP)) text[0] = 0;
        return true;
    } else if (SDL_GetAtomicInt(&slot->state) == ASKING) {
        memset(slot->text, 0, sizeof(slot->text));
        SDL_SetAtomicInt(&slot->state, EMPTY);
    }
    return false;
#endif
}

void player_host_invite_close(void) {
#ifdef _WIN32
    if (slot) UnmapViewOfFile(slot);
    if (invite_map) CloseHandle(invite_map);
    invite_map = NULL;
#elif defined(__linux__) && !defined(__ANDROID__)
    if (invite_owner == getpid()) shm_unlink(invite_name);
    invite_owner = 0;
    if (slot) munmap(slot, sizeof(*slot));
    if (invite_fd >= 0) close(invite_fd);
    invite_fd = -1;
#endif
    slot = NULL;
}

void player_host_startup(const char *stage) {
#if defined(__ANDROID__)
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject activity = NULL;
    jmethodID method = player_host_launcher_method(env, 2, stage, "()V", &activity);
    if (!method) {
        fprintf(stderr, "[PLAYER] Could not report startup step %s.\n", stage);
        return;
    }
    (*env)->CallVoidMethod(env, activity, method);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        fprintf(stderr, "[PLAYER] Startup step %s failed.\n", stage);
    }
    (*env)->PopLocalFrame(env, NULL);
#else
    (void)stage;
#endif
}

#if defined(__ANDROID__)
static jbyteArray player_host_bytes(JNIEnv *env, const char *text) {
    const jsize length = (jsize)strlen(text);
    jbyteArray bytes = (*env)->NewByteArray(env, length);
    if (bytes) (*env)->SetByteArrayRegion(env, bytes, 0, length, (const jbyte *)text);
    return bytes;
}
#endif

bool player_host_save_copy(PlayerSaveOperation operation, const PlayerSaveCopy *copy,
                           PlayerSaveCopyResult *result) {
    /* With no answer from the launcher, a copy that had begun may have left its folder. */
    memset(result, 0, sizeof(*result));
    result->end = operation == PLAYER_SAVE_OPEN ? PLAYER_SAVE_COPY_UNAVAILABLE : PLAYER_SAVE_COPY_STOPPED;
    (void)snprintf(result->folder, sizeof(result->folder), "%s", copy->folder);
#if defined(__ANDROID__)
    /* LauncherActivity.SaveCopy's words; "folder", "write" and "compare" are the step it failed in. */
    static const struct { const char *word; PlayerSaveCopyEnd end; } ends[] = {
        {"done", PLAYER_SAVE_COPY_DONE}, {"cancelled", PLAYER_SAVE_COPY_CANCELLED},
        {"stopped", PLAYER_SAVE_COPY_STOPPED}, {"unavailable", PLAYER_SAVE_COPY_UNAVAILABLE},
        {"busy", PLAYER_SAVE_COPY_BUSY}, {"folder", PLAYER_SAVE_COPY_NO_FOLDER},
        {"name", PLAYER_SAVE_COPY_RENAMED}, {"write", PLAYER_SAVE_COPY_NOT_WRITTEN},
        {"compare", PLAYER_SAVE_COPY_NOT_CHECKED}, {"other", PLAYER_SAVE_COPY_SHARED},
    };
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject activity = NULL;
    jmethodID method = player_host_launcher_method(env, 12, "copySave", "(I[B[B[B)[[B", &activity);
    if (!method) return true;
    jbyteArray zip = NULL, folder = NULL, file = NULL;
    bool over = true;
    if (operation == PLAYER_SAVE_OPEN) {
        zip = player_host_bytes(env, copy->zip);
        folder = zip ? player_host_bytes(env, copy->folder) : NULL;
        file = folder ? player_host_bytes(env, copy->file) : NULL;
    }
    if (operation != PLAYER_SAVE_OPEN || file) {
        jobjectArray answer = (jobjectArray)(*env)->CallObjectMethod(env, activity, method,
                                                                    (jint)operation, zip, folder, file);
        if (!(*env)->ExceptionCheck(env)) {
            char *words[3] = {NULL, NULL, NULL};
            over = answer != NULL;
            for (jsize i = 0; answer && i < 3; ++i) words[i] = player_host_metadata_text(env, answer, i);
            for (size_t i = 0; words[0] && i < sizeof(ends) / sizeof(ends[0]); ++i) {
                if (strcmp(words[0], ends[i].word) == 0) result->end = ends[i].end;
            }
            if (words[0]) (void)snprintf(result->folder, sizeof(result->folder), "%s", words[1] ? words[1] : "");
            if (words[2]) (void)snprintf(result->other, sizeof(result->other), "%s", words[2]);
            for (size_t i = 0; i < 3u; ++i) free(words[i]);
        }
    }
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->PopLocalFrame(env, NULL);
    return over;
#else
    return true;
#endif
}

bool player_host_disc_document(const char *uri, char *path, size_t capacity,
                               char *name, size_t name_size) {
#if defined(__ANDROID__)
    int64_t size = -1;
    int refused = 0;
    char *display = player_host_document_metadata(uri, &size, &refused);
    PlayerStageImportOptions options = {0};
    bool named = !refused && player_stage_prepare_document(uri, display, size, false, &options,
                                                            name, name_size, NULL, 0);
    free(display);
    const char *suffix = named ? strrchr(name, '.') : NULL;
    if (!suffix || strcasecmp(suffix, ".iso") != 0) return false;

    /* A URI can exceed the library's path limit. A display name can name several discs. */
    NkSha256 hash;
    uint8_t digest[32];
    char hex[65];
    nk_sha256_init(&hash);
    nk_sha256_update(&hash, (const uint8_t *)uri, strlen(uri));
    nk_sha256_finish(&hash, digest);
    for (size_t i = 0; i < sizeof(digest); i++) snprintf(hex + i * 2, 3, "%02x", digest[i]);
    int n = snprintf(path, capacity, NK_DISC_DOCUMENT "%s.iso", hex);
    if (n < 0 || (size_t)n >= capacity) return false;
    int fd = nk_android_open_disc(path, uri, size);
    if (fd < 0) return false;
    close(fd);
    return true;
#else
    (void)uri;
    (void)path;
    (void)capacity;
    (void)name;
    (void)name_size;
    return false;
#endif
}

void player_host_build_state(bool running, const char *title, int percent, int process_id, bool setup) {
#if defined(__ANDROID__)
    /* The title goes as UTF-8 bytes: a disc's title need not be valid modified UTF-8, which
       NewStringUTF requires. */
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject activity = NULL;
    jmethodID method = player_host_launcher_method(env, 4, "buildState", "(Z[BIIZ)V", &activity);
    if (!method) {
        fprintf(stderr, "[PLAYER] BUILD_SERVICE_UNAVAILABLE: the launcher has no buildState\n");
        return;
    }
    const size_t length = title ? strlen(title) : 0u;
    jbyteArray bytes = (*env)->NewByteArray(env, (jsize)length);
    if (bytes) {
        if (length) (*env)->SetByteArrayRegion(env, bytes, 0, (jsize)length, (const jbyte *)title);
        (*env)->CallVoidMethod(env, activity, method, (jboolean)running, bytes, (jint)percent,
                               (jint)process_id, (jboolean)setup);
    }
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        fprintf(stderr, "[PLAYER] BUILD_SERVICE_UNAVAILABLE: buildState failed\n");
    }
    (*env)->PopLocalFrame(env, NULL);
#else
    (void)running;
    (void)title;
    (void)percent;
    (void)process_id;
    (void)setup;
#endif
}

bool player_host_setup_notifications(bool show) {
#if defined(__ANDROID__)
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject activity = NULL;
    jmethodID method = player_host_launcher_method(env, 2, "setupNotifications", "(Z)Z", &activity);
    if (!method) return false;
    jboolean needed = (*env)->CallBooleanMethod(env, activity, method, (jboolean)show);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        needed = JNI_FALSE;
    }
    (*env)->PopLocalFrame(env, NULL);
    return needed;
#else
    (void)show;
    return false;
#endif
}

void player_host_ask_local_network(void) {
#if defined(__ANDROID__)
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject activity = NULL;
    jmethodID method = player_host_launcher_method(env, 2, "askLocalNetwork", "()V", &activity);
    if (!method) return;
    (*env)->CallVoidMethod(env, activity, method);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->PopLocalFrame(env, NULL);
#endif
}

bool player_host_local_network_allowed(void) {
#if defined(__ANDROID__)
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject activity = NULL;
    jmethodID method = player_host_launcher_method(env, 2, "localNetworkAllowed", "()Z", &activity);
    /* No launcher to ask is no refusal: the sockets then say for themselves what failed. */
    if (!method) return true;
    jboolean allowed = (*env)->CallBooleanMethod(env, activity, method);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        fprintf(stderr, "[PLAYER] LOCAL_NETWORK_UNKNOWN: localNetworkAllowed failed\n");
        allowed = JNI_TRUE;
    }
    (*env)->PopLocalFrame(env, NULL);
    return allowed == JNI_TRUE;
#else
    return true;
#endif
}

#if defined(__ANDROID__)
typedef int32_t (*PlayerSetRate)(ANativeWindow *, float, int8_t);

/* One launcher window. Only the event watch writes from outside the SDL thread. */
static SDL_AtomicInt s_input, s_surface_changed;
static struct {
    PlayerSetRate set_rate;
    PlayerLauncherRate rate;
    float highest;
    PlayerLauncherFrames mode;
    uint64_t poll_ms, since_ms, wait_ns, waves_ns;
    uint64_t *samples;
    size_t count, capacity, missed;
} s_frames;

static float player_host_highest_hz(SDL_Window *window) {
    SDL_DisplayID display = SDL_GetDisplayForWindow(window);
    const SDL_DisplayMode *current = SDL_GetCurrentDisplayMode(display);
    int count = 0;
    SDL_DisplayMode **modes = SDL_GetFullscreenDisplayModes(display, &count);
    float hz = 0;
    for (int i = 0; current && i < count; ++i) {
        if (modes[i]->w == current->w && modes[i]->h == current->h && modes[i]->refresh_rate > hz)
            hz = modes[i]->refresh_rate;
    }
    SDL_free(modes);
    if (!hz) {
        JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
        jobject activity = NULL;
        jmethodID method = player_host_launcher_method(env, 2, "launcherMaxHz", "()F", &activity);
        if (method) {
            hz = (*env)->CallFloatMethod(env, activity, method);
            if ((*env)->ExceptionCheck(env)) {
                (*env)->ExceptionClear(env);
                hz = 0;
            }
            (*env)->PopLocalFrame(env, NULL);
        }
    }
    return current && current->refresh_rate > hz ? current->refresh_rate : hz;
}

static int player_compare_times(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void player_host_frame_log(uint64_t now) {
    if (now >= s_frames.poll_ms) {
        char value[PROP_VALUE_MAX] = {0};
        __system_property_get("debug.nakagawa.launcher_frames", value);
        PlayerLauncherFrames mode = player_launcher_frames(value);
        if (!s_frames.poll_ms) {
            void *lib = dlopen("libandroid.so", RTLD_NOW);
            if (lib) s_frames.set_rate = (PlayerSetRate)dlsym(lib, "ANativeWindow_setFrameRate");
            if (!s_frames.set_rate)
                __android_log_print(ANDROID_LOG_INFO, "nakagawa", "Launcher rate unavailable");
        }
        s_frames.poll_ms = now + 2000;
        if (mode != s_frames.mode) {
            s_frames.mode = mode;
            s_frames.since_ms = now;
            s_frames.wait_ns = s_frames.waves_ns = s_frames.count = s_frames.missed = 0;
        }
    }
    if (s_frames.mode == PLAYER_FRAMES_OFF || now - s_frames.since_ms < 5000) return;
    size_t n = s_frames.count;
    uint64_t *times = s_frames.samples;
    if (n) qsort(times, n, sizeof(*times), player_compare_times);
    double median = n ? (times[(n - 1) / 2] + times[n / 2]) / 2e6 : 0;
    __android_log_print(ANDROID_LOG_INFO, "nakagawa",
        "Launcher frames %s ms=%llu presented=%zu present_max_ms=%.3f present_median_ms=%.3f "
        "wait_ms=%.3f waves_ms=%.3f asked_hz=%.3f missing_samples=%zu",
        s_frames.mode == PLAYER_FRAMES_NOASK ? "log,noask" : "log",
        (unsigned long long)(now - s_frames.since_ms), n + s_frames.missed,
        n ? times[n - 1] / 1e6 : 0, median, s_frames.wait_ns / 1e6, s_frames.waves_ns / 1e6,
        s_frames.rate.asked, s_frames.missed);
    s_frames.since_ms = now;
    s_frames.wait_ns = s_frames.waves_ns = s_frames.count = s_frames.missed = 0;
}
#endif

void player_host_frame_event(const SDL_Event *event, bool press) {
#if defined(__ANDROID__)
    if (press || event->type == SDL_EVENT_FINGER_MOTION || event->type == SDL_EVENT_FINGER_UP ||
        event->type == SDL_EVENT_MOUSE_MOTION || event->type == SDL_EVENT_MOUSE_BUTTON_UP ||
        event->type == SDL_EVENT_GAMEPAD_BUTTON_UP || event->type == SDL_EVENT_KEY_UP)
        SDL_SetAtomicInt(&s_input, 1);
    /* Foreground events reach watches only. A new surface may reuse an address. */
    switch (event->type) {
    case SDL_EVENT_DID_ENTER_FOREGROUND:
    case SDL_EVENT_WINDOW_RESTORED:
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
    case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
    case SDL_EVENT_DISPLAY_ORIENTATION:
    case SDL_EVENT_RENDER_DEVICE_RESET:
        SDL_SetAtomicInt(&s_surface_changed, 1);
        break;
    }
#else
    (void)event;
    (void)press;
#endif
}

uint64_t *player_host_wait_ns(void) {
#if defined(__ANDROID__)
    if (s_frames.mode != PLAYER_FRAMES_OFF) return &s_frames.wait_ns;
#endif
    return NULL;
}

uint64_t *player_host_launcher_frame(SDL_Window *window, bool moving) {
#if defined(__ANDROID__)
    uint64_t now = SDL_GetTicks();
    player_host_frame_log(now);
    bool active = SDL_SetAtomicInt(&s_input, 0) || moving;
    if (SDL_SetAtomicInt(&s_surface_changed, 0)) {
        s_frames.rate.window = 0;
        s_frames.highest = 0;
    }
    if (!s_frames.highest) {
        s_frames.highest = player_host_highest_hz(window);
        if (!s_frames.highest) {
            s_frames.highest = -1;
            __android_log_print(ANDROID_LOG_INFO, "nakagawa", "Launcher display rate unknown");
        }
    }
    SDL_PropertiesID props = SDL_GetWindowProperties(window);
    /* SDL 3.4.22 clears this property before releasing the window on the Java
       thread. Keep the lock from the read through the call (#5089). */
    if (SDL_LockProperties(props)) {
        ANativeWindow *native = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, NULL);
        bool can_ask = s_frames.set_rate && s_frames.mode != PLAYER_FRAMES_NOASK;
        float hz = player_launcher_rate(&s_frames.rate, now, active, (uintptr_t)native,
                                        s_frames.highest, can_ask);
        int result = 0;
        if (hz >= 0)
            result = s_frames.set_rate(native, hz, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT);
        SDL_UnlockProperties(props);
        if (hz >= 0)
            __android_log_print(ANDROID_LOG_INFO, "nakagawa",
                                "Launcher rate %.3f Hz returned %d", hz, result);
    }
    if (s_frames.mode != PLAYER_FRAMES_OFF) return &s_frames.waves_ns;
#else
    (void)window;
    (void)moving;
#endif
    return NULL;
}

bool player_host_present(SDL_Renderer *renderer) {
#if defined(__ANDROID__)
    if (s_frames.mode != PLAYER_FRAMES_OFF) {
        uint64_t start = SDL_GetTicksNS();
        if (!SDL_RenderPresent(renderer)) return false;
        uint64_t elapsed = SDL_GetTicksNS() - start;
        if (s_frames.count == s_frames.capacity) {
            size_t cap = s_frames.capacity ? 2 * s_frames.capacity : 1024;
            uint64_t *times = realloc(s_frames.samples, cap * sizeof(*times));
            if (!times) {
                ++s_frames.missed;
                return true;
            }
            s_frames.samples = times;
            s_frames.capacity = cap;
        }
        s_frames.samples[s_frames.count++] = elapsed;
        return true;
    }
#endif
    return SDL_RenderPresent(renderer);
}
