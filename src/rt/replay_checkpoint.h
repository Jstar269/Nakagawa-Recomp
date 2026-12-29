// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

/*
 * Replay checkpoints (#2147): SHA-256 digests of guest-visible state at one frame, so two
 * runs can be compared state by state and the first frame and subsystem where they split
 * can be named. A checkpoint holds digests only, never guest bytes.
 *
 * A checkpoint is a list of named digests in a fixed order:
 *   cpu.<uid>        one thread's CpuState (32-bit words, little-endian)
 *   <prefix>.<addr>  one chunk of a guest memory region, named by its guest address
 *   <name>           any other subsystem's own serialized state (sched, audio, ge, ...)
 *
 * One line of text carries one checkpoint, so a run that stops early still leaves every
 * checkpoint it reached, and tools/nkstate.py reads the same lines:
 *
 *   NKCKPT v=1 frame=<decimal> n=<count> <name>=<64 hex> ...
 *
 * Names are 1..23 characters of [A-Za-z0-9._-].
 */
#ifndef REPLAY_CHECKPOINT_H
#define REPLAY_CHECKPOINT_H

#include "nkstate.h" /* NkStateIdentity: what a direct state binds itself to */
#include "recomp.h"

#include <stddef.h>
#include <stdint.h>
#include <wchar.h>

#define NK_CKPT_NAME_LEN 24u
#define NK_CKPT_MAX_DIGESTS 1024u
#define NK_CKPT_LINE_PREFIX "NKCKPT v=1 "

typedef struct {
    char name[NK_CKPT_NAME_LEN];
    uint8_t sha256[32];
} NkCkptDigest;

typedef struct {
    uint64_t frame;
    uint32_t count;
    int overflow; /* a digest did not fit or had a bad name: the checkpoint is unusable */
    NkCkptDigest digests[NK_CKPT_MAX_DIGESTS];
} NkCheckpoint;

void nk_ckpt_begin(NkCheckpoint *ckpt, uint64_t frame);
/* Each returns 1, or 0 (and sets overflow) when the name is invalid or the list is full. */
int nk_ckpt_add(NkCheckpoint *ckpt, const char *name, const void *bytes, size_t len);
int nk_ckpt_add_cpu(NkCheckpoint *ckpt, uint32_t uid, const CpuState *cpu);
int nk_ckpt_add_chunks(NkCheckpoint *ckpt, const char *prefix, uint32_t guest_addr,
                       const uint8_t *host, size_t size, size_t chunk);

/* Write one line (with its newline) into out; returns the length, or 0 when it does not fit
 * or the checkpoint overflowed. */
size_t nk_ckpt_format(const NkCheckpoint *ckpt, char *out, size_t cap);
/* Parse one line (a trailing newline is allowed). Returns 1, or 0 with a reason in detail. */
int nk_ckpt_parse(const char *line, NkCheckpoint *out, char *detail, size_t detail_cap);

typedef enum {
    NK_CKPT_SAME = 0,
    NK_CKPT_FRAME,  /* the checkpoints are for different frames */
    NK_CKPT_NAMES,  /* the digest lists differ (a thread or region appeared or went) */
    NK_CKPT_DIGEST, /* one named digest differs */
} NkCkptDiff;

typedef struct {
    NkCkptDiff kind;
    uint64_t frame;              /* the expected checkpoint's frame */
    /* The first differing digest. NAMES: the expected list's name at the first difference,
     * or, when the expected list ends first, the actual list's extra name (as
     * tools/nkstate.py ckpt-diff reports it). FRAME: "". */
    char name[NK_CKPT_NAME_LEN];
} NkCkptMismatch;

/* The first difference between an expected and an actual checkpoint, in the expected
 * checkpoint's digest order. */
NkCkptDiff nk_ckpt_compare(const NkCheckpoint *expected, const NkCheckpoint *actual, NkCkptMismatch *out);

const char *nk_ckpt_diff_name(NkCkptDiff diff);

/* ---- the runtime's checkpoint stream ----------------------------------------------------
 *
 * SR_REPLAY_CHECKPOINTS=<file> writes a checkpoint at the first VBLANK of every
 * SR_REPLAY_CHECKPOINT_EVERY vblanks (default 60). The file starts with one line naming the
 * run's settings,
 *
 *   NKCKPT_RUN v=1 every=<n> clock=<deterministic|host>
 *
 * then one NKCKPT line per checkpoint, flushed as it is written. Each checkpoint holds:
 *   cpu.<uid>       every live guest thread's CpuState (the running thread's live registers)
 *   sched           each thread's uid, state, priority and wait object, and the guest clock
 *   vram.<addr>     VRAM, 1 MiB chunks
 *   ram.<addr>      main RAM, 1 MiB chunks
 * Reading the state changes nothing the guest can see. Off (unset), the VBLANK hook returns
 * at once. Two runs are compared with `python tools/nkstate.py ckpt-diff A B`. */

/* Called by sr_vblank_tick (hle_display.c) once per delivered VBLANK. */
void sr_replay_checkpoint_vblank(uint32_t vcount);

/* ---- recording and replay (SR_RECORD / SR_REPLAY) --------------------------------------
 *
 * A recording is a run's own checkpoints plus every host answer the guest received that
 * guest state does not determine. A replay is a fresh run of the same executable that is
 * served those answers and checks each checkpoint as it is reached. Both need
 * SR_DETERMINISTIC_CLOCK=1: with it the guest clock and the RTC are functions of guest time,
 * so what a person answers (the on-screen keyboard's text and the dialogs in the game window)
 * is the only host answer left to record. The replay is live
 * from the moment the recording is used up, so phase 1 of #2146 loads a state this way.
 *
 * SR_RECORD=<file> writes, each line flushed as it is written:
 *
 *   NKREC v=1 every=<n> clock=deterministic exe=<64 hex> disc=<id|-> abi=<n> cpustate=<n> [tweaks=<ids>]
 *   NKANSW v=1 call=osk request=<k> pending=<p> result=<ok|cancel|abandoned|open> units=<hex|->
 *   NKDLG v=1 request=<k> pending=<p> result=<yes|no|abandoned|open|gone|lost|at-once|failed> name=<hex|->
 *   NKCLK v=1 tick=<n>                        (SR_RECORD_PLAYED only)
 *   NKPAD v=1 first=<k> count=<n> value=<8 hex buttons>.<lx>.<ly>.<keyboard>|skip
 *   NKCKPT v=1 frame=<f> ...                  (every SR_REPLAY_CHECKPOINT_EVERY vblanks)
 *   NKREC_END frame=<last vblank>             (at a normal exit)
 *
 * exe= is the SHA-256 over the executable's size and the SHA-256 of each 1 MiB block of it.
 * A keyboard request is answered after `pending` polls that reported it still open; ok
 * carries the text as 8 hex digits per wchar_t unit. A request still open at a checkpoint
 * is written as `open` so far, and a later line for it supersedes that one. NKDLG is the same for
 * each message dialog or save list that could open in the window: `yes` is Yes, OK or the save
 * name= gives (hex, two digits per byte), `no` is No or a cancelled list, `at-once` a dialog
 * nobody was there to answer, `failed` one the window could not draw, and `gone` and `lost` one
 * that closed without an answer (`lost` because drawing it failed). A run ended by
 * _Exit has no NKREC_END line and replays to its last checkpoint. Pad samples are numbered in
 * the order sr_ctrl_sample takes them; a run of equal ones is one NKPAD line, written when the
 * value changes and before each checkpoint. `skip` is a sample not taken because a pause was
 * requested; the replay skips it too.
 *
 * The recording ends, with its NKREC_END line, when the person asks to quit: what the game's exit
 * callback does then is not in it. A line that cannot be written (a full disk) ends it with one
 * RECORDING_STOPPED line on stderr; the file is cut back to its last whole line and the game goes on.
 *
 * SR_RECORD_PLAYED=1 records a run a person plays (#4969). The dialogs in the window wait for the
 * person, each VBLANK waits for the host as in save-state play (sched_set_savestate_host_paced),
 * and the calendar starts at the real date and time, which NKCLK records as the RTC tick, rather
 * than at the deterministic clock's fixed date. A recording that cannot start, or a checkpoint
 * that does not fit, then costs the recording and not the game.
 *
 * SR_REPLAY=<file> checks the header first (refusals use the nkstate names:
 * executable-identity, disc-id, abi-version, cpustate-size, clock-not-deterministic, and
 * malformed for a line it cannot read) and then writes exactly one verdict to stderr:
 *
 *   REPLAY_REFUSED reason=<name> line=<n>             exit 1, before the guest runs
 *   REPLAY_MISMATCH frame=<f> index=<i> kind=<k> digest=<name>
 *                                                     exit 1, at the first differing checkpoint
 *                                                     (kind=frame, names or digest; kind=overflow
 *                                                     digest=- when the replay's own checkpoint
 *                                                     holds more threads than one can);
 *                                                     under SR_FLIGHT it first arms the flight
 *                                                     recorder (sr_flight_replay_divergence)
 *   REPLAY_MISSING_ANSWER call=osk request=<k> frame=<f> detail=<why>
 *   REPLAY_MISSING_ANSWER call=dialog request=<k> frame=<f> detail=<why>
 *   REPLAY_MISSING_ANSWER call=pad sample=<k> frame=<f> detail=<why>
 *                                                     exit 1: the guest asked for an answer
 *                                                     the recording does not hold; nothing
 *                                                     is invented
 *   REPLAY_COMPLETE frame=<f> checkpoints=<n> answers=<k>
 *                                                     every checkpoint matched; input recorded
 *                                                     after the last one is still served, and
 *                                                     each channel goes live when it runs out
 *   REPLAY_NOT_RUN reached=<f> end=<f> checkpoints=<i>/<n>
 *                                                     at exit, when the run stopped first;
 *                                                     never a pass
 *
 * The pad is recorded as the sample the guest was handed, after the route, the stick mode and
 * the keyboard's masking, so a replay needs neither the person nor the script. Scripted-input
 * bookkeeping still runs during a replay, so an SR_ROUTE run replays with the same route.
 *
 * With SR_FLIGHT set, the first divergent checkpoint arms the flight recorder's checkpoint mode
 * at the newest recorded event (unless SR_FLIGHT_TRIGGER armed a mode already), so the bundle
 * freezes with the events just before the divergence. When it froze the record and the ring no
 * longer holds the newest event before the last matching checkpoint, one more stderr line names the
 * SR_FLIGHT_TRIGGER=checkpoint:KIND:N:AFTER that makes the next replay keep the first events
 * after that checkpoint. These SR_FLIGHT lines are not verdicts. */

/* ---- save states, stage 1 (#2146): a state is the run's own recording ---------------------
 *
 * A save state needs no host state captured: a run on the deterministic clock is a function of
 * its input, so a state is the recording from boot to the save VBLANK plus the checkpoint of that
 * VBLANK, and a load replays it in a fresh run and checks every guest byte before going live.
 *
 * SR_SAVESTATE_DIR=<folder> turns it on. It needs SR_DETERMINISTIC_CLOCK=1 (otherwise the run
 * stops at once with SAVESTATE_REFUSED reason=clock-not-deterministic) and a build with an
 * executable and a runtime identity (SR_BUILD_ID), and cannot be combined with SR_RECORD or
 * SR_REPLAY. The run keeps the recording in memory from boot: the same NKREC, NKPAD, NKANSW and NKDLG
 * lines SR_RECORD writes, but no periodic checkpoints, so nothing is hashed while it plays.
 * F2 (sr_savestate_request) or SR_SAVESTATE_AT=<vblank>[,<vblank>...] (at most 8, ascending)
 * saves at the next VBLANK, before that VBLANK's pad sample, into <folder>/<disc>.nkstate
 * (<disc> is SR_DISC_ID, or NODISC), written whole or not at all (nkstate_write_file):
 *
 *   SAVESTATE_SAVED frame=<f> bytes=<n> path=<file>
 *   SAVESTATE_REFUSED reason=<name> frame=<f> detail=<why>   the run goes on; nothing is written
 *
 * Refusals: not-quiet (a state still loading, or the on-screen keyboard, a dialog in the game
 * window or sceJpeg open), user-file-write (the run wrote the Memory Stick or another user file,
 * sr_savestate_user_write), too-many-threads (the checkpoint does not fit), out-of-memory,
 * io-error, and the nkstate capture's own names.
 *
 * The file is an NKSTATE1 state (nkstate.h, kind 2, the deterministic-clock flag) with one
 * segment, "RPLY" version NKSTATE_RPLY_VERSION: the recording text, ending with the checkpoint of
 * the save VBLANK (every thread's CpuState, the scheduler digest, all of VRAM and RAM) and
 * NKREC_END at that frame. A state saved after a load also holds the checkpoints of the states
 * it came from, so its load checks each of them.
 *
 * SR_LOADSTATE=<file> loads one in a fresh run of the same executable: the container's checks
 * first (nkstate_restore: executable, runtime, ABI, disc, clock, the hashes), then the run replays
 * the recording and checks each checkpoint at its own frame. One verdict on stderr:
 *
 *   LOADSTATE_REFUSED reason=<name> ...      exit 1: the file is not this build's state, or is
 *                                            damaged; nothing is replayed
 *   LOADSTATE_MISMATCH frame=<f> index=<i> kind=<k> digest=<name>
 *                                            exit 1: the replay did not reach the saved state
 *                                            (for example a setting the game reads changed);
 *                                            nothing runs live
 *   LOADSTATE_STOPPED reason=user-file-write frame=<f> op=<what>
 *                                            exit 1: the replay reached a Memory Stick or
 *                                            user-file write before its check; nothing is
 *                                            written (sr_savestate_user_write)
 *   LOADSTATE_MISSING_ANSWER ...             exit 1, as REPLAY_MISSING_ANSWER
 *   LOADSTATE_COMPLETE frame=<f> checkpoints=<n> answers=<k>
 *                                            RAM, VRAM, every thread's CpuState and the
 *                                            scheduler digest equal the saved ones (kernel
 *                                            objects, descriptors and host GE and audio state
 *                                            are rebuilt by the replay, not compared); the
 *                                            run is live from here
 *   LOADSTATE_NOT_RUN ...                    at exit, when the run stopped first; never a pass
 *
 * With SR_SAVESTATE_DIR also set, the loaded run goes on recording, so a later save holds the
 * whole run from boot. Live play in this mode (sched_set_savestate_host_paced) waits for the host at
 * each VBLANK (sched.c), and the load's replay does not wait (gui.c), which only the host sees. */

#define NKSTATE_RPLY_TAG "RPLY"
#define NKSTATE_RPLY_VERSION 1u

/* Replay cannot verify the open library's frame limits or slot. */
int sr_jpeg_initialized(void);

/* Every guest-driven write to the Memory Stick or another user file passes here first, before
 * the host file changes (sceIoOpen with write access, sceIoRemove, sceIoRename, sceIoMkdir,
 * sceIoRmdir, sceIoChstat, a savedata save, delete, recovery or directory creation, a registry
 * flush); `what` names the operation. While a load replays, nothing is proven yet, so the run
 * stops here by name, with nothing written:
 *
 *   LOADSTATE_STOPPED reason=user-file-write frame=<f> op=<what>    exit 1
 *
 * In save-state mode it notes the first such write: a later save is refused as
 * user-file-write, since loading it would have to replay the write. Otherwise it does nothing. */
void sr_savestate_user_write(const char *what);
#if defined(SR_HLE_THREAD_SELFTEST)
#include <setjmp.h>
/* Test seams (the HLE selftest only): pretend a state is loading, and stop by longjmp instead of
 * exit. */
void sr_replay_test_set_loading(int on);
void sr_replay_test_set_stop(jmp_buf *stop);
/* Forget the recording or replay in progress and read the environment again, as a fresh run does. */
void sr_replay_test_restart(void);
/* Replay one recorded stick (x, y; no buttons) for every pad sample; NULL ends the replay. */
void sr_replay_test_serve_pad(const uint8_t stick[2]);
#endif

/* The presenter's save key (F2): saves at the next VBLANK. With SR_SAVESTATE_DIR unset it only
 * says, once, that save states are off. */
void sr_savestate_request(void);
/* 1 when this run is in save-state mode (SR_SAVESTATE_DIR or SR_LOADSTATE). */
int sr_savestate_mode(void);

/* SR_DIRECT_STATE=1 (state_direct.h): this module reads and checks the variables above, and
 * neither records nor replays. */
typedef struct SrDirectStateConfig {
    const char *save_path; /* <SR_SAVESTATE_DIR>/<disc>-direct.nkstate; NULL: this run saves nothing */
    const char *load_path; /* SR_LOADSTATE; NULL: this run starts from boot */
    NkStateIdentity self;
} SrDirectStateConfig;
/* 1 and the configuration when the switch is on; a setting it cannot run with stops the run. */
int sr_direct_state_config(SrDirectStateConfig *out);
/* 1, once per request, when F2 or SR_SAVESTATE_AT has asked for a state by this VBLANK. */
int sr_direct_state_asked(uint32_t vcount);
/* SR_DIRECT_STATE_IMAGE, for a test: called when a direct state is taken or loaded, and
 * written the first time only. */
void sr_direct_state_image(void);
/* The first VBLANK of SR_SAVESTATE_AT that sr_direct_state_asked has not been given yet, or 0. */
uint32_t sr_direct_state_unreached(void);
/* Implemented in sched.c: from now on, nonzero makes each delivered VBLANK wait for the host (live
 * play in save-state mode on the deterministic clock); 0 is the default. replay_checkpoint.c sets
 * it once the run is live, so sched.c needs nothing from this module. */
void sched_set_savestate_host_paced(int on);

/* sr_ctrl_sample's entry points (hle_route.c). At its top, sr_replay_pad_skip(live_skip)
 * says whether this sample is skipped: the live answer, written down under SR_RECORD; the
 * recorded one under SR_REPLAY. Once the sample is final, sr_replay_pad_sample records it, or
 * replaces it with the recorded one and returns 1; keyboard_took is whether the on-screen
 * keyboard took it. */
int sr_replay_pad_skip(int live_skip);
/* 1 when the pad is neither recorded nor replayed (SR_RECORD, SR_REPLAY, SR_SAVESTATE_DIR and
 * SR_LOADSTATE are unset): only then may late pad sampling refresh a latched sample (ace.h). */
int sr_replay_pad_live(void);
int sr_replay_pad_sample(uint32_t *buttons, uint8_t *lx, uint8_t *ly, int *keyboard_took);

#define SR_REPLAY_OSK_UNITS 256 /* the HLE keyboard's field bound, terminator included */

/* The keyboard's entry points, sr_replay_osk_poll and sr_replay_osk_abandon, are declared in
 * osk_text_entry.h, which the keyboard includes without the guest-memory headers. */

/* 1 when a person plays this recorded run (SR_RECORD_PLAYED=1), also after its recording ended. */
int sr_replay_played(void);

/* The person asked to quit: the recording ends here (hle.c, sr_exit_request_stop_due). */
void sr_replay_quit_requested(void);

/* The date the guest's calendar starts at, asked once. *tick is the host's date as an RTC tick.
 * 1: start at *tick, which a played run's recording keeps and its replay replaces with the
 * recorded one. 0: the run has no date of its own. */
int sr_replay_calendar(uint64_t *tick);

/* The dialogs a person answers in the game window (hle_utility.c), one at a time:
 *   sr_replay_dialog_host: whether this dialog opens in the window. `live` says so for this host.
 *   sr_replay_dialog_opened: after SR_DIALOG_HOST_SHOWN, whether it did open; returns `opened`.
 *     While sr_replay_dialog_served() is 1 the recording answers and no window is opened.
 *   sr_replay_dialog_poll: the answer, 1 or 2 as the overlays give it, with the chosen save in
 *     `name` for a save list (NULL otherwise), or one of the values below.
 *   sr_replay_dialog_abandon: the guest closed the dialog; `live` closes the window's, and may
 *     be called with none open. */
#define SR_REPLAY_DIALOG_NAME 24 /* a saveName is at most 20 bytes */
enum { SR_DIALOG_HOST_NONE = 0, SR_DIALOG_HOST_SHOWN = 1, SR_DIALOG_HOST_FAILED = 2 };
enum { SR_DIALOG_PENDING = -1, SR_DIALOG_GONE = 0, SR_DIALOG_LOST = 3 };
typedef int (*SrReplayDialogLive)(char *name, int cap);
int sr_replay_dialog_host(int (*live)(void));
int sr_replay_dialog_served(void);
int sr_replay_dialog_opened(int opened);
int sr_replay_dialog_poll(char *name, int cap, SrReplayDialogLive live);
void sr_replay_dialog_abandon(void (*live)(void));

/* Implemented in sched.c: visit every live guest thread, read-only. state is the scheduler's
 * TH_* value; cpu is the thread's saved registers, or the live ones for the running thread. */
typedef void (*SrSchedThreadVisit)(void *ctx, uint32_t uid, int state, int priority,
                                   uint32_t wait_obj, const CpuState *cpu);
void sched_for_each_thread_cpu(SrSchedThreadVisit visit, void *ctx);

#endif /* REPLAY_CHECKPOINT_H */
