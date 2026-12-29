/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Check for updates (AGENTS.md section 5).
 *
 * The player asks GitHub's public Releases API which Nakagawa versions exist,
 * only when the user presses Check for updates, has turned on the check at
 * start, or starts a game with Online play on, whose card says so (#5839). The request is anonymous: no ID, no hardware or game information.
 * Downloading the newer Windows ZIP is a second, separate click. It first fetches
 * the release's checksum file "<zip>.sha256" and its two minisign signatures, the
 * Ed25519 "<zip>.sha256.minisig" and the post-quantum SLH-DSA "<zip>.sha256.minisig2"
 * (minisign 2), and checks both over the checksum file's exact bytes with the two
 * update-signing public keys built into this player (docs/RELEASE_SIGNING.md). Only
 * when both signatures are valid is the checksum trusted, so neither a break of one
 * algorithm nor a flaw in one verifier alone can pass an update; the checksum must
 * then name this release's ZIP, whose name
 * carries the version, so an older signed checksum served for a newer release
 * fails. The ZIP is checked against that SHA-256 (and GitHub's own digest of the
 * asset when the API lists one) and deleted on any mismatch. A missing, unreadable
 * or invalid signature fails closed, and so does a build without both keys: it
 * still checks for updates but offers only the release page. Install only
 * unpacks the verified ZIP into a new folder; it never replaces the running
 * version and never touches the user's data. A new version finds data in the
 * per-user data folders on its own. In portable mode the data is in the install
 * folder (bin\data), and under --user-data-root it is in that folder, so the
 * Updates page names the folder and the step to take instead (#4583). A portable
 * copy's new version is unpacked beside it, never inside the data folder the
 * player then copies into it (nk_update_portable_install_folder).
 *
 * Every network call goes through a PackageHttpOpen transport (package_builder.h):
 * NULL selects the native one (WinHTTP on Windows, the system's libcurl on Linux, the
 * system's own client on Android, none elsewhere), and tests pass their own, so no test
 * touches the internet. Nothing here starts a thread; the player runs these calls on its
 * own worker. */

#ifndef NAKAGAWA_UPDATE_CHECK_H
#define NAKAGAWA_UPDATE_CHECK_H

#include "nk_sig.h"
#include "package_builder.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The one repository and the only hosts the update check reaches (the "Network
   use" table in docs/SETUP.md; tools/test_prereq_fetcher.py holds the list). */
#define NK_UPDATE_REPOSITORY "Jstar269/nakagawa-recomp"
#define NK_UPDATE_API_HOSTS "api.github.com"
/* GitHub's "latest release": the single full release selected as Latest on GitHub.
   Nightlies (pre-releases) cannot push it out of the answer, as they could out of a list
   of the ten newest (#5102). It answers 404 while the
   repository has no full release. */
#define NK_UPDATE_RELEASES_URL \
    "https://api.github.com/repos/" NK_UPDATE_REPOSITORY "/releases/latest"
/* Release assets download from github.com, which redirects to GitHub's asset host. */
#define NK_UPDATE_DOWNLOAD_HOSTS "github.com;release-assets.githubusercontent.com"
/* GitHub treats owner and repository names as case-insensitive, and its answers use the
   repository's current capitalisation (Jstar269/Nakagawa-Recomp since its rename), so this
   part of a URL compares without case and the rest of the URL exactly. */
#define NK_UPDATE_REPOSITORY_URL "https://github.com/" NK_UPDATE_REPOSITORY
/* Both prefixes start with NK_UPDATE_REPOSITORY_URL. They spell it out so that the network
   egress test in tools/test_prereq_fetcher.py can read each URL from this header. */
#define NK_UPDATE_RELEASE_PAGE_PREFIX "https://github.com/" NK_UPDATE_REPOSITORY "/releases/tag/"
#define NK_UPDATE_DOWNLOAD_PREFIX "https://github.com/" NK_UPDATE_REPOSITORY "/releases/download/"
#define NK_UPDATE_USER_AGENT "NakagawaRecomp/UpdateCheck"

/* The largest answers read into memory: the release list, a checksum file and its
   two signatures. A .minisig is four short lines; a .minisig2 holds a 10 488-character
   base64 line of the 7 866-byte signature, so with minisign's own limits on the two
   comment lines (1 024 and 8 192 bytes) it stays under 20 KiB. */
#define NK_UPDATE_MAX_RELEASES_BYTES (4u * 1024u * 1024u)
#define NK_UPDATE_MAX_CHECKSUM_BYTES 4096u
#define NK_UPDATE_MAX_SIGNATURE_BYTES 4096u
#define NK_UPDATE_MAX_SIGNATURE_PQ_BYTES 20480u

/* A Semantic Versioning 2.0.0 version. A tag may start with "v"; build
   metadata (+...) is accepted and ignored, as the standard says. */
typedef struct {
    unsigned long major;
    unsigned long minor;
    unsigned long patch;
    char prerelease[64];   /* "" for a release; "dev", "rc.1" */
} NkSemver;

bool nk_semver_parse(const char *text, NkSemver *out);
/* <0, 0 or >0 as a has lower, equal or higher precedence than b. */
int nk_semver_compare(const NkSemver *a, const NkSemver *b);

/* True when one of version's dot-separated pre-release identifiers is an eight-digit date
   (YYYYMMDD, month 01-12, day 01-31), as in a Nightly's name "0.1.1-20261225". */
bool nk_semver_is_date_stamped(const NkSemver *version);

/* Which release file a player downloads and which releases count for it (#5102). Each
   release carries one file per platform, named as tools/stage_install.py names them; a
   platform without one is offered the release page only. */
typedef enum {
    NK_UPDATE_PLATFORM_NONE = 0,       /* no release file (Linux arm64, Android x86_64, ...) */
    NK_UPDATE_PLATFORM_WINDOWS_X64,    /* nakagawa-recomp-<version>-windows-x64.zip */
    NK_UPDATE_PLATFORM_LINUX_X64,      /* nakagawa-recomp-<version>-linux-x64.tar.gz */
    NK_UPDATE_PLATFORM_ANDROID_ARM64   /* nakagawa-recomp-<version>-android-arm64.apk */
} NkUpdatePlatform;

typedef enum {
    /* Full releases only, as decided on #5102: Early Releases are full GitHub releases and
       Nightlies are pre-releases in the same repository, so a release GitHub marks
       "prerelease" is skipped, and so is a date-stamped version (nk_semver_is_date_stamped),
       a Nightly's name, should one be published as a full release. Until a Nightly channel
       exists every value is read this way, so a stray value never offers a Nightly. */
    NK_UPDATE_CHANNEL_EARLY_RELEASE = 0
} NkUpdateChannel;

typedef struct {
    NkUpdatePlatform platform;
    NkUpdateChannel channel;
} NkUpdateTarget;

/* This build's target: the platform it was built for, on the Early Release channel. */
NkUpdateTarget nk_update_host_target(void);

/* The name of platform's release file for version ("0.0.2"): "nakagawa-recomp-0.0.2-
   windows-x64.zip". False, with out empty, for NK_UPDATE_PLATFORM_NONE, a version that is
   not a tag's (NULL, empty, or holding a path), or a name that does not fit. */
bool nk_update_asset_name(NkUpdatePlatform platform, const char *version, char *out,
                          size_t out_size);

typedef struct {
    char code[48];
    char title[96];
    char message[512];
    /* The transport's own words for a request that got no answer (a TLS failure, a timeout),
       the status of one GitHub refused ("HTTP 403") or a proxy's sign-in stopped (HTTP 407), or
       "": for the developer log, never for the page. */
    char detail[160];
    bool retry_install;  /* Android kept the verified download available for Install. */
} NkUpdateError;

typedef struct {
    char tag[64];             /* "v0.0.2" */
    char version[64];         /* "0.0.2" */
    NkSemver semver;
    bool prerelease;
    char page_url[256];       /* the release page on github.com */
    char published[16];       /* "2026-10-28", or "" */
    char notes[480];          /* the first lines of the release notes, as plain text */
    /* The zip_ fields describe the target's release file (nk_update_asset_name), which is
       the Windows ZIP on Windows; the names stay from when it was the only one. */
    bool has_zip;             /* the release lists the target's file */
    char zip_name[128];       /* "nakagawa-recomp-0.0.2-windows-x64.zip" */
    char zip_url[512];
    uint64_t zip_size;
    char zip_digest[65];      /* GitHub's SHA-256 of the ZIP, or "" when not listed */
    bool has_checksum;        /* the release lists "<zip>.sha256" */
    char checksum_url[512];
    uint64_t checksum_size;
    bool has_signature;       /* the release lists "<zip>.sha256.minisig" */
    char signature_url[512];
    uint64_t signature_size;
    bool has_signature_pq;    /* the release lists "<zip>.sha256.minisig2" */
    char signature_pq_url[512];
    uint64_t signature_pq_size;
} NkUpdateRelease;

/* The two update-signing public keys a player checks a release with: the Ed25519
   minisign key and the SLH-DSA minisign 2 key. Both signatures must verify. */
typedef struct {
    NkMinisignKey classic;
    NkMinisign2Key pq;
} NkUpdateSigningKeys;

typedef struct {
    NkUpdateRelease newest;
    NkSemver current;
    bool newer;               /* newest is newer than the running version */
} NkUpdateCheckResult;

/* True when url is one of this repository's release pages: NK_UPDATE_RELEASE_PAGE_PREFIX
   (the repository part in any case) followed by a tag. */
bool nk_update_is_release_page(const char *url);

/* Picks the newest release for target (NULL: nk_update_host_target()) in a GitHub
   Releases API answer (the one release "releases/latest" answers with, or a JSON array of
   releases), with target's release file. Drafts and tags that are
   not versions are skipped, and so are the releases target's channel does not take (the
   Early Release channel: pre-releases and date-stamped versions). Fails closed when a
   release names a page or an asset outside this repository. */
bool nk_update_parse_releases(const NkUpdateTarget *target, const char *json, size_t length,
                              NkUpdateRelease *newest, NkUpdateError *error);

/* Release notes (Markdown) to a few plain sentences: quotes, headings, HTML
   comments, fenced code blocks and formatting are dropped, links keep their text.
   Cut at a word with an ellipsis; an out_size below 4 has no room for the
   ellipsis and gets whole characters only. */
void nk_update_short_notes(const char *markdown, char *out, size_t out_size);

/* Reads a "<sha256>  <file name>" checksum file for file_name: UPDATE_CHECKSUM_INVALID
   when it is not one, UPDATE_CHECKSUM_WRONG_FILE when it names another file. */
bool nk_update_parse_checksum(const char *text, size_t length, const char *file_name,
                              char out_sha256[65], NkUpdateError *error);

/* The update-signing public keys built into this player: the minisign public keys
   the build read from assets/update_signing_key.pub and assets/update_signing_key_pq.pub
   (the NK_UPDATE_SIGNING_KEY and NK_UPDATE_SIGNING_KEY_PQ defines;
   docs/RELEASE_SIGNING.md). False unless the build had both: such a build never
   downloads an update (UPDATE_NO_SIGNING_KEY). */
bool nk_update_builtin_signing_keys(NkUpdateSigningKeys *out);

/* True when the release lists both signatures of its checksum file, the .minisig and
   the post-quantum .minisig2: only such a release can be downloaded. */
bool nk_update_release_signed(const NkUpdateRelease *release);

/* The SHA-256 the ZIP must have. In order: keys must be given (NULL:
   UPDATE_NO_SIGNING_KEY); the release must list its checksum file
   (UPDATE_CHECKSUM_MISSING) and both of that file's signatures
   (UPDATE_SIGNATURE_MISSING); signature_text must be a valid minisign signature by
   keys->classic and signature_pq_text a valid minisign 2 signature by keys->pq, each
   over exactly checksum_text, trusted comment included (UPDATE_SIGNATURE_UNREADABLE,
   _UNKNOWN_KEY or _INVALID); only then is the checksum read, and it must name
   release->zip_name (UPDATE_CHECKSUM_INVALID, _WRONG_FILE) and agree with GitHub's
   own digest of the ZIP when the API lists one (UPDATE_CHECKSUM_CONFLICT). */
bool nk_update_expected_sha256(const NkUpdateRelease *release, const NkUpdateSigningKeys *keys,
                               const char *checksum_text, size_t checksum_length,
                               const char *signature_text, size_t signature_length,
                               const char *signature_pq_text, size_t signature_pq_length,
                               char out_sha256[65], NkUpdateError *error);

/* The transport to use, with its context. For the native one that is native: the update's own
   user agent, and the cancel of the PackageHttpOptions the caller gave, if any. */
PackageHttpOpen nk_update_transport(PackageHttpOpen transport, void **context,
                                    PackageHttpOptions *native);

/* Whether a check can reach GitHub at all: transport is given, or this host has a native one. */
bool nk_update_check_available(PackageHttpOpen transport);

/* Asks GitHub for the latest full release (NK_UPDATE_RELEASES_URL) and compares it, for
   target (NULL: nk_update_host_target()), with current_version. A NULL transport is the
   native one: where there is none the check is UPDATE_PLATFORM_UNSUPPORTED, and where the
   host's HTTPS client is missing (Linux without libcurl 7.66 or newer) it is
   UPDATE_TRANSPORT_MISSING. GitHub answering with an error is UPDATE_GITHUB_REFUSED, here and
   in nk_update_download; UPDATE_OFFLINE is only for GitHub not reached.
   With the native transport, transport_context is NULL or a PackageHttpOptions whose cancel
   ends its requests from another thread; the user agent is always NK_UPDATE_USER_AGENT. */
bool nk_update_check(const NkUpdateTarget *target, PackageHttpOpen transport,
                     void *transport_context, const char *current_version,
                     NkUpdateCheckResult *result, NkUpdateError *error);

/* False where nk_update_check with the native transport is UPDATE_PLATFORM_UNSUPPORTED (a host
   the player has no HTTPS client for), so the player does not offer the check there (#5840).
   Connects to nothing. */
bool nk_update_check_supported(void);

typedef struct {
    char sha256[65];
    uint64_t size_bytes;
} NkUpdateArchiveIdentity;

/* Downloads the release's file for its target (release->zip_name) into downloads_dir and
   verifies it: the checksum file and its two signatures first (nk_update_expected_sha256,
   with keys; NULL asks for nothing and fails with UPDATE_NO_SIGNING_KEY), then the file.
   On success out_zip_path names the verified file and out_identity, if supplied, receives
   the authenticated digest and checked size; on failure it stays cleared. On any failure
   nothing is left behind.
   progress may cancel by returning false. It is called after each part of the file, and once
   more, with 0 received, when a request fails: false then says the user stopped it, and the
   error is UPDATE_DOWNLOAD_CANCELLED. transport and transport_context are nk_update_check's. */
bool nk_update_download(PackageHttpOpen transport, void *transport_context,
                        const NkUpdateRelease *release, const NkUpdateSigningKeys *keys,
                        const char *downloads_dir, PackageDownloadContinue progress,
                        void *progress_context, char *out_zip_path, size_t out_zip_path_size,
                        NkUpdateArchiveIdentity *out_identity, NkUpdateError *error);

/* Android: removes the APKs in downloads_dir that a finished install leaves behind. Android ends
   the player to install one, so the new version calls this when it starts. Only a file with the
   name Download gives it (nk_update_asset_name) goes, and only when running_version is that
   version or a newer one: an update still to be installed stays. A version that is not one to
   compare (a development build's) removes nothing. Returns how many files went. */
size_t nk_update_remove_installed_apks(const char *downloads_dir, const char *running_version);

/* Whether code (NkUpdateError.code) says the release's files may not be the project's own:
   UPDATE_SIGNATURE_INVALID, UPDATE_SIGNATURE_UNKNOWN_KEY, UPDATE_HASH_MISMATCH or
   UPDATE_CHECKSUM_CONFLICT. The player then offers no release page for that release
   (player_update_release_refused). */
bool nk_update_error_distrusts_release(const char *code);

/* Whether an install that failed with code leaves a download that was checked again, so the
   player may install it again or show its folder to unpack by hand. False when the file changed, is gone
   (UPDATE_DOWNLOAD_REMOVED) or could not be read (UPDATE_INSTALL_ARCHIVE_UNVERIFIED). */
bool nk_update_error_leaves_checked_download(const char *code);

/* Whether zip_path is still the file nk_update_download checked: the check nk_update_install
   makes before it unpacks, here without changing or deleting anything. False on a host that
   cannot install. */
bool nk_update_download_unchanged(const char *zip_path, const NkUpdateArchiveIdentity *identity);

/* The folder Install unpacks zip_name into: beside the running version's folder
   when the player runs from a release folder's bin folder (exe_dir: <install>/bin, with
   the Windows ZIP's START HERE.txt in <install>, or on Linux the SHA256SUMS.txt every
   release folder holds), otherwise in downloads_dir. The folder is named after the
   release file without ".zip" (the Windows ZIP) or ".tar.gz" (the Linux archive). */
bool nk_update_install_folder(const char *exe_dir, const char *downloads_dir,
                              const char *zip_name, char *out, size_t out_size);

/* The folder Install unpacks zip_name into for a portable copy (#4583). Its data is
   in its own folder (bin\data, #1850) and the downloads folder is inside that data, so
   a new version unpacked there would sit inside the folder the player is told to copy
   into it. It goes beside this copy instead: beside the folder that holds bin (the
   release layout, with or without START HERE.txt), or beside the executable's own
   folder in any other layout. False, and never the downloads folder, when this copy
   has no folder beside it (it sits at a drive root) or the path does not fit. */
bool nk_update_portable_install_folder(const char *exe_dir, const char *zip_name,
                                       char *out, size_t out_size);

/* The file nk_update_claim_staging writes into a staging folder: it says the folder is
   Nakagawa's own unpack in progress, so a later try may remove it. */
#define NK_UPDATE_STAGING_MARK ".nakagawa-update-partial"

/* Creates staging (the "<target_dir>.partial" folder an install unpacks into) and
   writes NK_UPDATE_STAGING_MARK in it. A folder left there by an earlier install that
   was interrupted (power loss, a crash, the player closed mid-unpack) carries the
   mark and is removed first, so the next try works without the person deleting
   anything; a folder without the mark is never touched and is refused with
   UPDATE_INSTALL_LEFTOVER. Any host. */
bool nk_update_claim_staging(const char *staging, NkUpdateError *error);

/* The last step of an install on Windows (#5900): takes staging's mark away and renames staging to
   target_dir. While a program such as a virus scanner has a file in staging open, Windows refuses
   the rename, or the mark's removal when it is the mark, so both are tried up to
   NK_UPDATE_MOVE_TRIES times, about five seconds in all. Only an error host->held names, on a
   staging folder that is there and a target_dir that is not, is tried again; any other fails at
   once. The mark is back in staging during each wait, so a player
   closed meanwhile leaves a folder the next install removes. Not for the UI thread.
   On failure staging is marked again and removed. A NULL host is this computer. Any host. */
#define NK_UPDATE_MOVE_TRIES 8
typedef enum {
    NK_UPDATE_MOVE_DONE = 0,
    NK_UPDATE_MOVE_MARK_LEFT,   /* the mark could not be taken away */
    NK_UPDATE_MOVE_FAILED
} NkUpdateMoveResult;
typedef struct {
    int (*remove)(void *context, const char *path, int *os_error);                  /* 0: removed */
    int (*rename)(void *context, const char *from, const char *to, int *os_error);  /* 0: moved */
    bool (*held)(void *context, int os_error);
    void (*pause)(void *context, unsigned milliseconds);
    void *context;
} NkUpdateMoveHost;
NkUpdateMoveResult nk_update_move_staging(const char *staging, const char *target_dir,
                                          const NkUpdateMoveHost *host);

/* Unpacks the verified release file into target_dir, which must not exist yet: first into
   "<target_dir>.partial" (nk_update_claim_staging), then checks that every file the
   release's SHA256SUMS.txt lists arrived, then renames it into place. Until that rename
   the running version's folder is untouched, so an interrupted install leaves it working.
   A nonempty log_path takes the unpacker's output.
   The file is hashed again first and compared with identity (nk_update_download's), and what
   was hashed is what is unpacked. One that no longer matches is refused with
   UPDATE_HASH_MISMATCH and deleted; when it cannot be deleted the message says only that it
   may have been tampered with. A missing one is UPDATE_DOWNLOAD_REMOVED, one that cannot be
   read UPDATE_INSTALL_ARCHIVE_UNVERIFIED.
   Windows: Windows' own tar.exe (System32) unpacks the ZIP, which is held open
   so that nothing can change it meanwhile; the staging folder, its mark removed, becomes
   target_dir (nk_update_move_staging).
   Linux (#5102): the system's tar (/usr/bin/tar, then /bin/tar; never a PATH lookup)
   unpacks a sealed snapshot that matches the download's identity, using a fixed environment.
   The archive's files sit under one folder named like target_dir's last
   component. Before anything in it is read, staging must hold only its mark and that
   folder, and nothing under it may be a link (symbolic or hard), a device, a pipe or a
   socket, else UPDATE_INSTALL_INCOMPLETE; bin/nakagawa_player must be a program.
   That folder then becomes target_dir and the staging folder, holding only its mark, is
   removed. The unpacker's arguments are nk_update_unpack_argv's.
   Android: zip_path is the verified APK, which goes to the system installer
   (nk_platform_android_install_update) after the staged APK matches identity->sha256.
   Android asks the player to confirm, and target_dir and log_path are not used. Elsewhere
   UPDATE_PLATFORM_UNSUPPORTED. */
bool nk_update_install(const char *zip_path, const char *target_dir, const char *log_path,
                       const NkUpdateArchiveIdentity *identity, NkUpdateError *error);
/* The unpacker's command line for nk_update_install, NULL-terminated in argv: tar_path, the
   options, then -xf archive_arg -C staging. archive_arg receives the archive's path as tar
   must read it. On Linux (#5102) the options are --no-same-owner and --no-same-permissions,
   so GNU tar never applies the archive's owners, nor its setuid, setgid and sticky bits, even
   when Nakagawa runs as root; and a relative archive path gets a "./" first, so a colon
   before its first "/" is never read as another computer's file (host:file). argv keeps the
   pointers it is given (tar_path may be filled in later). False when archive_arg is too
   small or an argument is missing. */
#define NK_UPDATE_UNPACK_ARGV_MAX 8
bool nk_update_unpack_argv(const char *tar_path, const char *archive, const char *staging,
                           char *archive_arg, size_t archive_arg_size,
                           const char *argv[NK_UPDATE_UNPACK_ARGV_MAX]);
/* Whether the running player was put in place by the Windows installer (Setup.exe):
   exe_dir is <install>/bin and Inno's uninstaller "unins000.exe" sits in <install>.
   Such a copy updates by running the new release's Setup.exe, which upgrades it in
   place and keeps the person's data, so the Settings page offers the release page
   and never unpacks a ZIP beside it. False for a ZIP or portable copy, a NULL or
   empty exe_dir, and any folder not named bin. */
bool nk_update_installed_by_setup(const char *exe_dir);
/* Defence in depth for the player's download and install steps: when exe_dir is a copy the
   installer put in place (nk_update_installed_by_setup), fills error with UPDATE_INSTALLED_BY_SETUP
   and returns true, and the step must not start. The Settings page already offers only the release
   page for such a copy, so this is reached only if something starts a step anyway. Returns false and
   clears error otherwise. */
bool nk_update_refuse_for_setup_copy(const char *exe_dir, NkUpdateError *error);
/* Whether nk_update_install can work on this host: Windows and, Experimental until it
   has run on a real Linux desktop (#5102), Linux x86-64, the hosts with a release file to
   unpack; and Android, through the system installer. */
bool nk_update_install_supported(void);
/* Whether the Settings page offers Download on this host: Windows and Linux, where the
   verified file lands in a folder the player can open, and Android, which installs it.
   Where Install is not supported the page then names that folder and leaves the unpacking
   to the player. Elsewhere it offers the release page. */
bool nk_update_download_supported(void);
/* The result of an Android install, one of NK_ANDROID_UPDATE_* (nk_platform.h), as
   nk_update_install reports it: true only for INSTALLED; otherwise error says what happened in
   the player's words (UPDATE_INSTALL_PERMISSION, UPDATE_INSTALL_CANCELLED,
   UPDATE_INSTALL_NOT_THIS_APP, UPDATE_INSTALL_REFUSED, UPDATE_HASH_MISMATCH or
   UPDATE_DOWNLOAD_REMOVED). Any host, so it is tested off Android. */
bool nk_update_android_install_outcome(int outcome, NkUpdateError *error);

#ifdef __cplusplus
}
#endif

#endif /* NAKAGAWA_UPDATE_CHECK_H */
