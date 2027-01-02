/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#if !defined(_WIN32) && !defined(_WIN64)

/* realpath() is XSI rather than base POSIX: glibc guards its declaration on
   __USE_MISC || __USE_XOPEN_EXTENDED, so _POSIX_C_SOURCE 200809L alone leaves it
   undeclared and the call below compiles to an implicit int -- which -Werror
   turns into a build failure on every POSIX host while the Win32 backend builds
   clean. _XOPEN_SOURCE 700 is the portable spelling and implies POSIX.1-2008;
   glibc's _DEFAULT_SOURCE would also expose it but does not carry to musl or
   the BSDs. */
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
/* glibc and musl declare SEEK_DATA (nk_platform_skip_file_hole) only with _GNU_SOURCE. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#define _XOPEN_SOURCE 700
#define _POSIX_C_SOURCE 200809L
/* flock() is BSD, not POSIX: glibc declares it only with _DEFAULT_SOURCE; musl
   and the BSDs declare it anyway. */
#define _DEFAULT_SOURCE
#define _FILE_OFFSET_BITS 64

#include <errno.h>
#define NK_PLATFORM_MOVE_WAIT
#include "nk_platform.h"
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
#include "nk_launch.h"
#endif
#include "nk_data_migrate.h"
#include "nk_shared_helpers.h"
#include "nk_types.h"
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <dirent.h>
#include <dlfcn.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>   /* SYS_renameat2: nk_rename_noreplace_utf8 */
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h> /* case-insensitive Unicode file-name comparison */
#include <dlfcn.h>         /* dynamic lookup of libiconv and CoreFoundation */
#include <iconv.h>         /* CP932 -> UTF-8 for APFS filenames */
#include <mach-o/dyld.h>   /* _NSGetExecutablePath: nk_platform_get_executable_path */
#endif
#if defined(__linux__) && !defined(__ANDROID__)
#include <sys/prctl.h>     /* PR_SET_PDEATHSIG: a game ends with its launcher */
#endif
/* renameat2's flag (linux/fs.h), named here so no kernel header is needed. */
#define NK_RENAME_NOREPLACE 1u
#if defined(__ANDROID__)
#include <android/log.h>
#include <jni.h>
#include <pthread.h>
#endif

extern char **environ;

bool nk_platform_absolute_path(const char *path, char *out_path, size_t max_len) {
    if (!path || !*path || !out_path || max_len == 0) return false;

    char *resolved = realpath(path, NULL);
    if (!resolved) return false;

    size_t length = strlen(resolved);
    if (length >= max_len) {
        free(resolved);
        return false;
    }
    memcpy(out_path, resolved, length + 1);
    free(resolved);
    return true;
}

int nk_fseek64(FILE *f, int64_t offset, int whence) {
    return fseeko(f, (off_t)offset, whence);
}

uint64_t nk_platform_skip_file_hole(FILE *file, uint64_t offset, uint64_t end) {
#if defined(__linux__) && defined(SEEK_DATA)
    /* lseek(2) moves the descriptor behind stdio's back. Restore its read-ahead
       position before seeking the stream. A file system without holes reads normally. */
    int fd = fileno(file);
    off_t saved = lseek(fd, 0, SEEK_CUR);
    if (saved < 0 || offset >= end) return offset;
    off_t next = lseek(fd, (off_t)offset, SEEK_DATA);
    if (next < 0) {
        struct stat st;
        if (errno != ENXIO || fstat(fd, &st) != 0 || st.st_size < (off_t)end) return offset;
    }
    if (next >= 0 && lseek(fd, saved, SEEK_SET) < 0) return offset;
    uint64_t data = next < 0 || (uint64_t)next > end ? end : (uint64_t)next;
    if (data > offset && nk_fseek64(file, (int64_t)data, SEEK_SET) == 0) return data;
#else
    (void)file;
    (void)end;
#endif
    return offset;
}

int64_t nk_ftell64(FILE *f) {
    return (int64_t)ftello(f);
}

char nk_platform_path_separator(void) {
    return '/';
}

char nk_platform_path_list_separator(void) {
    return ':';
}

bool nk_platform_paths_fold_case(void) {
#if defined(__APPLE__)
    /* APFS and HFS+ are case-insensitive by default on macOS. */
    return true;
#else
    return false;
#endif
}

#if defined(__APPLE__)
/* Resolve CoreFoundation and libiconv from Apple's dyld shared cache so callers
 * that compile nk_platform_posix.c directly (standalone selftests, tools) never
 * need extra macOS-only link flags (-liconv -framework CoreFoundation). */
typedef CFStringRef (*NkCfStringCreateFn)(CFAllocatorRef, const char *, CFStringEncoding);
typedef CFComparisonResult (*NkCfStringCompareFn)(CFStringRef, CFStringRef, CFStringCompareFlags);
typedef void (*NkCfReleaseFn)(CFTypeRef);
typedef iconv_t (*NkIconvOpenFn)(const char *, const char *);
typedef size_t (*NkIconvFn)(iconv_t, char **, size_t *, char **, size_t *);
typedef int (*NkIconvCloseFn)(iconv_t);

static pthread_once_t s_darwin_dylib_once = PTHREAD_ONCE_INIT;
static NkCfStringCreateFn s_cf_create = NULL;
static NkCfStringCompareFn s_cf_compare = NULL;
static NkCfReleaseFn s_cf_release = NULL;
static NkIconvOpenFn s_iconv_open = NULL;
static NkIconvFn s_iconv = NULL;
static NkIconvCloseFn s_iconv_close = NULL;

static void nk_darwin_load_sym(void *handle, const char *name, void *out_fn, size_t fn_size) {
    void *sym = handle ? dlsym(handle, name) : NULL;
    if (sym) memcpy(out_fn, &sym, fn_size);
}

static void nk_darwin_init_dylibs(void) {
    void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation",
                      RTLD_LAZY | RTLD_LOCAL);
    if (cf) {
        nk_darwin_load_sym(cf, "CFStringCreateWithCString", &s_cf_create, sizeof(s_cf_create));
        nk_darwin_load_sym(cf, "CFStringCompare", &s_cf_compare, sizeof(s_cf_compare));
        nk_darwin_load_sym(cf, "CFRelease", &s_cf_release, sizeof(s_cf_release));
    }
    void *ic = dlopen("/usr/lib/libiconv.2.dylib", RTLD_LAZY | RTLD_LOCAL);
    if (ic) {
        nk_darwin_load_sym(ic, "iconv_open", &s_iconv_open, sizeof(s_iconv_open));
        if (!s_iconv_open) nk_darwin_load_sym(ic, "libiconv_open", &s_iconv_open, sizeof(s_iconv_open));
        nk_darwin_load_sym(ic, "iconv", &s_iconv, sizeof(s_iconv));
        if (!s_iconv) nk_darwin_load_sym(ic, "libiconv", &s_iconv, sizeof(s_iconv));
        nk_darwin_load_sym(ic, "iconv_close", &s_iconv_close, sizeof(s_iconv_close));
        if (!s_iconv_close) nk_darwin_load_sym(ic, "libiconv_close", &s_iconv_close, sizeof(s_iconv_close));
    }
}
#endif

int nk_platform_compare_file_names(const char *a, const char *b) {
#if defined(__APPLE__)
    pthread_once(&s_darwin_dylib_once, nk_darwin_init_dylibs);
    if (s_cf_create && s_cf_compare && s_cf_release) {
        CFStringRef sa = s_cf_create(NULL, a, kCFStringEncodingUTF8);
        CFStringRef sb = s_cf_create(NULL, b, kCFStringEncodingUTF8);
        if (sa && sb) {
            CFComparisonResult order = s_cf_compare(sa, sb, kCFCompareCaseInsensitive);
            s_cf_release(sa);
            s_cf_release(sb);
            if (order == kCFCompareLessThan) return -1;
            if (order == kCFCompareGreaterThan) return 1;
            return 0;
        }
        if (sa) s_cf_release(sa);
        if (sb) s_cf_release(sb);
        if (sa != sb) return sa ? -1 : 1;
    }
#endif
    return strcmp(a, b);
}

bool nk_platform_sjis_to_host_path(const char *member, char *out_path, size_t out_size) {
    if (!member || !out_path || out_size == 0) return false;
#if defined(__APPLE__)
    pthread_once(&s_darwin_dylib_once, nk_darwin_init_dylibs);
    if (!s_iconv_open || !s_iconv || !s_iconv_close) return false;
    iconv_t cd = s_iconv_open("UTF-8", "CP932");
    if (cd == (iconv_t)-1) return false;
    size_t in_left = strlen(member);
    char *in_ptr = (char *)(uintptr_t)member;
    char *out_ptr = out_path;
    size_t out_left = out_size - 1u;
    size_t converted = s_iconv(cd, &in_ptr, &in_left, &out_ptr, &out_left);
    int ok = converted != (size_t)-1 && in_left == 0u;
    if (ok) {
        size_t flush_res = s_iconv(cd, NULL, NULL, &out_ptr, &out_left);
        if (flush_res == (size_t)-1) ok = 0;
    }
    s_iconv_close(cd);
    if (!ok) {
        out_path[0] = '\0';
        return false;
    }
    *out_ptr = '\0';
    return true;
#else
    size_t length = strlen(member);
    if (length >= out_size) return false;
    memcpy(out_path, member, length + 1u);
    return true;
#endif
}

/* POSIX file names are byte strings and this project's paths are UTF-8, so the
 * narrow CRT calls already carry the exact name the wide Win32 path would
 * have produced. These exist so host code never has to know that. */
int nk_remove_utf8(const char *path) {
    if (!path || !*path) return -1;
    return unlink(path);
}

int nk_rename_utf8(const char *from, const char *to) {
    if (!from || !*from || !to || !*to) return -1;
    return rename(from, to);
}

/* A check found something at the new name: the answer 1, with the error the system gives for it. */
static int move_name_taken(void) {
    errno = EEXIST;
    return 1;
}

/* rename() lets a folder take the place of an empty folder only, never of a file or of a folder
 * with something in it, so for a folder it keeps the promise of nk_rename_noreplace_utf8 even
 * when an entry appears between the check and the move. */
static int rename_folder_noreplace(const char *from, const char *to) {
    uint64_t size;
    if (nk_platform_inspect_entry(from, &size) != NK_ENTRY_DIRECTORY) return -1;
    NkEntryKind there = nk_platform_inspect_entry(to, &size);
    if (there == NK_ENTRY_UNKNOWN) return -1;
    if (there != NK_ENTRY_MISSING) return move_name_taken();
    if (rename(from, to) == 0) return 0;
    if (errno == EEXIST || errno == ENOTEMPTY) return 1;
    /* A file is there now, or a part of the path is a file and nothing can be there. */
    return errno == ENOTDIR && !nk_platform_path_missing(to) ? 1 : -1;
}

/* A move that the system itself keeps from replacing anything: 0, 1 or -1 as
 * nk_rename_noreplace_utf8, or MOVE_NO_GUARD when it has no such rename here. *no_links then says
 * whether link() was refused for the same reason, and not for one about these names. */
enum { MOVE_NO_GUARD = -2 };
static int move_guarded(const char *from, const char *to, bool *no_links) {
    *no_links = false;
    if (link(from, to) == 0) {
        /* `to` is published; a `from` left behind is a stray temporary name, not a failure. */
        (void)unlink(from);
        return 0;
    }
    if (errno == EEXIST) return 1;
    /* Linux gives EPERM for a file system without hard links (link(2)), others ENOTSUP. */
    *no_links = errno == EPERM || errno == ENOSYS || errno == EOPNOTSUPP || errno == ENOTSUP;
#if defined(__linux__) && defined(SYS_renameat2)
    /* A file system without hard links (FAT, some network shares): the kernel's no-replace rename. */
    if (syscall(SYS_renameat2, AT_FDCWD, from, AT_FDCWD, to, NK_RENAME_NOREPLACE) == 0) return 0;
    if (errno == EEXIST) return 1;
    /* A kernel or file system without the flag answers with one of these (NFS, 9p, some FUSE file
       systems and some of Android's storage); any other refusal is about the names (#5565). */
    if (errno != EINVAL && errno != ENOSYS && errno != EOPNOTSUPP) return -1;
#elif defined(__APPLE__) && defined(RENAME_EXCL)
    if (renamex_np(from, to, RENAME_EXCL) == 0) return 0;
    if (errno == EEXIST) return 1;
    /* A file system without the flag answers with one of these, as above. Darwin's ENOTSUP is not
       its EOPNOTSUPP. */
    if (errno != ENOTSUP && errno != EINVAL) return -1;
#endif
    return MOVE_NO_GUARD;
}

int nk_rename_noreplace_utf8(const char *from, const char *to) {
    bool no_links;
    if (!from || !*from || !to || !*to) return -1;
    int moved = move_guarded(from, to, &no_links);
    return moved == MOVE_NO_GUARD ? rename_folder_noreplace(from, to) : moved;
}

int nk_rename_noreplace_locked_utf8(const char *from, const char *to) {
    bool no_links;
    uint64_t size;
    if (!from || !*from || !to || !*to) return -1;
    int moved = move_guarded(from, to, &no_links);
    if (moved != MOVE_NO_GUARD) return moved;
    if (!no_links || nk_platform_inspect_entry(from, &size) != NK_ENTRY_FILE)
        return rename_folder_noreplace(from, to);
    NkEntryKind there = nk_platform_inspect_entry(to, &size);
    if (there != NK_ENTRY_MISSING) return there == NK_ENTRY_UNKNOWN ? -1 : move_name_taken();
    return rename(from, to) == 0 ? 0 : -1;
}

#if defined(NK_PLAYER_STATE_TEST_SEAMS)
bool (*g_nk_platform_test_move_held)(const char *from, const char *to, uint64_t now_ms);
uint64_t g_nk_platform_test_move_clock_ms;
#endif

static atomic_bool s_move_waits_ended;

void nk_platform_end_move_waits(bool end) { atomic_store(&s_move_waits_ended, end); }

static bool move_waits_ended(void) { return atomic_load(&s_move_waits_ended); }

static uint64_t move_clock_ms(void) {
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
    if (g_nk_platform_test_move_held) return g_nk_platform_test_move_clock_ms;
#endif
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0u;
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
}

/* An open file stops no move here. */
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
static void move_refused_as_held(void) { errno = EACCES; }
#endif

static int move_try(const char *from, const char *to, int (*move)(const char *, const char *), bool *held) {
    *held = false;
    return move(from, to);
}

/* No program that works needs this long. */
#define MOVE_WAIT_MS 3000u

int nk_rename_wait_utf8(const char *from, const char *to) {
    NkMoveWait wait = {MOVE_WAIT_MS, false};
    return move_wait(from, to, nk_rename_noreplace_utf8, &wait);
}

int nk_replace_wait_utf8(const char *from, const char *to) {
    NkMoveWait wait = {MOVE_WAIT_MS, false};
    return nk_replace_within_utf8(from, to, &wait);
}

int nk_replace_within_utf8(const char *from, const char *to, NkMoveWait *wait) {
    return move_wait(from, to, nk_rename_utf8, wait);
}

int nk_rename_locked_within_utf8(const char *from, const char *to, NkMoveWait *wait) {
    return move_wait(from, to, nk_rename_noreplace_locked_utf8, wait);
}

#if defined(__ANDROID__)
int nk_android_disc_stat(const char *path, struct stat *st) {
    int fd = nk_android_open_disc(path, NULL, -1);
    if (fd < 0) return -1;
    int result = fstat(fd, st);
    close(fd);
    return result;
}
#endif

bool nk_platform_file_exists(const char *path) {
    if (!path || !*path) return false;
    struct stat st;
#if defined(__ANDROID__)
    if (nk_disc_document(path)) return nk_android_disc_stat(path, &st) == 0;
#endif
    if (stat(path, &st) != 0) return false;
    return S_ISREG(st.st_mode);
}

bool nk_platform_dir_exists(const char *path) {
    if (!path || !*path) return false;
    struct stat st;
    if (stat(path, &st) != 0) return false;
    return S_ISDIR(st.st_mode);
}

bool nk_platform_dir_usable(const char *path) {
    return nk_platform_dir_exists(path) &&
           (access(path, R_OK | W_OK | X_OK) == 0 || errno != EACCES);
}

bool nk_platform_path_missing(const char *path) {
    struct stat st;
    if (!path || !*path) return false;
#if defined(__ANDROID__)
    if (nk_disc_document(path)) return !nk_platform_file_exists(path);
#endif
    if (lstat(path, &st) == 0) return false;
    return errno == ENOENT || errno == ENOTDIR;
}

bool nk_platform_available_disk_bytes(const char *path, uint64_t *available) {
    struct statvfs volume;
    if (!path || !available || statvfs(path, &volume) != 0) return false;
    uint64_t block = volume.f_frsize ? volume.f_frsize : volume.f_bsize;
    if (!block) return false;
    uint64_t count = (uint64_t)volume.f_bavail;
    *available = count > UINT64_MAX / block ? UINT64_MAX : count * block;
    return true;
}

/* ---- Keeping the PC awake (#5855) ----

   Both ways below use libraries the system has, by name and only while a request is made or held:
   without them the answer is no. What holds a request ends with this process, so a launcher that
   is killed never leaves the PC awake: on Linux the bus connections and logind's descriptor, on
   macOS the assertion. */
#if !defined(__ANDROID__)
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
void *(*g_nk_platform_test_awake_symbol)(const char *library, const char *name);
int g_nk_platform_test_awake_answer_ms;
#endif

typedef void (*AwakeFn)(void);

/* The function `name` of `library`, or NULL. The library stays loaded, as SDL's own use of it does. */
static AwakeFn awake_symbol(const char *library, const char *name) {
    AwakeFn fn = NULL;
    void *found;
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
    if (g_nk_platform_test_awake_symbol) {
        found = g_nk_platform_test_awake_symbol(library, name);
        memcpy(&fn, &found, sizeof(fn));
        return fn;
    }
#endif
    void *handle = dlopen(library, RTLD_NOW | RTLD_LOCAL);
    if (!handle) return NULL;
    found = dlsym(handle, name);
    memcpy(&fn, &found, sizeof(fn));
    return fn;
}

/* Who asks and why: the desktop can show both in its power menu. */
#define AWAKE_WHO "Nakagawa Recomp"
#define AWAKE_WHY "Building a game"

#if !defined(__APPLE__) || defined(NK_PLAYER_STATE_TEST_SEAMS)
/* libdbus-1, by its public interface: its error struct, and the value types used here. */
#define AWAKE_DBUS "libdbus-1.so.3"
#define AWAKE_STRING ((int)'s')
#define AWAKE_UINT32 ((int)'u')
#define AWAKE_FD ((int)'h')
#define AWAKE_END 0
/* No service that works needs this long: then the next one is asked. */
#define AWAKE_REPLY_MS 1000
/* libdbus waits without end for a bus that takes a connection and says nothing. */
#define AWAKE_ANSWER_MS 10000
/* Where the D-Bus specification has the system bus. */
#define AWAKE_SYSTEM_BUS "unix:path=/var/run/dbus/system_bus_socket"

typedef struct {
    const char *name, *message;
    unsigned dummy1 : 1, dummy2 : 1, dummy3 : 1, dummy4 : 1, dummy5 : 1;
    void *padding1;
} AwakeDbusError;

typedef struct {
    void (*error_init)(AwakeDbusError *);
    void (*error_free)(AwakeDbusError *);
    void *(*open_private)(const char *, AwakeDbusError *);
    uint32_t (*bus_register)(void *, AwakeDbusError *);
    void (*set_exit_on_disconnect)(void *, uint32_t);
    void (*set_change_sigpipe)(uint32_t);
    void (*close)(void *);
    void (*unref)(void *);
    void (*flush)(void *);
    uint32_t (*send)(void *, void *, uint32_t *);
    void *(*send_and_block)(void *, void *, int, AwakeDbusError *);
    void *(*new_call)(const char *, const char *, const char *, const char *);
    void (*set_auto_start)(void *, uint32_t);
    uint32_t (*append)(void *, int, ...);
    uint32_t (*get)(void *, AwakeDbusError *, int, ...);
    void (*message_unref)(void *);
} AwakeDbus;

static bool awake_dbus_load(AwakeDbus *dbus) {
    const struct { const char *name; void *slot; } symbols[] = {
        {"dbus_error_init", &dbus->error_init},
        {"dbus_error_free", &dbus->error_free},
        {"dbus_connection_open_private", &dbus->open_private},
        {"dbus_bus_register", &dbus->bus_register},
        {"dbus_connection_set_exit_on_disconnect", &dbus->set_exit_on_disconnect},
        {"dbus_connection_set_change_sigpipe", &dbus->set_change_sigpipe},
        {"dbus_connection_close", &dbus->close},
        {"dbus_connection_unref", &dbus->unref},
        {"dbus_connection_flush", &dbus->flush},
        {"dbus_connection_send", &dbus->send},
        {"dbus_connection_send_with_reply_and_block", &dbus->send_and_block},
        {"dbus_message_new_method_call", &dbus->new_call},
        {"dbus_message_set_auto_start", &dbus->set_auto_start},
        {"dbus_message_append_args", &dbus->append},
        {"dbus_message_get_args", &dbus->get},
        {"dbus_message_unref", &dbus->message_unref},
    };
    for (size_t i = 0u; i < sizeof(symbols) / sizeof(symbols[0]); ++i) {
        const AwakeFn fn = awake_symbol(AWAKE_DBUS, symbols[i].name);
        if (!fn) return false;
        memcpy(symbols[i].slot, &fn, sizeof(fn));
    }
    return true;
}

/* The desktops' own request, which keeps the PC from sleeping and lets the screen go dark. */
static const struct {
    const char *service, *path, *interface, *take_back;
    bool gnome;
} k_awake_desktops[] = {
    /* GNOME, Cinnamon and MATE; flag 4 is "suspending the session or computer". */
    {"org.gnome.SessionManager", "/org/gnome/SessionManager", "org.gnome.SessionManager",
     "Uninhibit", true},
    /* KDE Plasma and Xfce. */
    {"org.freedesktop.PowerManagement", "/org/freedesktop/PowerManagement/Inhibit",
     "org.freedesktop.PowerManagement.Inhibit", "UnInhibit", false},
};
#define AWAKE_GNOME_SUSPEND 4u

/* The thread that asks, holds the request and gives it back. It runs only while there is something
   to do or to hold, and it alone uses what is above the lock. */
static struct {
    AwakeDbus dbus;
    void *session;     /* the session bus's connection, with the desktop's cookie, or NULL */
    size_t desktop;
    uint32_t cookie;
    int logind;        /* logind's lock, or -1 */
    /* Where the buses are, or "": written before the thread starts. */
    char session_bus[NK_MAX_PATH + 32], system_bus[NK_MAX_PATH + 32];
    /* Under the lock. */
    bool running, wanted, held, refused;
    struct timespec asked;     /* when `wanted` became true */
} s_awake_linux;
static pthread_mutex_t s_awake_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_awake_changed = PTHREAD_COND_INITIALIZER;

static void awake_linux_close(const AwakeDbus *dbus, void *bus) {
    if (!bus) return;
    dbus->close(bus);
    dbus->unref(bus);
}

static bool awake_linux_ask_desktop(const AwakeDbus *dbus, void *bus, size_t desktop,
                                    uint32_t *cookie) {
    const char *who = AWAKE_WHO, *why = AWAKE_WHY;
    const uint32_t no_window = 0u, suspend = AWAKE_GNOME_SUSPEND;
    void *call = dbus->new_call(k_awake_desktops[desktop].service, k_awake_desktops[desktop].path,
                                k_awake_desktops[desktop].interface, "Inhibit");
    void *reply = NULL;
    AwakeDbusError error;
    bool ok = call != NULL;
    dbus->error_init(&error);
    if (ok) {
        /* A desktop that isn't running is not started for this. */
        dbus->set_auto_start(call, 0u);
        ok = k_awake_desktops[desktop].gnome
            ? dbus->append(call, AWAKE_STRING, &who, AWAKE_UINT32, &no_window, AWAKE_STRING, &why,
                           AWAKE_UINT32, &suspend, AWAKE_END)
            : dbus->append(call, AWAKE_STRING, &who, AWAKE_STRING, &why, AWAKE_END);
    }
    if (ok) reply = dbus->send_and_block(bus, call, AWAKE_REPLY_MS, &error);
    ok = reply && dbus->get(reply, &error, AWAKE_UINT32, cookie, AWAKE_END);
    if (reply) dbus->message_unref(reply);
    if (call) dbus->message_unref(call);
    dbus->error_free(&error);
    return ok;
}

/* Whether an address leads to sockets on this PC alone. Other kinds connect over the network (tcp:)
   or start a program (unixexec:, autolaunch:). */
static bool awake_linux_local(const char *address) {
    for (;;) {
        if (strncmp(address, "unix:", 5u) != 0) return false;
        address = strchr(address, ';');
        if (!address) return true;
        ++address;
    }
}

/* A bus's address: the one the session gives, else the usual one, or "" for none that is taken. */
static void awake_linux_address(char *out, size_t size, const char *given, const char *usual) {
    if (!given || !given[0]) given = usual;
    const int n = awake_linux_local(given) ? snprintf(out, size, "%s", given) : -1;
    if (n < 0 || (size_t)n >= size) out[0] = '\0';
}

/* The environment is read where it may change, on the launcher's own thread. */
static void awake_linux_find_buses(void) {
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    char usual[NK_MAX_PATH + 32];
    const int n = runtime && runtime[0] == '/'
        ? snprintf(usual, sizeof(usual), "unix:path=%s/bus", runtime) : -1;
    if (n < 0 || (size_t)n >= sizeof(usual)) usual[0] = '\0';
    awake_linux_address(s_awake_linux.session_bus, sizeof(s_awake_linux.session_bus),
                        getenv("DBUS_SESSION_BUS_ADDRESS"), usual);
    awake_linux_address(s_awake_linux.system_bus, sizeof(s_awake_linux.system_bus),
                        getenv("DBUS_SYSTEM_BUS_ADDRESS"), AWAKE_SYSTEM_BUS);
}

/* A connection of our own to a bus. Only where it is known to be: libdbus alone could start one. */
static void *awake_linux_bus(const AwakeDbus *dbus, const char *address) {
    AwakeDbusError error;
    void *bus;
    if (!address[0]) return NULL;
    dbus->error_init(&error);
    bus = dbus->open_private(address, &error);
    if (bus) dbus->set_exit_on_disconnect(bus, 0u);
    if (bus && !dbus->bus_register(bus, &error)) {
        awake_linux_close(dbus, bus);
        bus = NULL;
    }
    dbus->error_free(&error);
    return bus;
}

/* logind's "idle" lock, for a session without such a desktop. Not first: Plasma also keeps the
   screen on for it. Not "sleep": that would refuse a person's own Sleep. */
static int awake_linux_ask_logind(const AwakeDbus *dbus) {
    const char *what = "idle", *who = AWAKE_WHO, *why = AWAKE_WHY, *mode = "block";
    void *call = NULL, *reply = NULL, *bus;
    AwakeDbusError error;
    int fd = -1;
    dbus->error_init(&error);
    bus = awake_linux_bus(dbus, s_awake_linux.system_bus);
    if (bus) {
        call = dbus->new_call("org.freedesktop.login1", "/org/freedesktop/login1",
                              "org.freedesktop.login1.Manager", "Inhibit");
    }
    if (call) {
        dbus->set_auto_start(call, 0u);
        if (dbus->append(call, AWAKE_STRING, &what, AWAKE_STRING, &who, AWAKE_STRING, &why,
                         AWAKE_STRING, &mode, AWAKE_END))
            reply = dbus->send_and_block(bus, call, AWAKE_REPLY_MS, &error);
    }
    if (reply && !dbus->get(reply, &error, AWAKE_FD, &fd, AWAKE_END)) fd = -1;
    if (reply) dbus->message_unref(reply);
    if (call) dbus->message_unref(call);
    awake_linux_close(dbus, bus);
    dbus->error_free(&error);
    /* No build process may inherit it: the lock lasts as long as its last copy. */
    if (fd >= 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        (void)close(fd);
        fd = -1;
    }
    return fd;
}

static bool awake_linux_ask(void) {
    const AwakeDbus *dbus = &s_awake_linux.dbus;
    s_awake_linux.logind = -1;
    s_awake_linux.session = awake_linux_bus(dbus, s_awake_linux.session_bus);
    for (size_t i = 0u; s_awake_linux.session &&
                        i < sizeof(k_awake_desktops) / sizeof(k_awake_desktops[0]); ++i) {
        s_awake_linux.desktop = i;
        if (awake_linux_ask_desktop(dbus, s_awake_linux.session, i, &s_awake_linux.cookie))
            return true;
    }
    awake_linux_close(dbus, s_awake_linux.session);
    s_awake_linux.session = NULL;
    s_awake_linux.logind = awake_linux_ask_logind(dbus);
    return s_awake_linux.logind >= 0;
}

/* The desktop is told, and the connection it was asked on is closed, which ends the request even
   when it does not listen. */
static void awake_linux_give_back(void) {
    const AwakeDbus *dbus = &s_awake_linux.dbus;
    if (s_awake_linux.session) {
        const size_t i = s_awake_linux.desktop;
        void *call = dbus->new_call(k_awake_desktops[i].service, k_awake_desktops[i].path,
                                    k_awake_desktops[i].interface, k_awake_desktops[i].take_back);
        if (call) {
            dbus->set_auto_start(call, 0u);
            if (dbus->append(call, AWAKE_UINT32, &s_awake_linux.cookie, AWAKE_END) &&
                dbus->send(s_awake_linux.session, call, NULL))
                dbus->flush(s_awake_linux.session);
            dbus->message_unref(call);
        }
        awake_linux_close(dbus, s_awake_linux.session);
        s_awake_linux.session = NULL;
    }
    if (s_awake_linux.logind >= 0) (void)close(s_awake_linux.logind);
    s_awake_linux.logind = -1;
}

/* Does what is wanted now, whatever was wanted when it began: an answer that comes after the build
   ended is given back at once, and one that a second build waits for is kept for it. */
static void *awake_linux_thread(void *unused) {
    (void)unused;
    pthread_mutex_lock(&s_awake_lock);
    while (s_awake_linux.wanted || s_awake_linux.held) {
        if (s_awake_linux.wanted && s_awake_linux.held) {
            pthread_cond_wait(&s_awake_changed, &s_awake_lock);
        } else if (s_awake_linux.held) {
            s_awake_linux.held = false;
            pthread_mutex_unlock(&s_awake_lock);
            awake_linux_give_back();
            pthread_mutex_lock(&s_awake_lock);
        } else {
            pthread_mutex_unlock(&s_awake_lock);
            const bool held = awake_linux_ask();
            pthread_mutex_lock(&s_awake_lock);
            s_awake_linux.held = held;
            if (!held) {
                s_awake_linux.refused = s_awake_linux.wanted;
                s_awake_linux.wanted = false;
            }
        }
    }
    s_awake_linux.running = false;
    pthread_mutex_unlock(&s_awake_lock);
    return NULL;
}

/* Under the lock. False when there is no libdbus or no thread. */
static bool awake_linux_start(void) {
    pthread_t thread;
    if (!awake_dbus_load(&s_awake_linux.dbus)) return false;
    s_awake_linux.dbus.set_change_sigpipe(0u);
    awake_linux_find_buses();
    if (pthread_create(&thread, NULL, awake_linux_thread, NULL) != 0) return false;
    (void)pthread_detach(thread);
    return true;
}

static bool awake_linux_too_long(void) {
    int limit_ms = AWAKE_ANSWER_MS;
    struct timespec now;
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
    if (g_nk_platform_test_awake_answer_ms > 0) limit_ms = g_nk_platform_test_awake_answer_ms;
#endif
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return false;
    return (int64_t)(now.tv_sec - s_awake_linux.asked.tv_sec) * 1000 +
           (now.tv_nsec - s_awake_linux.asked.tv_nsec) / 1000000 >= limit_ms;
}

static NkAwake awake_linux(bool on) {
    NkAwake answer = NK_AWAKE_NO;
    pthread_mutex_lock(&s_awake_lock);
    if (on && !s_awake_linux.refused) {
        if (!s_awake_linux.wanted) (void)clock_gettime(CLOCK_MONOTONIC, &s_awake_linux.asked);
        s_awake_linux.wanted = true;
        if (!s_awake_linux.running) s_awake_linux.running = awake_linux_start();
        if (s_awake_linux.held) answer = NK_AWAKE_YES;
        else if (s_awake_linux.running && !awake_linux_too_long()) answer = NK_AWAKE_ASKING;
    }
    /* A no was told, or the request is over: the next one is new. */
    s_awake_linux.refused = false;
    if (answer == NK_AWAKE_NO) s_awake_linux.wanted = false;
    pthread_cond_signal(&s_awake_changed);
    pthread_mutex_unlock(&s_awake_lock);
    return answer;
}
#endif

#if defined(__APPLE__) || defined(NK_PLAYER_STATE_TEST_SEAMS)
#define AWAKE_CORE_FOUNDATION "/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation"
#define AWAKE_IOKIT "/System/Library/Frameworks/IOKit.framework/IOKit"
#define AWAKE_MAC_LEVEL_ON 255u        /* kIOPMAssertionLevelOn */
#define AWAKE_MAC_UTF8 0x08000100u     /* kCFStringEncodingUTF8 */

/* An assertion against idle sleep of the system; the display may still sleep. */
static NkAwake awake_mac(bool on) {
    static uint32_t held_id;
    static bool held;
    const void *(*make_string)(const void *, const char *, uint32_t);
    void (*release)(const void *);
    int (*create)(const void *, uint32_t, const void *, uint32_t *);
    int (*give_back)(uint32_t);
    AwakeFn fn[4];
    if (on == held) return held ? NK_AWAKE_YES : NK_AWAKE_NO;
    fn[0] = awake_symbol(AWAKE_CORE_FOUNDATION, "CFStringCreateWithCString");
    fn[1] = awake_symbol(AWAKE_CORE_FOUNDATION, "CFRelease");
    fn[2] = awake_symbol(AWAKE_IOKIT, "IOPMAssertionCreateWithName");
    fn[3] = awake_symbol(AWAKE_IOKIT, "IOPMAssertionRelease");
    if (!fn[0] || !fn[1] || !fn[2] || !fn[3]) return NK_AWAKE_NO;
    memcpy(&make_string, &fn[0], sizeof(fn[0]));
    memcpy(&release, &fn[1], sizeof(fn[1]));
    memcpy(&create, &fn[2], sizeof(fn[2]));
    memcpy(&give_back, &fn[3], sizeof(fn[3]));
    if (!on) {
        held = false;
        return give_back(held_id) == 0 ? NK_AWAKE_NO : NK_AWAKE_YES;
    }
    const void *type = make_string(NULL, "PreventUserIdleSystemSleep", AWAKE_MAC_UTF8);
    const void *name = make_string(NULL, AWAKE_WHO ": " AWAKE_WHY, AWAKE_MAC_UTF8);
    held = type && name && create(type, AWAKE_MAC_LEVEL_ON, name, &held_id) == 0;
    if (type) release(type);
    if (name) release(name);
    return held ? NK_AWAKE_YES : NK_AWAKE_NO;
}
#endif

#if defined(NK_PLAYER_STATE_TEST_SEAMS)
NkAwake nk_platform_test_keep_awake(bool mac, bool on) {
    return mac ? awake_mac(on) : awake_linux(on);
}

bool nk_platform_test_awake_busy(void) {
    pthread_mutex_lock(&s_awake_lock);
    const bool busy = s_awake_linux.running;
    pthread_mutex_unlock(&s_awake_lock);
    return busy;
}
#endif
#endif

NkAwake nk_platform_keep_awake(bool on) {
#if defined(__ANDROID__)
    return on ? NK_AWAKE_YES : NK_AWAKE_NO;   /* BuildService holds the wake lock (player_host_build_state) */
#elif defined(__APPLE__)
    return awake_mac(on);
#else
    return awake_linux(on);
#endif
}

static NkEntryKind inspect_entry_posix(const char *path, uint64_t *size, bool follow) {
    struct stat st;
    if (!path || !*path || !size) return NK_ENTRY_UNKNOWN;
    if ((follow ? stat(path, &st) : lstat(path, &st)) != 0)
        return errno == ENOENT || errno == ENOTDIR ? NK_ENTRY_MISSING : NK_ENTRY_UNKNOWN;
    if (S_ISDIR(st.st_mode)) return NK_ENTRY_DIRECTORY;
    if (!S_ISREG(st.st_mode)) return NK_ENTRY_OTHER;
    *size = (uint64_t)st.st_size;
    return NK_ENTRY_FILE;
}

NkEntryKind nk_platform_inspect_entry(const char *path, uint64_t *size) {
    return inspect_entry_posix(path, size, false);
}

NkEntryKind nk_platform_inspect_target(const char *path, uint64_t *size) {
    return inspect_entry_posix(path, size, true);
}

typedef struct {
    NkRemoveStepFn step;
    void *ctx;
} RemoveSteps;

static bool remove_stepped(const RemoveSteps *steps) {
    return !steps->step || steps->step(steps->ctx);
}

static bool remove_tree_posix(const char *path, const RemoveSteps *steps) {
    /* unlink() removes a file or symlink as itself and fails on a directory. */
    if (unlink(path) == 0) return remove_stepped(steps);
    if (errno == ENOENT || errno == ENOTDIR) return true;
    if (errno != EISDIR && errno != EPERM) return false;
    /* O_NOFOLLOW refuses a symlink swapped in for the directory. */
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd < 0) return errno == ENOENT;
    DIR *dir = fdopendir(fd);
    if (!dir) {
        close(fd);
        return false;
    }
    struct dirent *ent;
    bool ok = true;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char child[4096];
        int n = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (n < 0 || (size_t)n >= sizeof(child) || !remove_tree_posix(child, steps)) {
            ok = false;
            break;
        }
    }
    closedir(dir);
    if (!ok) return false;
    if (rmdir(path) == 0) return remove_stepped(steps);
    return errno == ENOENT;
}

/* Runs fn on path, or with skip_child set on each top-level child but that one. */
static bool tree_walk_top(const char *path, const char *skip_child,
                          bool (*fn)(const char *, void *), void *ctx, bool *kept) {
    if (!path || !*path) return false;
    if (kept) *kept = false;
    struct stat st;
    if (!skip_child || lstat(path, &st) != 0 || !S_ISDIR(st.st_mode)) return fn(path, ctx);
    DIR *dir = opendir(path);
    if (!dir) return false;
    struct dirent *ent;
    bool ok = true;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (strcmp(ent->d_name, skip_child) == 0) {
            if (kept) *kept = true;
            continue;
        }
        char child[4096];
        int n = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (n < 0 || (size_t)n >= sizeof(child) || !fn(child, ctx)) {
            ok = false;
            break;
        }
    }
    closedir(dir);
    return ok;
}

static bool remove_tree_child(const char *path, void *ctx) {
    return remove_tree_posix(path, (const RemoveSteps *)ctx);
}

/* One walk of nk_platform_tree_tally: the folder it is in, one path cut back
   after each level. */
typedef struct {
    NkTreeTally *tally;
    char path[4096];
    size_t top_length;
    const char *skip_child;
    uint32_t walk;
    bool ok;
} TreeTallyWalk;

/* A sum past 64 bits fails the walk: every total made of these names then fits too. */
static bool tree_tally_add(NkTreeTally *tally, const NkTreeName *name) {
    if (tally->stop && tally->stop(tally->stop_ctx)) return false;
    if (name->bytes > UINT64_MAX - tally->name_bytes) return false;
    if (tally->count == tally->capacity) {
        size_t capacity = tally->capacity ? tally->capacity * 2u : 256u;
        NkTreeName *grown = (NkTreeName *)realloc(tally->names, capacity * sizeof(*grown));
        if (!grown) return false;
        tally->names = grown;
        tally->capacity = capacity;
    }
    tally->names[tally->count++] = *name;
    tally->name_bytes += name->bytes;
    return true;
}

/* An entry the listing cannot size adds no bytes. */
static bool tree_tally_skipped(const char *name, void *ctx) {
    (void)name;
    ((TreeTallyWalk *)ctx)->tally->unsized++;
    return true;
}

static bool tree_tally_entry(const NkDirSizedEntry *entry, void *ctx) {
    TreeTallyWalk *w = (TreeTallyWalk *)ctx;
    size_t length = strlen(w->path);
    int n;
    if (entry->kind == NK_DIR_ENTRY_LINK ||
        (length == w->top_length && w->skip_child && strcmp(entry->name, w->skip_child) == 0))
        return true;
    if (entry->kind == NK_DIR_ENTRY_FILE) {
        NkTreeName name = {entry->volume, entry->id_high, entry->id_low, entry->bytes,
                           entry->links, w->walk};
        w->ok = tree_tally_add(w->tally, &name);
        return w->ok;
    }
    n = snprintf(w->path + length, sizeof(w->path) - length, "/%s", entry->name);
    w->ok = n > 0 && (size_t)n < sizeof(w->path) - length &&
            nk_platform_list_dir_sized(w->path, tree_tally_entry, tree_tally_skipped, w) && w->ok;
    w->path[length] = '\0';
    return w->ok;
}

bool nk_platform_tree_tally(NkTreeTally *tally, const char *path, const char *skip_child,
                            uint32_t walk) {
    uint64_t size = 0u;
    NkEntryKind kind;
    size_t count, unsized;
    uint64_t name_bytes;
    bool ok;
    if (!tally || !path || !*path || walk >= 32u) return false;
    count = tally->count;
    unsized = tally->unsized;
    name_bytes = tally->name_bytes;
    kind = nk_platform_inspect_entry(path, &size);
    if (kind == NK_ENTRY_FILE) {
        NkTreeName name = {0u, 0u, 0u, size, 0u, walk};
        struct stat st;
        if (tally->want_links && lstat(path, &st) == 0) {
            name.volume = (uint64_t)st.st_dev;
            name.id_low = (uint64_t)st.st_ino;
            name.links = st.st_nlink > UINT32_MAX ? UINT32_MAX : (uint32_t)st.st_nlink;
        }
        ok = tree_tally_add(tally, &name);
    } else if (kind == NK_ENTRY_DIRECTORY) {
        TreeTallyWalk w;
        int n = snprintf(w.path, sizeof(w.path), "%s", path);
        w.tally = tally;
        w.top_length = n > 0 ? (size_t)n : 0u;
        w.skip_child = skip_child;
        w.walk = walk;
        w.ok = true;
        ok = n > 0 && (size_t)n < sizeof(w.path) &&
             nk_platform_list_dir_sized(w.path, tree_tally_entry, tree_tally_skipped, &w) && w.ok;
    } else {
        ok = kind != NK_ENTRY_UNKNOWN;
    }
    if (!ok) {
        tally->count = count;
        tally->unsized = unsized;
        tally->name_bytes = name_bytes;
    }
    return ok;
}

static bool tree_name_identified(const NkTreeName *name) {
    return (name->volume | name->id_high | name->id_low) != 0u;
}

static int tree_name_order(const void *a, const void *b) {
    const NkTreeName *x = (const NkTreeName *)a, *y = (const NkTreeName *)b;
    if (x->volume != y->volume) return x->volume < y->volume ? -1 : 1;
    if (x->id_high != y->id_high) return x->id_high < y->id_high ? -1 : 1;
    if (x->id_low != y->id_low) return x->id_low < y->id_low ? -1 : 1;
    return 0;
}

/* The names of one file sort next to each other. A name with no identity is a
   file of its own. */
void nk_platform_tree_tally_files(NkTreeTally *tally, NkTreeFileFn fn, void *ctx) {
    if (!tally || !fn) return;
    if (tally->count > 1u) qsort(tally->names, tally->count, sizeof(*tally->names), tree_name_order);
    for (size_t i = 0u; i < tally->count;) {
        const NkTreeName *file = &tally->names[i];
        uint32_t walks = 0u, names = 0u, links = 0u;
        do {
            walks |= 1u << tally->names[i].walk;
            if (tally->names[i].links > links) links = tally->names[i].links;
            ++names;
            ++i;
        } while (i < tally->count && tree_name_identified(file) &&
                 tree_name_order(file, &tally->names[i]) == 0);
        fn(file->bytes, walks, links == 0u || names >= links, ctx);
    }
}

void nk_platform_tree_tally_free(NkTreeTally *tally) {
    if (!tally) return;
    free(tally->names);
    memset(tally, 0, sizeof(*tally));
}

static void tree_size_file(uint64_t bytes, uint32_t walks, bool every_name, void *ctx) {
    (void)walks;
    (void)every_name;
    *(uint64_t *)ctx += bytes;
}

bool nk_platform_tree_size(const char *path, const char *skip_child, uint64_t *out_bytes) {
    NkTreeTally tally;
    bool ok;
    if (!out_bytes) return false;
    *out_bytes = 0;
    memset(&tally, 0, sizeof(tally));
    ok = nk_platform_tree_tally(&tally, path, skip_child, 0u);
    if (ok) nk_platform_tree_tally_files(&tally, tree_size_file, out_bytes);
    nk_platform_tree_tally_free(&tally);
    return ok;
}

bool nk_platform_remove_tree_steps(const char *path, const char *skip_child,
                                   NkRemoveStepFn step, void *ctx) {
    RemoveSteps steps = {step, ctx};
    bool kept = false;
    if (!tree_walk_top(path, skip_child, remove_tree_child, &steps, &kept)) return false;
    if (!skip_child || kept) return true;
    return remove_tree_posix(path, &steps);
}

bool nk_platform_remove_tree(const char *path, const char *skip_child) {
    return nk_platform_remove_tree_steps(path, skip_child, NULL, NULL);
}

bool nk_platform_remove_empty_dir(const char *path) {
    /* rmdir refuses a directory that holds anything, and a symlink (ENOTDIR). */
    return path && *path && rmdir(path) == 0;
}

#if defined(NK_PLAYER_STATE_TEST_SEAMS)
static char s_test_broken_listing[256];

void nk_platform_test_break_listing(const char *folder_name) {
    snprintf(s_test_broken_listing, sizeof(s_test_broken_listing), "%s",
             folder_name ? folder_name : "");
}

static bool test_listing_breaks(const char *dir, size_t listed) {
    const char *name = strrchr(dir, '/');
    return listed && s_test_broken_listing[0] && name && !strcmp(name + 1, s_test_broken_listing);
}
#endif

/* The next entry but "." and "..", or NULL: at the end with errno 0, or with the read error. */
static struct dirent *listing_next(DIR *handle, const char *dir, size_t *listed) {
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
    if (test_listing_breaks(dir, *listed)) {
        errno = EIO;
        return NULL;
    }
#else
    (void)dir;
#endif
    struct dirent *item;
    do {
        errno = 0;
        item = readdir(handle);
    } while (item && (strcmp(item->d_name, ".") == 0 || strcmp(item->d_name, "..") == 0));
    if (item) ++*listed;
    return item;
}

bool nk_platform_list_files(const char *dir, NkDirFileFn fn, void *ctx) {
    if (!dir || !*dir || !fn) return false;
    DIR *handle = opendir(dir);
    if (!handle) return false;
    size_t listed = 0u;
    bool complete = true;
    struct dirent *item;
    /* A name that starts with a dot is listed, as the Win32 backend lists it. */
    while ((item = listing_next(handle, dir, &listed)) != NULL) {
        char path[4096];
        int written = snprintf(path, sizeof(path), "%s/%s", dir, item->d_name);
        struct stat st;
        if (written < 0 || (size_t)written >= sizeof(path) || lstat(path, &st) != 0) {
            complete = false;
            continue;
        }
        if (!S_ISREG(st.st_mode)) continue;
        if (!fn(item->d_name, ctx)) break;
    }
    const bool whole = item || errno == 0;
    closedir(handle);
    return complete && whole;
}

/* Count or report skipped entries only for strict walks. */
static bool posix_list_dir(const char *dir, NkDirEntryFn fn, void *ctx, size_t *skipped,
                          NkDirFileFn skipped_name) {
    if (!dir || !*dir || !fn) return false;
    if (skipped) *skipped = 0;
    DIR *handle = opendir(dir);
    if (!handle) return false;
    bool ok = true;
    size_t listed = 0u;
    for (;;) {
        struct dirent *item = listing_next(handle, dir, &listed);
        if (!item) {
            if ((skipped || skipped_name) && errno != 0) ok = false;
            break;
        }
        char path[4096];
        int written = snprintf(path, sizeof(path), "%s/%s", dir, item->d_name);
        struct stat st;
        /* lstat: a symlink is neither a file nor a directory here. */
        if (written < 0 || (size_t)written >= sizeof(path) || lstat(path, &st) != 0 ||
            (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode))) {
            if (skipped) ++*skipped;
            if (skipped_name && !skipped_name(item->d_name, ctx)) break;
            continue;
        }
        if (!fn(item->d_name, S_ISDIR(st.st_mode), ctx)) break;
    }
    closedir(handle);
    return ok;
}

bool nk_platform_list_dir(const char *dir, NkDirEntryFn fn, void *ctx) {
    return posix_list_dir(dir, fn, ctx, NULL, NULL);
}

bool nk_platform_list_dir_counted(const char *dir, NkDirEntryFn fn, void *ctx,
                                  size_t *skipped) {
    size_t none = 0;
    return posix_list_dir(dir, fn, ctx, skipped ? skipped : &none, NULL);
}

bool nk_platform_list_dir_report_skipped(const char *dir, NkDirEntryFn fn,
                                        NkDirFileFn skipped_name, void *ctx) {
    return skipped_name && posix_list_dir(dir, fn, ctx, NULL, skipped_name);
}

static uint64_t listing_stamp(const struct timespec *at) {
    return (uint64_t)at->tv_sec * 1000000000u + (uint64_t)at->tv_nsec;
}

/* The lstat the listing makes for each entry also gives its size, identity and times. */
bool nk_platform_list_dir_sized(const char *dir, NkDirSizedFn fn, NkDirFileFn skipped_name,
                                void *ctx) {
    if (!dir || !*dir || !fn || !skipped_name) return false;
    DIR *handle = opendir(dir);
    if (!handle) return false;
    bool ok = true;
    size_t listed = 0u;
    for (;;) {
        struct dirent *item = listing_next(handle, dir, &listed);
        if (!item) {
            if (errno != 0) ok = false;
            break;
        }
        char path[4096];
        struct stat st;
        NkDirSizedEntry entry;
        int written = snprintf(path, sizeof(path), "%s/%s", dir, item->d_name);
        bool sized = written >= 0 && (size_t)written < sizeof(path) && lstat(path, &st) == 0;
        memset(&entry, 0, sizeof(entry));
        entry.name = item->d_name;
        if (sized && S_ISREG(st.st_mode)) {
            entry.kind = NK_DIR_ENTRY_FILE;
            entry.bytes = st.st_size > 0 ? (uint64_t)st.st_size : 0u;
            entry.volume = (uint64_t)st.st_dev;
            entry.id_low = (uint64_t)st.st_ino;
            entry.links = st.st_nlink > UINT32_MAX ? UINT32_MAX : (uint32_t)st.st_nlink;
#if defined(__APPLE__)
            entry.written = listing_stamp(&st.st_mtimespec);
            entry.changed = listing_stamp(&st.st_ctimespec);
#else
            entry.written = listing_stamp(&st.st_mtim);
            entry.changed = listing_stamp(&st.st_ctim);
#endif
        } else if (sized && S_ISDIR(st.st_mode)) {
            entry.kind = NK_DIR_ENTRY_DIR;
        } else if (sized && S_ISLNK(st.st_mode)) {
            entry.kind = NK_DIR_ENTRY_LINK;
            entry.bytes = st.st_size > 0 ? (uint64_t)st.st_size : 0u;
        } else {
            sized = false;
        }
        if (!(sized ? fn(&entry, ctx) : skipped_name(item->d_name, ctx))) break;
    }
    closedir(handle);
    return ok;
}

bool nk_platform_sync_file(FILE *f) {
    /* A flush that failed before this one emptied the buffer, so only ferror still knows of it. */
    if (!f || fflush(f) != 0 || ferror(f)) return false;
    int fd = fileno(f);
    if (fd < 0) return false;
#if defined(__APPLE__)
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    if (fcntl(fd, F_FULLFSYNC) == 0) return true;
    /* Some non-Apple filesystems (e.g. FAT32/exFAT, SMB/NFS, RAM disks) return
     * ENOTSUP, EINVAL, or ENOTTY for F_FULLFSYNC; fall back to fsync there. */
    if (errno == ENOTSUP || errno == EINVAL || errno == ENOTTY) return fsync(fd) == 0;
    return false;
#else
    return fsync(fd) == 0;
#endif
}

bool nk_platform_random_bytes(void *out, size_t n) {
    if (!out && n) return false;
    if (n == 0) return true;
    FILE *f = fopen("/dev/urandom", "rb");
    if (!f) return false;
    const size_t got = fread(out, 1u, n, f);
    fclose(f);
    return got == n;
}

#if defined(NK_SAVES_TEST_SEAMS)
int g_nk_platform_test_sync_dir_errno;   /* what the sync of a folder fails with; 0 leaves it alone */
#endif

/* A drive with no way to sync a folder says so with one of these; anything else is a failure. */
static bool sync_dir_unsupported(int error) {
    return error == EINVAL || error == ENOSYS || error == ENOTSUP || error == EOPNOTSUPP;
}

bool nk_platform_sync_dir(const char *dir) {
    if (!dir || !*dir) return false;
    int fd = open(dir, O_RDONLY);
    if (fd < 0) return false;
    struct stat st;
    bool ok = fstat(fd, &st) == 0 && S_ISDIR(st.st_mode);
    int error = ok && fsync(fd) != 0 ? errno : 0;
#if defined(NK_SAVES_TEST_SEAMS)
    if (ok && g_nk_platform_test_sync_dir_errno) error = g_nk_platform_test_sync_dir_errno;
#endif
    if (error && !sync_dir_unsupported(error)) ok = false;
    close(fd);
    return ok;
}

/* Call fn for each folder directly inside dir (not following a link to a non-folder); with
 * nested, also for each folder inside those. Returns false once fn has asked to stop. */
static bool posix_list_mount_folders(const char *dir, bool nested, NkDirFileFn fn, void *ctx) {
    DIR *handle = opendir(dir);
    if (!handle) return true;
    bool keep = true;
    struct dirent *item;
    while (keep && (item = readdir(handle)) != NULL) {
        if (item->d_name[0] == '.') continue;
        char path[4096];
        int written = snprintf(path, sizeof(path), "%s/%s", dir, item->d_name);
        if (written < 0 || (size_t)written >= sizeof(path)) continue;
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        keep = fn(path, ctx);
        if (keep && nested) keep = posix_list_mount_folders(path, false, fn, ctx);
    }
    closedir(handle);
    return keep;
}

void nk_platform_list_drive_roots(NkDirFileFn fn, void *ctx) {
    if (!fn) return;
#if defined(__APPLE__)
    (void)posix_list_mount_folders("/Volumes", false, fn, ctx);
#else
    /* /media/<label> and /media/<user>/<label>, /run/media/<user>/<label>, /mnt/<label>. */
    if (!posix_list_mount_folders("/media", true, fn, ctx)) return;
    if (!posix_list_mount_folders("/run/media", true, fn, ctx)) return;
    (void)posix_list_mount_folders("/mnt", false, fn, ctx);
#endif
}

int64_t nk_platform_get_file_size(const char *path) {
    if (!path) return -1;
    struct stat st;
#if defined(__ANDROID__)
    if (nk_disc_document(path)) return nk_android_disc_stat(path, &st) == 0 ? st.st_size : -1;
#endif
    if (stat(path, &st) != 0) return -1;
    return (int64_t)st.st_size;
}

bool nk_platform_mkdir_p(const char *dir_path) {
    if (!dir_path || !*dir_path) return false;
    char tmp[1024];
    size_t len = strlen(dir_path);
    if (len >= sizeof(tmp)) {
        errno = ENAMETOOLONG;
        return false;
    }
    memcpy(tmp, dir_path, len + 1);

    /* The first missing folder that could not be made is why the rest could not. */
    int cause = 0;
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST && cause == 0) {
                int failed = errno;
                if (!nk_platform_dir_exists(tmp)) cause = failed;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && cause == 0) cause = errno;
    if (nk_platform_dir_exists(dir_path)) return true;
    if (cause != 0) errno = cause;
    return false;
}

bool nk_platform_mkdir_p_private(const char *dir_path) {
    if (!dir_path || !*dir_path) return false;
    char tmp[1024];
    size_t len = strlen(dir_path);
    if (len >= sizeof(tmp)) return false;
    memcpy(tmp, dir_path, len + 1);

    /* Only newly-created components are made private. Existing ancestors can
       be shared application or system directories (for example /home or
       /tmp); changing their mode here would be an unrelated permission
       mutation. An ancestor that already exists may be a symlink the system
       or the user set up (/home -> var/home on Fedora Silverblue, /tmp and
       /var -> private/... on macOS, a data folder on another disk), so stat()
       follows it. The final component, and any component this call created,
       goes through lstat(): a symlink there does not satisfy the directory
       check, so it cannot redirect later writes outside the intended tree. */
    for (char *p = tmp + 1;; p++) {
        if (*p != '/' && *p != '\0') continue;
        char saved = *p;
        *p = '\0';
        if (tmp[0] != '\0') {
            bool created = mkdir(tmp, 0700) == 0;
            if (!created && errno != EEXIST) {
                *p = saved;
                return false;
            }
            struct stat st;
            int got = (created || saved == '\0') ? lstat(tmp, &st) : stat(tmp, &st);
            if (got != 0 || !S_ISDIR(st.st_mode)) {
                *p = saved;
                return false;
            }
        }
        *p = saved;
        if (saved == '\0') break;
    }
    return true;
}

int nk_platform_mkdir_exclusive_private(const char *dir_path) {
    if (!dir_path || !*dir_path) return -1;
    if (mkdir(dir_path, 0700) == 0) return 0;
    return errno == EEXIST ? 1 : -1;
}

FILE *nk_platform_fopen_private(const char *path, const char *mode) {
    if (!path || !mode || mode[0] != 'w' || strchr(mode, '+') != NULL) return NULL;
    bool exclusive = strchr(mode, 'x') != NULL;
    int flags = O_WRONLY | O_CREAT | (exclusive ? O_EXCL : O_TRUNC);
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    int fd = open(path, flags, 0600);
    if (fd < 0) return NULL;
    /* The descriptor already carries O_EXCL, so fdopen gets the mode without its 'x'. */
    FILE *file = fdopen(fd, "wb");
    if (!file) close(fd);
    return file;
}

bool nk_platform_os_description(char *out, size_t out_size) {
    if (!out || out_size == 0u) return false;
    out[0] = '\0';
    struct utsname name;
    if (uname(&name) != 0 || !name.sysname[0]) return false;
    const int written = snprintf(out, out_size, "%s %s", name.sysname, name.release);
    if (written <= 0 || (size_t)written >= out_size) {
        out[0] = '\0';
        return false;
    }
    /* A User-Agent comment holds no parentheses or control bytes; anything else becomes '_'. */
    for (char *c = out; *c; ++c) {
        if (*c < 0x20 || *c > 0x7e || *c == '(' || *c == ')') *c = '_';
    }
    return true;
}

bool nk_platform_credential_store_available(void) {
    return false;
}

bool nk_platform_credential_read(const char *target, char *username, size_t username_size,
                                char *secret, size_t secret_size) {
    (void)target;
    if (username && username_size) username[0] = '\0';
    if (secret && secret_size) secret[0] = '\0';
    return false;
}

bool nk_platform_credential_write(const char *target, const char *username, const char *secret) {
    (void)target;
    (void)username;
    (void)secret;
    return false;
}

bool nk_platform_credential_delete(const char *target) {
    (void)target;
    return false;
}

bool nk_platform_guest_memory_channel_create(NkGuestMemoryChannel *channel,
                                             const char *name, size_t arena_size) {
    (void)name;
    (void)arena_size;
    if (channel) memset(channel, 0, sizeof(*channel));
    return false;
}

bool nk_platform_guest_memory_channel_open(NkGuestMemoryChannel *channel,
                                           const char *name, size_t arena_size) {
    (void)name;
    (void)arena_size;
    if (channel) memset(channel, 0, sizeof(*channel));
    return false;
}

int nk_platform_guest_memory_channel_wait_frame(NkGuestMemoryChannel *channel) {
    (void)channel;
    return -1;
}

bool nk_platform_guest_memory_channel_ack_frame(NkGuestMemoryChannel *channel) {
    (void)channel;
    return false;
}

bool nk_platform_guest_memory_channel_serve(NkGuestMemoryChannel *channel,
                                            void (*frame)(void *context), void *context) {
    (void)channel;
    (void)frame;
    (void)context;
    return false;
}

int nk_platform_guest_memory_channel_serving(NkGuestMemoryChannel *channel) {
    (void)channel;
    return 0;
}

bool nk_platform_guest_memory_channel_runtime_attached(const NkGuestMemoryChannel *channel) {
    (void)channel;
    return false;
}

bool nk_platform_guest_memory_channel_sync_vblank(NkGuestMemoryChannel *channel) {
    (void)channel;
    return false;
}

void nk_platform_guest_memory_channel_stop(NkGuestMemoryChannel *channel) {
    (void)channel;
}

void nk_platform_guest_memory_channel_close(NkGuestMemoryChannel *channel) {
    if (channel) memset(channel, 0, sizeof(*channel));
}

bool nk_platform_guest_memory_channel_notify(NkGuestMemoryChannel *channel, const char *text) {
    (void)channel;
    (void)text;
    return false;
}

bool nk_platform_guest_memory_channel_read_notification(NkGuestMemoryChannel *channel,
                                                        uint32_t *seen_sequence,
                                                        char *text, size_t text_size) {
    (void)channel;
    if (seen_sequence) *seen_sequence = 0u;
    if (text && text_size) text[0] = '\0';
    return false;
}

static long long posix_elapsed_ms(const struct timespec *start) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)(now.tv_sec - start->tv_sec) * 1000LL +
           (now.tv_nsec - start->tv_nsec) / 1000000L;
}

bool nk_platform_file_lock_acquire(NkFileLock *lock, const char *path, unsigned timeout_ms) {
    if (!lock) return false;
    memset(lock, 0, sizeof(*lock));
    lock->fd = -1;
    lock->failure = NK_FILE_LOCK_IO;
    if (!path || !*path) return false;
    int flags = O_RDWR | O_CREAT;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    /* A holder may unlink the file before it releases it: a lock taken on a file that is no
       longer the one the name opens is dropped and the name opened again, so two holders
       never lock two different files of one name. */
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    int fd = -1;
    for (;;) {
        if (fd < 0) {
            fd = open(path, flags, 0600);
            if (fd < 0) return false;
        }
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
            struct stat held;
            struct stat named;
            if (fstat(fd, &held) == 0 &&
                (held.st_nlink == 0 || stat(path, &named) != 0 ||
                 named.st_dev != held.st_dev || named.st_ino != held.st_ino)) {
                flock(fd, LOCK_UN);
                close(fd);
                fd = -1;
                /* Another holder removed or replaced the file while this one waited: the lock
                   was in use for the whole wait, not a file that cannot be locked. */
                if (posix_elapsed_ms(&start) >= (long long)timeout_ms) {
                    lock->failure = NK_FILE_LOCK_HELD;
                    return false;
                }
                continue;
            }
            break;
        }
        int error = errno;
        if (error == EINTR) continue;
        if (error != EWOULDBLOCK || posix_elapsed_ms(&start) >= (long long)timeout_ms) {
            close(fd);
            if (error == EWOULDBLOCK) lock->failure = NK_FILE_LOCK_HELD;
            return false;
        }
        struct timespec pause = {0, 50L * 1000000L};
        nanosleep(&pause, NULL);
    }
    lock->fd = fd;
    lock->held = true;
    lock->failure = NK_FILE_LOCK_OK;
    return true;
}

bool nk_platform_file_lock_probe_existing(const char *path, NkFileLockFailure *failure) {
    NkFileLockFailure unused;
    if (!failure) failure = &unused;
    *failure = NK_FILE_LOCK_IO;
    if (!path || !*path) return false;
    /* No O_CREAT: a name that is gone is not a lock that was let go. An unlinked file keeps
       its holder's flock, and a file made again here would be another one. */
    int flags = O_RDWR;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    int fd = open(path, flags);
    if (fd < 0) return false;
    int rc;
    do {
        rc = flock(fd, LOCK_EX | LOCK_NB);
    } while (rc != 0 && errno == EINTR);
    if (rc != 0) {
        if (errno == EWOULDBLOCK) *failure = NK_FILE_LOCK_HELD;
        close(fd);
        return false;
    }
    struct stat held;
    struct stat named;
    bool same = fstat(fd, &held) == 0 && held.st_nlink != 0 && lstat(path, &named) == 0 &&
                named.st_dev == held.st_dev && named.st_ino == held.st_ino;
    flock(fd, LOCK_UN);
    close(fd);
    if (!same) return false;
    *failure = NK_FILE_LOCK_OK;
    return true;
}

NkInstanceResult nk_platform_single_instance_acquire(NkSingleInstance *instance,
                                                     const char *name) {
    if (!instance) return NK_INSTANCE_UNAVAILABLE;
    memset(instance, 0, sizeof(*instance));
    if (nk_platform_host_kind() != NK_HOST_LINUX) return NK_INSTANCE_ACQUIRED;
    if (!name || !*name) return NK_INSTANCE_UNAVAILABLE;
    int fd = open(name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return NK_INSTANCE_UNAVAILABLE;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        const int error = errno;
        close(fd);
        if (error == EWOULDBLOCK) return NK_INSTANCE_RUNNING;
        /* Some network drives have no locks. The launcher must still open there. */
        return error == ENOLCK || error == ENOSYS || error == ENOTSUP || error == EOPNOTSUPP || error == EINVAL
                   ? NK_INSTANCE_ACQUIRED : NK_INSTANCE_UNAVAILABLE;
    }
    instance->directory_fd = fd;
    instance->held = true;
    return NK_INSTANCE_ACQUIRED;
}

void nk_platform_single_instance_release(NkSingleInstance *instance) {
    if (!instance || !instance->held) return;
    close(instance->directory_fd);
    memset(instance, 0, sizeof(*instance));
}

void nk_platform_file_lock_release(NkFileLock *lock) {
    if (!lock || !lock->held) return;
    flock(lock->fd, LOCK_UN);
    close(lock->fd);
    lock->fd = -1;
    lock->held = false;
}

/* No LOCK_UN: a child that inherited the description keeps the flock until it exits. */
void nk_platform_file_lock_drop(NkFileLock *lock) {
    if (!lock || !lock->held) return;
    close(lock->fd);
    lock->fd = -1;
    lock->held = false;
}

void nk_platform_sleep_ms(unsigned ms) {
    struct timespec pause = {0, (long)(ms < 1000u ? ms : 999u) * 1000000L};
    (void)nanosleep(&pause, NULL);
}

static char s_app_data_dir_override[NK_MAX_PATH];

bool nk_platform_set_app_data_dir_override(const char *path) {
    if (!path || !path[0]) {
        s_app_data_dir_override[0] = '\0';
        return true;
    }
    size_t length = strlen(path);
    if (length >= sizeof(s_app_data_dir_override)) return false;
    memcpy(s_app_data_dir_override, path, length + 1u);
    return true;
}

/* With an override, every per-user folder of this process is in it: the data
   folder is the override itself, and settings, cache, logs and saves are its
   config, cache, logs and saves folders. A player opened on another data root
   then never reads or writes the default profile's settings or saves. */
static bool resolve_rooted_path(const char *root, NkPathType type, char sep, char *out_path,
                                size_t max_len) {
    const char *leaf = NULL;
    switch (type) {
        case NK_PATH_DATA:   leaf = NULL; break;
        case NK_PATH_CONFIG: leaf = "config"; break;
        case NK_PATH_CACHE:  leaf = "cache"; break;
        case NK_PATH_LOGS:   leaf = "logs"; break;
        case NK_PATH_SAVES:  leaf = "saves"; break;
        default: return false;
    }
    int written = leaf
        ? snprintf(out_path, max_len, "%s%c%s", root, sep, leaf)
        : snprintf(out_path, max_len, "%s", root);
    return written > 0 && (size_t)written < max_len;
}

#if !defined(__ANDROID__)
/* The default per-user folders from before #324, resolved exactly as they were until then: the
   layout an existing Linux or macOS install keeps (nk_data_migrate.h). */
static bool resolve_old_layout_path(NkPathType type, char *out_path, size_t max_len) {
#if defined(__APPLE__)
    const char *home = getenv("HOME");
    if (!home) return false;
    int written = 0;
    switch (type) {
        case NK_PATH_CONFIG:
            written = snprintf(out_path, max_len, "%s/Library/Application Support/" NK_APP_COMPACT_ID "/config", home);
            break;
        case NK_PATH_DATA:
            written = snprintf(out_path, max_len, "%s/Library/Application Support/" NK_APP_COMPACT_ID "/data", home);
            break;
        case NK_PATH_CACHE:
            written = snprintf(out_path, max_len, "%s/Library/Caches/" NK_APP_COMPACT_ID, home);
            break;
        case NK_PATH_LOGS:
            written = snprintf(out_path, max_len, "%s/Library/Logs/" NK_APP_COMPACT_ID, home);
            break;
        case NK_PATH_SAVES:
            written = snprintf(out_path, max_len, "%s/Library/Application Support/" NK_APP_COMPACT_ID "/saves", home);
            break;
        default:
            written = snprintf(out_path, max_len, "%s/Library/Application Support/" NK_APP_COMPACT_ID, home);
            break;
    }
#else
    const char *home = getenv("HOME");
    const char *env_val = NULL;
    int written = 0;

    switch (type) {
        case NK_PATH_CONFIG:
            env_val = getenv("XDG_CONFIG_HOME");
            if (env_val && *env_val) {
                written = snprintf(out_path, max_len, "%s/" NK_APP_DESKTOP_ID, env_val);
            } else if (home && *home) {
                written = snprintf(out_path, max_len, "%s/.config/" NK_APP_DESKTOP_ID, home);
            }
            break;
        case NK_PATH_DATA:
            env_val = getenv("XDG_DATA_HOME");
            if (env_val && *env_val) {
                written = snprintf(out_path, max_len, "%s/" NK_APP_DESKTOP_ID, env_val);
            } else if (home && *home) {
                written = snprintf(out_path, max_len, "%s/.local/share/" NK_APP_DESKTOP_ID, home);
            }
            break;
        case NK_PATH_CACHE:
            env_val = getenv("XDG_CACHE_HOME");
            if (env_val && *env_val) {
                written = snprintf(out_path, max_len, "%s/" NK_APP_DESKTOP_ID, env_val);
            } else if (home && *home) {
                written = snprintf(out_path, max_len, "%s/.cache/" NK_APP_DESKTOP_ID, home);
            }
            break;
        case NK_PATH_LOGS:
            env_val = getenv("XDG_STATE_HOME");
            if (env_val && *env_val) {
                written = snprintf(out_path, max_len, "%s/" NK_APP_DESKTOP_ID "/logs", env_val);
            } else if (home && *home) {
                written = snprintf(out_path, max_len, "%s/.local/state/" NK_APP_DESKTOP_ID "/logs", home);
            }
            break;
        case NK_PATH_SAVES:
            env_val = getenv("XDG_DATA_HOME");
            if (env_val && *env_val) {
                written = snprintf(out_path, max_len, "%s/" NK_APP_DESKTOP_ID "/saves", env_val);
            } else if (home && *home) {
                written = snprintf(out_path, max_len, "%s/.local/share/" NK_APP_DESKTOP_ID "/saves", home);
            }
            break;
        default:
            return false;
    }
#endif

    return written > 0 && (size_t)written < max_len;
}

static bool join_path(char *out, size_t cap, const char *base, const char *rest) {
    int written = snprintf(out, cap, "%s%s", base, rest);
    return written > 0 && (size_t)written < cap;
}

#if !defined(__APPLE__)
/* An XDG base folder: the variable when it is set to an absolute path (trailing '/' dropped), else
   HOME and the default below it. A relative value is ignored, as the XDG Base Directory
   specification says. False when neither is usable or the path does not fit. */
static bool xdg_base(const char *variable, const char *below_home, char *out, size_t cap) {
    const char *value = getenv(variable);
    if (value && value[0] == '/') {
        size_t length = strlen(value);
        while (length > 1u && value[length - 1u] == '/') length--;
        if (length >= cap) return false;
        memcpy(out, value, length);
        out[length] = '\0';
        return true;
    }
    const char *home = getenv("HOME");
    if (!home || !home[0]) return false;
    return join_path(out, cap, home, below_home);
}
#endif

/* The default per-user folders of a fresh install (#324): settings, data and saves in `Nakagawa`
   in the host's data base, beside each other as on Windows. macOS keeps its cache and logs there
   too; Linux keeps them in the XDG cache and state homes, where they always were. */
static bool resolve_new_layout_path(NkPathType type, char *out_path, size_t max_len) {
#if defined(__APPLE__)
    const char *home = getenv("HOME");
    if (!home || !home[0]) return false;
    const char *rest = NULL;
    switch (type) {
        case NK_PATH_CONFIG: rest = "/Library/Application Support/" NK_APP_DATA_FOLDER "/config"; break;
        case NK_PATH_DATA:   rest = "/Library/Application Support/" NK_APP_DATA_FOLDER "/data"; break;
        case NK_PATH_SAVES:  rest = "/Library/Application Support/" NK_APP_DATA_FOLDER "/saves"; break;
        case NK_PATH_CACHE:  rest = "/Library/Application Support/" NK_APP_DATA_FOLDER "/cache"; break;
        case NK_PATH_LOGS:   rest = "/Library/Application Support/" NK_APP_DATA_FOLDER "/logs"; break;
        default: return false;
    }
    return join_path(out_path, max_len, home, rest);
#else
    char base[NK_MAX_PATH];
    switch (type) {
        case NK_PATH_CACHE:
            return xdg_base("XDG_CACHE_HOME", "/.cache", base, sizeof(base)) &&
                   join_path(out_path, max_len, base, "/" NK_APP_DESKTOP_ID);
        case NK_PATH_LOGS:
            return xdg_base("XDG_STATE_HOME", "/.local/state", base, sizeof(base)) &&
                   join_path(out_path, max_len, base, "/" NK_APP_DESKTOP_ID "/logs");
        case NK_PATH_CONFIG:
            return xdg_base("XDG_DATA_HOME", "/.local/share", base, sizeof(base)) &&
                   join_path(out_path, max_len, base, "/" NK_APP_DATA_FOLDER "/config");
        case NK_PATH_DATA:
            return xdg_base("XDG_DATA_HOME", "/.local/share", base, sizeof(base)) &&
                   join_path(out_path, max_len, base, "/" NK_APP_DATA_FOLDER "/data");
        case NK_PATH_SAVES:
            return xdg_base("XDG_DATA_HOME", "/.local/share", base, sizeof(base)) &&
                   join_path(out_path, max_len, base, "/" NK_APP_DATA_FOLDER "/saves");
        default:
            return false;
    }
#endif
}

/* A layout exists, as nk_data_migrate.h defines it: its settings, data or saves folder is present
   by lstat (an empty folder or a dangling link counts; nothing inside is read). */
static bool layout_exists(const NkDataLayoutFolders *folders) {
    static const NkPathType kinds[3] = {NK_PATH_CONFIG, NK_PATH_DATA, NK_PATH_SAVES};
    for (size_t i = 0; i < 3u; ++i) {
        struct stat st;
        const char *path = folders->path[kinds[i]];
        if (path[0] && lstat(path, &st) == 0) return true;
    }
    return false;
}

static void layout_folders(bool old, NkDataLayoutFolders *folders) {
    memset(folders, 0, sizeof(*folders));
    for (int type = NK_PATH_CONFIG; type <= NK_PATH_SAVES; ++type) {
        char *path = folders->path[type];
        bool named = old ? resolve_old_layout_path((NkPathType)type, path, NK_MAX_PATH)
                         : resolve_new_layout_path((NkPathType)type, path, NK_MAX_PATH);
        if (!named) path[0] = '\0';
    }
    folders->exists = layout_exists(folders);
}

/* The layout in use, decided by the rule (nk_data_migrate.h) the first time a folder is looked up
   and kept for the run. Only a change of HOME or an XDG variable the rule reads makes it decide
   again, which a test does between its cases and a start never does. */
static pthread_mutex_t s_layout_lock = PTHREAD_MUTEX_INITIALIZER;
static NkUserDataLayout s_layout;
static char *s_layout_key = NULL; /* HOME, XDG_DATA_HOME and XDG_CONFIG_HOME as last decided */

/* Whether the variables the rule reads are the ones it decided with: each as '-' (unset) or '='
   and its value, one per line, compared in place without a copy. */
static bool layout_key_matches(const char *key) {
    static const char *const variables[3] = {"HOME", "XDG_DATA_HOME", "XDG_CONFIG_HOME"};
    if (!key) return false;
    for (size_t i = 0; i < 3u; ++i) {
        const char *value = getenv(variables[i]);
        if (*key++ != (value ? '=' : '-')) return false;
        size_t length = value ? strlen(value) : 0u;
        if (value && strncmp(key, value, length) != 0) return false;
        key += length;
        if (*key++ != '\n') return false;
    }
    return *key == '\0';
}

static char *layout_key_make(void) {
    static const char *const variables[3] = {"HOME", "XDG_DATA_HOME", "XDG_CONFIG_HOME"};
    size_t size = 1u;
    for (size_t i = 0; i < 3u; ++i) {
        const char *value = getenv(variables[i]);
        size += 2u + (value ? strlen(value) : 0u);
    }
    char *key = (char *)malloc(size);
    if (!key) return NULL;
    key[0] = '\0';
    for (size_t i = 0; i < 3u; ++i) {
        const char *value = getenv(variables[i]);
        size_t used = strlen(key);
        (void)snprintf(key + used, size - used, "%c%s\n", value ? '=' : '-', value ? value : "");
    }
    return key;
}

/* Decides when needed; returns the decision under the lock into *out when it is not NULL. Out of
   memory for the key, the decision is still made and used, and made again at the next lookup. */
static bool layout_old_in_use(NkUserDataLayout *out) {
    pthread_mutex_lock(&s_layout_lock);
    if (!layout_key_matches(s_layout_key)) {
        layout_folders(false, &s_layout.new_layout);
        layout_folders(true, &s_layout.old_layout);
        s_layout.old_in_use = s_layout.old_layout.exists;
        free(s_layout_key);
        s_layout_key = layout_key_make();
    }
    bool old = s_layout.old_in_use;
    if (out) *out = s_layout;
    pthread_mutex_unlock(&s_layout_lock);
    return old;
}
#endif

#if defined(__ANDROID__)
static void android_data_dir_unset(void) {
    fprintf(stderr, "[PLAYER] The app's data folder is not known: NK_ANDROID_DATA_DIR is not set\n");
}
#endif

static bool resolve_posix_path(NkPathType type, char *out_path, size_t max_len) {
    if (!out_path || max_len == 0) return false;
    if (s_app_data_dir_override[0]) {
        return resolve_rooted_path(s_app_data_dir_override, type, '/', out_path, max_len);
    }

#if defined(__ANDROID__)
    /* No HOME or XDG folders on Android: the per-user folders are in the app's private files
       folder, which the activity names in NK_ANDROID_DATA_DIR, laid out as an override is. */
    const char *android_root = getenv("NK_ANDROID_DATA_DIR");
    if (!android_root || !android_root[0]) {
        /* The player's card does not name the variable; the log does, once. */
        static pthread_once_t said = PTHREAD_ONCE_INIT;
        (void)pthread_once(&said, android_data_dir_unset);
        return false;
    }
    return resolve_rooted_path(android_root, type, '/', out_path, max_len);
#else
    return layout_old_in_use(NULL) ? resolve_old_layout_path(type, out_path, max_len)
                                   : resolve_new_layout_path(type, out_path, max_len);
#endif
}

bool nk_platform_user_data_layout(struct NkUserDataLayout *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
#if defined(__ANDROID__)
    return false;
#else
    if (s_app_data_dir_override[0]) return false;
    (void)layout_old_in_use(out);
    return true;
#endif
}

bool nk_platform_get_path(NkPathType type, char *out_path, size_t max_len) {
    if (!resolve_posix_path(type, out_path, max_len)) return false;
    /* The per-user data, config, cache, log and save folders hold the library, private
       per-title files and saves, so the folders this creates are owner-only (0700), as the
       XDG Base Directory specification asks. Folders that already exist keep their mode. */
    (void)nk_platform_mkdir_p_private(out_path);
    return true;
}

bool nk_platform_resolve_app_data_dir(char *out_path, size_t max_len) {
    return resolve_posix_path(NK_PATH_DATA, out_path, max_len);
}

bool nk_platform_resolve_path(NkPathType type, char *out_path, size_t max_len) {
    return resolve_posix_path(type, out_path, max_len);
}

bool nk_platform_get_executable_path(char *out_path, size_t max_len) {
    if (!out_path || max_len < 2) return false;
    out_path[0] = '\0';
#if defined(__linux__)
    ssize_t length = readlink("/proc/self/exe", out_path, max_len - 1u);
    if (length <= 0 || (size_t)length >= max_len - 1u) {
        out_path[0] = '\0';
        return false;
    }
    out_path[length] = '\0';
    return true;
#elif defined(__APPLE__)
    uint32_t raw_cap = 0;
    (void)_NSGetExecutablePath(NULL, &raw_cap);
    if (raw_cap == 0) return false;
    char *raw = (char *)malloc(raw_cap);
    if (!raw) return false;
    if (_NSGetExecutablePath(raw, &raw_cap) != 0) {
        free(raw);
        return false;
    }
    char *resolved = realpath(raw, NULL);
    const char *src = resolved ? resolved : raw;
    size_t len = strlen(src);
    bool ok = len > 0 && len < max_len;
    if (ok) memcpy(out_path, src, len + 1u);
    free(resolved);
    free(raw);
    return ok;
#else
    return false;
#endif
}

bool nk_platform_get_app_data_dir(char *out_path, size_t max_len) {
    return nk_platform_get_path(NK_PATH_DATA, out_path, max_len);
}

bool nk_platform_get_bundled_files_dir(char *out_path, size_t max_len) {
    if (!out_path || max_len == 0) return false;
    out_path[0] = '\0';
#if defined(__ANDROID__)
    /* NakagawaHost.prepare sets it in the launcher's and the title's process alike. */
    const char *app_dir = getenv("NK_ANDROID_APP_DIR");
    if (!app_dir || !app_dir[0]) return false;
    int written = snprintf(out_path, max_len, "%s", app_dir);
    if (written <= 0 || (size_t)written >= max_len) {
        out_path[0] = '\0';
        return false;
    }
    return true;
#else
    return false;
#endif
}

const char *nk_platform_android_package_inbox(void) {
#if defined(__ANDROID__) && defined(__aarch64__)
    const char *path = getenv("NK_ANDROID_PACKAGE_INBOX");
    return path && *path ? path : NULL;
#else
    return NULL;
#endif
}

bool nk_platform_real_path(const char *path, char *out_path, size_t max_len) {
    return nk_platform_absolute_path(path, out_path, max_len);
}

/* Removable and network volumes are not told apart here: nothing as cheap and as reliable as
   Windows' drive type exists on every POSIX host, so the kind is NK_VOLUME_NOT_CHECKED. A
   volume's top folder is: "/" (its parent is itself) or a mount point (its device differs
   from its parent's), such as /media/<user>/<card> or /Volumes/<card>. */
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
static const char *s_test_other_device, *s_test_mount_table;

void nk_platform_test_set_other_device(const char *path, const char *mount_table) {
    s_test_other_device = path;
    s_test_mount_table = mount_table;
}
#endif

/* Whether `real`, whose device is not its parent's, is a mount point. A btrfs subvolume has a
 * device number of its own without being mounted there, and is a folder like any other. Linux
 * lists every mount point in the fifth field of a mountinfo line, with a space, tab, newline and
 * backslash as \ooo (proc_pid_mountinfo(5)). True when that list cannot be read. */
static bool other_device_is_mount(const char *real) {
#if defined(__linux__)
    const char *table = "/proc/self/mountinfo";
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
    if (s_test_mount_table) table = s_test_mount_table;
#endif
    FILE *mounts = fopen(table, "r");
    if (!mounts) return true;
    char *line = NULL;
    size_t capacity = 0u;
    bool any = false, found = false;
    while (!found && getline(&line, &capacity, mounts) > 0) {
        const char *at = line;
        for (int field = 1; at && field < 5; ++field) {
            at = strchr(at, ' ');
            if (at) ++at;
        }
        if (!at) continue;
        any = true;
        const char *want = real;
        bool same = true;
        while (same && *at && *at != ' ') {
            char c = *at++;
            if (c == '\\' && at[0] >= '0' && at[0] <= '3' && at[1] >= '0' && at[1] <= '7' &&
                at[2] >= '0' && at[2] <= '7') {
                c = (char)((at[0] - '0') * 64 + (at[1] - '0') * 8 + (at[2] - '0'));
                at += 3;
            }
            same = *want != '\0' && *want == c;
            if (same) ++want;
        }
        found = same && *want == '\0';
    }
    bool whole = any && !ferror(mounts);
    free(line);
    (void)fclose(mounts);
    return found || !whole;
#else
    (void)real;
    return true;
#endif
}

bool nk_platform_volume_info(const char *path, NkVolumeKind *kind, bool *is_volume_root,
                             char *resolved, size_t resolved_size) {
    if (!path || !*path || !kind || !is_volume_root || !resolved || resolved_size == 0) {
        return false;
    }
    char real[PATH_MAX];
    char parent[PATH_MAX + 4];
    struct stat self_st;
    struct stat parent_st;
    if (!nk_platform_real_path(path, real, sizeof(real)) || strlen(real) >= resolved_size ||
        stat(real, &self_st) != 0) {
        return false;
    }
    bool root = false;
    if (S_ISDIR(self_st.st_mode)) {
        int written = snprintf(parent, sizeof(parent), "%s/..", real);
        if (written <= 0 || (size_t)written >= sizeof(parent) || stat(parent, &parent_st) != 0) {
            return false;
        }
        bool other_device = self_st.st_dev != parent_st.st_dev;
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
        if (s_test_other_device && !strcmp(real, s_test_other_device)) other_device = true;
#endif
        root = other_device ? other_device_is_mount(real) : self_st.st_ino == parent_st.st_ino;
    }
    *kind = NK_VOLUME_NOT_CHECKED;
    *is_volume_root = root;
    memcpy(resolved, real, strlen(real) + 1u);
    return true;
}

FILE *nk_platform_open_regular_file(const char *path) {
    if (!path || !*path) return NULL;
#if defined(__ANDROID__)
    if (nk_disc_document(path)) {
        int fd = nk_android_open_disc(path, NULL, -1);
        if (fd < 0) return NULL;
        FILE *file = fdopen(fd, "rb");
        if (!file) close(fd);
        return file;
    }
#endif
    /* O_NONBLOCK: opening a FIFO must not wait for a writer before it is refused. */
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return NULL;
    struct stat st;
    int flags = fcntl(fd, F_GETFL);
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || flags < 0 ||
        fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) != 0) {
        close(fd);
        return NULL;
    }
    FILE *file = fdopen(fd, "rb");
    if (!file) close(fd);
    return file;
}

/* No share modes here: a writer stops no open. */
FILE *nk_platform_open_regular_file_shared(const char *path) {
    return nk_platform_open_regular_file(path);
}

bool nk_platform_exdata_file(FILE *file) {
    struct stat st;
    return fstat(fileno(file), &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
           st.st_size >= 0 && (uint64_t)st.st_size <= UINT32_MAX;
}

bool nk_platform_file_write_time(FILE *file, NkFileWriteTime *out) {
    struct stat st;
    if (!file || !out || fstat(fileno(file), &st) != 0 || !S_ISREG(st.st_mode)) return false;
#if defined(__APPLE__)
    *out = (NkFileWriteTime){st.st_mtimespec.tv_sec, (uint32_t)st.st_mtimespec.tv_nsec};
#else
    *out = (NkFileWriteTime){st.st_mtim.tv_sec, (uint32_t)st.st_mtim.tv_nsec};
#endif
    return true;
}

bool nk_platform_set_file_write_time(FILE *file, NkFileWriteTime when) {
    const struct timespec times[2] = {
        {0, UTIME_OMIT}, {(time_t)when.seconds, (long)when.nanoseconds}};
    return file && fflush(file) == 0 && futimens(fileno(file), times) == 0;
}

FILE *nk_platform_open_read_deny_writes(const char *path, bool *opened_shared) {
    if (opened_shared) *opened_shared = false;
    if (!path || !*path) {
        errno = EINVAL;
        return NULL;
    }
    /* No share modes here: an ordinary read (see nk_platform.h). */
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == EPERM) errno = EACCES;
        return NULL;
    }
    FILE *file = fdopen(fd, "rb");
    if (!file) close(fd);
    return file;
}

void nk_platform_file_change_identity(const char *path, uint64_t *changed, uint64_t *volume,
                                      uint64_t *file_id) {
    struct stat data;
    if (changed) *changed = 0;
    if (volume) *volume = 0;
    if (file_id) *file_id = 0;
    if (!path || !*path || stat(path, &data) != 0) return;
    if (changed) {
#if defined(__APPLE__)
        *changed = (uint64_t)data.st_ctimespec.tv_sec * 1000000000ull + (uint64_t)data.st_ctimespec.tv_nsec;
#else
        *changed = (uint64_t)data.st_ctim.tv_sec * 1000000000ull + (uint64_t)data.st_ctim.tv_nsec;
#endif
    }
    if (volume) *volume = (uint64_t)data.st_dev;
    if (file_id) *file_id = (uint64_t)data.st_ino;
}

bool nk_platform_file_clock_past(uint64_t changed) {
    for (int pauses = 0; pauses <= 100; pauses++) {
        struct timespec stamp;
        const struct timespec pause = {0, 1000000L};
        /* Linux stamps a change with its coarse clock, which moves once a tick. */
#if defined(CLOCK_REALTIME_COARSE)
        if (clock_gettime(CLOCK_REALTIME_COARSE, &stamp) != 0) return false;
#else
        if (clock_gettime(CLOCK_REALTIME, &stamp) != 0) return false;
#endif
        const uint64_t now = (uint64_t)stamp.tv_sec * 1000000000ull + (uint64_t)stamp.tv_nsec;
        if (now > changed) return true;
        if (changed - now > 100000000u) return false;
        nanosleep(&pause, NULL);
    }
    return false;
}

bool nk_platform_get_legacy_app_data_dir(char *out_path, size_t max_len) {
    (void)out_path;
    (void)max_len;
    return false;
}

bool nk_platform_get_desktop_dir(char *out_path, size_t max_len) {
    if (!out_path || max_len == 0) return false;
    out_path[0] = '\0';
    const char *home = getenv("HOME");
    if (!home || !*home) return false;
    int written = snprintf(out_path, max_len, "%s/Desktop", home);
    if (written > 0 && (size_t)written < max_len && nk_platform_dir_exists(out_path)) return true;
    written = snprintf(out_path, max_len, "%s", home);
    if (written > 0 && (size_t)written < max_len && nk_platform_dir_exists(out_path)) return true;
    out_path[0] = '\0';
    return false;
}

/* The folder user-dirs.dirs names for key ("XDG_DOWNLOAD_DIR" and so on): a line
   KEY="$HOME/<path>" or KEY="/<path>", as xdg-user-dirs writes it. */
static bool posix_xdg_user_dir(const char *key, const char *home, char *out_path,
                               size_t max_len) {
    char config[4096];
    char line[4096];
    const char *config_home = getenv("XDG_CONFIG_HOME");
    size_t key_length = strlen(key);
    bool found = false;
    int written = config_home && config_home[0] == '/'
        ? snprintf(config, sizeof(config), "%s/user-dirs.dirs", config_home)
        : snprintf(config, sizeof(config), "%s/.config/user-dirs.dirs", home);
    if (written <= 0 || (size_t)written >= sizeof(config)) return false;
    FILE *file = fopen(config, "r");
    if (!file) return false;
    while (!found && fgets(line, sizeof(line), file)) {
        char *value = line + key_length + 2;
        char *end;
        if (strncmp(line, key, key_length) != 0 || line[key_length] != '=' ||
            line[key_length + 1] != '"' || (end = strchr(value, '"')) == NULL)
            continue;
        *end = '\0';
        if (strncmp(value, "$HOME", 5) == 0 && (value[5] == '/' || value[5] == '\0'))
            written = snprintf(out_path, max_len, "%s%s", home, value + 5);
        else if (value[0] == '/')
            written = snprintf(out_path, max_len, "%s", value);
        else
            continue;
        found = written > 0 && (size_t)written < max_len;
    }
    fclose(file);
    return found;
}

bool nk_platform_get_personal_dir(NkPersonalDir which, char *out_path, size_t max_len) {
    static const char *const names[NK_PERSONAL_COUNT] = {
        "Documents", "Downloads", "Music", "Pictures", "Videos", "Desktop"
    };
    static const char *const keys[NK_PERSONAL_COUNT] = {
        "XDG_DOCUMENTS_DIR", "XDG_DOWNLOAD_DIR", "XDG_MUSIC_DIR", "XDG_PICTURES_DIR",
        "XDG_VIDEOS_DIR", "XDG_DESKTOP_DIR"
    };
    if (!out_path || max_len == 0) return false;
    out_path[0] = '\0';
    if ((unsigned)which >= (unsigned)NK_PERSONAL_COUNT) return false;
    const char *home = getenv("HOME");
    if (!home || !*home) return false;
    if (posix_xdg_user_dir(keys[which], home, out_path, max_len) &&
        nk_platform_dir_exists(out_path))
        return true;
    int written = snprintf(out_path, max_len, "%s/%s", home, names[which]);
    if (written > 0 && (size_t)written < max_len && nk_platform_dir_exists(out_path)) return true;
    out_path[0] = '\0';
    return false;
}

/* ---- fork/exec children ----------------------------------------------------------------------
 *
 * Every POSIX process the desktop starts, and on Android the bundled tool programs
 * (nk_platform_spawn_tool), are ordinary forked children; these posix_child_* functions are the
 * one implementation of starting, polling, waiting for, ending and closing them. */

/* A descriptor the forked child keeps or moves onto standard input, output or error must not
 * itself be one of them. A player started with any of the three closed gets 0, 1 or 2 back
 * for the next file it opens, and the child's dup2 onto one of them would then replace a
 * descriptor it still needs: the unpacker's verified archive on 2, say, overwritten by the
 * log before it became standard input, or the log closed again after it was moved onto 2.
 * The parent therefore moves each such descriptor to 3 or above before fork. The copy is
 * close-on-exec from the same call, so no other thread's child inherits it. A descriptor
 * this file opened (owned) is closed once copied; the caller's own stays open. Returns
 * false with errno set. */
static bool posix_fd_above_standard(int fd, int *out_fd, bool owned) {
    *out_fd = fd;
    if (fd < 0 || fd > STDERR_FILENO) return true;
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    if (copy < 0) return false;
    if (owned) close(fd);
    *out_fd = copy;
    return true;
}

/* The pipe a forked child reports a failed set-up or exec through. Both ends close on exec,
 * so the parent's read sees end-of-file once the program has started. On Linux and Android
 * pipe2 sets that in the same call, so no other thread's child can inherit the write end
 * and hold the parent's read open; elsewhere (macOS) the flag is set right after. Both ends
 * sit above the standard descriptors, out of reach of the child's redirection. */
static int posix_status_pipe(int fds[2]) {
    bool made = false;
#if defined(__linux__) && defined(SYS_pipe2)
    if (syscall(SYS_pipe2, fds, O_CLOEXEC) == 0) made = true;
    else if (errno != ENOSYS) return -1;
#endif
    if (!made) {
        if (pipe(fds) != 0) return -1;
        if (fcntl(fds[0], F_SETFD, FD_CLOEXEC) != 0 || fcntl(fds[1], F_SETFD, FD_CLOEXEC) != 0) {
            int saved = errno;
            close(fds[0]);
            close(fds[1]);
            errno = saved;
            return -1;
        }
    }
    if (!posix_fd_above_standard(fds[0], &fds[0], true) ||
        !posix_fd_above_standard(fds[1], &fds[1], true)) {
        int saved = errno;
        close(fds[0]);
        close(fds[1]);
        errno = saved;
        return -1;
    }
    return 0;
}

/* In the forked child: hand errno to the parent and end. Only async-signal-safe calls. */
static void posix_child_fail(int status_fd) {
    int error = errno != 0 ? errno : EINVAL;
    ssize_t put;
    do {
        put = write(status_fd, &error, sizeof(error));
    } while (put < 0 && errno == EINTR);
    _exit(127);
}

static bool posix_child_spawn(
    const char *executable_path,
    const char * const *argv,
    const char * const *envp,
    const char *working_directory,
    const char *output_log_path,
    int relay_fd,
    NkProcessPriority priority,
    int inherited_lock_fd,
    int input_fd,
#if defined(__ANDROID__)
    const char *disc_key,
#endif
    bool ends_with_launcher,
    NkProcessHandle *out_process
) {
    if (!executable_path || !out_process) return false;
    memset(out_process, 0, sizeof(*out_process));
#if defined(__linux__) && !defined(__ANDROID__)
    const pid_t launcher = getpid();
#else
    (void)ends_with_launcher;
#endif

    /* The log, the input and the status pipe all reach the child above the standard
       descriptors (posix_fd_above_standard), so moving one onto 0, 1 or 2 never replaces
       another. child_input is input_fd, or this call's own copy of it. relay_fd, when not -1,
       is the write end of a relayed game's output pipe (nk_platform_spawn_relayed_process): it
       is already above them (posix_status_pipe), it is used in place of output_log_path, and
       the caller keeps and closes it. */
    int output_fd = relay_fd;
    if (relay_fd < 0 && output_log_path && output_log_path[0]) {
        int opened = open(output_log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
        if (opened < 0 || !posix_fd_above_standard(opened, &output_fd, true)) {
            out_process->spawn_error = errno;
            if (opened >= 0) close(opened);
            return false;
        }
    }
    int child_input = -1;
    if (input_fd >= 0 && !posix_fd_above_standard(input_fd, &child_input, false)) {
        out_process->spawn_error = errno;
        if (output_fd >= 0 && output_fd != relay_fd) close(output_fd);
        return false;
    }

    int status_pipe[2];
    if (posix_status_pipe(status_pipe) != 0) {
        out_process->spawn_error = errno;
        if (output_fd >= 0 && output_fd != relay_fd) close(output_fd);
        if (child_input != input_fd) close(child_input);
        return false;
    }

    pid_t pid = fork();
    if (pid < 0) {
        out_process->spawn_error = errno;
        if (output_fd >= 0 && output_fd != relay_fd) close(output_fd);
        if (child_input != input_fd) close(child_input);
        close(status_pipe[0]);
        close(status_pipe[1]);
        return false;
    }

    if (pid == 0) {
        close(status_pipe[0]);
        /* The shared Memory Stick's lock (#2744): a duplicate without close-on-exec, on the
           same open file description, keeps the flock held while the runtime lives. */
        if (inherited_lock_fd >= 0 && fcntl(inherited_lock_fd, F_DUPFD, 3) < 0)
            posix_child_fail(status_pipe[1]);
        /* Child process: establish own process group to allow tree-wide signals */
        (void)setpgid(0, 0);
#if defined(__linux__) && !defined(__ANDROID__)
        /* A game ends with its launcher (posix_game_spawn). The signal is kept across exec.
           A launcher that went between the fork and here is not there to be told of. */
        if (ends_with_launcher) {
            (void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
            if (getppid() != launcher) _exit(127);
        }
#endif

        /* The signal mask and ignored dispositions survive exec. The spawning thread may
           block SIGTERM and the other asynchronous signals (SDL's threads do, and the player
           starts games from one), which would leave nk_platform_terminate_process's SIGTERM
           pending until the grace period ends in SIGKILL. The program starts with nothing
           blocked, and SIGPIPE and SIGXFSZ at their defaults, as a shell would start it. */
        sigset_t none;
        sigemptyset(&none);
        (void)sigprocmask(SIG_SETMASK, &none, NULL);
        struct sigaction dfl;
        memset(&dfl, 0, sizeof(dfl));
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        (void)sigaction(SIGPIPE, &dfl, NULL);
        (void)sigaction(SIGXFSZ, &dfl, NULL);

        /* Lower the priority before exec, so the program never runs above it; what it
           starts inherits the nice value. A child already nicer keeps its own. */
        if (priority == NK_PROCESS_PRIORITY_LOW) {
            errno = 0;
            int nice_now = getpriority(PRIO_PROCESS, 0);
            if ((nice_now != -1 || errno == 0) && nice_now < NK_PLATFORM_LOW_PRIORITY_NICE &&
                setpriority(PRIO_PROCESS, 0, NK_PLATFORM_LOW_PRIORITY_NICE) != 0) {
                posix_child_fail(status_pipe[1]);
            }
        }

        if (output_fd >= 0) {
            if (dup2(output_fd, STDOUT_FILENO) < 0 ||
                dup2(output_fd, STDERR_FILENO) < 0) {
                posix_child_fail(status_pipe[1]);
            }
            close(output_fd);
        }

        if (working_directory && *working_directory) {
            if (chdir(working_directory) != 0) {
                posix_child_fail(status_pipe[1]);
            }
        }

        char * const default_argv[] = { (char *)executable_path, NULL };
        char * const *exec_argv = argv ? (char * const *)argv : default_argv;
        if (child_input >= 0) {
#if defined(__ANDROID__)
            /* Only the builder inherits this disc. Its library lookup still uses the key. */
            char value[NK_MAX_PATH + 32];
            int n = snprintf(value, sizeof(value), "%d:%s", child_input, disc_key);
            if (n < 0 || (size_t)n >= sizeof(value) || fcntl(child_input, F_SETFD, 0) < 0 ||
                setenv("NK_ANDROID_DISC", value, 1) != 0) posix_child_fail(status_pipe[1]);
#else
            if (dup2(child_input, STDIN_FILENO) < 0 || fcntl(STDIN_FILENO, F_SETFD, 0) < 0) {
                posix_child_fail(status_pipe[1]);
            }
            execve(executable_path, exec_argv, (char *const *)envp);
            posix_child_fail(status_pipe[1]);
#endif
        }

        /* If custom envp provided, apply it. The entries are const (callers pass
         * string literals), so the name is copied out rather than split in place. */
        if (envp) {
            for (int i = 0; envp[i]; i++) {
                const char *eq = strchr(envp[i], '=');
                if (eq) {
                    char name[256];
                    size_t name_len = (size_t)(eq - envp[i]);
                    if (name_len == 0 || name_len >= sizeof(name)) {
                        errno = EINVAL;
                        posix_child_fail(status_pipe[1]);
                    }
                    memcpy(name, envp[i], name_len);
                    name[name_len] = '\0';
                    if (setenv(name, eq + 1, 1) != 0) posix_child_fail(status_pipe[1]);
                } else {
                    unsetenv(envp[i]);
                }
            }
        }

        execv(executable_path, exec_argv);
        posix_child_fail(status_pipe[1]);
    }

    close(status_pipe[1]);
    if (output_fd >= 0 && output_fd != relay_fd) close(output_fd);
    if (child_input != input_fd) close(child_input);

    /* Parent process: close race by setting child's process group */
    (void)setpgid(pid, pid);
    /* The same race for the priority: the child lowers its own before exec, and the
       parent does too, so the child already runs low when this returns. A child that
       has already exited cannot be found; that is no failure of the spawn. */
    if (priority == NK_PROCESS_PRIORITY_LOW) {
        errno = 0;
        int child_nice = getpriority(PRIO_PROCESS, (id_t)pid);
        if ((child_nice != -1 || errno == 0) && child_nice < NK_PLATFORM_LOW_PRIORITY_NICE) {
            (void)setpriority(PRIO_PROCESS, (id_t)pid, NK_PLATFORM_LOW_PRIORITY_NICE);
        }
    }

    /* End-of-file: the program started (the pipe closed on exec). An errno: the set-up or
       the exec failed, so the spawn fails with that error, as the Win32 backend reports
       CreateProcess's, instead of a started child that soon exits 127. */
    int child_error = 0;
    ssize_t got;
    do {
        got = read(status_pipe[0], &child_error, sizeof(child_error));
    } while (got < 0 && errno == EINTR);
    close(status_pipe[0]);
    if (got > 0) {
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        out_process->spawn_error =
            got == (ssize_t)sizeof(child_error) && child_error != 0 ? child_error : ECHILD;
        return false;
    }

    out_process->native_handle = (void *)(intptr_t)pid;
    out_process->job_handle = NULL;
    out_process->process_id = (int)pid;
    out_process->is_active = true;
    return true;
}

bool nk_platform_external_path_too_long(const char *path, bool build) {
    /* Also exercise the Windows preflight with ASCII fixtures on Linux. */
    return nk_platform_host_kind() == NK_HOST_WINDOWS && path &&
           strlen(path) > (build ? 247u : 259u);
}

bool nk_platform_path_exceeds_limit(const char *path, bool is_directory) {
    (void)is_directory;
    if (!path || !*path) return false;
#ifdef PATH_MAX
    return strlen(path) + 1u > (size_t)PATH_MAX;
#else
    return strlen(path) + 1u > 4096u;
#endif
}

/* A POSIX spawn has no security-product refusal the player can tell apart. */
NkSpawnBlock nk_platform_spawn_block(int os_error) {
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
    return nk_launch_test_spawn_block(os_error);
#else
    (void)os_error;
    return NK_SPAWN_BLOCK_NONE;
#endif
}

bool nk_platform_describe_os_error(int os_error, char *out, size_t out_size) {
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    if (os_error == 0) return false;
    const char *text = strerror(os_error);
    if (!text || !text[0]) return false;
    snprintf(out, out_size, "%s", text);
    return true;
}

static bool posix_child_priority(const NkProcessHandle *process, NkProcessPriority *out) {
    if (!process || !process->is_active || process->process_id <= 0 || !out) return false;
    errno = 0;
    int nice_now = getpriority(PRIO_PROCESS, (id_t)process->process_id);
    if (nice_now == -1 && errno != 0) return false;
    *out = nice_now > 0 ? NK_PROCESS_PRIORITY_LOW : NK_PROCESS_PRIORITY_NORMAL;
    return true;
}

static bool posix_child_force_again(NkProcessHandle *process, pid_t pid);

static bool posix_child_is_running(NkProcessHandle *process) {
    if (!process || !process->is_active) return false;
    pid_t pid = (pid_t)(intptr_t)process->native_handle;
    int status = 0;
    pid_t res = waitpid(pid, &status, WNOHANG);
    if (res == 0) {
        return !posix_child_force_again(process, pid);
    }
    /* This call just reaped the child, so it is the only chance to read the
       exit status: a second waitpid fails with ECHILD. Cache it so a following
       nk_platform_wait_process reports the real code instead of -1. */
    if (res == pid && WIFEXITED(status)) {
        process->cached_exit_code = WEXITSTATUS(status);
        process->has_cached_exit = true;
    }
    process->is_active = false;
    return false;
}

/* nk_platform.h reserves a negative timeout for an infinite wait; every
   nonnegative value is a real deadline, and the Win32 backend honours it via
   WaitForSingleObject. Discarding it here and always blocking meant a caller
   such as nk_launch_wait(..., 5000) hung forever on POSIX whenever the runtime
   stalled, with no way to recover -- the opposite of what the timeout is for.

   POSIX has no portable "wait for this child, but only for so long" primitive.
   sigtimedwait on SIGCHLD is close, but SIGCHLD belongs to the whole process
   and a host application may already handle it, so consuming it here would
   break code this backend does not own. Polling with a short bounded sleep is
   correct on every POSIX target and costs nothing on a wait already measured
   in seconds. */
static bool deadline_passed(const struct timespec *deadline) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return true;
    if (now.tv_sec != deadline->tv_sec) return now.tv_sec > deadline->tv_sec;
    return now.tv_nsec >= deadline->tv_nsec;
}

static int posix_child_wait(NkProcessHandle *process, int timeout_ms) {
    if (!process) return -1;
    if (process->has_cached_exit) {
        return process->cached_exit_code;
    }
    pid_t pid = (pid_t)(intptr_t)process->native_handle;
    int status = 0;

    if (timeout_ms < 0) {
        pid_t res;
        do {
            res = waitpid(pid, &status, 0);
        } while (res < 0 && errno == EINTR);
        process->is_active = false;
        if (res == pid && WIFEXITED(status)) {
            return WEXITSTATUS(status);
        }
        return -1;
    }

    struct timespec deadline;
    if (clock_gettime(CLOCK_MONOTONIC, &deadline) != 0) {
        /* No usable clock: refuse to convert a bounded wait into an unbounded
           one. Report failure rather than blocking indefinitely. */
        return -1;
    }
    deadline.tv_sec += (time_t)(timeout_ms / 1000);
    deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec += 1;
        deadline.tv_nsec -= 1000000000L;
    }

    for (;;) {
        pid_t res = waitpid(pid, &status, WNOHANG);
        if (res == pid) {
            process->is_active = false;
            if (WIFEXITED(status)) {
                /* Kept for a later wait, as posix_child_is_running keeps it: the terminate
                   reaps through here and reports no status itself. */
                process->cached_exit_code = WEXITSTATUS(status);
                process->has_cached_exit = true;
                return process->cached_exit_code;
            }
            return -1;
        }
        if (res < 0) {
            if (errno == EINTR) continue;
            process->is_active = false;
            return -1;
        }
        if (deadline_passed(&deadline)) {
            /* Timed out with the child still alive. is_active stays true and
               the handle stays valid, so the caller can wait again or
               terminate -- the same state WAIT_TIMEOUT leaves on Win32. */
            return -1;
        }
        struct timespec slice = { 0, 2L * 1000L * 1000L }; /* 2 ms */
        nanosleep(&slice, NULL);
    }
}

/* How long a child gets to honour SIGTERM before it is killed, and how long
   the kill itself is given to take effect. Both are short enough that the UI
   thread calling Stop does not visibly hang. */
#define NK_TERM_GRACE_MS 2000
#define NK_KILL_GRACE_MS 1000
#define NK_KILL_SETTLE_MS 100

#if defined(NK_PLATFORM_HAS_STOP_TEST_SEAM)
static int s_test_unstoppable;

void nk_platform_test_set_unstoppable(int process_id) {
    s_test_unstoppable = process_id;
}
#endif

/* Whether a test has named this child as one the host does not end (nk_platform.h). */
static bool posix_child_end_left_out(pid_t pid) {
#if defined(NK_PLATFORM_HAS_STOP_TEST_SEAM)
    return s_test_unstoppable > 0 && (pid_t)s_test_unstoppable == pid;
#else
    (void)pid;
    return false;
#endif
}

static uint64_t posix_monotonic_ms(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0u;
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
}

/* ---- What a stop reaches ---------------------------------------------------------------------
 *
 * A stop asks first (SIGTERM, then SIGCONT, so that a stopped program can act on it) and forces
 * NK_TERM_GRACE_MS later (SIGKILL). Both go to
 *   - the child's process group, which the spawn gave it and which what it starts inherits;
 *   - the child itself when it has left that group;
 *   - on Linux and Android, the processes the child started, and theirs, that have left the
 *     group: found by their parent links in /proc before the first signal, while those links
 *     exist, and again before the forced one.
 * A program that traces the child and is one of those processes ends with them, and with it
 * what it held back of the child's end. One that is not (somebody's debugger) keeps the ended
 * child from being reaped; that child counts as ended (posix_child_ended_unreaped).
 *
 * Whose number it is. A child that waitpid has not reaped keeps its number, so a signal to it
 * or to the group it leads reaches nobody else. Once it is reaped the number can be given out
 * again; its group is then signalled only while no process has the number, because a group in
 * use keeps its number from being given out, so a process that has it is another program
 * (posix_group_left_behind). A process found in /proc is its number and its start time
 * together. Where the system has pidfds it is held by one from then on (Linux 5.3; not asked
 * for on Android, where an older seccomp filter ends the process that asks); elsewhere the
 * start time is read again before each signal. */

#if defined(__linux__)
/* One process as /proc/<pid>/stat describes it. */
typedef struct {
    pid_t pid, parent, group;
    char state;                 /* 'Z': ended, and waiting for its end to be taken */
    long threads;
    unsigned long long start;   /* clock ticks since boot */
} PosixProcStat;

static bool posix_proc_stat(pid_t pid, PosixProcStat *out) {
    char path[48], text[1024];
    (void)snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t length = 0;
    for (;;) {
        ssize_t got = read(fd, text + length, sizeof(text) - 1u - length);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        length += (size_t)got;
        if (length == sizeof(text) - 1u) break;
    }
    close(fd);
    text[length] = '\0';
    /* The program's name, in brackets, may hold spaces and brackets of its own: the fields
       that follow start after the last ')'. They are the state (3), the parent (4), the
       process group (5), the thread count (20) and the start time (22). */
    const char *rest = strrchr(text, ')');
    long parent = 0, group = 0;
    if (!rest ||
        sscanf(rest + 1, " %c %ld %ld %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s "
                         "%ld %*s %llu",
               &out->state, &parent, &group, &out->threads, &out->start) != 5) {
        return false;
    }
    out->pid = pid;
    out->parent = (pid_t)parent;
    out->group = (pid_t)group;
    return true;
}
#endif

#if defined(__linux__) && !defined(__ANDROID__) && defined(SYS_pidfd_open) && \
    defined(SYS_pidfd_send_signal)
#define NK_POSIX_HAS_PIDFD 1
#if defined(NK_PLATFORM_HAS_STOP_TEST_SEAM)
static bool s_test_no_pidfd;

void nk_platform_test_set_no_pidfd(bool none) {
    s_test_no_pidfd = none;
}
#endif

/* A descriptor that is this one process whatever becomes of its number, closed on exec by the
   call itself; -1 where the system has none (ENOSYS before Linux 5.3, or a sandbox's answer). */
static int posix_pidfd_open(pid_t pid) {
#if defined(NK_PLATFORM_HAS_STOP_TEST_SEAM)
    if (s_test_no_pidfd) {
        errno = ENOSYS;
        return -1;
    }
#endif
    return (int)syscall(SYS_pidfd_open, pid, 0);
}

static int posix_pidfd_signal(int fd, int sig) {
    return (int)syscall(SYS_pidfd_send_signal, fd, sig, NULL, 0);
}
#elif defined(NK_PLATFORM_HAS_STOP_TEST_SEAM)
void nk_platform_test_set_no_pidfd(bool none) {
    (void)none;
}
#endif

/* A process the child started, or one of theirs, outside the child's process group. */
typedef struct {
    pid_t pid;
    unsigned long long start;
    int fd;   /* its pidfd, or -1 */
} PosixKin;

typedef struct {
    PosixKin *items;
    size_t count;
} PosixKinList;

static void posix_kin_free(PosixKinList *kin) {
    for (size_t i = 0; i < kin->count; i++) {
        if (kin->items[i].fd >= 0) close(kin->items[i].fd);
    }
    free(kin->items);
    kin->items = NULL;
    kin->count = 0;
}

/* Fills `kin` with the processes `root` started, and theirs, that are outside its process
   group: the group's signal does not reach them. Empty where there is no /proc to ask (macOS)
   or no memory. One pass over /proc, so only a stop that waits anyway calls it. */
static void posix_child_kin(pid_t root, PosixKinList *kin) {
    kin->items = NULL;
    kin->count = 0;
#if defined(__linux__)
    DIR *dir = opendir("/proc");
    if (!dir) return;
    PosixProcStat *all = NULL;
    size_t count = 0, capacity = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        char *end = NULL;
        if (entry->d_name[0] < '1' || entry->d_name[0] > '9') continue;
        long number = strtol(entry->d_name, &end, 10);
        if (*end != '\0' || number <= 0) continue;
        if (count == capacity) {
            size_t wider = capacity ? capacity * 2u : 256u;
            PosixProcStat *grown = (PosixProcStat *)realloc(all, wider * sizeof(*all));
            if (!grown) break;
            all = grown;
            capacity = wider;
        }
        if (posix_proc_stat((pid_t)number, &all[count])) count++;
    }
    closedir(dir);
    bool *below = count ? (bool *)calloc(count, sizeof(*below)) : NULL;
    size_t outside = 0;
    for (bool grew = below != NULL; grew;) {
        grew = false;
        for (size_t i = 0; i < count; i++) {
            if (below[i] || all[i].pid == root) continue;
            bool child = all[i].parent == root;
            for (size_t j = 0; !child && j < count; j++) {
                child = below[j] && all[j].pid == all[i].parent;
            }
            if (!child) continue;
            below[i] = true;
            grew = true;
            if (all[i].group != root) outside++;
        }
    }
    if (outside) kin->items = (PosixKin *)calloc(outside, sizeof(*kin->items));
    for (size_t i = 0; kin->items && i < count; i++) {
        if (!below[i] || all[i].group == root) continue;
        PosixKin *one = &kin->items[kin->count];
        one->pid = all[i].pid;
        one->start = all[i].start;
        one->fd = -1;
#if defined(NK_POSIX_HAS_PIDFD)
        /* Held from here on, once it is seen to be the process that was listed. */
        PosixProcStat now;
        one->fd = posix_pidfd_open(one->pid);
        if (one->fd >= 0 && !(posix_proc_stat(one->pid, &now) && now.start == one->start)) {
            close(one->fd);
            continue;
        }
#endif
        kin->count++;
    }
    free(below);
    free(all);
#else
    (void)root;
#endif
}

static void posix_kin_signal(const PosixKinList *kin, int sig) {
    for (size_t i = 0; i < kin->count; i++) {
        const PosixKin *one = &kin->items[i];
#if defined(NK_POSIX_HAS_PIDFD)
        if (one->fd >= 0) {
            (void)posix_pidfd_signal(one->fd, sig);
            continue;
        }
#endif
#if defined(__linux__)
        PosixProcStat now;
        if (posix_proc_stat(one->pid, &now) && now.start == one->start) (void)kill(one->pid, sig);
#else
        (void)one;
        (void)sig;
#endif
    }
}

/* One signal to a child that is not reaped: to its group, and to the child itself when it has
   left that group. SIGKILL goes to both always; no process sees it twice. True when one of
   them took it; *refused gets the reason of a refusal other than "no such process". */
static bool posix_child_signal(pid_t pid, int sig, int *refused) {
    bool taken = false;
    if (kill(-pid, sig) == 0) taken = true;
    else if (errno != ESRCH) *refused = errno;
    if (sig == SIGKILL || getpgid(pid) != pid) {
        if (kill(pid, sig) == 0) taken = true;
        else if (errno != ESRCH) *refused = errno;
    }
    return taken;
}

/* Whether a reaped child's process group still has members (see "Whose number it is"). */
static bool posix_group_left_behind(pid_t pid) {
    if (kill(pid, 0) == 0 || errno != ESRCH) return false;
    return kill(-pid, 0) == 0;
}

/* A stopped child that has ended, though waitpid still answers "running" for it: a program
   that traces it (a debugger, a crash reporter) has not taken its end yet, and until it does
   the end is kept from the parent. Everything of the child is gone by then, its memory and
   its open files, the stick's lock with them, so it counts as ended, without an exit status,
   as a child a signal ended. True when the child is ended now, whichever way. */
static bool posix_child_ended_unreaped(NkProcessHandle *process, pid_t pid) {
#if defined(__linux__)
    PosixProcStat now;
    /* A main thread that ended before the program's other threads reads 'Z' too. */
    if (!posix_proc_stat(pid, &now) || now.state != 'Z' || now.threads > 1) return false;
    (void)posix_child_wait(process, 0);   /* it may be reaped by now, with its real status */
    if (!process->is_active) return true;
    fprintf(stderr, "[PLATFORM] process %ld has ended; the program that traces it has not "
                    "taken its end yet\n", (long)pid);
    process->cached_exit_code = -1;
    process->has_cached_exit = true;
    process->is_active = false;
    return true;
#else
    (void)process;
    (void)pid;
    return false;
#endif
}

/* The forced close again, for a child that was asked to end and that the look just before
   this call still saw: waitpid answered 0 for it, so it is not reaped and its number is still
   its own. About once a second, and never with a wait or a pass over /proc (nk_platform.h).
   True when the child turned out to have ended. */
static bool posix_child_force_again(NkProcessHandle *process, pid_t pid) {
    if (!process->stop_requested || pid <= 0) return false;
    const uint64_t now = posix_monotonic_ms();
    if (now - process->stop_forced_ms < NK_PLATFORM_FORCE_AGAIN_MS) return false;
    process->stop_forced_ms = now;
    if (posix_child_end_left_out(pid)) return false;
    int refused = 0;
    (void)posix_child_signal(pid, SIGKILL, &refused);
    return posix_child_ended_unreaped(process, pid);
}

static void posix_child_terminate(NkProcessHandle *process) {
    if (!process) return;
    /* A child that is not reaped is waited for by this number, so it is the child's own. */
    pid_t pid = process->is_active ? (pid_t)(intptr_t)process->native_handle : 0;
    if (pid <= 0) pid = (pid_t)process->process_id;
    if (pid <= 0) pid = (pid_t)(intptr_t)process->native_handle;
    if (pid <= 0) return;
    const bool left_out = posix_child_end_left_out(pid);
    if (!process->is_active) {
        /* Reaped before the stop: only what it left behind in its group can still run. */
        if (!left_out && posix_group_left_behind(pid)) {
            (void)kill(-pid, SIGTERM);
            (void)kill(-pid, SIGKILL);
        }
        return;
    }
    /* From here on a look that still sees the child forces its end again. */
    process->stop_requested = true;
    process->stop_forced_ms = posix_monotonic_ms();

    PosixKinList kin = { NULL, 0 }, late = { NULL, 0 };
    int refused = 0, unused = 0;
    bool taken = false;
    if (!left_out) {
        posix_child_kin(pid, &kin);
        taken = posix_child_signal(pid, SIGTERM, &refused);
        posix_kin_signal(&kin, SIGTERM);
        /* A stopped program acts on SIGTERM only once it is continued. */
        (void)posix_child_signal(pid, SIGCONT, &unused);
        posix_kin_signal(&kin, SIGCONT);
    }

    /* SIGTERM is a request, not an outcome. Marking the child inactive right
       here and then erasing the pid in close_process left a normally
       terminating runtime as a zombie until the player itself exited, and left
       a runtime that delays or ignores SIGTERM still running while the UI
       reported it stopped. Reap it, and escalate if it will not go.
       posix_child_wait leaves is_active true on a timeout and clears
       it once the child is reaped, which is what distinguishes the two.
       A refused SIGTERM (EPERM from a sandbox or a policy) gets the same time: the forced
       close is no earlier for it than for any other child, and it is tried all the same. */
    posix_child_wait(process, NK_TERM_GRACE_MS);
    if (!left_out) {
        if (process->is_active) {
            posix_child_kin(pid, &late);   /* what it started meanwhile */
            if (posix_child_signal(pid, SIGKILL, &refused)) taken = true;
        } else if (posix_group_left_behind(pid)) {
            (void)kill(-pid, SIGKILL);
        }
        posix_kin_signal(&kin, SIGKILL);
        posix_kin_signal(&late, SIGKILL);
    }
    if (process->is_active) {
        if (!left_out && !taken && refused != 0) {
            /* The host refused every signal, so the child was not seen to end. is_active
               stays as it was, as a timeout leaves it: clearing it here reported a build
               that may still be running as ended, and its caller dropped the handle and
               the guard on the build tools with it (#4613). */
            fprintf(stderr, "[PLATFORM] PROCESS_STOP_REFUSED: process %ld was not stopped: %s\n",
                    (long)pid, strerror(refused));
        } else {
            /* A killed child is reaped within milliseconds. One that is not may have ended
               under a trace, which the rest of the wait would not show. */
            posix_child_wait(process, NK_KILL_SETTLE_MS);
            if (process->is_active && (left_out || !posix_child_ended_unreaped(process, pid))) {
                posix_child_wait(process, NK_KILL_GRACE_MS - NK_KILL_SETTLE_MS);
            }
        }
    }
    if (process->is_active && !left_out) (void)posix_child_ended_unreaped(process, pid);
    posix_kin_free(&kin);
    posix_kin_free(&late);
    /* is_active stays as the waits left it: true when the child was not reaped, as on
       Win32. Clearing it here reported a child that outlived the kill (one stuck in the
       kernel) as ended, and its caller dropped the handle while it ran on (#4456). The next
       forced close is a second after this one's wait, not after its signal. */
    process->stop_forced_ms = posix_monotonic_ms();
}

static void posix_child_close(NkProcessHandle *process) {
    if (!process) return;
    process->native_handle = NULL;
    process->job_handle = NULL;
    process->process_id = 0;
    process->is_active = false;
    process->has_cached_exit = false;
    process->cached_exit_code = 0;
    process->tool_child = false;
    process->stop_requested = false;
    process->stop_forced_ms = 0u;
}

/* ---- Bundled tool programs (nk_platform.h) --------------------------------------------------- */

bool nk_platform_path_is_tool_in_dir(const char *dir, const char *path) {
    if (!dir || !*dir || !path || !*path) return false;
    char *real_dir = realpath(dir, NULL);
    char *real_path = realpath(path, NULL);
    bool ok = false;
    if (real_dir && real_path) {
        size_t dir_len = strlen(real_dir);
        struct stat st;
        /* Directly inside: the resolved path is "<dir>/<name>" and <name> has no further '/'. */
        ok = strncmp(real_path, real_dir, dir_len) == 0 && real_path[dir_len] == '/' &&
             real_path[dir_len + 1u] != '\0' && strchr(real_path + dir_len + 1u, '/') == NULL &&
             stat(real_path, &st) == 0 && S_ISREG(st.st_mode);
    }
    free(real_dir);
    free(real_path);
    return ok;
}

#if !defined(__ANDROID__)
/* ---- A game ends with its launcher -----------------------------------------------------------
 *
 * A game must not play on unseen once its launcher is gone, however the launcher went: closed,
 * crashed or killed. Win32 has the kill-on-close job for that. Linux has the parent-death
 * signal: the system sends the child SIGKILL when its parent ends (PR_SET_PDEATHSIG, prctl(2)).
 * But "parent" there is the thread that started the child, not the process, and the player
 * starts a game from a worker thread that ends long before the game does. So games are started
 * from one thread of their own, which never ends: it ends only with the launcher's process,
 * and then the system ends every game it started.
 *
 * The signal goes to the game itself, at once, as a job's close ends its processes at once.
 * What the game started is ended by a stop, not by this. A launcher that closes with a game
 * running stops the game first, the same way as before.
 *
 * A game that runs without the launcher's window (a shortcut, Add to Steam) is started by the
 * player all the same, which waits for it: that player is its launcher here. Every other
 * program the player starts is a tool (nk_platform_spawn_tool) and is not tied. macOS has no
 * such signal and is as it was; an Android title is another app process and lives by Android's
 * rules. */
#if defined(__linux__)
typedef struct {
    const char *executable_path;
    const char * const *argv;
    const char * const *envp;
    const char *working_directory;
    const char *output_log_path;
    int relay_fd;                /* the launcher's pipe for the game's output, or -1 */
    int lock_fd;
    NkProcessHandle *out_process;
    bool started;
    bool done;
} PosixGameStart;

static pthread_mutex_t s_game_starter_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_game_starter_wake = PTHREAD_COND_INITIALIZER;
static pthread_cond_t s_game_starter_done = PTHREAD_COND_INITIALIZER;
static PosixGameStart *s_game_start;
static bool s_game_starter_runs;
static pthread_once_t s_game_starter_fork_once = PTHREAD_ONCE_INIT;

/* A forked copy of this process has none of its threads, and may have copied the lock while
   another thread held it: it starts over, with a thread of its own for the games it starts. */
static void posix_game_starter_forked(void) {
    (void)pthread_mutex_init(&s_game_starter_lock, NULL);
    (void)pthread_cond_init(&s_game_starter_wake, NULL);
    (void)pthread_cond_init(&s_game_starter_done, NULL);
    s_game_start = NULL;
    s_game_starter_runs = false;
}

static void posix_game_starter_watch_forks(void) {
    (void)pthread_atfork(NULL, NULL, posix_game_starter_forked);
}

/* The thread games are started from. It takes no signal and has no way to end. */
static void *posix_game_starter(void *unused) {
    (void)unused;
    sigset_t all;
    (void)sigfillset(&all);
    (void)pthread_sigmask(SIG_SETMASK, &all, NULL);
    pthread_mutex_lock(&s_game_starter_lock);
    for (;;) {
        while (!s_game_start) pthread_cond_wait(&s_game_starter_wake, &s_game_starter_lock);
        PosixGameStart *start = s_game_start;
        start->started = posix_child_spawn(start->executable_path, start->argv, start->envp,
                                           start->working_directory, start->output_log_path,
                                           start->relay_fd, NK_PROCESS_PRIORITY_NORMAL,
                                           start->lock_fd, -1, true,
                                           start->out_process);
        start->done = true;
        s_game_start = NULL;
        pthread_cond_broadcast(&s_game_starter_done);
    }
    return NULL;
}
#endif

static bool posix_game_spawn(const char *executable_path, const char * const *argv,
                             const char * const *envp, const char *working_directory,
                             const char *output_log_path, int relay_fd, int lock_fd,
                             NkProcessHandle *out_process) {
#if defined(__linux__)
    PosixGameStart start = { executable_path, argv, envp, working_directory, output_log_path,
                             relay_fd, lock_fd, out_process, false, false };
    (void)pthread_once(&s_game_starter_fork_once, posix_game_starter_watch_forks);
    pthread_mutex_lock(&s_game_starter_lock);
    if (!s_game_starter_runs) {
        pthread_t thread;
        pthread_attr_t detached;
        if (pthread_attr_init(&detached) == 0) {
            s_game_starter_runs =
                pthread_attr_setdetachstate(&detached, PTHREAD_CREATE_DETACHED) == 0 &&
                pthread_create(&thread, &detached, posix_game_starter, NULL) == 0;
            (void)pthread_attr_destroy(&detached);
        }
    }
    if (s_game_starter_runs) {
        /* One start at a time; another caller's turn is over once its place is free. */
        while (s_game_start) pthread_cond_wait(&s_game_starter_done, &s_game_starter_lock);
        s_game_start = &start;
        pthread_cond_signal(&s_game_starter_wake);
        while (!start.done) pthread_cond_wait(&s_game_starter_done, &s_game_starter_lock);
        pthread_mutex_unlock(&s_game_starter_lock);
        return start.started;
    }
    pthread_mutex_unlock(&s_game_starter_lock);
    fprintf(stderr, "[PLATFORM] GAME_NOT_TIED_TO_LAUNCHER: no thread to start the game from, so "
                    "it would outlive a launcher that ends without stopping it\n");
#endif
    return posix_child_spawn(executable_path, argv, envp, working_directory, output_log_path,
                             relay_fd, NK_PROCESS_PRIORITY_NORMAL, lock_fd, -1, false, out_process);
}

bool nk_platform_spawn_process(const char *executable_path, const char * const *argv,
                               const char * const *envp, const char *working_directory,
                               const char *output_log_path, NkProcessHandle *out_process) {
    return posix_game_spawn(executable_path, argv, envp, working_directory, output_log_path, -1, -1,
                            out_process);
}

bool nk_platform_spawn_locked_process(const char *executable_path,
                                      const char *const *argv, const char *const *envp,
                                      const char *working_directory, const char *output_log_path,
                                      const NkFileLock *lock, NkProcessHandle *out_process) {
    if (!lock || !lock->held || lock->fd < 0) return false;
    return posix_game_spawn(executable_path, argv, envp, working_directory, output_log_path,
                            -1, lock->fd, out_process);
}

/* The child keeps a duplicate of the locked descriptor across exec (nk_platform.h). */
bool nk_platform_title_holds_launch_lock(void) {
    return true;
}

bool nk_platform_spawn_process_at_priority(const char *executable_path, const char * const *argv,
                                           const char * const *envp,
                                           const char *working_directory,
                                           const char *output_log_path,
                                           NkProcessPriority priority,
                                           NkProcessHandle *out_process) {
    return posix_child_spawn(executable_path, argv, envp, working_directory, output_log_path, -1,
                             priority, -1, -1, false, out_process);
}

/* Every desktop program is an ordinary child, a tool included (nk_platform.h). */
bool nk_platform_spawn_tool(const char *executable_path, const char * const *argv,
                            const char * const *envp, const char *working_directory,
                            const char *output_log_path, NkProcessHandle *out_process) {
    return nk_platform_spawn_tool_at_priority(executable_path, argv, envp, working_directory,
                                              output_log_path, NK_PROCESS_PRIORITY_NORMAL,
                                              out_process);
}

bool nk_platform_spawn_tool_with_input(const char *executable_path, const char *const *argv,
                                       const char *const *environment, int input_fd,
                                       const char *output_log_path, NkProcessHandle *out_process) {
    if (!environment || input_fd < 0) return false;
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
    if (executable_path && out_process && !nk_launch_test_spawn_allowed(executable_path)) {
        memset(out_process, 0, sizeof(*out_process));
        out_process->spawn_error = nk_launch_test_spawn_error(EACCES);
        return false;
    }
#endif
    return posix_child_spawn(executable_path, argv, environment, NULL, output_log_path, -1,
                             NK_PROCESS_PRIORITY_NORMAL, -1, input_fd, false, out_process);
}

bool nk_platform_spawn_tool_at_priority(const char *executable_path, const char * const *argv,
                                        const char * const *envp, const char *working_directory,
                                        const char *output_log_path, NkProcessPriority priority,
                                        NkProcessHandle *out_process) {
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
    if (executable_path && out_process && !nk_launch_test_spawn_allowed(executable_path)) {
        memset(out_process, 0, sizeof(*out_process));
        out_process->spawn_error = nk_launch_test_spawn_error(EACCES);
        return false;
    }
#endif
    return posix_child_spawn(executable_path, argv, envp, working_directory, output_log_path, -1,
                             priority, -1, -1, false, out_process);
}

bool nk_platform_process_priority(const NkProcessHandle *process, NkProcessPriority *out) {
    return posix_child_priority(process, out);
}

/* The desktop finds its tools on PATH or in the prerequisites folder, not in one bundled folder. */
bool nk_platform_get_tool_dir(char *out_path, size_t max_len) {
    if (out_path && max_len) out_path[0] = '\0';
    return false;
}

bool nk_platform_is_process_running(NkProcessHandle *process) {
    return posix_child_is_running(process);
}

int nk_platform_wait_process(NkProcessHandle *process, int timeout_ms) {
    return posix_child_wait(process, timeout_ms);
}

bool nk_platform_bring_process_window_to_front(const NkProcessHandle *process) {
    (void)process;
    return false;
}

void nk_platform_terminate_process(NkProcessHandle *process) {
    posix_child_terminate(process);
}

void nk_platform_close_process(NkProcessHandle *process) {
    posix_child_close(process);
}
#endif /* !__ANDROID__ */

#if defined(__ANDROID__)
/* ---- Android: a title runs in its own app process ----------------------------------------
 *
 * A title is not a forked child here. Since API 29 an app may not execute files from its data
 * folder, and a title's SDL activity needs an app process of its own. The desktop model, one
 * child process per title, maps onto Android's own process model instead: the
 * launcher asks Java (LauncherActivity.startTitle) to start TitleActivity, which the manifest puts
 * in the separate ":title" process. TitleActivity loads the title's runtime library and calls its
 * entry point with the argv and environment given here, so the runtime starts exactly as a
 * desktop child would, and ends its process when the run ends (android/app/src/main/cpp/
 * nk_android_title.c). The guest sees no difference.
 *
 * That process is not this one's child, so it cannot be waited for. The title records its pid in
 * NK_ANDROID_PID_FILE when it starts and its exit status in NK_ANDROID_EXIT_FILE when it ends;
 * both are per-launch files in the cache folder. A title process that dies without recording a
 * status (killed, or a crash) reads as exit -1, as a signalled POSIX child does.
 * Android may then give its number to another process, so the launcher takes a process for the
 * title, and stops it, only by the name the manifest gives the title's process (#5574).
 *
 * A stop can come before that process exists, and Android may still start it later (#5952). The
 * launcher then leaves a ".stop" file beside the pid file and looks for the pid once more.
 * TitleActivity records its pid first and looks for the ".stop" file next, before it loads any
 * game code. Whichever comes second sees the other, so the title is killed or ends itself.
 * A stop of a title that runs leaves the file too, before the kill: Android may start a killed
 * process's activity again with the same launch, and that process then ends itself the same way.
 *
 * A title on the shared Memory Stick holds the stick's lock too (#3919), since Android may end the
 * launcher's process while it plays. TitleActivity asks for the locked descriptor over Binder
 * (LauncherActivity.StickLock) before it loads any game code, and ends itself without it.
 *
 * The app's own tool programs are the exception (nk_platform_spawn_tool). The APK ships them as
 * lib*.so files in its native library folder, the one place an app may execute from (measured on
 * an Android 16 device for #360: a program there runs, a program the app wrote is denied
 * execute_no_trans). They are ordinary fork/exec children, and every process call below hands a
 * handle with tool_child set to the posix_child_* implementation. */

static bool android_tool_child(const NkProcessHandle *process) {
    return process && process->tool_child;
}

/* The folder this library (or, in a test program, this executable) was loaded from. */
bool nk_platform_get_tool_dir(char *out_path, size_t max_len) {
    if (!out_path || max_len == 0) return false;
    out_path[0] = '\0';
    Dl_info info;
    if (!dladdr((void *)nk_platform_get_tool_dir, &info) || !info.dli_fname) return false;
    char *real = realpath(info.dli_fname, NULL);
    if (!real) return false;
    char *slash = strrchr(real, '/');
    bool ok = slash && slash != real && (size_t)(slash - real) < max_len;
    if (ok) {
        memcpy(out_path, real, (size_t)(slash - real));
        out_path[slash - real] = '\0';
    }
    free(real);
    return ok;
}

bool nk_platform_spawn_tool(const char *executable_path, const char * const *argv,
                            const char * const *envp, const char *working_directory,
                            const char *output_log_path, NkProcessHandle *out_process) {
    return nk_platform_spawn_tool_at_priority(executable_path, argv, envp, working_directory,
                                              output_log_path, NK_PROCESS_PRIORITY_NORMAL,
                                              out_process);
}

bool nk_platform_spawn_tool_at_priority(const char *executable_path, const char * const *argv,
                                        const char * const *envp, const char *working_directory,
                                        const char *output_log_path, NkProcessPriority priority,
                                        NkProcessHandle *out_process) {
    if (!executable_path || !out_process) return false;
    memset(out_process, 0, sizeof(*out_process));
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
    if (!nk_launch_test_spawn_allowed(executable_path)) {
        out_process->spawn_error = nk_launch_test_spawn_error(EACCES);
        return false;
    }
#endif
    char tool_dir[NK_MAX_PATH];
    if (!nk_platform_get_tool_dir(tool_dir, sizeof(tool_dir)) ||
        !nk_platform_path_is_tool_in_dir(tool_dir, executable_path)) {
        out_process->spawn_error = EACCES;
        return false;
    }
    const char *disc = NULL;
    for (size_t i = 0; argv && argv[i]; i++) {
        if (!strcmp(argv[i], "--iso-path") && nk_disc_document(argv[i + 1])) disc = argv[i + 1];
    }
    int fd = disc ? nk_android_open_disc(disc, NULL, -1) : -1;
    if (disc && fd < 0) {
        out_process->spawn_error = EIO;
        return false;
    }
    bool started = posix_child_spawn(executable_path, argv, envp, working_directory, output_log_path,
                                     -1, priority, -1, fd, disc, false, out_process);
    if (fd >= 0) close(fd);
    if (!started) return false;
    out_process->tool_child = true;
    return true;
}

static JavaVM *s_android_vm;
static jclass s_android_launcher_class;
static jmethodID s_android_start_title;
/* android.animation.ValueAnimator and its areAnimatorsEnabled (nk_platform_prefers_reduced_motion). */
static jclass s_android_animator_class;
static jmethodID s_android_animators_enabled;
static unsigned s_android_launch_serial;
/* HttpsGet (nk_platform_android_https_get) and its members. */
static jclass s_android_https_class;
static jmethodID s_android_https_open;
static jmethodID s_android_https_answered;
static jmethodID s_android_https_read;
static jmethodID s_android_https_close;
static jfieldID s_android_https_status;
static jfieldID s_android_https_location;
static jfieldID s_android_https_type;
static jfieldID s_android_https_length;
/* AppUpdate.install (nk_platform_android_install_update). */
static jclass s_android_update_class;
static jmethodID s_android_update_install;
static jmethodID s_android_update_may_charge;   /* connectionMayCharge; NULL when not found */

static jclass s_disc_host;

static void android_disc_init(JNIEnv *env) {
    if (s_disc_host) return;
    (*env)->GetJavaVM(env, &s_android_vm);
    jclass host = (*env)->FindClass(env, "io/github/jstar269/nakagawa/NakagawaHost");
    if (host) {
        s_disc_host = (*env)->NewGlobalRef(env, host);
        (*env)->DeleteLocalRef(env, host);
    }
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
}

/* This thread's JNI environment, attaching it when Java does not know it yet (*attached: the
   caller detaches it when its request is done). NULL, with nothing to detach, when that fails. */
static JNIEnv *android_thread_env(bool *attached) {
    JNIEnv *env = NULL;
    *attached = false;
    if (!s_android_vm) return NULL;
    jint got = (*s_android_vm)->GetEnv(s_android_vm, (void **)&env, JNI_VERSION_1_6);
    if (got == JNI_EDETACHED) {
        if ((*s_android_vm)->AttachCurrentThread(s_android_vm, (void *)&env, NULL) != JNI_OK) return NULL;
        *attached = true;
    } else if (got != JNI_OK) {
        return NULL;
    }
    return env;
}

int nk_android_open_disc(const char *key, const char *picked, int64_t expected) {
    /* The builder's disc-member helper has no JVM. Python passes only this image. */
    if (!s_android_vm && !picked) {
        const char *value = getenv("NK_ANDROID_DISC");
        if (!value) return -1;
        char *end;
        long fd = strtol(value, &end, 10);
        if (fd < 3 || fd > INT_MAX || *end != ':' || strcmp(end + 1, key) ||
            lseek((int)fd, 0, SEEK_SET) != 0) return -1;
        return fcntl((int)fd, F_DUPFD_CLOEXEC, 3);
    }
    if (!s_disc_host || !s_android_vm) return -1;
    bool attached;
    JNIEnv *env = android_thread_env(&attached);
    if (!env) return -1;
    int fd = -1;
    jmethodID method = (*env)->GetStaticMethodID(env, s_disc_host, "openDisc",
        "(Ljava/lang/String;Ljava/lang/String;J)I");
    jstring name = method ? nk_platform_android_new_string(env, key, "disc key", false) : NULL;
    jstring uri = name && picked
        ? nk_platform_android_new_string(env, picked, "the document address", true) : NULL;
    if (name && (!picked || uri))
        fd = (*env)->CallStaticIntMethod(env, s_disc_host, method, name, uri, (jlong)expected);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        fd = -1;
    }
    if (uri) (*env)->DeleteLocalRef(env, uri);
    if (name) (*env)->DeleteLocalRef(env, name);
    if (attached) (*s_android_vm)->DetachCurrentThread(s_android_vm);
    return fd;
}

const char *nk_android_disc_error(const char *path) {
    if (!nk_disc_document(path)) return NULL;
    int fd = nk_android_open_disc(path, NULL, -1);
    if (fd < 0) return nk_android_disc_advice(fd);
    close(fd);
    return NULL;
}

void *nk_platform_android_new_string(void *jni_env, const char *text, const char *what,
                                     bool from_java) {
    JNIEnv *env = (JNIEnv *)jni_env;
    const size_t length = strlen(text);
    size_t count = 0;
    jchar *units = length <= INT32_MAX ? (jchar *)malloc((length + 1u) * sizeof(*units)) : NULL;
    const bool valid = units && nk_utf8_to_utf16(text, from_java, units, length, &count);
    jstring made = valid ? (*env)->NewString(env, units, (jsize)count) : NULL;
    const bool refused = units && !valid;
    if (!made) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        __android_log_print(ANDROID_LOG_ERROR, "nakagawa", "NK_JAVA_TEXT_REFUSED %s: %s", what,
                            refused ? "not valid UTF-8" : "no memory for the Java string");
    }
    free(units);
    if (!made) errno = refused ? EILSEQ : ENOMEM;
    return made;
}

/* `count` units of a Java string as UTF-8 the caller frees; NULL when they are not valid text or
   there is no memory. JNI's GetStringUTFChars gives Modified UTF-8, which may write a character
   past U+FFFF as two surrogates: a path would then name another file (#5130). */
static char *android_utf8(const jchar *units, size_t count) {
    const size_t capacity = count * 3u + 1u;   /* a jsize of units: no overflow on 64-bit Android */
    char *text = (char *)malloc(capacity);
    if (text && !nk_utf16_to_utf8(units, count, text, capacity)) {
        free(text);
        text = NULL;
    }
    return text;
}

/* Sets one NAME=VALUE of the activity's environment. False after a line naming the entry by its
   index and, when it has one, its name; never its value. */
static bool android_import_entry(JNIEnv *env, jstring entry, int index) {
    const size_t count = entry ? (size_t)(*env)->GetStringLength(env, entry) : 0u;
    jchar *units = (jchar *)malloc((count + 1u) * sizeof(*units));
    size_t eq = 0;
    if (units && count) (*env)->GetStringRegion(env, entry, 0, (jsize)count, units);
    while (units && eq < count && units[eq] != '=') eq++;
    const bool named = units && eq > 0u && eq < count;
    char *name = named ? android_utf8(units, eq) : NULL;
    char *value = name ? android_utf8(units + eq + 1u, count - eq - 1u) : NULL;
    const bool applied = value && setenv(name, value, 1) == 0;
    if (!applied) {
        __android_log_print(ANDROID_LOG_ERROR, "nakagawa", "NK_ENV_IMPORT_FAILED entry=%d%s%s: %s",
                            index, name ? " name=" : "", name ? name : "",
                            !units ? "no memory" : !named ? "no name before '='"
                            : !name ? "its name is not valid text"
                            : !value ? "its value is not valid text" : "it could not be set");
    }
    free(value);
    free(name);
    free(units);
    return applied;
}

/* The player's libmain.so is loaded by System.loadLibrary from app code, so FindClass here sees
   the app's classes; a native thread later would not. A library loaded in a process without the
   launcher class (a title's runtime library) simply has no starter. */
/* The activity's environment (NakagawaHost.nativeEnvironment), applied to this library's own
   libc. Java's Os.setenv already did so for the process's libc; this matters where native code
   runs on a different one (an arm64 library under ARM translation on an x86 device). */
static bool android_import_environment(JNIEnv *env) {
    jclass host = (*env)->FindClass(env, "io/github/jstar269/nakagawa/NakagawaHost");
    if (!host) {
        (*env)->ExceptionClear(env);
        __android_log_print(ANDROID_LOG_ERROR, "nakagawa",
                            "NK_ENV_IMPORT_FAILED: class NakagawaHost not found; the activity's "
                            "variables are not applied to this library");
        return false;
    }
    jmethodID get = (*env)->GetStaticMethodID(env, host, "nativeEnvironment", "()[Ljava/lang/String;");
    jobjectArray entries = get ? (jobjectArray)(*env)->CallStaticObjectMethod(env, host, get) : NULL;
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    if (!entries) {
        __android_log_print(ANDROID_LOG_ERROR, "nakagawa",
                            "NK_ENV_IMPORT_FAILED: NakagawaHost.nativeEnvironment() gave no list; "
                            "the activity's variables are not applied to this library");
        (*env)->DeleteLocalRef(env, host);
        return false;
    }
    bool applied = true;
    jsize count = (*env)->GetArrayLength(env, entries);
    for (jsize i = 0; i < count; i++) {
        /* No JNI call may follow one that left an exception pending: each is cleared here,
           and the entry it concerns is named in the log as not applied. */
        jstring entry = (jstring)(*env)->GetObjectArrayElement(env, entries, i);
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            __android_log_print(ANDROID_LOG_ERROR, "nakagawa", "NK_ENV_IMPORT_FAILED entry=%d", (int)i);
            applied = false;
            continue;
        }
        if (!android_import_entry(env, entry, (int)i)) applied = false;
        if (entry) (*env)->DeleteLocalRef(env, entry);
    }
    (*env)->DeleteLocalRef(env, entries);
    (*env)->DeleteLocalRef(env, host);
    return applied;
}

bool nk_platform_android_import_environment(void *jni_env) {
    if (!jni_env) {
        __android_log_print(ANDROID_LOG_ERROR, "nakagawa",
                            "NK_ENV_IMPORT_FAILED: no JNI environment on this thread; the activity's "
                            "variables are not applied to this library");
        return false;
    }
    android_disc_init((JNIEnv *)jni_env);
    return android_import_environment((JNIEnv *)jni_env);
}

/* LauncherActivity.nativeImportEnvironment, on SDL's thread just before the player's main():
   the variables NakagawaHost set after this library loaded (a toolchain unpacked on this start
   sets its own then), applied to this library's libc as JNI_OnLoad applied the earlier ones. */
JNIEXPORT void JNICALL Java_io_github_jstar269_nakagawa_LauncherActivity_nativeImportEnvironment(
    JNIEnv *env, jclass cls);
JNIEXPORT void JNICALL Java_io_github_jstar269_nakagawa_LauncherActivity_nativeImportEnvironment(
    JNIEnv *env, jclass cls) {
    (void)cls;
    (void)android_import_environment(env);
}

/* HttpsGet's members, looked up here where FindClass sees the app's classes. Missing, the player
   has no HTTPS transport and says so where a feature needs one (NK_HTTPS_UNAVAILABLE in the log). */
static void android_https_load(JNIEnv *env) {
    jclass https = (*env)->FindClass(env, "io/github/jstar269/nakagawa/HttpsGet");
    if (https) {
        s_android_https_open = (*env)->GetStaticMethodID(
            env, https, "open", "(Ljava/lang/String;Ljava/lang/String;)Lio/github/jstar269/nakagawa/HttpsGet;");
        s_android_https_answered = s_android_https_open
            ? (*env)->GetMethodID(env, https, "answered", "(I)Z") : NULL;
        s_android_https_read = s_android_https_answered
            ? (*env)->GetMethodID(env, https, "read", "([BII)I") : NULL;
        s_android_https_close = s_android_https_read
            ? (*env)->GetMethodID(env, https, "close", "()V") : NULL;
        s_android_https_status = s_android_https_close
            ? (*env)->GetFieldID(env, https, "status", "I") : NULL;
        s_android_https_location = s_android_https_status
            ? (*env)->GetFieldID(env, https, "location", "Ljava/lang/String;") : NULL;
        s_android_https_type = s_android_https_location
            ? (*env)->GetFieldID(env, https, "contentType", "Ljava/lang/String;") : NULL;
        s_android_https_length = s_android_https_type
            ? (*env)->GetFieldID(env, https, "contentLength", "J") : NULL;
    }
    if (https && s_android_https_length) {
        s_android_https_class = (jclass)(*env)->NewGlobalRef(env, https);
    } else {
        (*env)->ExceptionClear(env);
        __android_log_print(ANDROID_LOG_ERROR, "nakagawa",
                            "NK_HTTPS_UNAVAILABLE: HttpsGet not found; no feature can connect");
    }
    if (https) (*env)->DeleteLocalRef(env, https);
    jclass update = (*env)->FindClass(env, "io/github/jstar269/nakagawa/AppUpdate");
    jmethodID install = update
        ? (*env)->GetStaticMethodID(env, update, "install", "(Ljava/lang/String;Ljava/lang/String;)I") : NULL;
    if (install) {
        s_android_update_class = (jclass)(*env)->NewGlobalRef(env, update);
        s_android_update_install = install;
        s_android_update_may_charge =
            (*env)->GetStaticMethodID(env, s_android_update_class, "connectionMayCharge", "()Z");
        if (!s_android_update_may_charge) (*env)->ExceptionClear(env);
    } else {
        (*env)->ExceptionClear(env);
    }
    if (update) (*env)->DeleteLocalRef(env, update);
}

JNIEXPORT jint JNI_OnLoad(JavaVM *vm, void *reserved) {
    (void)reserved;
    JNIEnv *env = NULL;
    s_android_vm = vm;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK || !env) return JNI_VERSION_1_6;
    android_disc_init(env);
    (void)android_import_environment(env);
    jclass animator = (*env)->FindClass(env, "android/animation/ValueAnimator");
    jmethodID enabled = animator
        ? (*env)->GetStaticMethodID(env, animator, "areAnimatorsEnabled", "()Z") : NULL;
    if (enabled) {
        s_android_animator_class = (jclass)(*env)->NewGlobalRef(env, animator);
        s_android_animators_enabled = enabled;
    } else {
        (*env)->ExceptionClear(env);
        __android_log_print(ANDROID_LOG_ERROR, "nakagawa",
                            "NK_REDUCED_MOTION_UNREAD: ValueAnimator.areAnimatorsEnabled not found; "
                            "Reduce motion \"Automatic\" does not follow Remove animations");
    }
    if (animator) (*env)->DeleteLocalRef(env, animator);
    android_https_load(env);
    jclass cls = (*env)->FindClass(env, "io/github/jstar269/nakagawa/LauncherActivity");
    if (!cls) {
        (*env)->ExceptionClear(env);
        return JNI_VERSION_1_6;
    }
    jmethodID start = (*env)->GetStaticMethodID(env, cls, "startTitle",
        "(Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;"
        "Ljava/lang/String;I)Z");
    if (!start) {
        (*env)->ExceptionClear(env);
        (*env)->DeleteLocalRef(env, cls);
        return JNI_VERSION_1_6;
    }
    s_android_launcher_class = (jclass)(*env)->NewGlobalRef(env, cls);
    s_android_start_title = start;
    (*env)->DeleteLocalRef(env, cls);
    return JNI_VERSION_1_6;
}

/* A duplicate of the launcher's locked descriptor, kept for the title of launch
   s_android_stick_launch until it takes it (on a Binder thread) or is seen to end. */
static pthread_mutex_t s_android_stick_mutex = PTHREAD_MUTEX_INITIALIZER;
static int s_android_stick_fd = -1;
static unsigned s_android_stick_launch;

static bool android_stick_offer(unsigned launch, int lock_fd) {
    const int fd = fcntl(lock_fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) return false;
    pthread_mutex_lock(&s_android_stick_mutex);
    s_android_stick_fd = fd;   /* an earlier one is gone: this launch could lock the stick */
    s_android_stick_launch = launch;
    pthread_mutex_unlock(&s_android_stick_mutex);
    return true;
}

/* The descriptor kept for `launch`, now the caller's to close, or -1. */
static int android_stick_take(unsigned launch) {
    pthread_mutex_lock(&s_android_stick_mutex);
    const int fd = launch == s_android_stick_launch ? s_android_stick_fd : -1;
    if (fd >= 0) s_android_stick_fd = -1;
    pthread_mutex_unlock(&s_android_stick_mutex);
    return fd;
}

static void android_stick_withdraw(unsigned launch) {
    const int fd = android_stick_take(launch);
    if (fd >= 0) close(fd);
}

static bool android_launch_file(unsigned serial, const char *suffix, char *out, size_t out_size) {
    char cache[NK_MAX_PATH];
    if (!nk_platform_get_path(NK_PATH_CACHE, cache, sizeof(cache))) return false;
    int written = snprintf(out, out_size, "%s/title-launch-%d-%u.%s", cache, (int)getpid(),
                           serial, suffix);
    return written > 0 && (size_t)written < out_size;
}

/* One element of android_string_array: item `index` of the list called `kind`. A variable is named
   too, never with its value. */
static bool android_array_put(JNIEnv *env, jobjectArray array, jsize at, const char *text,
                              const char *kind, size_t index) {
    char what[96];
    const size_t name = strspn(text, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_");
    const bool variable = name > 0u && name < 64u && text[name] == '=';
    (void)snprintf(what, sizeof(what), "%s %zu%s%.*s%s", kind, index, variable ? " (" : "",
                   variable ? (int)name : 0, text, variable ? ")" : "");
    jstring s = (jstring)nk_platform_android_new_string(env, text, what, false);
    if (!s) return false;
    (*env)->SetObjectArrayElement(env, array, at, s);
    (*env)->DeleteLocalRef(env, s);
    return true;
}

/* The items from `skip` on, then the extras given, as a Java String[]. NULL, with no exception
   pending and nothing for the caller to use, when any of them cannot be a Java string. */
static jobjectArray android_string_array(JNIEnv *env, const char * const *items, size_t skip,
                                         const char *kind, const char *extra1, const char *extra2) {
    const char *extras[2] = { extra1, extra2 };
    size_t count = 0;
    while (items && items[count]) count++;
    size_t total = (count > skip ? count - skip : 0) + (extra1 ? 1u : 0u) + (extra2 ? 1u : 0u);
    jclass string_class = (*env)->FindClass(env, "java/lang/String");
    jobjectArray array = string_class
        ? (*env)->NewObjectArray(env, (jsize)total, string_class, NULL) : NULL;
    if (string_class) (*env)->DeleteLocalRef(env, string_class);
    if (!array) {
        (*env)->ExceptionClear(env);
        return NULL;
    }
    jsize at = 0;
    bool ok = true;
    for (size_t i = skip; ok && i < count; i++) {
        ok = android_array_put(env, array, at++, items[i], kind, i);
    }
    for (size_t i = 0; ok && i < 2u; i++) {
        if (extras[i]) ok = android_array_put(env, array, at++, extras[i], kind, count + i);
    }
    if (ok) return array;
    (*env)->DeleteLocalRef(env, array);
    return NULL;
}

/* LauncherActivity.startTitle with the launch as Java strings. A value that cannot be one stops
   here, named in the log, before anything reaches Java. */
static bool android_start_title(JNIEnv *env, const char *executable_path, const char * const *argv,
                                const char * const *envp, const char *working_directory,
                                const char *output_log_path, const char *pid_env,
                                const char *exit_env, unsigned stick_launch) {
    const bool has_cwd = working_directory && working_directory[0];
    const bool has_log = output_log_path && output_log_path[0];
    if ((*env)->PushLocalFrame(env, 64) != 0) {
        (*env)->ExceptionClear(env);
        return false;
    }
    bool ok = false;
    jstring cwd = NULL, log = NULL;
    jobjectArray args = NULL, environment = NULL;
    jstring library = (jstring)nk_platform_android_new_string(env, executable_path,
                                                              "the library path", false);
    /* argv[0] is the program path on the desktop; SDL supplies its own argv[0]. */
    if (library) args = android_string_array(env, argv, argv && argv[0] ? 1u : 0u, "argument", NULL, NULL);
    if (args) environment = android_string_array(env, envp, 0u, "environment entry", pid_env, exit_env);
    if (environment && has_cwd) {
        cwd = (jstring)nk_platform_android_new_string(env, working_directory, "the package folder", false);
    }
    if (environment && has_log && (cwd || !has_cwd)) {
        log = (jstring)nk_platform_android_new_string(env, output_log_path, "the log path", false);
    }
    if (environment && (cwd || !has_cwd) && (log || !has_log)) {
        ok = (*env)->CallStaticBooleanMethod(env, s_android_launcher_class, s_android_start_title,
                                             library, args, environment, cwd, log,
                                             (jint)stick_launch) == JNI_TRUE;
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            ok = false;
        }
    }
    (*env)->PopLocalFrame(env, NULL);
    return ok;
}

bool nk_platform_spawn_process(
    const char *executable_path,
    const char * const *argv,
    const char * const *envp,
    const char *working_directory,
    const char *output_log_path,
    NkProcessHandle *out_process
) {
    return nk_platform_spawn_process_at_priority(executable_path, argv, envp,
                                                 working_directory, output_log_path,
                                                 NK_PROCESS_PRIORITY_NORMAL, out_process);
}

bool nk_platform_title_holds_launch_lock(void) {
    return true;
}

/* LauncherActivity.StickLock: the title of `launch` asks for the stick's locked descriptor. */
JNIEXPORT jint JNICALL Java_io_github_jstar269_nakagawa_LauncherActivity_takeStickLock(
    JNIEnv *env, jclass cls, jint launch);
JNIEXPORT jint JNICALL Java_io_github_jstar269_nakagawa_LauncherActivity_takeStickLock(
    JNIEnv *env, jclass cls, jint launch) {
    (void)env;
    (void)cls;
    return (jint)android_stick_take((unsigned)launch);
}

/* A zombie still answers kill(pid, 0). Leave its status for the player's waitpid. */
JNIEXPORT jboolean JNICALL Java_io_github_jstar269_nakagawa_LauncherActivity_childExitedWithoutReaping(
    JNIEnv *env, jclass cls, jint pid);
JNIEXPORT jboolean JNICALL Java_io_github_jstar269_nakagawa_LauncherActivity_childExitedWithoutReaping(
    JNIEnv *env, jclass cls, jint pid) {
    (void)env;
    (void)cls;
    siginfo_t info = {0};
    return pid > 0 && waitid(P_PID, (id_t)pid, &info, WEXITED | WNOHANG | WNOWAIT) == 0 &&
           info.si_pid == pid;
}

/* Starts the title, which gets the stick's lock when lock_fd is its descriptor (-1: none). */
static bool android_spawn_title(const char *executable_path, const char *const *argv,
                                const char *const *envp, const char *working_directory,
                                const char *output_log_path, NkProcessPriority priority,
                                int lock_fd, NkProcessHandle *out_process) {
    if (!executable_path || !out_process) return false;
    memset(out_process, 0, sizeof(*out_process));
    /* A title starts as an Android activity, which takes no priority: a low one is
       refused rather than started at normal priority. */
    if (priority != NK_PROCESS_PRIORITY_NORMAL) {
        out_process->spawn_error = ENOTSUP;
        return false;
    }
    if (!s_android_vm || !s_android_start_title) {
        out_process->spawn_error = ENOSYS;
        return false;
    }
    unsigned serial = ++s_android_launch_serial;
    char pid_file[NK_MAX_PATH];
    char exit_file[NK_MAX_PATH];
    char pid_env[NK_MAX_PATH + 32];
    char exit_env[NK_MAX_PATH + 32];
    if (!android_launch_file(serial, "pid", pid_file, sizeof(pid_file)) ||
        !android_launch_file(serial, "exit", exit_file, sizeof(exit_file))) {
        out_process->spawn_error = ENAMETOOLONG;
        return false;
    }
    (void)unlink(pid_file);
    (void)unlink(exit_file);
    char stop_file[NK_MAX_PATH];
    if (android_launch_file(serial, "stop", stop_file, sizeof(stop_file))) (void)unlink(stop_file);
    snprintf(pid_env, sizeof(pid_env), "NK_ANDROID_PID_FILE=%s", pid_file);
    snprintf(exit_env, sizeof(exit_env), "NK_ANDROID_EXIT_FILE=%s", exit_file);

    bool attached;
    JNIEnv *env = android_thread_env(&attached);
    if (!env) {
        out_process->spawn_error = ENOSYS;
        return false;
    }
    const bool locked = lock_fd >= 0;
    if (locked && !android_stick_offer(serial, lock_fd)) {
        out_process->spawn_error = errno;
    } else if (!android_start_title(env, executable_path, argv, envp, working_directory,
                                    output_log_path, pid_env, exit_env, locked ? serial : 0u)) {
        out_process->spawn_error = ECHILD;
        android_stick_withdraw(serial);
    }
    if (attached) (*s_android_vm)->DetachCurrentThread(s_android_vm);
    if (out_process->spawn_error != 0) return false;
    out_process->native_handle = (void *)(uintptr_t)serial;
    out_process->process_id = 0;   /* learned from the pid file */
    out_process->is_active = true;
    return true;
}

bool nk_platform_spawn_process_at_priority(const char *executable_path, const char *const *argv,
                                           const char *const *envp, const char *working_directory,
                                           const char *output_log_path, NkProcessPriority priority,
                                           NkProcessHandle *out_process) {
    return android_spawn_title(executable_path, argv, envp, working_directory, output_log_path,
                               priority, -1, out_process);
}

bool nk_platform_spawn_locked_process(const char *executable_path,
                                      const char *const *argv, const char *const *envp,
                                      const char *working_directory, const char *output_log_path,
                                      const NkFileLock *lock, NkProcessHandle *out_process) {
    return lock && lock->held &&
           android_spawn_title(executable_path, argv, envp, working_directory, output_log_path,
                               NK_PROCESS_PRIORITY_NORMAL, lock->fd, out_process);
}

static bool android_read_int(const char *path, int *out, NkProcessHandle *title) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    int value = 0;
    bool ok = fscanf(f, "%d", &value) == 1;
    if (ok && title && value == 127 && fgetc(f) == ' ') {
        char *reason = title->android_start_failure;
        size_t n = fread(reason, 1, sizeof(title->android_start_failure), f);
        if (n && feof(f) && !ferror(f) && reason[n - 1] == '\n' && !memchr(reason, '\0', n)) {
            reason[n - 1] = '\0';
        } else {
            reason[0] = '\0';
        }
    }
    fclose(f);
    if (ok) *out = value;
    return ok;
}

typedef enum {
    ANDROID_TITLE_ENDED,     /* no such process, or its number is another process's now */
    ANDROID_TITLE_RUNNING,
    ANDROID_TITLE_UNKNOWN    /* could not check the lock */
} AndroidTitleState;

/* Android can hide a live title's /proc entry (#6317). TitleLibrary.recordStart locks
   this launch's file before publishing the pid. A reused pid owns no such lock (#5574). */
static AndroidTitleState android_title_state(const NkProcessHandle *process) {
    int pid = process->process_id;
    if (kill((pid_t)pid, 0) != 0) {
        return errno == ESRCH || errno == EPERM ? ANDROID_TITLE_ENDED : ANDROID_TITLE_UNKNOWN;
    }
    char path[NK_MAX_PATH];
    if (!android_launch_file((unsigned)(uintptr_t)process->native_handle, "lock", path,
                             sizeof(path))) return ANDROID_TITLE_UNKNOWN;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
    if (fd < 0) return ANDROID_TITLE_UNKNOWN;
    struct flock lock = { .l_type = F_RDLCK, .l_whence = SEEK_SET };
    int result = fcntl(fd, F_GETLK, &lock);
    close(fd);
    if (result < 0) return ANDROID_TITLE_UNKNOWN;
    return lock.l_type == F_WRLCK && lock.l_pid == pid ? ANDROID_TITLE_RUNNING : ANDROID_TITLE_ENDED;
}

static bool android_learn_pid(NkProcessHandle *process) {
    char path[NK_MAX_PATH];
    int value = 0;
    if (process->process_id <= 0 &&
        android_launch_file((unsigned)(uintptr_t)process->native_handle, "pid", path, sizeof(path)) &&
        android_read_int(path, &value, NULL) && value > 0) {
        process->process_id = value;
    }
    return process->process_id > 0;
}

/* Tells a title whose process does not exist yet not to start. The file outlives the handle:
   the title that finds it removes it, and so does a launch of the same name. */
static bool android_refuse_start(const NkProcessHandle *process) {
    char path[NK_MAX_PATH];
    if (!android_launch_file((unsigned)(uintptr_t)process->native_handle, "stop", path,
                             sizeof(path))) return false;
    int fd = open(path, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    close(fd);
    return true;
}

bool nk_platform_process_priority(const NkProcessHandle *process, NkProcessPriority *out) {
    if (android_tool_child(process)) return posix_child_priority(process, out);
    return false;
}

/* The title is gone, and with it the offer of a stick lock that it never took. */
static bool android_title_ended(NkProcessHandle *process, int exit_code) {
    android_stick_withdraw((unsigned)(uintptr_t)process->native_handle);
    process->cached_exit_code = exit_code;
    process->has_cached_exit = true;
    process->is_active = false;
    return false;
}

bool nk_platform_is_process_running(NkProcessHandle *process) {
    if (android_tool_child(process)) return posix_child_is_running(process);
    if (!process || !process->is_active) return false;
    unsigned serial = (unsigned)(uintptr_t)process->native_handle;
    char path[NK_MAX_PATH];
    int value = 0;
    if (android_launch_file(serial, "exit", path, sizeof(path)) && android_read_int(path, &value, process)) {
        /* It recorded its end, which it does last. After a stop, a process that is still
           there all the same gets the kill too: nobody would look at it again. */
        if (process->stop_requested && android_learn_pid(process) &&
            android_title_state(process) == ANDROID_TITLE_RUNNING) {
            (void)kill((pid_t)process->process_id, SIGKILL);
        }
        return android_title_ended(process, value);
    }
    if (!android_learn_pid(process)) {
        /* The title process has not started yet. After a stop it must not start any more; while
           that cannot be recorded it still counts as running, and the next look tries again. */
        if (!process->stop_requested || !android_refuse_start(process)) return true;
        if (!android_learn_pid(process)) return android_title_ended(process, -1);
    }
    /* Leave the stop file before the kill in case Android restarts this activity.
       Check the owner again after creating the file. The title may have ended meanwhile. */
    AndroidTitleState state = android_title_state(process);
    if (state == ANDROID_TITLE_RUNNING && process->stop_requested) {
        (void)android_refuse_start(process);
        state = android_title_state(process);
        if (state == ANDROID_TITLE_RUNNING) (void)kill((pid_t)process->process_id, SIGKILL);
    }
    if (state != ANDROID_TITLE_ENDED) return true;
    /* Gone. It may have recorded its status between the first check and now. */
    const bool recorded = android_launch_file(serial, "exit", path, sizeof(path)) &&
                          android_read_int(path, &value, process);
    return android_title_ended(process, recorded ? value : -1);
}

int nk_platform_wait_process(NkProcessHandle *process, int timeout_ms) {
    if (android_tool_child(process)) return posix_child_wait(process, timeout_ms);
    if (!process) return -1;
    struct timespec start;
    if (clock_gettime(CLOCK_MONOTONIC, &start) != 0) return -1;
    for (;;) {
        if (!nk_platform_is_process_running(process)) {
            return process->has_cached_exit ? process->cached_exit_code : -1;
        }
        if (timeout_ms >= 0) {
            struct timespec now;
            if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return -1;
            long long elapsed = (long long)(now.tv_sec - start.tv_sec) * 1000LL +
                                (now.tv_nsec - start.tv_nsec) / 1000000L;
            if (elapsed >= timeout_ms) return -1;   /* still running; the handle stays valid */
        }
        struct timespec slice = { 0, 10L * 1000L * 1000L };
        nanosleep(&slice, NULL);
    }
}

bool nk_platform_bring_process_window_to_front(const NkProcessHandle *process) {
    (void)process;
    return false;   /* TitleActivity is started in front of the launcher already */
}

void nk_platform_terminate_process(NkProcessHandle *process) {
    if (android_tool_child(process)) {
        posix_child_terminate(process);
        return;
    }
    if (!process || !process->is_active) return;
    process->stop_requested = true;   /* nk_platform_is_process_running sends the kill */
    (void)nk_platform_wait_process(process, 1000);
    if (process->is_active && process->process_id > 0 &&
        android_title_state(process) == ANDROID_TITLE_UNKNOWN) {
        __android_log_print(ANDROID_LOG_ERROR, "nakagawa",
                            "TITLE_STOP_REFUSED pid=%d: could not check that this process is "
                            "the game, so it was not stopped", process->process_id);
    }
}

void nk_platform_close_process(NkProcessHandle *process) {
    if (android_tool_child(process)) {
        posix_child_close(process);
        return;
    }
    if (!process) return;
    unsigned serial = (unsigned)(uintptr_t)process->native_handle;
    char path[NK_MAX_PATH];
    if (serial && !process->is_active && android_launch_file(serial, "lock", path, sizeof(path))) (void)unlink(path);
    if (serial && android_launch_file(serial, "pid", path, sizeof(path))) (void)unlink(path);
    if (serial && android_launch_file(serial, "exit", path, sizeof(path))) (void)unlink(path);
    process->native_handle = NULL;
    process->job_handle = NULL;
    process->process_id = 0;
    process->is_active = false;
    process->has_cached_exit = false;
    process->cached_exit_code = 0;
    process->android_start_failure[0] = '\0';
    process->stop_requested = false;
    process->stop_forced_ms = 0u;
}

/* stdout and stderr of an app process go nowhere; copy them, line by line, to the system log
   and to a file: the run log when the launcher named one (NK_ANDROID_LOG_FILE, as the desktop
   child's streams are), else the process's own log in the logs folder
   (nk_platform_setup_standard_streams). Some devices' system logs keep no verbose or info lines
   at all, so the file is the record that always has them. */
static int s_android_log_pipe[2] = { -1, -1 };
static char s_android_log_tag[32] = "nakagawa";
/* The file and the three below are shared by the pump thread and the thread that opens the
   process's own log, so they change only under the lock. */
static pthread_mutex_t s_android_log_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *s_android_log_file;
/* The process's own log, which it rotates; empty for a run log the launcher named and reads. */
static char s_android_log_path[NK_MAX_PATH];
static long s_android_log_bytes;
/* A write to the file failed and was reported; cleared by the next one that succeeds. */
static bool s_android_log_write_failed;
static pthread_t s_android_log_thread;
static bool s_android_log_thread_running;

/* A file of the process's own log is set aside at this size, so the log stays bounded: the
   current file and NK_ANDROID_LOG_KEEP earlier copies. */
#define NK_ANDROID_LOG_MAX_BYTES (1L << 20)
#define NK_ANDROID_LOG_KEEP 4u

/* The run log the launcher named (#3750) keeps growing in length, because the launcher reads it
   by offset while the game appends to it, but not on the disk: beyond its first
   NK_ANDROID_RUN_LOG_HEAD_BYTES and its last NK_ANDROID_RUN_LOG_TAIL_BYTES (what
   nk_launch_keep_run_log keeps: NK_LAUNCH_RUN_LOG_MAX_BYTES) its blocks are given back and read
   as zeros. The launcher may read only once the game ends. Keep problem marks apart from
   events, with room for four times the 64 marks the launcher saves, even if a game prints them. */
#define NK_ANDROID_RUN_LOG_HEAD_BYTES ((int64_t)1 << 20)
#define NK_ANDROID_RUN_LOG_TAIL_BYTES ((int64_t)16 << 20)
#define NK_ANDROID_RUN_LOG_EVENT_BLOCKS 1024u
#define NK_ANDROID_RUN_LOG_MARKS 256u
#define NK_ANDROID_RUN_LOG_STEP_BYTES ((int64_t)64 << 10)
#define NK_ANDROID_RUN_LOG_BLOCK ((int64_t)4096)
/* fallocate's flags (linux/falloc.h), named here so no kernel header is needed. */
#define NK_FALLOC_FL_KEEP_SIZE 0x01
#define NK_FALLOC_FL_PUNCH_HOLE 0x02
/* Everything before this offset is settled: given back, or kept for good. */
static int64_t s_android_run_log_settled;
static unsigned s_android_run_log_event_blocks;
static bool s_android_run_log_events_dropped;
static unsigned s_android_run_log_marks;
static bool s_android_run_log_marks_dropped;

enum AndroidRunLogBlock { LOG_DROP, LOG_EVENT, LOG_MARK };

/* Mark the blocks of data[at, at + STEP) that hold part of an event line or the newline before
   it (the launcher's reader needs that newline: a line it joins after zeros is no line). The
   launcher takes no line longer than 1023 bytes, so one block on either side is enough. */
static void android_run_log_mark_events(const char *data, size_t size, enum AndroidRunLogBlock *keep) {
    static const char mark[] = "SR_MARK: ";
    /* Process marks last so a shared block never costs an event block. */
    static const char *const marks[] = { "BOOT_EVENT", "SEMANTIC_BOUNDARY: ", mark };
    const size_t block = (size_t)NK_ANDROID_RUN_LOG_BLOCK;
    const size_t blocks = (size_t)(NK_ANDROID_RUN_LOG_STEP_BYTES / NK_ANDROID_RUN_LOG_BLOCK);
    for (size_t m = 0; m < sizeof(marks) / sizeof(marks[0]); ++m) {
        const size_t length = strlen(marks[m]);
        const bool problem = marks[m] == mark;
        const char *from = data;
        while ((from = memchr(from, marks[m][0], size - (size_t)(from - data))) != NULL) {
            const size_t at = (size_t)(from - data);
            size_t first = at;
            size_t last = at;
            if (size - first < length || memcmp(from, marks[m], length) != 0) {
                ++from;
                continue;
            }
            while (first > 0 && data[first] != '\n') --first;
            while (last + 1u < size && data[last] != '\n') ++last;
            from += length;
            if (problem) {
                /* Match launch_run_log_read_marks: start of line, at most 160 bytes with LF. */
                if (last < block || first >= size - block || data[first] != '\n' ||
                    first + 1u != at || last - first > 160u) continue;
                if (s_android_run_log_marks == NK_ANDROID_RUN_LOG_MARKS) {
                    if (!s_android_run_log_marks_dropped) {
                        s_android_run_log_marks_dropped = true;
                        __android_log_print(ANDROID_LOG_WARN, s_android_log_tag,
                                            "NK_RUN_LOG_MARKS_DROPPED: the run log already keeps "
                                            "%u problem marks", NK_ANDROID_RUN_LOG_MARKS);
                    }
                    continue;
                }
                /* A line across two steps is seen twice. Count it where it ends. */
                if (last < size - block) ++s_android_run_log_marks;
            }
            for (size_t b = first / block; b <= last / block; ++b) {
                if (b >= 1u && b <= blocks) keep[b - 1u] = problem ? LOG_MARK : LOG_EVENT;
            }
        }
    }
}

/* Give back what lies between the head and the tail of the run log. False (with errno) when the
   file system refuses or a read fails. Called with the lock held. */
static bool android_run_log_trim(int fd) {
    static char data[NK_ANDROID_RUN_LOG_STEP_BYTES + 2 * NK_ANDROID_RUN_LOG_BLOCK];
    enum { BLOCKS = (int)(NK_ANDROID_RUN_LOG_STEP_BYTES / NK_ANDROID_RUN_LOG_BLOCK) };
    struct stat info;
    if (fstat(fd, &info) != 0) return false;
    if (s_android_run_log_settled < NK_ANDROID_RUN_LOG_HEAD_BYTES) {
        s_android_run_log_settled = NK_ANDROID_RUN_LOG_HEAD_BYTES;
    }
    while (s_android_run_log_settled + NK_ANDROID_RUN_LOG_STEP_BYTES <=
           (int64_t)info.st_size - NK_ANDROID_RUN_LOG_TAIL_BYTES) {
        const int64_t start = s_android_run_log_settled;
        enum AndroidRunLogBlock keep[BLOCKS + 1] = { LOG_DROP };
        size_t got = 0;
        while (got < sizeof(data)) {
            ssize_t n = pread(fd, data + got, sizeof(data) - got,
                              (off_t)(start - NK_ANDROID_RUN_LOG_BLOCK + (int64_t)got));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return false;
            if (n == 0) { errno = EIO; return false; }   /* the tail lies beyond: never the end */
            got += (size_t)n;
        }
        android_run_log_mark_events(data, sizeof(data), keep);
        for (int b = 0; b < BLOCKS; ++b) {
            if (keep[b] != LOG_EVENT) continue;
            if (s_android_run_log_event_blocks < NK_ANDROID_RUN_LOG_EVENT_BLOCKS) {
                ++s_android_run_log_event_blocks;
                continue;
            }
            keep[b] = LOG_DROP;
            if (!s_android_run_log_events_dropped) {
                s_android_run_log_events_dropped = true;
                __android_log_print(ANDROID_LOG_WARN, s_android_log_tag,
                                    "NK_RUN_LOG_EVENTS_DROPPED: the run log already keeps %u "
                                    "blocks of events; older ones leave the file from here on",
                                    NK_ANDROID_RUN_LOG_EVENT_BLOCKS);
            }
        }
        keep[BLOCKS] = LOG_EVENT;   /* ends the last run */
        for (int b = 0; b < BLOCKS; ++b) {
            int end = b;
            while (!keep[end]) ++end;
            if (end == b) continue;
            if (syscall(SYS_fallocate, fd, NK_FALLOC_FL_PUNCH_HOLE | NK_FALLOC_FL_KEEP_SIZE,
                        (off_t)(start + b * NK_ANDROID_RUN_LOG_BLOCK),
                        (off_t)((end - b) * NK_ANDROID_RUN_LOG_BLOCK)) != 0) {
                return false;
            }
            b = end;
        }
        s_android_run_log_settled = start + NK_ANDROID_RUN_LOG_STEP_BYTES;
    }
    return true;
}

static void android_log_line(const char *line) {
    __android_log_write(ANDROID_LOG_INFO, s_android_log_tag, line);
    pthread_mutex_lock(&s_android_log_lock);
    if (s_android_log_file) {
        int n = fprintf(s_android_log_file, "%s\n", line);
        bool wrote = n > 0;
        if (fflush(s_android_log_file) != 0) wrote = false;
        if (wrote) {
            s_android_log_bytes += n;
            s_android_log_write_failed = false;
        } else if (!s_android_log_write_failed) {
            /* Said once, until a line is written again (a full disk would fail every line). */
            int error = errno;
            s_android_log_write_failed = true;
            __android_log_print(ANDROID_LOG_ERROR, s_android_log_tag,
                                "NK_LOG_WRITE_FAILED %s (%s): lines are missing from the file "
                                "until a write succeeds; the system log still has them",
                                s_android_log_path[0] ? s_android_log_path : "the run log",
                                strerror(error));
        }
        if (!s_android_log_path[0] && s_android_log_bytes >= NK_ANDROID_RUN_LOG_STEP_BYTES) {
            s_android_log_bytes = 0;
            if (!android_run_log_trim(fileno(s_android_log_file))) {
                /* No bound can be kept here, so the file stops growing instead (#3750). */
                int error = errno;
                __android_log_print(ANDROID_LOG_ERROR, s_android_log_tag,
                                    "NK_RUN_LOG_STOPPED (%s): the run log cannot give its middle "
                                    "back; output goes to the system log only", strerror(error));
                fprintf(s_android_log_file, "[nakagawa] OUTPUT_STOPPED: this file could not be "
                        "kept within its size limit (%s); the rest of this run's output is only "
                        "in the system log\n", strerror(error));
                fclose(s_android_log_file);
                s_android_log_file = NULL;
            }
        } else if (s_android_log_path[0] && s_android_log_bytes >= NK_ANDROID_LOG_MAX_BYTES) {
            fclose(s_android_log_file);
            if (!nk_platform_rotate_log_files(s_android_log_path, NK_ANDROID_LOG_KEEP)) {
                __android_log_print(ANDROID_LOG_ERROR, s_android_log_tag,
                                    "NK_LOG_ROTATE_FAILED %s: an earlier copy was not set aside",
                                    s_android_log_path);
            }
            s_android_log_file = fopen(s_android_log_path, "we");
            s_android_log_bytes = 0;
            if (!s_android_log_file) {
                __android_log_print(ANDROID_LOG_ERROR, s_android_log_tag,
                                    "NK_LOG_FILE_UNAVAILABLE %s (%s): output goes to the system "
                                    "log only", s_android_log_path, strerror(errno));
                s_android_log_path[0] = '\0';
            }
        }
    }
    pthread_mutex_unlock(&s_android_log_lock);
}

static void *android_log_pump(void *arg) {
    (void)arg;
    char buf[1024];
    size_t used = 0;
    for (;;) {
        ssize_t n = read(s_android_log_pipe[0], buf + used, sizeof(buf) - 1u - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        used += (size_t)n;
        size_t start = 0;
        for (size_t i = 0; i < used; i++) {
            if (buf[i] != '\n') continue;
            buf[i] = '\0';
            android_log_line(buf + start);
            start = i + 1u;
        }
        if (start < used) memmove(buf, buf + start, used - start);
        used -= start;
        if (used == sizeof(buf) - 1u) {   /* an overlong line: emit what there is */
            buf[used] = '\0';
            android_log_line(buf);
            used = 0;
        }
    }
    if (used > 0) {   /* a last line with no newline */
        buf[used] = '\0';
        android_log_line(buf);
    }
    return NULL;
}

/* The process's own log, <logs folder>/<name>, for a process the launcher gave no run log (the
   launcher itself): earlier runs' files are set aside first (name.1.ext, name.2.ext and on),
   and the file is set aside again whenever it reaches NK_ANDROID_LOG_MAX_BYTES. It is written
   only in the app's own files folder. */
static void android_open_own_log(const char *name) {
    char dir[NK_MAX_PATH];
    char path[NK_MAX_PATH];
    if (!name || !name[0] || !s_android_log_thread_running) return;
    pthread_mutex_lock(&s_android_log_lock);
    bool has_file = s_android_log_file != NULL;
    pthread_mutex_unlock(&s_android_log_lock);
    if (has_file) return;   /* the run log the launcher named, and reads */
    if (!nk_platform_get_path(NK_PATH_LOGS, dir, sizeof(dir)) || !nk_platform_mkdir_p(dir)) {
        __android_log_print(ANDROID_LOG_ERROR, s_android_log_tag,
                            "NK_LOG_FILE_UNAVAILABLE: no logs folder; output goes to the system "
                            "log only");
        return;
    }
    int n = snprintf(path, sizeof(path), "%s/%s", dir, name);
    if (n <= 0 || (size_t)n >= sizeof(path)) return;
    if (!nk_platform_rotate_log_files(path, NK_ANDROID_LOG_KEEP)) {
        __android_log_print(ANDROID_LOG_ERROR, s_android_log_tag,
                            "NK_LOG_ROTATE_FAILED %s: an earlier copy was not set aside", path);
    }
    FILE *file = fopen(path, "we");
    if (!file) {
        __android_log_print(ANDROID_LOG_ERROR, s_android_log_tag,
                            "NK_LOG_FILE_UNAVAILABLE %s (%s): output goes to the system log only",
                            path, strerror(errno));
        return;
    }
    pthread_mutex_lock(&s_android_log_lock);
    s_android_log_file = file;
    snprintf(s_android_log_path, sizeof(s_android_log_path), "%s", path);
    s_android_log_bytes = 0;
    pthread_mutex_unlock(&s_android_log_lock);
    printf("[PLAYER] Log file: %s (earlier ones beside it, up to %u)\n", path,
           NK_ANDROID_LOG_KEEP);
}

bool nk_platform_host_startup(const char *log_tag) {
    const char *app_dir = getenv("NK_ANDROID_APP_DIR");
    if (log_tag && log_tag[0]) snprintf(s_android_log_tag, sizeof(s_android_log_tag), "%s", log_tag);
    const char *log_path = getenv("NK_ANDROID_LOG_FILE");
    if (log_path && log_path[0]) {
        FILE *file = fopen(log_path, "a+e");   /* read too: the trim looks for event lines */
        pthread_mutex_lock(&s_android_log_lock);
        s_android_log_file = file;
        s_android_log_path[0] = '\0';
        s_android_log_bytes = 0;
        s_android_run_log_settled = 0;
        s_android_run_log_event_blocks = 0;
        s_android_run_log_events_dropped = false;
        s_android_run_log_marks = 0;
        s_android_run_log_marks_dropped = false;
        pthread_mutex_unlock(&s_android_log_lock);
    }
    /* O_CLOEXEC: a child the runtime starts keeps no copy of the pipe's own write end, which would
       hold off the end of file nk_platform_host_shutdown waits for. The standard streams it gets
       are dup2() copies, inherited as on the desktop. */
    if (s_android_log_pipe[0] < 0 && pipe2(s_android_log_pipe, O_CLOEXEC) == 0) {
        pthread_t thread;
        setvbuf(stdout, NULL, _IOLBF, 0);
        setvbuf(stderr, NULL, _IOLBF, 0);
        (void)dup2(s_android_log_pipe[1], STDOUT_FILENO);
        (void)dup2(s_android_log_pipe[1], STDERR_FILENO);
        if (pthread_create(&thread, NULL, android_log_pump, NULL) == 0) {
            s_android_log_thread = thread;
            s_android_log_thread_running = true;
        }
    }
    /* SDL_GetBasePath() is "./" on Android: the folder the app unpacked its bundled files to
       (fonts) is made the working directory so that relative base resolves there. */
    if (!app_dir || !app_dir[0] || chdir(app_dir) != 0) {
        __android_log_print(ANDROID_LOG_ERROR, s_android_log_tag,
                            "NK_ANDROID_APP_DIR is not set or not a folder (%s); bundled files "
                            "will not be found", app_dir ? app_dir : "unset");
        return false;
    }
    return true;
}

void nk_platform_host_shutdown(void) {
    if (!s_android_log_thread_running) return;
    s_android_log_thread_running = false;
    fflush(stdout);
    fflush(stderr);
    /* The pump reads until every write end is closed: the two standard streams and the pipe's
       own. Then it has written every line, and it ends. */
    int null_fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (null_fd >= 0) {
        (void)dup2(null_fd, STDOUT_FILENO);
        (void)dup2(null_fd, STDERR_FILENO);
        close(null_fd);
    }
    close(s_android_log_pipe[1]);
    s_android_log_pipe[1] = -1;
    (void)pthread_join(s_android_log_thread, NULL);
    pthread_mutex_lock(&s_android_log_lock);
    if (s_android_log_file) {
        fclose(s_android_log_file);
        s_android_log_file = NULL;
    }
    s_android_log_path[0] = '\0';
    s_android_log_write_failed = false;
    pthread_mutex_unlock(&s_android_log_lock);
}
#else
bool nk_platform_android_import_environment(void *jni_env) {
    (void)jni_env;
    return true;
}

bool nk_platform_host_startup(const char *log_tag) {
    (void)log_tag;
    return true;
}

void nk_platform_host_shutdown(void) {}
#endif

bool nk_platform_local_time_zone(int *standard_minutes, bool *daylight_now) {
    time_t now = time(NULL);
    time_t as_standard;
    struct tm local;
    struct tm utc;
    if (!standard_minutes || !daylight_now || now == (time_t)-1) return false;
    if (!localtime_r(&now, &local) || !gmtime_r(&now, &utc)) return false;
    /* The UTC clock read back as local standard time lands the standard offset before now. */
    utc.tm_isdst = 0;
    as_standard = mktime(&utc);
    if (as_standard == (time_t)-1) return false;
    *standard_minutes = (int)(difftime(now, as_standard) / 60.0);
    *daylight_now = local.tm_isdst > 0;
    return true;
}

#if defined(__ANDROID__)
/* "Remove animations" (Settings > Accessibility) sets the system's animator duration scale to 0,
   and this process's ValueAnimator follows that setting as it changes: areAnimatorsEnabled is
   false while it is 0 (API 26; the app's minimum is 29). Called on a thread Java knows (the
   player's loop runs on SDL's); any other thread, or a call that throws, reads false. */
bool nk_platform_prefers_reduced_motion(void) {
    JNIEnv *env = NULL;
    if (!s_android_vm || !s_android_animator_class ||
        (*s_android_vm)->GetEnv(s_android_vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK || !env) {
        return false;
    }
    jboolean enabled = (*env)->CallStaticBooleanMethod(env, s_android_animator_class,
                                                       s_android_animators_enabled);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return false;
    }
    return !enabled;
}
#else
bool nk_platform_prefers_reduced_motion(void) {
    return false;
}
#endif

#if defined(__ANDROID__)
/* One request of HttpsGet, used on the thread that made it. */
#define NK_ANDROID_HTTPS_CHUNK 65536
#define NK_ANDROID_HTTPS_WAITING (-2)   /* HttpsGet.WAITING */
#define NK_ANDROID_HTTPS_NO_ANSWER (-1) /* HttpsGet.NO_ANSWER */
struct NkAndroidHttps {
    jobject get;          /* the HttpsGet, a global reference */
    jbyteArray chunk;     /* one read's bytes, a global reference */
    NkAndroidHttpsGoOn go_on;
    void *go_on_context;
    bool ended;           /* a read failed or go_on said no: no later read is made */
    bool attached;        /* this request attached its thread to Java, and detaches it */
};

static void android_thread_detach(bool attached) {
    if (attached) (*s_android_vm)->DetachCurrentThread(s_android_vm);
}

/* A String member of the answer into out, or `instead` when it does not fit or is not valid text.
   Empty when null. */
static void android_https_text(JNIEnv *env, jobject get, jfieldID member, char *out,
                               size_t out_size, const char *instead) {
    out[0] = '\0';
    jstring value = (jstring)(*env)->GetObjectField(env, get, member);
    if (!value) return;
    const size_t count = (size_t)(*env)->GetStringLength(env, value);
    jchar *units = count < out_size ? (jchar *)malloc((count + 1u) * sizeof(*units)) : NULL;
    if (units && count) (*env)->GetStringRegion(env, value, 0, (jsize)count, units);
    char *text = units ? android_utf8(units, count) : NULL;
    snprintf(out, out_size, "%s", text && strlen(text) < out_size ? text : instead);
    free(text);
    free(units);
    (*env)->DeleteLocalRef(env, value);
}

static bool android_https_goes_on(const NkAndroidHttps *request) {
    return !request->go_on || request->go_on(request->go_on_context);
}

/* Waits for the answer in short steps. HttpsGet's own thread is the one the network holds, so
   this one can ask go_on between two steps and leave (#5211). */
static bool android_https_answered(JNIEnv *env, const NkAndroidHttps *request, jobject get) {
    for (;;) {
        jboolean answered = (*env)->CallBooleanMethod(env, get, s_android_https_answered,
                                                      (jint)NK_ANDROID_HTTPS_WAIT_MS);
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            return false;
        }
        if (answered) return true;
        if (!android_https_goes_on(request)) return false;
    }
}

bool nk_platform_android_https_get(const char *url, const char *user_agent,
                                   NkAndroidHttpsGoOn go_on, void *go_on_context,
                                   NkAndroidHttpsHead *head, NkAndroidHttps **answer) {
    bool attached = false;
    if (!url || !user_agent || !head || !answer) return false;
    *answer = NULL;
    memset(head, 0, sizeof(*head));
    if (!s_android_https_class) return false;
    JNIEnv *env = android_thread_env(&attached);
    if (!env) return false;
    NkAndroidHttps *result = (NkAndroidHttps *)calloc(1u, sizeof(*result));
    if (result) {
        result->go_on = go_on;
        result->go_on_context = go_on_context;
        result->attached = attached;
    }
    /* What the read needs is made first, so a request that is sent can be read. */
    jbyteArray chunk = result ? (*env)->NewByteArray(env, NK_ANDROID_HTTPS_CHUNK) : NULL;
    jstring jurl = chunk ? (jstring)nk_platform_android_new_string(env, url, "the request address", false) : NULL;
    jstring jagent = jurl ? (jstring)nk_platform_android_new_string(env, user_agent, "the user agent", false) : NULL;
    jobject get = jagent ? (*env)->CallStaticObjectMethod(env, s_android_https_class,
                                                          s_android_https_open, jurl, jagent)
                         : NULL;
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        get = NULL;
    }
    bool ok = get && android_https_answered(env, result, get);
    if (ok) {
        head->status = (int)(*env)->GetIntField(env, get, s_android_https_status);
        ok = head->status != NK_ANDROID_HTTPS_NO_ANSWER;
    }
    if (ok) {
        /* A Location too long to keep is kept empty: the redirect rule then refuses it. */
        android_https_text(env, get, s_android_https_location, head->location,
                           sizeof(head->location), "");
        android_https_text(env, get, s_android_https_type, head->media_type,
                           sizeof(head->media_type), "?");
        jlong announced = (*env)->GetLongField(env, get, s_android_https_length);
        head->has_length = announced >= 0;
        head->length = announced >= 0 ? (uint64_t)announced : 0u;
        result->get = (*env)->NewGlobalRef(env, get);
        result->chunk = (jbyteArray)(*env)->NewGlobalRef(env, chunk);
        ok = result->get && result->chunk;
    }
    if (!ok && get) {
        (*env)->CallVoidMethod(env, get, s_android_https_close);
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    }
    if (get) (*env)->DeleteLocalRef(env, get);
    if (jagent) (*env)->DeleteLocalRef(env, jagent);
    if (jurl) (*env)->DeleteLocalRef(env, jurl);
    if (chunk) (*env)->DeleteLocalRef(env, chunk);
    if (!ok) {
        if (result) {
            if (result->get) (*env)->DeleteGlobalRef(env, result->get);
            if (result->chunk) (*env)->DeleteGlobalRef(env, result->chunk);
            free(result);
        }
        android_thread_detach(attached);
        return false;
    }
    *answer = result;
    return true;
}

bool nk_platform_android_https_read(NkAndroidHttps *answer, unsigned char *buffer,
                                    size_t capacity, size_t *bytes_read) {
    JNIEnv *env = NULL;
    if (bytes_read) *bytes_read = 0;
    if (!answer || answer->ended || !buffer || !bytes_read || !s_android_vm ||
        (*s_android_vm)->GetEnv(s_android_vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
        return false;
    }
    if (capacity == 0) return true;
    /* At most the caller's capacity, so no byte is read that the caller cannot take. */
    jint want = capacity < NK_ANDROID_HTTPS_CHUNK ? (jint)capacity : NK_ANDROID_HTTPS_CHUNK;
    jint n;
    for (;;) {
        n = (*env)->CallIntMethod(env, answer->get, s_android_https_read, answer->chunk, want,
                                  (jint)NK_ANDROID_HTTPS_WAIT_MS);
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            n = -1;
        }
        if (n != NK_ANDROID_HTTPS_WAITING) break;
        if (!android_https_goes_on(answer)) break;
    }
    if (n < 0 || n > want) {
        answer->ended = true;
        return false;
    }
    (*env)->GetByteArrayRegion(env, answer->chunk, 0, (jsize)n, (jbyte *)buffer);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        answer->ended = true;
        return false;
    }
    *bytes_read = (size_t)n;
    return true;
}

int nk_platform_android_install_update(const char *apk_path, const char *expected_sha256) {
    bool attached = false;
    JNIEnv *env = s_android_update_class ? android_thread_env(&attached) : NULL;
    if (!env || !apk_path) {
        android_thread_detach(attached);
        return NK_ANDROID_UPDATE_NO_WINDOW;
    }
    int result = NK_ANDROID_UPDATE_FAILED;
    jstring path = (jstring)nk_platform_android_new_string(env, apk_path, "the update file", false);
    jstring digest = path && expected_sha256 ? (jstring)nk_platform_android_new_string(env, expected_sha256, "the update checksum", false) : NULL;
    if (path && digest) {
        result = (int)(*env)->CallStaticIntMethod(env, s_android_update_class,
                                                  s_android_update_install, path, digest);
    }
    if (digest) (*env)->DeleteLocalRef(env, digest);
    if (path) (*env)->DeleteLocalRef(env, path);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        result = NK_ANDROID_UPDATE_FAILED;
    }
    android_thread_detach(attached);
    return result;
}

bool nk_platform_connection_may_charge(void) {
    bool attached = false;
    bool may_charge = true;   /* no answer: the player asks */
    JNIEnv *env = s_android_update_may_charge ? android_thread_env(&attached) : NULL;
    if (env) {
        may_charge = (*env)->CallStaticBooleanMethod(env, s_android_update_class,
                                                     s_android_update_may_charge) == JNI_TRUE;
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            may_charge = true;
        }
    }
    android_thread_detach(attached);
    return may_charge;
}

void nk_platform_android_https_close(NkAndroidHttps *answer) {
    JNIEnv *env = NULL;
    if (!answer) return;
    if (s_android_vm &&
        (*s_android_vm)->GetEnv(s_android_vm, (void **)&env, JNI_VERSION_1_6) == JNI_OK) {
        (*env)->CallVoidMethod(env, answer->get, s_android_https_close);
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        (*env)->DeleteGlobalRef(env, answer->get);
        (*env)->DeleteGlobalRef(env, answer->chunk);
    }
    android_thread_detach(answer->attached);
    free(answer);
}
#else
bool nk_platform_connection_may_charge(void) {
    return false;
}
#endif

bool nk_platform_high_contrast(void) {
    return false;
}

/* ---- Host seam (nk_platform.h) ----------------------------------------------------------- */

bool nk_platform_can_front_process_windows(void) {
    /* X11 and Wayland leave focus to the window manager, which gives a new game window
       focus itself; no POSIX backend raises another process's window. */
    return false;
}

/* The first line of a small /sys file, or "" (#5109). */
static const char *device_sys_line(const char *path, char *out, size_t size) {
    out[0] = '\0';
    FILE *file = fopen(path, "rb");
    if (!file) return out;
    if (!fgets(out, (int)size, file)) out[0] = '\0';
    fclose(file);
    return out;
}

#if defined(NK_PLAYER_STATE_TEST_SEAMS) || defined(NK_PLAYER_UI_REGRESSION_TEST)
static int s_test_device_form = -1;
#endif

NkDeviceForm nk_platform_device_form(void) {
#if defined(NK_PLAYER_STATE_TEST_SEAMS) || defined(NK_PLAYER_UI_REGRESSION_TEST)
    if (s_test_device_form >= 0) return (NkDeviceForm)s_test_device_form;
#endif
    static int form = -1;
    if (form < 0) {
        char vendor[64], product[64];
        NkDeviceFacts facts = {
            nk_platform_host_kind(),
            device_sys_line("/sys/devices/virtual/dmi/id/board_vendor", vendor, sizeof(vendor)),
            device_sys_line("/sys/devices/virtual/dmi/id/product_name", product, sizeof(product)),
            getenv("SteamDeck"),
            getenv("NK_ANDROID_DEVICE_FORM"),
        };
        form = nk_device_form_from(&facts);
    }
    return (NkDeviceForm)form;
}

#if defined(NK_PLAYER_STATE_TEST_SEAMS) || defined(NK_PLAYER_UI_REGRESSION_TEST)
static int s_test_host_kind = -1;

void nk_platform_test_set_host_kind(NkHostKind host) {
    s_test_host_kind = (int)host;
}

void nk_platform_test_set_device_form(int form) {
    s_test_device_form = form;
}
#endif

NkHostKind nk_platform_host_kind(void) {
#if defined(NK_PLAYER_STATE_TEST_SEAMS) || defined(NK_PLAYER_UI_REGRESSION_TEST)
    if (s_test_host_kind >= 0) return (NkHostKind)s_test_host_kind;
#endif
#if defined(__ANDROID__)   /* before __linux__, which Android also defines */
    return NK_HOST_ANDROID;
#elif defined(__APPLE__)
    return NK_HOST_MACOS;
#elif defined(__linux__)
    return NK_HOST_LINUX;
#else
    return NK_HOST_OTHER_POSIX;
#endif
}

bool nk_platform_folder_is_read_only(const char *path) {
    struct statvfs info;
    if (!path || !path[0] || statvfs(path, &info) != 0) return false;
    if (info.f_flag & ST_RDONLY) return true;
    /* A read-only btrfs subvolume on a writable mount has no mount flag; only the
       write check answers, with EROFS before any permission. */
    return access(path, W_OK) != 0 && errno == EROFS;
}

bool nk_platform_linux_steam_find_root(char *root, size_t root_cap,
                                      bool (*has_accounts)(const char *)) {
    char home[NK_MAX_PATH];
    unsigned best_rank = 0u;
    static const char *const suffixes[] = {"/.local/share/Steam", "/.steam/steam"};
    if (!root || root_cap == 0u) return false;
    root[0] = '\0';
    if (nk_platform_host_kind() != NK_HOST_LINUX ||
        nk_platform_env_utf8("HOME", home, sizeof(home)) <= 0 || home[0] != '/') return false;
    for (size_t i = 0u; i < sizeof(suffixes) / sizeof(suffixes[0]); ++i) {
        char candidate[NK_MAX_PATH], userdata[NK_MAX_PATH];
        int n = snprintf(candidate, sizeof(candidate), "%s%s", home, suffixes[i]);
        if (n < 0 || (size_t)n >= sizeof(candidate) || (size_t)n >= root_cap ||
            !nk_platform_dir_exists(candidate)) continue;
        size_t candidate_length = (size_t)n;
        unsigned rank = 1u;
        n = snprintf(userdata, sizeof(userdata), "%s/userdata", candidate);
        if (n >= 0 && (size_t)n < sizeof(userdata) && nk_platform_dir_exists(userdata)) {
            rank = has_accounts(candidate) ? 3u : 2u;
        }
        if (rank > best_rank) {
            memcpy(root, candidate, candidate_length + 1u);
            best_rank = rank;
            if (rank == 3u) break;
        }
    }
    return best_rank != 0u;
}

bool nk_platform_linux_steam_client_running(void) {
    char home[NK_MAX_PATH], path[NK_MAX_PATH], contents[64];
    struct stat info;
    ssize_t length;
    unsigned long value = 0u;
    if (nk_platform_host_kind() != NK_HOST_LINUX) return false;
    if (nk_platform_env_utf8("HOME", home, sizeof(home)) <= 0 || home[0] != '/') return true;
    int n = snprintf(path, sizeof(path), "%s/.steam/steam.pid", home);
    if (n < 0 || (size_t)n >= sizeof(path)) return true;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return errno != ENOENT && errno != ENOTDIR;
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) { close(fd); return true; }
    length = read(fd, contents, sizeof(contents));
    close(fd);
    if (length < 0 || length == (ssize_t)sizeof(contents)) return true;
    if (length > 0 && contents[length - 1] == '\n') {
        --length;
        if (length > 0 && contents[length - 1] == '\r') --length;
    }
    if (length <= 0) return true;
    for (ssize_t i = 0; i < length; ++i) {
        unsigned digit;
        if (contents[i] < '0' || contents[i] > '9') return true;
        digit = (unsigned)(contents[i] - '0');
        if (value > ((unsigned long)INT_MAX - digit) / 10u) return true;
        value = value * 10u + digit;
    }
    if (value == 0u) return true;
    if (kill((pid_t)value, 0) == 0) return true;
    return errno != ESRCH;
}

bool nk_platform_is_path_separator(char c) {
    return c == '/';
}

bool nk_platform_path_is_absolute(const char *path) {
    return path != NULL && path[0] == '/';
}

/* POSIX has no Win32 device namespace or reserved DOS device path names. */
bool nk_platform_path_is_device(const char *path) {
    (void)path;
    return false;
}

bool nk_platform_path_chars_equal(char a, char b) {
    return a == b;
}

const char *nk_platform_env_home_dir(void) {
    return getenv("HOME");
}

const char *nk_platform_env_user_name(void) {
    return getenv("USER");
}

int nk_platform_env_utf8(const char *name, char *out, size_t cap) {
    if (!out || cap == 0) return -1;
    out[0] = '\0';
    const char *value = name ? getenv(name) : NULL;
    if (!value) return 0;
    const size_t n = strlen(value);
    if (n >= cap) return -1;
    memcpy(out, value, n + 1u);
    return 1;
}

bool nk_platform_machine_name_utf8(char *out, size_t cap) {
    char name[256];
    if (!out || cap == 0) return false;
    out[0] = '\0';
    /* POSIX leaves a name cut at the buffer's end without its terminator. */
    if (gethostname(name, sizeof(name)) != 0 || memchr(name, '\0', sizeof(name)) == NULL)
        return false;
    const size_t n = strlen(name);
    if (n == 0 || n >= cap) return false;
    memcpy(out, name, n + 1u);
    return true;
}

unsigned long nk_platform_process_id(void) {
    return (unsigned long)getpid();
}

/* Local pipes are unsupported on POSIX: every open fails and the caller's feature stays
   off. */
bool nk_platform_local_pipe_supported(void) {
    return false;
}

bool nk_platform_local_pipe_open(NkLocalPipe *pipe, const char *name) {
    (void)name;
    if (pipe) memset(pipe, 0, sizeof(*pipe));
    return false;
}

bool nk_platform_local_pipe_write(NkLocalPipe *pipe, const void *data, size_t len,
                                  unsigned timeout_ms) {
    (void)pipe;
    (void)data;
    (void)len;
    (void)timeout_ms;
    return false;
}

long nk_platform_local_pipe_read(NkLocalPipe *pipe, void *buf, size_t cap) {
    (void)pipe;
    (void)buf;
    (void)cap;
    return -1;
}

void nk_platform_local_pipe_close(NkLocalPipe *pipe) {
    if (!pipe) return;
    pipe->handle = NULL;
    pipe->open = false;
}

int nk_platform_last_os_error(void) {
    return errno;
}

void nk_platform_set_last_os_error(int os_error) {
    errno = os_error;
}

void nk_platform_clear_stream_error(void) {
    errno = 0;
}

int nk_platform_last_stream_error(void) {
    return errno;
}

bool nk_platform_os_error_is_disk_full(int os_error) {
#if defined(EDQUOT)
    if (os_error == EDQUOT) return true;
#endif
    return os_error == ENOSPC;
}

bool nk_platform_os_error_is_path_too_long(int os_error) {
    return os_error == ENAMETOOLONG;
}

bool nk_platform_os_error_is_held(int os_error) {
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
    /* move_wait's own error for a file that a test holds. */
    if (g_nk_platform_test_move_held) return os_error == EACCES;
#endif
    (void)os_error;
    return false;
}

bool nk_platform_os_error_is_open_elsewhere(int os_error) {
    (void)os_error;
    return false;
}

void nk_platform_pause(unsigned int milliseconds) {
    struct timespec left = {(time_t)(milliseconds / 1000u),
                            (long)(milliseconds % 1000u) * 1000000L};
    while (nanosleep(&left, &left) != 0 && errno == EINTR) {
    }
}

bool nk_platform_os_error_is_denied(int os_error) {
    return os_error == EACCES || os_error == EPERM || os_error == EROFS;
}

bool nk_platform_find_system_ui_font(char *out_path, size_t out_len) {
    if (!out_path || out_len == 0) return false;
#if defined(__APPLE__)
    static const char *kFiles[] = {
        "/System/Library/Fonts/Supplemental/Arial.ttf",
        "/System/Library/Fonts/Helvetica.ttc",
        "/Library/Fonts/Arial.ttf",
        NULL
    };
#else
    static const char *kFiles[] = {
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/freefont/FreeSans.ttf",
        NULL
    };
#endif
    for (int i = 0; kFiles[i]; i++) {
        FILE *f = fopen(kFiles[i], "rb");
        if (!f) continue;
        fclose(f);
        snprintf(out_path, out_len, "%s", kFiles[i]);
        return true;
    }
    return false;
}

bool nk_platform_harden_library_search(void) {
    /* dlopen of a bare name searches the configured library paths, never the current folder. */
    return true;
}

bool nk_platform_init_utf8_main(int *argc, char ***argv) {
    /* POSIX arguments are already UTF-8 bytes. */
    return argc != NULL && argv != NULL;
}

void nk_platform_setup_standard_streams(const char *fallback_log_name) {
#if defined(__ANDROID__)
    /* The streams reach the system log (nk_platform_host_startup); a process the launcher
       gave no run log also keeps its own file of them. */
    android_open_own_log(fallback_log_name);
#else
    /* The streams already reach the terminal, or the log the launcher gave the child. */
    (void)fallback_log_name;
#endif
}

/* `path` with ".<n>" before its extension (from the last '.' of its last component, unless
   that component starts with it), else at its end. */
static bool numbered_log_path(const char *path, unsigned n, char *out, size_t out_size) {
    const char *slash = strrchr(path, '/');
    const char *leaf = slash ? slash + 1 : path;
    const char *dot = strrchr(leaf, '.');
    if (dot == leaf) dot = NULL;
    size_t stem = dot ? (size_t)(dot - path) : strlen(path);
    int written = snprintf(out, out_size, "%.*s.%u%s", (int)stem, path, n, dot ? dot : "");
    return written > 0 && (size_t)written < out_size;
}

bool nk_platform_rotate_log_files(const char *path, unsigned keep) {
    char from[NK_MAX_PATH];
    char to[NK_MAX_PATH];
    bool ok = true;
    if (!path || !path[0] || strlen(path) >= NK_MAX_PATH) return false;
    if (keep == 0u) return unlink(path) == 0 || errno == ENOENT;
    if (!numbered_log_path(path, keep, to, sizeof(to))) return false;
    if (unlink(to) != 0 && errno != ENOENT) ok = false;
    for (unsigned n = keep; n > 1u; n--) {
        if (!numbered_log_path(path, n - 1u, from, sizeof(from)) ||
            !numbered_log_path(path, n, to, sizeof(to))) {
            return false;
        }
        if (rename(from, to) != 0 && errno != ENOENT) ok = false;
    }
    if (!numbered_log_path(path, 1u, to, sizeof(to))) return false;
    if (rename(path, to) != 0 && errno != ENOENT) ok = false;
    return ok;
}

/* ---- A game's output through its launcher (#3750) ---------------------------------------- */

struct NkOutputPipe {
    int read_fd;
};

#if !defined(__ANDROID__)
bool nk_platform_can_relay_game_output(void) {
    return true;
}

bool nk_platform_spawn_relayed_process(const char *executable_path,
                                       const char *const *argv, const char *const *envp,
                                       const char *working_directory, const NkFileLock *lock,
                                       NkOutputPipe **out_pipe, NkProcessHandle *out_process) {
    if (out_pipe) *out_pipe = NULL;
    if (!executable_path || !out_pipe || !out_process) return false;
    memset(out_process, 0, sizeof(*out_process));
    if (lock && (!lock->held || lock->fd < 0)) return false;
    NkOutputPipe *pipe_ends = (NkOutputPipe *)calloc(1u, sizeof(*pipe_ends));
    if (!pipe_ends) {
        out_process->spawn_error = ENOMEM;
        return false;
    }
    /* Both ends close on exec: the child gets the write end only as its stdout and stderr
       (dup2 clears the flag on those), so no other program the launcher starts holds it. */
    int fds[2];
    if (posix_status_pipe(fds) != 0) {
        out_process->spawn_error = errno;
        free(pipe_ends);
        return false;
    }
    /* A game, so it ends with its launcher (posix_game_spawn). */
    bool ok = posix_game_spawn(executable_path, argv, envp, working_directory, NULL, fds[1],
                               lock ? lock->fd : -1, out_process);
    close(fds[1]);
    if (!ok) {
        close(fds[0]);
        free(pipe_ends);
        return false;
    }
    pipe_ends->read_fd = fds[0];
    *out_pipe = pipe_ends;
    return true;
}
#else
/* A title is an app process of its own here, which writes its run log itself. */
bool nk_platform_can_relay_game_output(void) {
    return false;
}

bool nk_platform_spawn_relayed_process(const char *executable_path,
                                       const char *const *argv, const char *const *envp,
                                       const char *working_directory, const NkFileLock *lock,
                                       NkOutputPipe **out_pipe, NkProcessHandle *out_process) {
    (void)executable_path;
    (void)argv;
    (void)envp;
    (void)working_directory;
    (void)lock;
    if (out_pipe) *out_pipe = NULL;
    if (out_process) {
        memset(out_process, 0, sizeof(*out_process));
        out_process->spawn_error = ENOTSUP;
    }
    return false;
}
#endif

long nk_platform_output_pipe_read(NkOutputPipe *pipe_ends, void *buffer, size_t capacity,
                                  unsigned timeout_ms, int *os_error) {
    if (os_error) *os_error = 0;
    if (!pipe_ends || pipe_ends->read_fd < 0 || !buffer || capacity == 0u) {
        if (os_error) *os_error = EINVAL;
        return NK_OUTPUT_PIPE_ERROR;
    }
    struct pollfd ready;
    memset(&ready, 0, sizeof(ready));
    ready.fd = pipe_ends->read_fd;
    ready.events = POLLIN;
    int timeout = timeout_ms > (unsigned)INT_MAX ? INT_MAX : (int)timeout_ms;
    int polled = poll(&ready, 1u, timeout);
    if (polled == 0) return NK_OUTPUT_PIPE_TIMEOUT;
    if (polled < 0) {
        if (errno == EINTR) return NK_OUTPUT_PIPE_TIMEOUT;
        if (os_error) *os_error = errno;
        return NK_OUTPUT_PIPE_ERROR;
    }
    size_t want = capacity > (size_t)LONG_MAX ? (size_t)LONG_MAX : capacity;
    ssize_t got;
    do {
        got = read(pipe_ends->read_fd, buffer, want);
    } while (got < 0 && errno == EINTR);
    if (got < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return NK_OUTPUT_PIPE_TIMEOUT;
        if (os_error) *os_error = errno;
        return NK_OUTPUT_PIPE_ERROR;
    }
    return (long)got;
}

void nk_platform_output_pipe_close(NkOutputPipe *pipe_ends) {
    if (!pipe_ends) return;
    if (pipe_ends->read_fd >= 0) close(pipe_ends->read_fd);
    free(pipe_ends);
}

struct NkThread {
    pthread_t thread;
    void (*fn)(void *argument);
    void *argument;
};

static void *posix_thread_main(void *parameter) {
    NkThread *thread = (NkThread *)parameter;
    thread->fn(thread->argument);
    return NULL;
}

bool nk_platform_thread_start(NkThread **out_thread, void (*fn)(void *argument), void *argument) {
    if (!out_thread) return false;
    *out_thread = NULL;
    if (!fn) return false;
    NkThread *thread = (NkThread *)calloc(1u, sizeof(*thread));
    if (!thread) return false;
    thread->fn = fn;
    thread->argument = argument;
    if (pthread_create(&thread->thread, NULL, posix_thread_main, thread) != 0) {
        free(thread);
        return false;
    }
    *out_thread = thread;
    return true;
}

void nk_platform_thread_join(NkThread *thread) {
    if (!thread) return;
    (void)pthread_join(thread->thread, NULL);
    free(thread);
}

struct NkMutex {
    pthread_mutex_t mutex;
};

NkMutex *nk_platform_mutex_create(void) {
    NkMutex *mutex = (NkMutex *)calloc(1u, sizeof(*mutex));
    if (mutex && pthread_mutex_init(&mutex->mutex, NULL) != 0) {
        free(mutex);
        mutex = NULL;
    }
    return mutex;
}

void nk_platform_mutex_lock(NkMutex *mutex) {
    (void)pthread_mutex_lock(&mutex->mutex);
}

void nk_platform_mutex_unlock(NkMutex *mutex) {
    (void)pthread_mutex_unlock(&mutex->mutex);
}

void nk_platform_mutex_destroy(NkMutex *mutex) {
    if (!mutex) return;
    (void)pthread_mutex_destroy(&mutex->mutex);
    free(mutex);
}

FILE *nk_platform_run_file_open(const char *path) {
    if (!path || !path[0]) {
        errno = EINVAL;
        return NULL;
    }
    int fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return NULL;
    struct stat st;
    /* The lock is what tells a later launcher's clean-up that this file is in use. */
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || flock(fd, LOCK_EX | LOCK_NB) != 0) {
        int saved = errno != 0 ? errno : EINVAL;
        if (fstat(fd, &st) == 0 && !S_ISREG(st.st_mode)) saved = EINVAL;
        close(fd);
        errno = saved;
        return NULL;
    }
    FILE *file = fdopen(fd, "r+b");
    if (!file) {
        int saved = errno;
        close(fd);
        errno = saved;
    }
    return file;
}

bool nk_platform_file_truncate(FILE *file, uint64_t size) {
    if (!file || size > (uint64_t)INT64_MAX || fflush(file) != 0) return false;
    return ftruncate(fileno(file), (off_t)size) == 0;
}

bool nk_platform_process_id_running(int process_id) {
    if (process_id <= 0) return false;
    if (kill((pid_t)process_id, 0) == 0) return true;
    return errno == EPERM;
}

/* The file `name` of the open folder `dir`: whatever is put in the folder's own place meanwhile,
   every step below stays in the folder that was opened. */
static NkLeftBehindResult remove_left_behind_in(int dir, const char *name) {
    struct stat named;
    if (fstatat(dir, name, &named, AT_SYMLINK_NOFOLLOW) != 0) {
        return errno == ENOENT ? NK_LEFT_BEHIND_GONE : NK_LEFT_BEHIND_FAILED;
    }
    if (!S_ISREG(named.st_mode)) return NK_LEFT_BEHIND_NOT_PLAIN;
    int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) return NK_LEFT_BEHIND_GONE;
        if (errno == ELOOP) return NK_LEFT_BEHIND_NOT_PLAIN;
        return NK_LEFT_BEHIND_FAILED;
    }
    struct stat opened;
    if (fstat(fd, &opened) != 0 || !S_ISREG(opened.st_mode) ||
        opened.st_dev != named.st_dev || opened.st_ino != named.st_ino) {
        close(fd);
        return NK_LEFT_BEHIND_NOT_PLAIN;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        int saved = errno;
        close(fd);
        if (saved == EWOULDBLOCK || saved == EAGAIN) return NK_LEFT_BEHIND_HELD;
        errno = saved;
        return NK_LEFT_BEHIND_FAILED;
    }
    /* Holding the lock, unlink the name only while it still names the file checked. */
    NkLeftBehindResult result = NK_LEFT_BEHIND_REMOVED;
    struct stat again;
    if (fstatat(dir, name, &again, AT_SYMLINK_NOFOLLOW) != 0) {
        result = errno == ENOENT ? NK_LEFT_BEHIND_GONE : NK_LEFT_BEHIND_FAILED;
    } else if (again.st_dev != opened.st_dev || again.st_ino != opened.st_ino ||
               !S_ISREG(again.st_mode)) {
        result = NK_LEFT_BEHIND_NOT_PLAIN;
    } else if (unlinkat(dir, name, 0) != 0) {
        result = errno == ENOENT ? NK_LEFT_BEHIND_GONE : NK_LEFT_BEHIND_FAILED;
    }
    int saved = errno;
    close(fd);
    errno = saved;
    return result;
}

NkLeftBehindResult nk_platform_remove_left_behind_file(const char *path) {
    const char *slash = path ? strrchr(path, '/') : NULL;
    const char *name = slash ? slash + 1 : path;
    if (!name || !name[0]) {
        errno = EINVAL;
        return NK_LEFT_BEHIND_FAILED;
    }
    char folder[NK_MAX_PATH] = ".";
    if (slash) {
        size_t length = slash == path ? 1u : (size_t)(slash - path); /* "/name" lies in "/" */
        if (length >= sizeof(folder)) {
            errno = ENAMETOOLONG;
            return NK_LEFT_BEHIND_FAILED;
        }
        memcpy(folder, path, length);
        folder[length] = '\0';
    }
    int dir = open(folder, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) return errno == ENOENT ? NK_LEFT_BEHIND_GONE : NK_LEFT_BEHIND_FAILED;
    NkLeftBehindResult result = remove_left_behind_in(dir, name);
    int saved = errno;
    close(dir);
    errno = saved;
    return result;
}

/* No scanner stands between open and the file here, so one thread opens them all. */
size_t nk_platform_file_open_threads(size_t count, size_t most) {
    (void)count;
    (void)most;
    return 1u;
}

size_t nk_platform_run_slots(size_t count, size_t threads, void (*run)(void *ctx, size_t slot),
                             void *ctx) {
    (void)threads;
    for (size_t slot = 0; slot < count; slot++) run(ctx, slot);
    return 0u;
}

#endif /* !_WIN32 */
