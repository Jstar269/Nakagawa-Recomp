/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/*
 * The launcher for the on-device toolchain (#360): one binary, two names, one role each.
 *
 * An app may execute only files in its native library folder, and that folder holds only
 * names of the form lib<name>.so. The tools there are named that way too, so each one that
 * picks its role from its program name, or needs fixed options, starts through this launcher.
 * The launcher picks its own role from the file name it runs under (the basename of
 * /proc/self/exe), and starts the real tool from the same folder:
 *
 *   libnk_ld.so  the linker clang starts. lld picks its role from the name it was started
 *                under (ld.lld, ld64.lld, lld-link, wasm-ld), so lld installed as
 *                libnk_lld.so refuses to run: "lld is a generic driver". This role starts
 *                libnk_lld.so with argv[0] set to "ld.lld". Every other argument passes
 *                through unchanged.
 *   libnk_cc.so  the C compiler. It starts libnk_clang.so with argv[0] set to "clang" and
 *                these arguments right after it, then every original argument unchanged:
 *                --sysroot=<T>/sysroot, -resource-dir=<T>/clang-resource, -fuse-ld=lld,
 *                --ld-path=<this folder>/libnk_ld.so and -Qunused-arguments, where <T> is
 *                the folder NK_ANDROID_TOOLCHAIN_DIR names (the app's unpacked toolchain).
 *                Without that variable it returns 127 and says so, since the app then has no
 *                complete toolchain unpack.
 *
 * Any other file name is refused with 127. The launcher's exit status is the tool's. It
 * returns 127 too when its own path cannot be read or the tool cannot be started, as a shell
 * does for a command it cannot run.
 *
 * It is built only for Android (and Linux, for its test); like src/core/nk_platform_posix.c,
 * a Windows compile sees an empty unit.
 */

#if !defined(_WIN32) && !defined(_WIN64)

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NK_LD_NAME "libnk_ld.so"
#define NK_CC_NAME "libnk_cc.so"
#define NK_LD_TARGET "libnk_lld.so"
#define NK_LD_ROLE "ld.lld"
#define NK_CC_TARGET "libnk_clang.so"
#define NK_CC_ROLE "clang"
#define NK_TOOLCHAIN_ENV "NK_ANDROID_TOOLCHAIN_DIR"
#define NK_CC_EXTRA 5 /* the arguments libnk_cc.so inserts after argv[0] */
#define NK_LD_CANNOT_RUN 127

/* A path with room for an option name in front of it. */
#define NK_OPTION_MAX (PATH_MAX + 32)

static int run_tool(const char *prefix, const char *target, char **argv)
{
    execv(target, argv);
    fprintf(stderr, "%s: cannot start %s: %s\n", prefix, target, strerror(errno));
    return NK_LD_CANNOT_RUN;
}

static int run_ld(const char *folder, int argc, char **argv)
{
    char target[PATH_MAX];
    int written = snprintf(target, sizeof(target), "%s/%s", folder, NK_LD_TARGET);
    if (written < 0 || (size_t)written >= sizeof(target)) {
        fprintf(stderr, "libnk_ld: the path of %s in %s is too long\n", NK_LD_TARGET, folder);
        return NK_LD_CANNOT_RUN;
    }
    if (argc < 1) {
        fprintf(stderr, "libnk_ld: started without argv[0]\n");
        return NK_LD_CANNOT_RUN;
    }
    argv[0] = (char *)NK_LD_ROLE;
    return run_tool("libnk_ld", target, argv);
}

static int run_cc(const char *folder, int argc, char **argv)
{
    char target[PATH_MAX];
    char sysroot[NK_OPTION_MAX];
    char resource[NK_OPTION_MAX];
    char ld_path[NK_OPTION_MAX];
    const char *toolchain = getenv(NK_TOOLCHAIN_ENV);
    if (toolchain == NULL || toolchain[0] == '\0') {
        fprintf(stderr, "libnk_cc: " NK_TOOLCHAIN_ENV
                        " is not set: the app has no complete toolchain unpack\n");
        return NK_LD_CANNOT_RUN;
    }
    int written = snprintf(target, sizeof(target), "%s/%s", folder, NK_CC_TARGET);
    if (written < 0 || (size_t)written >= sizeof(target)) {
        fprintf(stderr, "libnk_cc: the path of %s in %s is too long\n", NK_CC_TARGET, folder);
        return NK_LD_CANNOT_RUN;
    }
    written = snprintf(sysroot, sizeof(sysroot), "--sysroot=%s/sysroot", toolchain);
    if (written < 0 || (size_t)written >= sizeof(sysroot)) {
        fprintf(stderr, "libnk_cc: the path of the sysroot in %s is too long\n", toolchain);
        return NK_LD_CANNOT_RUN;
    }
    written = snprintf(resource, sizeof(resource), "-resource-dir=%s/clang-resource", toolchain);
    if (written < 0 || (size_t)written >= sizeof(resource)) {
        fprintf(stderr, "libnk_cc: the path of clang-resource in %s is too long\n", toolchain);
        return NK_LD_CANNOT_RUN;
    }
    written = snprintf(ld_path, sizeof(ld_path), "--ld-path=%s/%s", folder, NK_LD_NAME);
    if (written < 0 || (size_t)written >= sizeof(ld_path)) {
        fprintf(stderr, "libnk_cc: the path of %s in %s is too long\n", NK_LD_NAME, folder);
        return NK_LD_CANNOT_RUN;
    }
    if (argc < 1) {
        fprintf(stderr, "libnk_cc: started without argv[0]\n");
        return NK_LD_CANNOT_RUN;
    }
    /* argv[0], the five inserted arguments, argv[1..argc-1], and the terminating NULL. */
    char **command = calloc((size_t)argc + NK_CC_EXTRA + 1, sizeof(char *));
    if (command == NULL) {
        fprintf(stderr, "libnk_cc: out of memory for %d arguments\n", argc);
        return NK_LD_CANNOT_RUN;
    }
    size_t at = 0;
    command[at++] = (char *)NK_CC_ROLE;
    command[at++] = sysroot;
    command[at++] = resource;
    command[at++] = (char *)"-fuse-ld=lld";
    command[at++] = ld_path;
    command[at++] = (char *)"-Qunused-arguments";
    for (int i = 1; i < argc; i++) {
        command[at++] = argv[i];
    }
    command[at] = NULL;
    int status = run_tool("libnk_cc", target, command);
    free(command);
    return status;
}

int main(int argc, char **argv)
{
    char self[PATH_MAX];
    ssize_t length = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (length <= 0) {
        fprintf(stderr, "nk_ld_launcher: cannot read /proc/self/exe: %s\n", strerror(errno));
        return NK_LD_CANNOT_RUN;
    }
    self[length] = '\0';
    char *slash = strrchr(self, '/');
    if (slash == NULL) {
        fprintf(stderr, "nk_ld_launcher: %s is not an absolute path\n", self);
        return NK_LD_CANNOT_RUN;
    }
    *slash = '\0';
    const char *name = slash + 1;
    if (strcmp(name, NK_LD_NAME) == 0) {
        return run_ld(self, argc, argv);
    }
    if (strcmp(name, NK_CC_NAME) == 0) {
        return run_cc(self, argc, argv);
    }
    fprintf(stderr, "nk_ld_launcher: %s/%s is not a name this launcher serves (%s, %s)\n", self, name,
            NK_LD_NAME, NK_CC_NAME);
    return NK_LD_CANNOT_RUN;
}

#endif /* !_WIN32 */
