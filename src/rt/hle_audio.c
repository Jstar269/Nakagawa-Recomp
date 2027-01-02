// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-11.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors

/* Audio output: sceAudio channels and the sceSas voice mixer. Extracted from hle.c on 2026-10-31
 * (#307). */

#include "hle_internal.h"
#include "state_direct.h" /* direct save states: the channels and the mixer (#2146) */
#include "sas_envelope.h"
#include "sas_resample.h"   /* Ace Mode's sas=sinc (#2054) */

/* SR_AUDIOSTAT aggregate counters (investigation telemetry). Declared here because
 * the ATRAC decode path and the vblank exit dump both precede the SAS definitions. */
unsigned long g_sas_calls, g_sas_calls_add, g_sas_pre_nonzero, g_sas_post_nonzero;
unsigned long g_sas_erased;    /* nonzero on entry, silent on exit */
int g_sas_pre_peak, g_sas_post_peak;
unsigned long g_sas_no_voice, g_sas_no_voice_overwrite;
/* Buffer identities: [0]=sceAudioOutput2 submissions per channel, plus the SAS
 * output targets, so the two stages can be shown to be the same memory. */
uint32_t g_sas_bufs[4];
int      g_sas_nbufs;
static void audio_note_sas_buf(uint32_t buf) { hle_note_buf(g_sas_bufs, &g_sas_nbufs, 4, buf); }

/* ---- audio / control / display / GE / SAS: functional stubs ----
 * These return success and neutral data so the boot reaches and runs its main loop without an
 * actual audio device or GPU. Real rendering (sceGe display lists) and audio are later work;
 * here the calls must not block forever and must hand back valid-shaped results. */

/* sceAudio: a small channel table. The *Blocking output calls must block until the buffer is
 * consumed by the (virtual) audio hardware; that block is what lets the rest of the game run,
 * so a no-op return makes the audio thread monopolise the CPU. Here it yields the thread for
 * the buffer's duration AND forwards the samples to the host waveOut backend (audio.c). */
extern void sr_audio_push(int ch, const int16_t *lr, int nframes, int volL, int volR);
extern void sr_audio_push_wide(int ch, const int16_t *lr, const int32_t *wide, int nframes, int volL, int volR);
/* Slots 0..7 are the regular hardware channels. Slot 8 models the separate
 * sceAudioOutput2 channel, which has its own reservation and queue. */
#define AUDIO_OUTPUT2_CHANNEL 8u
static int s_audio_ch[9], s_audio_fmt[9];   /* regular fmt: 0=stereo, 0x10=mono */
static uint32_t s_audio_len[9];
static uint32_t s_pushed_period[9];   /* mixer frames in the last submission */
static uint32_t s_output2_previous_period;
static uint32_t s_audio_volL[8], s_audio_volR[8];   /* a regular channel's volumes; 0 when reserved */
/* sceAudioSRC* shares slot 8 with Output2: the PSP-3000 refused either API's reserve with
 * 0x80268002 while the other held it, in both orders (PSP-HLE-AUDIO-SRC-001). sceVaudio plays
 * through the same converter, so the slot also records which of the two APIs reserved it. */
enum { AUDIO_SRC_FREE = 0, AUDIO_SRC_BY_SRC = 1, AUDIO_SRC_BY_VAUDIO = 2, AUDIO_VAUDIO_RELEASING };
static int s_audio_src_owned;
static uint32_t s_vaudio_releaser;
static uint32_t s_audio_src_freq;
static SrAudioResampler s_audio_src_resampler;

/* The thread waiting in a blocking output, per slot. A PSP lets one thread wait on a channel;
 * while it does, every other output on that channel is refused at once with 0x80260002 and plays
 * nothing, and so are a release, a new length and a new format of a regular channel (#5649).
 * PSPAutotests tests/audio/blocking/contend.expected at 49ed32cd5890d3817d18d253fa7ea95b7faa8279
 * (recorded on a PSP; corroborative, not measured by this project) records this for a regular
 * channel, and the refused output for Output2. SRC and Vaudio share Output2's slot and take the
 * same rule; that recording has no line of their own. Which of this and a bad volume or buffer
 * wins is unmeasured. */
static struct { int active; uint32_t thread; } s_audio_waiter[9];
static int audio_waiting(uint32_t ch) { return s_audio_waiter[ch].active; }

/* The waiting thread ended (sr_hle_release_thread_resources): its call never returns to clear the
 * record, and the channel would stay busy for good. Unmeasured on a PSP. */
void hle_audio_release_thread(uint32_t thread_uid) {
    if (s_audio_src_owned == AUDIO_VAUDIO_RELEASING && s_vaudio_releaser == thread_uid)
        s_audio_src_owned = AUDIO_SRC_BY_VAUDIO;
    for (unsigned ch = 0; ch < 9u; ch++)
        if (s_audio_waiter[ch].active && s_audio_waiter[ch].thread == thread_uid)
            s_audio_waiter[ch].active = 0;
}

/* Public contract vocabulary pinned to PSPSDK src/audio/pspaudio.h at
 * 314b2083f2e1eaf145fc5de342736336fe1f0148 and PSPAutotests
 * tests/audio/sceaudio/{reserve,datalen}.{c,expected} at
 * ea71108f00933712c4662276261b39cd42249b1e. Those sources are corroborative
 * inputs; the executable checks in this tree are host evidence. */
#define SCE_AUDIO_ERROR_NOT_INITIALIZED 0x80260001u
#define SCE_AUDIO_ERROR_OUTPUT_BUSY     0x80260002u
#define SCE_AUDIO_ERROR_INVALID_CH      0x80260003u
#define SCE_AUDIO_ERROR_NOT_FOUND       0x80260005u
#define SCE_AUDIO_ERROR_INVALID_SIZE    0x80260006u
#define SCE_AUDIO_ERROR_INVALID_FORMAT  0x80260007u
#define SCE_AUDIO_ERROR_NOT_RESERVED    0x80260008u
#define SCE_AUDIO_ERROR_INVALID_FREQ    0x8026000au
#define SCE_AUDIO_ERROR_INVALID_VOL     0x8026000bu
/* The largest volume the Output2/SRC channel's blocking output accepts. PPSSPP-derived and
 * UNMEASURED on a PSP (#1986): hrydgard/ppsspp caa91b54b535, Core/HLE/sceAudio.cpp,
 * sceAudioOutput2OutputBlocking and sceAudioSRCOutputBlocking refuse only above 0xFFFFF
 * ("0xFFFFF, not 0xFFFF!"). The PSP probes PSP-AUDIO-001 and PSP-HLE-AUDIO-SRC-001 used
 * only volume 0x8000, the unity gain (PSPSDK PSP_AUDIO_VOLUME_MAX), which the runtime had
 * taken as the bound. A larger value amplifies, and the mixer clamps the result.
 * sceVaudioOutputBlocking shares the bound through audio_src_output by analogy only: PPSSPP's
 * Core/HLE/sceVaudio.cpp checks no Vaudio volume. */
#define SCE_AUDIO_OUTPUT2_VOLUME_MAX    0x000fffffu
/* Output2 release while samples are still queued. Measured on PSP-3001, firmware 6.6.1
 * (2026-10-01, issue #311); the raw records stay private. */
#define SCE_AUDIO_ERROR_OUTPUT2_BUSY    0x80268002u
/* sceAudioSRCChReserve argument errors, measured on PSP-3000 firmware 6.6.1 (2026-10-15,
 * PSP-HLE-AUDIO-SRC-001): a sample count of 0 and a channel count of 1 both returned
 * 0x80000104, a channel count of 4 returned 0x80000003. */
#define SCE_AUDIO_ERROR_SRC_INVALID_SIZE     0x80000104u
#define SCE_AUDIO_ERROR_SRC_INVALID_CHANNELS 0x80000003u
#define PSP_AUDIO_FORMAT_STEREO         0u
#define PSP_AUDIO_FORMAT_MONO           0x10u
#define PSP_AUDIO_SAMPLE_MIN            64u
#define PSP_AUDIO_SAMPLE_MAX            65472u

static int audio_regular_sample_count_valid(uint32_t frames) {
    return frames >= PSP_AUDIO_SAMPLE_MIN && frames <= PSP_AUDIO_SAMPLE_MAX &&
           (frames & 63u) == 0u;
}

/* A negative channel asks for a free channel. Two evidence tiers, kept apart:
 * - All eight free: channel 7. PSPAutotests tests/audio/sceaudio/reserve.expected at
 *   ea71108f00933712c4662276261b39cd42249b1e (reference output recorded on a PSP; corroborative,
 *   not measured by this project) records 7 for channels -9, -7, -2, -1 and 0x80000000 with every
 *   channel free, and 0x80260005 once all eight are reserved. Those are the only automatic cells
 *   it records.
 * - Some channels held: the highest free one, searching down from 7. PPSSPP-derived, not
 *   PSP-measured: hrydgard/ppsspp caa91b54b53585811b0fd84405ea04aec72a952b, Core/HLE/sceAudio.cpp,
 *   GetFreeChannel (runs from PSP_AUDIO_CHANNEL_MAX - 1 down). Logged once per run, the first
 *   time the search passes a held channel. */
static int s_audio_auto_order_noted;
static uint32_t h_AudioChReserve(CpuState *s) {
    int32_t ch = (int32_t)A0;
    if (ch < 0) {
        ch = -1;
        for (int32_t i = 7; i >= 0; i--) {
            if (!s_audio_ch[i]) { ch = i; break; }
        }
        if (ch < 0) return SCE_AUDIO_ERROR_NOT_FOUND;
        if (ch < 7 && !s_audio_auto_order_noted) {
            s_audio_auto_order_noted = 1;
            fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceAudioChReserve(%d) with "
                            "channel 7 held takes the highest free channel (%d)\n",
                    (int)(int32_t)A0, (int)ch);
        }
    }
    if (ch >= 8) return SCE_AUDIO_ERROR_INVALID_CH;
    if (!audio_regular_sample_count_valid(A1)) return SCE_AUDIO_ERROR_INVALID_SIZE;
    if (A2 != PSP_AUDIO_FORMAT_STEREO && A2 != PSP_AUDIO_FORMAT_MONO)
        return SCE_AUDIO_ERROR_INVALID_FORMAT;
    if (s_audio_ch[ch]) return SCE_AUDIO_ERROR_INVALID_CH;
    s_audio_ch[ch] = 1;
    s_audio_volL[ch] = s_audio_volR[ch] = 0u;
    s_audio_len[ch] = A1;
    s_audio_fmt[ch] = (int)A2;
    return (uint32_t)ch;
}
/* sceAudioChRelease(ch): only a reserved regular channel releases, and with it goes the length,
 * format and retained volumes the reservation set, so nothing of it outlives the channel. The two
 * refusals are PPSSPP-derived, not PSP-measured: hrydgard/ppsspp
 * caa91b54b53585811b0fd84405ea04aec72a952b, Core/HLE/sceAudio.cpp, sceAudioChRelease returns
 * INVALID_CH for a channel of 8 or more and NOT_RESERVED for one that is not reserved. A buffer
 * already handed to the host keeps playing to its end. */
static uint32_t h_AudioChRelease(CpuState *s) {
    if (A0 >= 8u) return SCE_AUDIO_ERROR_INVALID_CH;
    if (!s_audio_ch[A0]) return SCE_AUDIO_ERROR_NOT_RESERVED;
    if (audio_waiting(A0)) return SCE_AUDIO_ERROR_OUTPUT_BUSY;
    s_audio_ch[A0] = 0;
    s_audio_len[A0] = 0u;
    s_pushed_period[A0] = 0u;
    s_audio_fmt[A0] = 0;
    s_audio_volL[A0] = 0u;
    s_audio_volR[A0] = 0u;
    return 0;
}
static uint32_t h_AudioSetChannelDataLen(CpuState *s) {
    if (A0 >= 8u) return SCE_AUDIO_ERROR_INVALID_CH;
    /* The length before the reservation: errors.expected (below) gives 0x80260006 for a bad length
     * on a channel that is not reserved. */
    if (!audio_regular_sample_count_valid(A1)) return SCE_AUDIO_ERROR_INVALID_SIZE;
    if (!s_audio_ch[A0]) return SCE_AUDIO_ERROR_NOT_INITIALIZED;
    if (audio_waiting(A0)) return SCE_AUDIO_ERROR_OUTPUT_BUSY;
    s_audio_len[A0] = A1;
    return 0;
}
/* sceAudioChangeChannelVolume(ch, leftvol, rightvol): the channel's volumes, which an output with a
 * negative volume plays at (audio_regular_volume). The codes are those PSPAutotests
 * tests/audio/blocking/errors.expected records (49ed32cd5890d3817d18d253fa7ea95b7faa8279, recorded
 * on a PSP; corroborative, not measured by this project): 0x8026000b above 0xFFFF on either side,
 * 0x80260003 for channel 8, and 0 for 0xFFFF, for a negative left volume and for a channel that is
 * not reserved. That a negative side stays as it was, and that the volume is checked first, is
 * PPSSPP-derived, not PSP-measured (hrydgard/ppsspp caa91b54b53585811b0fd84405ea04aec72a952b,
 * Core/HLE/sceAudio.cpp, sceAudioChangeChannelVolume). Sound already handed over keeps its volume. */
static int audio_regular_volume_bad(uint32_t vol) { return (int32_t)vol > 0xFFFF; }
static void audio_set_channel_volume(uint32_t ch, int left, int right) {
    if (left >= 0) s_audio_volL[ch] = (uint32_t)left;
    if (right >= 0) s_audio_volR[ch] = (uint32_t)right;
}
static uint32_t h_AudioChangeChannelVolume(CpuState *s) {
    if (audio_regular_volume_bad(A1) || audio_regular_volume_bad(A2)) return SCE_AUDIO_ERROR_INVALID_VOL;
    if (A0 >= 8u) return SCE_AUDIO_ERROR_INVALID_CH;
    audio_set_channel_volume(A0, (int)A1, (int)A2);
    return 0;
}
/* Read a guest sample buffer, expand mono to stereo, hand to the backend, then block until
 * the host queue is back down to ~one buffer of lead (real sceAudio blocking semantics).
 * Pacing against the queue self-corrects: a late thread returns immediately and catches up,
 * an early one sleeps the difference. The old open-loop sleep of the buffer's duration ran
 * slightly slower than the device every iteration (sleep + decode time), so streams drifted
 * behind (voice lagging subtitles) and underran (crackle). */
extern int sr_audio_queued(int ch);
extern int sr_audio_load_silent(void);
extern int sr_audio_load_pending_sound(int ch);
extern void sr_audio_replace_silent_queue(int ch, int frames, int hold);

/* ---- the audio device under the deterministic clock (#2037) --------------------------------
 *
 * The host mixer drains its queue in host time. A guest that paces itself against the queue
 * (sceAudioOutput*Blocking waits out the lead beyond one period, sceAudioGetChannelRestLength
 * and the PSMF player's audio lead report it) then sees guest time depend on how fast the host
 * ran: a run that is faster than real time never sees the queue drain, so each blocking output
 * waits out the same lead again, guest time races ahead of the work, and the title sits in its
 * music while its clock runs. Under the deterministic clock the queue the guest sees is the
 * device the PSP has: it plays 44100 frames a second of GUEST time from the first push. The
 * host mixer still plays what it is given and follows the guest: it may drop or pad, and it
 * counts both (AUDIOSTAT_HOST), but nothing it does reaches the guest.
 *
 * The device is an optional sink (#2160, #2163). The model answers the same whether the host has
 * an output device, none, or a mixer that is full or starved: a run on a headless runner and a
 * run on a desktop give the guest the same queue depth, the same blocking waits and the same
 * sample counters, at any host speed. Only a run without the deterministic clock reads the host
 * mixer's depth, and there -1 (no output) still gives open-loop pacing. */
static uint32_t s_vq_frames[9];
static uint64_t s_vq_last_us[9];
static uint64_t s_vq_carry[9];   /* microsecond-frames not yet a whole frame, denominator 1e6 */

/* Fast forward (recomp.h) gives the host device no audio: the queue the guest sees is then this
 * guest-time model, as under the deterministic clock, seeded with the host queue's depth each
 * time fast forward starts so the first blocking output after it waits as it would have. When it
 * stops, the guest reads the host queue again, which drained while nothing was pushed. */
static uint32_t s_vq_ff_epoch[9];

static int audio_vq_on(int ch);

static void audio_vq_drain(uint32_t slot) {
    uint64_t now = now_usec();
    uint64_t dt = now > s_vq_last_us[slot] ? now - s_vq_last_us[slot] : 0u;
    s_vq_last_us[slot] = now;
    if (!s_vq_frames[slot]) { s_vq_carry[slot] = 0u; return; }
    uint64_t scaled = dt * 44100u + s_vq_carry[slot];
    uint64_t drained = scaled / 1000000u;
    s_vq_carry[slot] = scaled % 1000000u;
    if (drained >= s_vq_frames[slot]) { s_vq_frames[slot] = 0u; s_vq_carry[slot] = 0u; }
    else s_vq_frames[slot] -= (uint32_t)drained;
}

/* ---- what the host mixer holds that the guest does not see ----------------------------------
 *
 * The PSP plays a channel's buffer as it is handed over, so a guest that is released with one period
 * left (below, #6095) never runs its channel dry. A host output device does not drain like that: it takes a whole
 * block from the mixer at a time (441 frames from WASAPI and 1024 from DirectSound on the
 * reference PC), and the guest thread that refills the queue learns of a pull only when its wait
 * ends, from a host scheduler that can be late. When the queue was held to two periods of a 256-frame
 * channel (512 frames), it was smaller than one 1024-frame pull: every pull came up short, and Warship
 * Gunner 2 Portable's 256-frame channel delivered three periods per pull, 75% of its audio, with
 * the queue empty at 2491 of its pushes in 59 seconds. With 441-frame pulls the two periods covered
 * a pull and nothing more, so each late wake was a dropout (#2361).
 *
 * So the queue holds one device pull and a margin for late wakes, P + W frames, where the guest's view
 * of it is one period: P is the block the device was seen to take at once
 * (sr_audio_host_pull_frames) and W the backend window or by default one VBLANK period, the longest the scheduler ordinarily runs
 * without reaching a boundary, which is how late a wait can end (#67). That covers the blocking
 * output as it waits now: for as long as the frames it sees above one period take to play. Say
 * y of them are left when the pull comes that takes its view to one period or under. That pull
 * leaves n + hold - P + y frames, and the guest finds out when its wait ends, at most y + W
 * frames of play time later. floor((y + W) / P) more pulls can come before it refills, each
 * taking P, and n + hold - P + y >= floor((y + W) / P) * P for every y when
 * hold >= P + W - n (a regular channel's 64 taken frames count too, audio_taken_frames). No period is added for the wait: a wait is only as long as the queue is
 * deep.
 *
 * W grows when a wait ends later than that (audio_note_late_wake), so a host that is slower than one
 * VBLANK period loses sound once and not at every such wake. It grows to three, and past those to the second
 * block every channel kept until #6095, so no channel is held deeper than that and none covers less.
 *
 * The guest's own period counts towards the sum, and only the frames beyond it are hidden:
 * the guest sees and paces against its one period, as on the PSP, and a channel whose
 * period already covers the sum (about 1177 frames and up against 441-frame pulls, 1760 and up
 * against 1024-frame pulls) has nothing hidden.
 *
 * A channel the device has played dry (a pull came while its stream could give nothing: at its
 * start, or after it stopped or stalled for longer than its queue) gets the hold as silence ahead
 * of its next push (audio_host_hold_prime): the guest then sees its own frames from the first
 * one, and as many outputs return at once as on the PSP. A queue that still has frames, after a
 * late wake the hold absorbed or a pull that took the last of it, gets none, because silence
 * there would cut into audio that is playing: the guest's next outputs return at once and refill
 * it.
 *
 * Under the deterministic clock, and while fast forward runs, the guest sees the guest-time
 * model instead and none of this applies: the host mixer only follows, or is given nothing. */
extern int sr_audio_host_pull_frames(void);
extern int sr_audio_played_dry(int ch);
extern void sr_audio_push_silence(int ch, int nframes);

/* One display period in mixer frames, rounded up (736). */
#define AUDIO_LATE_WAKE_FRAMES ((SR_DISPLAY_PERIOD_US * 44100u + 999999u) / 1000000u)

/* One period of `ch` in mixer frames: the reserved sample count, converted to the 44100 Hz mixer
 * rate (rounded up) for an SRC/Vaudio reservation at another rate. The hold, the queue the guest
 * sees and the blocking release all count the host queue in these frames. */
static uint32_t audio_mixer_period(uint32_t ch) {
    const uint32_t n = s_audio_len[ch];
    if (ch != AUDIO_OUTPUT2_CHANNEL || !s_audio_src_freq || s_audio_src_freq == 44100u) return n;
    return (uint32_t)(((uint64_t)n * 44100u + s_audio_src_freq - 1u) / s_audio_src_freq);
}

/* W above: how late a blocking output's wait may end without running the host dry. The observed margin
 * grows by whole display periods, in every channel's hold, when a wait ends later than it covers, up to
 * AUDIO_LATE_WAKE_MAX. A wake later than that gives every channel a second block (audio_late_cover): with
 * blocks of 1024 frames and more that is the longer cover, and small channels are not held deeper for it.
 * A halt (a file read or a graphics pipeline built on the scheduler's thread took up to 604 ms, #2361) does
 * the same: the observed margin and the second block persist across device changes. */
#define AUDIO_LATE_WAKE_MAX (3u * AUDIO_LATE_WAKE_FRAMES)
static atomic_uint s_audio_window;
static uint32_t s_audio_late_frames;  /* observed lower bound, independent of device changes */

void sr_audio_set_latency_frames(uint16_t frames) {
    atomic_store(&s_audio_window, frames);
}

static uint32_t audio_window(void) {
    uint32_t frames = atomic_load(&s_audio_window);
    if (!frames) frames = AUDIO_LATE_WAKE_FRAMES;
    return frames > s_audio_late_frames ? frames : s_audio_late_frames;
}
static int s_audio_second_block;
/* A late wake that a channel's queue did not outlast leaves a gap. The hold is not put behind it as silence then:
 * the guest's next output returns at once too, and its block fills the hold, up to one block, so that the gap is no
 * longer than when the guest kept two blocks. A sound that starts on a quiet channel gets the silence (below). */
static int s_audio_hitch[9];        /* the channel's last wait ended later than its hold covers */
static uint32_t s_audio_owed[9];    /* frames of its hold that the guest's next blocks still have to fill */

static void audio_note_late_wake(uint32_t ch, uint64_t late_us) {
    const uint64_t late = (late_us * 44100u + 999999u) / 1000000u;
    const uint32_t before = audio_window();
    if (late <= before) return;
    s_audio_hitch[ch] = 1;
    if (late > AUDIO_LATE_WAKE_MAX) {
        if (!s_audio_second_block)
            fprintf(stderr, "AUDIO_RESERVE: a sound thread woke %u ms late; every channel now keeps two of its "
                            "blocks in reserve for that\n", (unsigned)(late_us / 1000u));
        s_audio_second_block = 1;
        return;
    }
    s_audio_late_frames = (uint32_t)((late + AUDIO_LATE_WAKE_FRAMES - 1u) / AUDIO_LATE_WAKE_FRAMES) *
                          AUDIO_LATE_WAKE_FRAMES;
    fprintf(stderr, "AUDIO_RESERVE: a sound thread woke %u ms late; the sound now keeps %u ms in reserve for that, "
                    "up from %u\n", (unsigned)(late_us / 1000u), (unsigned)(s_audio_late_frames * 10u / 441u),
            (unsigned)(before * 10u / 441u));
}

/* The frames of a regular channel's queue that its rest length leaves out (#6095): 64, as if the hardware
 * took them from the block at once. PSP-HLE-AUDIO-REST-002 (PSP-3000, the game context, blocks of 256 and
 * 768 frames): after the output that starts a silent channel the rest reads 192 and 704, the second output
 * returns when those have played (4371 and 15983 us) and not after a whole block, and from then on one whole
 * block is left at each return. Output2 and the SRC channel show the whole block from the first output on.
 * For other block sizes the rule is inferred. */
#define AUDIO_TAKEN_FRAMES 64u
static uint32_t audio_taken_frames(int ch) { return ch < (int)AUDIO_OUTPUT2_CHANNEL ? AUDIO_TAKEN_FRAMES : 0u; }

/* W for a channel of `n` frames against pulls of `pull`: with the second block, what two blocks leave after a
 * pull, if that is more. */
static uint32_t audio_late_cover(uint32_t n, uint32_t pull) {
    const uint64_t two = 2u * (uint64_t)n;
    const uint32_t window = audio_window();
    if (!s_audio_second_block || two <= (uint64_t)pull + window) return window;
    return (uint32_t)(two - pull);
}

static uint32_t audio_host_hold_frames(int ch, uint32_t n) {
    if (!n) return 0u;   /* no period reserved: nothing paces against this queue */
    const int pull = sr_audio_host_pull_frames();
    if (pull <= 0) return 0u;   /* no device takes blocks from this queue: there is nothing to cover */
    const uint64_t need = (uint64_t)(uint32_t)pull + audio_late_cover(n, (uint32_t)pull);
    const uint64_t kept = (uint64_t)n + audio_taken_frames(ch);
    return need > kept ? (uint32_t)(need - kept) : 0u;
}

/* A length change applies to the next push. The host still holds the previous block. */
static uint32_t audio_queue_period(int ch) {
    return s_pushed_period[ch] ? s_pushed_period[ch] : audio_mixer_period((uint32_t)ch);
}

static uint32_t audio_host_held(int ch) {
    const uint32_t hold = audio_host_hold_frames(ch, audio_queue_period(ch));
    return hold > s_audio_owed[ch] ? hold - s_audio_owed[ch] : 0u;
}

/* Before a push: a channel the device has played dry gets its hold as silence, so the frames about
 * to be pushed are the first the guest sees queued. After a hitch it gets a block's length less. */
static void audio_host_hold_prime(int ch, uint32_t n) {
    const int virtual_queue = audio_vq_on(ch);   /* seed from the preceding submission */
    if (ch == AUDIO_OUTPUT2_CHANNEL) s_output2_previous_period = s_pushed_period[ch];
    s_pushed_period[ch] = n;
    const int hitch = s_audio_hitch[ch];
    s_audio_hitch[ch] = 0;
    if (virtual_queue || !sr_audio_played_dry(ch)) return;
    s_audio_owed[ch] = hitch ? n : 0u;
    const uint32_t held = audio_host_held(ch);
    if (held) sr_audio_push_silence(ch, (int)held);
}

/* A blocking output that would wait for `over` frames fills what is owed of the hold first. */
static uint32_t audio_host_hold_fill(uint32_t ch, uint32_t period, uint32_t over) {
    const uint32_t hold = audio_host_hold_frames((int)ch, period);
    if (s_audio_owed[ch] > hold) s_audio_owed[ch] = hold;
    const uint32_t fill = over < s_audio_owed[ch] ? over : s_audio_owed[ch];
    s_audio_owed[ch] -= fill;
    return over - fill;
}

/* The frames of `ch` the host has not played yet: what a listener is still to hear. Under the
 * deterministic clock and in fast forward it is the guest-time model's; otherwise the host
 * mixer's whole queue, the hold included, or -1 when the host has no output for it. The model
 * is seeded with the guest's view (the queue less the hold, audio_vq_on), so a lead read here
 * drops by the hold when fast forward starts and rises by it when fast forward ends. Nothing
 * plays from the host while fast forward runs, so no listener hears the difference. */
int hle_audio_play_lead(int ch) {
    if (ch < 0 || ch > 8 || !audio_vq_on(ch)) return sr_audio_queued(ch);
    audio_vq_drain((uint32_t)ch);
    return s_vq_frames[ch] > (uint32_t)INT_MAX ? INT_MAX : (int)s_vq_frames[ch];
}

/* The queue depth in frames the guest sees on `ch`. Under the deterministic clock and in fast
 * forward it is the guest-time model's, whatever the host has; otherwise the host mixer's beyond
 * what it holds for its device (above), or -1 when the host has no output for it. Less the frames
 * the hardware has taken (audio_taken_frames). */
static int audio_unplayed(int ch) {   /* the same, the taken frames included */
    const int lead = hle_audio_play_lead(ch);
    if (ch < 0 || ch > 8 || lead <= 0) return lead;
    const uint32_t hold = audio_vq_on(ch) ? 0u : audio_host_held(ch);
    return (uint32_t)lead > hold ? (int)((uint32_t)lead - hold) : 0;
}
int hle_audio_queued(int ch) {
    const int unplayed = audio_unplayed(ch);
    if (ch < 0 || ch > 8 || unplayed <= 0) return unplayed;
    const uint32_t taken = audio_taken_frames(ch);
    return (uint32_t)unplayed > taken ? (int)((uint32_t)unplayed - taken) : 0;
}

/* The model answers on `ch` (0 to 8) under the deterministic clock and while fast forward runs.
 * Any other channel has no model slot, so the arrays below are never indexed with it. */
static int audio_vq_on(int ch) {
    if (ch < 0 || ch > 8) return 0;
    if (sched_clock_deterministic()) return 1;
    if (!sched_fast_forward_on()) return 0;
    const uint32_t epoch = sched_fast_forward_epoch();
    if (s_vq_ff_epoch[ch] != epoch) {
        s_vq_ff_epoch[ch] = epoch;
        /* What the guest saw of the host queue: less the hold, so the first blocking output
         * of the run waits as it would have. Not through hle_audio_queued(): the epoch is
         * recorded, so that would read this model before it is seeded. */
        const int q = sr_audio_queued(ch);
        const uint32_t hold = audio_host_held(ch);
        s_vq_frames[ch] = q > 0 && (uint32_t)q > hold ? (uint32_t)q - hold : 0u;
        s_vq_carry[ch] = 0u;
        s_vq_last_us[ch] = now_usec();
    }
    return 1;
}

static void audio_vq_pushed(int ch, int nframes) {
    if (ch < 0 || ch > 8 || nframes <= 0 || !audio_vq_on(ch)) return;
    audio_vq_drain((uint32_t)ch);
    uint64_t sum = (uint64_t)s_vq_frames[ch] + (uint32_t)nframes;
    s_vq_frames[ch] = sum > UINT32_MAX ? UINT32_MAX : (uint32_t)sum;
}

static void audio_auto_load_transition(int active) {
    for (int ch = 0; ch < 9; ++ch) {
        if (active) {
            (void)audio_vq_on(ch); /* seed once at the transition, before any clock advance */
            continue;
        }
        audio_vq_drain((uint32_t)ch);
        const uint32_t frames = s_vq_frames[ch];
        s_audio_owed[ch] = 0u;
        const uint32_t hold = frames ? audio_host_hold_frames(ch, audio_queue_period(ch)) : 0u;
        const uint64_t lead = (uint64_t)frames + hold;
        sr_audio_replace_silent_queue(ch, lead > INT_MAX ? INT_MAX : (int)lead, (int)hold);
    }
}

/* At the output boundary, every accepted sample that could play ends the
 * automatic mode before touching the host queue. A zero per-call gain keeps
 * that channel's new samples silent, including SAS wide and converted SRC. */
static void audio_auto_load_output(int ch, const int16_t *lr, const int32_t *wide, uint32_t frames,
                                   int vol_l, int vol_r) {
    if (!sched_auto_load_enabled()) return;
    /* Feeding a played-dry stream can release retained converter or limiter
     * samples, even with a zero input block. Give the backend that block at
     * normal speed so it applies its existing dry-stream rules. */
    if (sched_auto_load_active() && sr_audio_load_pending_sound(ch)) {
        sched_auto_load_audible();
        return;
    }
    if (vol_l == 0 && vol_r == 0) return;
    for (uint32_t i = 0; i < frames * 2u; i += 2u) {
        if ((vol_l && (lr[i] || (wide && wide[i]))) ||
            (vol_r && (lr[i + 1u] || (wide && wide[i + 1u])))) {
            sched_auto_load_audible();
            return;
        }
    }
}
static uint32_t s_audio_delay_carry[9];

/* Convert a frame delta to microseconds without discarding the 44.1 kHz fractional carry.
 * The old integer division lost up to almost one microsecond on every wake and could also
 * produce a zero-delay scheduler spin for a small queue lead. */
static uint32_t audio_frames_to_us(uint32_t ch, uint32_t frames) {
    uint32_t slot = ch < 9u ? ch : 8u;
    uint64_t scaled = (uint64_t)frames * 1000000u + s_audio_delay_carry[slot];
    uint32_t us = (uint32_t)(scaled / 44100u);
    s_audio_delay_carry[slot] = (uint32_t)(scaled % 44100u);
    return us ? us : 1u;
}

/* SR_AUDIOSTAT: the audio drift the guest actually felt, read where it is felt.
 *
 * hle_audio_queued() is the value the blocking output below paces against -- the audio the
 * guest sees queued, which is the host mixer's less what it holds for its device (above; a
 * listener hears the hold too) -- so it is also the honest place to measure drift. Counting
 * pushed frames cannot: a guest that submits exactly what it consumes and one that submits
 * twice as much both push frames, and only the queue depth tells them apart. A queue that only
 * grows is drift a consumer hears as lag building over minutes while nothing is dropped; once
 * it reaches the mixer's capacity the push clamps and real guest audio is lost. Neither is
 * visible in the end-of-run totals, so the reading is windowed (LEAD_WINDOW_VBLANK vblanks,
 * about five seconds) and printed as AUDIOSTAT_LEAD, which gives a long run a series instead
 * of a single end figure.
 *
 * The line is backend-neutral on purpose: the two host mixers are separate translation units
 * with separate telemetry, and neither is in every build, but this code is. `queued` is the
 * deepest lead any channel carried in the window and `lead_ms` is that lead in milliseconds
 * of audio; both are -1 when every output in the window had no host queue at all, which is
 * absence of a measurement and must never read as a drift of zero. */
#define LEAD_WINDOW_VBLANK 300u
#define LEAD_FRAMES_PER_MS  (44100u / 1000u)
static uint32_t s_lead_last_vbl;
static unsigned long s_lead_outputs, s_lead_noqueue;
static int s_lead_peak;
static uint32_t s_lead_peak_ch;
static long s_lead_last_ms;

static void audio_lead_note(uint32_t vbl, int ch, int queued) {
    s_lead_outputs++;
    if (queued < 0) {
        s_lead_noqueue++;
    } else if (queued > s_lead_peak) {
        s_lead_peak = queued;
        s_lead_peak_ch = (uint32_t)(ch < 0 ? 0 : ch);
    }
    if (vbl < s_lead_last_vbl) return;                  /* no window across a vcount reset */
    if (vbl - s_lead_last_vbl < LEAD_WINDOW_VBLANK) return;
    s_lead_last_vbl = vbl;
    int measured = s_lead_noqueue < s_lead_outputs;     /* some output saw a real queue */
    s_lead_last_ms = measured ? (long)s_lead_peak / (long)LEAD_FRAMES_PER_MS : -1L;
    fprintf(stderr, "AUDIOSTAT_LEAD: vbl=%u ch=%u outputs=%lu queued=%d lead_ms=%ld\n",
            vbl, s_lead_peak_ch, s_lead_outputs, measured ? s_lead_peak : -1, s_lead_last_ms);
    s_lead_outputs = s_lead_noqueue = 0;
    s_lead_peak = 0;
    s_lead_peak_ch = 0;
}

static void audio_note_lead(int ch, int queued) {
    if (!audio_stat_on()) return;
    audio_lead_note(sr_audio_vbl(), ch, queued);
}

#ifdef SR_HLE_THREAD_SELFTEST
/* Test-build-only view of the drift window, so the selftest can assert what the
 * AUDIOSTAT_LEAD line would say without capturing stderr: feed a reading, read the
 * window's own accumulator back, and read the milliseconds the line printed. */
void sr_hle_test_audio_lead_reset(void) {
    s_lead_last_vbl = 0;
    s_lead_outputs = s_lead_noqueue = 0;
    s_lead_peak = 0;
    s_lead_peak_ch = 0;
    s_lead_last_ms = -1L;
}
void sr_hle_test_audio_lead_feed(uint32_t vbl, int ch, int queued) {
    audio_lead_note(vbl, ch, queued);
}
unsigned long sr_hle_test_audio_lead_window(int *peak, uint32_t *peak_ch,
                                            unsigned long *noqueue, long *last_ms) {
    *peak = s_lead_peak;
    *peak_ch = s_lead_peak_ch;
    *noqueue = s_lead_noqueue;
    *last_ms = s_lead_last_ms;
    return s_lead_outputs;
}
#endif

/* SR_AUDIOSTAT: buffer identity per channel. Proving the buffer sceAudioOutput2
 * receives is the same one __sceSasCore wrote is what links the two stages; the
 * addresses are guest-side and the game double-buffers, so record a small set. */
uint32_t g_audio_bufs[9][4];
int      g_audio_nbufs[9];
static void audio_note_buf(uint32_t ch, uint32_t buf) {
    if (ch > 8u) return;
    hle_note_buf(g_audio_bufs[ch], &g_audio_nbufs[ch], 4, buf);
}

/* pspautotests audio/sceaudio/routing. Only the mode setter returns the old value. */
static uint32_t s_routing_mode, s_routing_volume;
static uint32_t h_AudioRoutingGetMode(CpuState *s) { (void)s; return s_routing_mode; }
static uint32_t h_AudioRoutingGetVolumeMode(CpuState *s) { (void)s; return s_routing_volume; }
static uint32_t h_AudioRoutingSetMode(CpuState *s) {
    if (A0 > 3) return 0x802c01feu;
    const uint32_t previous = s_routing_mode;
    s_routing_mode = A0;
    return previous;
}
static uint32_t h_AudioRoutingSetVolumeMode(CpuState *s) {
    if (A0 > 1) return 0x802c01feu;
    s_routing_volume = A0;
    return 0;
}

/* pspautotests audio/sceaudio/input. Check the count before the rate.
 * The runtime has no microphone source. Never report samples we did not take. */
static int s_input_ready;
static uint32_t h_AudioInputInit(CpuState *s) {
    if (A0 || A1 || A2 || s_input_ready)
        return hle_unmodelled_stop("sceAudioInputInit", "only the first call with three zeros is recorded");
    s_input_ready = 1;
    return 0;
}
static uint32_t audio_input(const char *name, uint32_t samples, uint32_t rate) {
    uint32_t error;
    if (!s_input_ready) error = 0x80000001u;
    else if ((int32_t)samples <= 0 || (samples & 63u)) error = 0x80260006u;
    else if (rate != 11025 && rate != 22050 && rate != 44100) error = 0x8026000au;
    else return hle_unmodelled_stop(name, "no microphone input is available");
    fprintf(stderr, "HLE: %s(%u samples, %u Hz) returned 0x%08x\n", name, samples, rate, error);
    return error;
}
static uint32_t h_AudioInput(CpuState *s) { return audio_input("sceAudioInput", A0, A1); }
static uint32_t h_AudioInputBlocking(CpuState *s) { return audio_input("sceAudioInputBlocking", A0, A1); }

void hle_audio_guest_reset(void) {
    s_input_ready = 0;
    s_routing_mode = s_routing_volume = 0;
    memset(s_audio_ch, 0, sizeof(s_audio_ch));
    memset(s_audio_fmt, 0, sizeof(s_audio_fmt));
    memset(s_audio_len, 0, sizeof(s_audio_len));
    s_output2_previous_period = 0u;
    memset(s_pushed_period, 0, sizeof(s_pushed_period));
    memset(s_audio_hitch, 0, sizeof(s_audio_hitch));
    memset(s_audio_owed, 0, sizeof(s_audio_owed));
    memset(s_audio_volL, 0, sizeof(s_audio_volL));
    memset(s_audio_volR, 0, sizeof(s_audio_volR));
    memset(s_audio_waiter, 0, sizeof(s_audio_waiter));
    s_audio_src_owned = AUDIO_SRC_FREE;
    s_audio_src_freq = 0;
    sr_audio_resampler_destroy(&s_audio_src_resampler);
    memset(s_audio_delay_carry, 0, sizeof(s_audio_delay_carry));
    memset(s_vq_frames, 0, sizeof(s_vq_frames));
    memset(s_vq_last_us, 0, sizeof(s_vq_last_us));
    memset(s_vq_carry, 0, sizeof(s_vq_carry));
    memset(g_audio_bufs, 0, sizeof(g_audio_bufs));
    memset(g_audio_nbufs, 0, sizeof(g_audio_nbufs));
    s_lead_last_vbl = 0u;
    s_lead_outputs = s_lead_noqueue = 0u;
    s_lead_peak = 0;
    s_lead_peak_ch = 0u;
    s_lead_last_ms = -1L;
}

#ifdef SR_HLE_THREAD_SELFTEST
/* Read-only regular-audio state for production-dispatch contract regressions. */
void sr_hle_test_audio_reset(void) { hle_audio_guest_reset(); }

int sr_hle_test_audio_state(uint32_t ch, int *reserved, uint32_t *frames, int *format) {
    if (ch >= 8u) return 0;
    if (reserved) *reserved = s_audio_ch[ch];
    if (frames)   *frames   = s_audio_len[ch];
    if (format)   *format   = s_audio_fmt[ch];
    return 1;
}

/* Read-only view of the retained ChangeChannelVolume levels for the
 * production-dispatch regression below. Test builds only. */
int sr_hle_test_audio_volume(uint32_t ch, uint32_t *left, uint32_t *right) {
    if (ch >= 8u) return 0;
    if (left)  *left  = s_audio_volL[ch];
    if (right) *right = s_audio_volR[ch];
    return 1;
}
#endif

/* The one place a blocking output parks the guest. The test build also totals what was asked
 * for, because sched_delay_current() is inert without a scheduler thread and a fixture could
 * otherwise not see how long the guest would have waited (#2160, #2163). */
#ifdef SR_HLE_THREAD_SELFTEST
static uint64_t s_audio_wait_total_us;
static void (*s_audio_wait_hook)(uint32_t us);
/* A fixture without a scheduler thread cannot advance guest time by waiting; the hook lets it. */
void sr_hle_test_audio_wait_hook(void (*hook)(uint32_t us)) { s_audio_wait_hook = hook; }
void sr_hle_test_audio_wait_reset(void) { s_audio_wait_total_us = 0u; }
uint64_t sr_hle_test_audio_wait_total_us(void) { return s_audio_wait_total_us; }
/* The late wake the host hold covers, for a fixture that ends every wait that late. */
uint32_t sr_hle_test_audio_late_wake_us(void) { return SR_DISPLAY_PERIOD_US; }
void sr_hle_test_audio_second_block(void) { s_audio_second_block = 1; }
/* The margin for late wakes in mixer frames, and back to its start. */
uint32_t sr_hle_test_audio_late_frames(int reset) {
    if (reset) {
        s_audio_late_frames = 0;
        s_audio_second_block = 0;
        memset(s_audio_hitch, 0, sizeof(s_audio_hitch));
        memset(s_audio_owed, 0, sizeof(s_audio_owed));
    }
    return audio_window();
}
static uint64_t s_audio_wait_late_us;
/* How late the fixture ended the wait it was just given. */
void sr_hle_test_audio_wait_was_late(uint64_t us) { s_audio_wait_late_us = us; }
#endif
/* Whether a wait on `ch` still belongs to the current thread. A Vaudio release can give the slot away before an
 * output wakes. The release itself waits to drain the channel without taking the output's waiter slot. */
static int audio_wait_is_mine(uint32_t ch) {
    const uint32_t self = sched_current_uid();
    const int releasing = ch == AUDIO_OUTPUT2_CHANNEL && s_audio_src_owned == AUDIO_VAUDIO_RELEASING &&
                          s_vaudio_releaser == self;
    return releasing || (audio_waiting(ch) && s_audio_waiter[ch].thread == self);
}
/* `park` and its words: how a direct save state goes on after the wait. SR_PARK_NONE is a wait it has to let end. */
static int audio_wait(uint32_t ch, uint32_t us, SrParkWait park, uint64_t word0, uint64_t word1) {
    const uint64_t due = now_usec() + us;
#ifdef SR_HLE_THREAD_SELFTEST
    s_audio_wait_total_us += us;
    if (s_audio_wait_hook) s_audio_wait_hook(us);
#endif
    sched_delay_parked(us, park, word0, word1);
    uint64_t now = now_usec();
#ifdef SR_HLE_THREAD_SELFTEST
    if (s_audio_wait_late_us) now = due + s_audio_wait_late_us;
    s_audio_wait_late_us = 0u;
#endif
    if (!audio_wait_is_mine(ch)) return 0;
    if (now > due && !sched_clock_deterministic() && !sched_fast_forward_on()) audio_note_late_wake(ch, now - due);
    return 1;
}

static int s_audio_wait_unmoved_noted;
#ifdef SR_HLE_THREAD_SELFTEST
void sr_hle_test_audio_wait_note_reset(void) { s_audio_wait_unmoved_noted = 0; }
#endif
/* A wait outside a guest thread (an interrupt handler, or a caller with no scheduler) ends at once and moves no guest
 * time. The queue model (audio_vq_on) drains in guest time alone, so another wait would find the same queue, for ever.
 * A guest thread never gets here: its wait always moves the clock, by a microsecond at least. The host's own queue
 * drains by itself, and there a wait that moved nothing proves nothing. */
static int audio_wait_moved_nothing(uint32_t ch, uint64_t before_us, int before, int now) {
    if (now != before || now_usec() != before_us || !audio_vq_on((int)ch)) return 0;
    if (!s_audio_wait_unmoved_noted) {
        s_audio_wait_unmoved_noted = 1;
        fprintf(stderr, "HLE: AUDIO_WAIT_UNMOVED: a wait on channel %u was called outside a guest thread, where "
                        "no wait moves the clock. It returns with %d frames left to play; what a PSP does there is not "
                        "measured.\n", ch, now);
    }
    return 1;
}

/* A blocking output's wait, after its frames were pushed: until the queue the guest sees is
 * back down to one period (`period` mixer frames). With no host queue (-1) or no period it
 * paces open-loop, waiting out the `pushed` mixer frames it handed over (1 ms when none).
 * audio_block_until_one_period() below records the caller as the channel's waiting thread. */
/* In a parked wait's first word, over the channel and the period: the wait is the only one. */
#define SOUND_PARK_ONCE (1ull << 63)
static uint32_t audio_waited(uint32_t ch, uint32_t answer);
static void audio_wait_for_one_period(uint32_t ch, uint32_t period, uint32_t pushed, uint32_t answer) {
    const uint64_t place = ch | (uint64_t)period << 8;   /* a direct save state goes on from these two */
    int q = hle_audio_queued((int)ch);
    if (q < 0 || period == 0) {
        audio_wait(ch, pushed ? audio_frames_to_us(ch, pushed) : 1000u, SR_PARK_SOUND, place | SOUND_PARK_ONCE, answer);
        return;
    }
    /* hle_audio_queued() is signed only so the backend can report -1. Once that
     * sentinel is excluded, keep the frame comparison/subtraction unsigned;
     * never narrow the guest-derived frame count into the signed queue domain.
     * This form is defense in depth, not a repaired defect: with the reserve and
     * SetChannelDataLen size contracts, a period cannot exceed INT_MAX, so
     * no production dispatch distinguishes it and it has no failing-before.
     *
     * Release at one period, as a PSP does (#6095). PSP-HLE-AUDIO-REST-001 and -002: when a blocking
     * output returns, one block is left to play, on a regular channel, Output2 and SRC alike. The
     * first output returns at once and later ones a block apart (audio_taken_frames has the
     * exception).
     *
     * This runtime released at two periods from #67 on. A delayed thread is only woken at a
     * scheduler boundary, and a busy lower-priority runner can hold the CPU until the next one,
     * as much as a VBLANK period; with one period queued, a wake that late drained the host ring.
     * The frames that cover such a wake are the host's now, out of the guest's sight
     * (audio_host_hold_frames). */
    if ((uint32_t)q > period && !audio_vq_on((int)ch))
        q = (int)(period + audio_host_hold_fill(ch, period, (uint32_t)q - period));
    while (q >= 0 && (uint32_t)q > period) {
        const uint64_t before_us = now_usec();
        const int before = q;
        if (!audio_wait(ch, audio_frames_to_us(ch, (uint32_t)q - period), SR_PARK_SOUND, place, answer)) return;
        q = hle_audio_queued((int)ch);
        if (audio_wait_moved_nothing(ch, before_us, before, q)) break;   /* the block is queued: the caller gets its count */
    }
    audio_note_lead((int)ch, q);
}

/* Ends the call: returns `answer`, which stays with the thread while it waits. */
static uint32_t audio_block_until_one_period(uint32_t ch, uint32_t period, uint32_t pushed, uint32_t answer) {
    s_audio_waiter[ch].thread = sched_current_uid();
    s_audio_waiter[ch].active = 1;
    audio_wait_for_one_period(ch, period, pushed, answer);
    return audio_waited(ch, answer);
}
static uint32_t audio_waited(uint32_t ch, uint32_t answer) {
    const uint32_t self = sched_current_uid();
    /* A Vaudio release in between gave the slot away: the record may be a new owner's by now. */
    if (s_audio_waiter[ch].thread == self) s_audio_waiter[ch].active = 0;
    return answer;
}
uint32_t hle_sound_wait_restored(void) {
    uint64_t words[SR_PARK_WORDS];
    (void)sched_finish_parked_block(0, words);
    const uint32_t ch = (uint32_t)(words[0] & 0xFFu) % 9u, answer = (uint32_t)words[1];
    if (!(words[0] & SOUND_PARK_ONCE) && audio_wait_is_mine(ch))
        audio_wait_for_one_period(ch, (uint32_t)(words[0] >> 8), 0u, answer);
    return audio_waited(ch, answer);
}

static const int32_t *sas_wide_for_output(uint32_t buf, uint32_t n, const int16_t *lr);

/* The volumes a regular output plays at. A volume of 0 or more becomes the channel's; a negative
 * one leaves that side as the last output or sceAudioChangeChannelVolume set it (#5652), 0 on a
 * channel nobody gave one. PPSSPP-derived, not PSP-measured: hrydgard/ppsspp
 * caa91b54b53585811b0fd84405ea04aec72a952b, Core/HLE/__sceAudio.cpp, __AudioEnqueue, and
 * Core/HLE/sceAudio.cpp, sceAudioChReserve. Corroborative only: a note in PSPAutotests
 * tests/audio/sceaudio/output.c, whose author heard a negative volume play at a default. */
static void audio_regular_volume(uint32_t ch, int *left, int *right) {
    static int noted;
    if ((*left < 0 || *right < 0) && !noted) {
        noted = 1;
        fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: an output on channel %u with a "
                        "negative volume plays at the channel's own volume\n", ch);
    }
    audio_set_channel_volume(ch, *left, *right);
    *left = (int)s_audio_volL[ch];
    *right = (int)s_audio_volR[ch];
}

/* The host stereo copy of the block an output hands over. One for every output: nothing between
 * filling it and the push can yield to another guest thread. */
#define AUDIO_OUTPUT_BLOCK 65536u
static int16_t s_output_lr[AUDIO_OUTPUT_BLOCK * 2u];

/* `ch` is a regular channel the caller checked (audio_regular_output_refusal) or the
 * Output2/SRC slot 8; anything else is refused here too, before any state is read. A blocking
 * output waits out the queue below; a non-blocking one (sceAudioOutputPanned) never waits and is
 * refused as busy while the guest still sees frames queued on the channel. A blocking one answers
 * its length, or 0 where `answer` is 0. */
static uint32_t audio_output_mode(CpuState *s, uint32_t ch, uint32_t buf, int voll, int volr,
                                  int blocking, uint32_t answer) {
    (void)s;
    if (ch > AUDIO_OUTPUT2_CHANNEL) return SCE_AUDIO_ERROR_INVALID_CH;
    if (audio_waiting(ch)) return SCE_AUDIO_ERROR_OUTPUT_BUSY;
    uint32_t n = s_audio_len[ch];
    int mono = s_audio_fmt[ch] == (int)PSP_AUDIO_FORMAT_MONO;
    uint32_t bytes = 0;

    /* Validate the complete source span before telemetry, scalar reads, backend
     * submission, host-queue observation, or scheduler delay. A null buffer is
     * intentionally preserved: public PSPAutotests show it is accepted by the
     * regular blocking API, and this path has never dereferenced it. */
    if (buf && n > 0u &&
        (!sr_size_mul_ok(n, mono ? 2u : 4u, &bytes) ||
         !sr_guest_span_readable(buf, bytes)))
        return 0x80000103u; /* SCE_KERNEL_ERROR_ILLEGAL_ADDR */

    /* The non-blocking output's busy rule is PPSSPP-derived, not PSP-measured: hrydgard/ppsspp
     * caa91b54b53585811b0fd84405ea04aec72a952b, Core/HLE/__sceAudio.cpp, __AudioEnqueue keeps one
     * buffer slot per channel and returns SCE_ERROR_AUDIO_CHANNEL_BUSY while the previous buffer
     * still plays (corroborative only: PSPAutotests tests/audio/sceaudio/output.expected at
     * ea71108f00933712c4662276261b39cd42249b1e records 0x80260002 for a second non-blocking
     * sceAudioOutput straight after the first). Here that is the queue the guest sees
     * (hle_audio_queued: the guest-time model, or the host mixer's less its device hold). With no
     * host queue at all (-1) nothing is known to be playing, so the buffer is taken. */
    if (!blocking && hle_audio_queued((int)ch) > 0) return SCE_AUDIO_ERROR_OUTPUT_BUSY;

    if (ch < AUDIO_OUTPUT2_CHANNEL) audio_regular_volume(ch, &voll, &volr);
    if (audio_stat_on()) audio_note_buf(ch, buf);
    if (buf && n > 0 && n <= AUDIO_OUTPUT_BLOCK) {
        int16_t *const lr = s_output_lr;
        for (uint32_t i = 0; i < n; i++) {
            if (mono) { int16_t v = (int16_t)MEM_R16(buf + i * 2); lr[i*2] = v; lr[i*2+1] = v; }
            else { lr[i*2] = (int16_t)MEM_R16(buf + i * 4); lr[i*2+1] = (int16_t)MEM_R16(buf + i * 4 + 2); }
        }
        const int32_t *wide = !mono && (!sched_fast_forward_on() || sched_auto_load_enabled())
            ? sas_wide_for_output(buf, n, lr) : NULL;
        audio_auto_load_output((int)ch, lr, wide, n, voll, volr);
        /* The output counters live here, on the guest-visible sceAudioOutput* hand-off,
         * not inside a host audio backend. A backend that does not instrument itself made
         * audio_output_calls/frames read zero for a run whose music was plainly audible,
         * which is exactly the case the counters exist to describe. */
        audio_host_hold_prime((int)ch, n);
        psmf_av_audio_submit((int)ch, buf, bytes, mono ? 2u : 4u, 44100u);   /* queue lead read before the push */
        uint64_t out_started = sr_perf_now_ns();
        sr_videorec_audio((int)ch, lr, (int)n, voll, volr, sched_vtime_us());
        if (!sched_fast_forward_on()) {
            /* Ace Mode's peak=limit: a SAS grain the output hands over unchanged plays unsaturated. */
            if (wide) sr_audio_push_wide((int)ch, lr, wide, (int)n, voll, volr);
            else sr_audio_push((int)ch, lr, (int)n, voll, volr);
        }
        audio_vq_pushed((int)ch, (int)n);
        if (out_started) sr_perf_audio_output(out_started, n);
    }
    if (!blocking) return n;
    return audio_block_until_one_period(ch, n, n, answer ? n : 0u);
}
static uint32_t audio_output(CpuState *s, uint32_t ch, uint32_t buf, int voll, int volr) {
    return audio_output_mode(s, ch, buf, voll, volr, 1, 1u);
}

/* A regular output names a reserved channel 0 to 7, or nothing is played and nothing waits. The
 * codes are PPSSPP-derived, not PSP-measured: hrydgard/ppsspp
 * caa91b54b53585811b0fd84405ea04aec72a952b, Core/HLE/sceAudio.cpp, sceAudioOutputBlocking,
 * sceAudioOutputPannedBlocking and sceAudioOutputPanned return INVALID_CH for a channel of 8 or
 * more, and Core/HLE/__sceAudio.cpp, __AudioEnqueue, returns NOT_INITIALIZED (0x80260001) for one
 * that is not reserved, the code SetChannelDataLen gives here too (ChangeChannelConfig: 0x80260008).
 * Corroborative only: PSPAutotests tests/audio/sceaudio/output.expected at
 * ea71108f00933712c4662276261b39cd42249b1e records 0x80260003 for sceAudioOutputBlocking on
 * channel -1 and 0x80260001 on an unreserved channel 5. The first refusal of a run is reported by
 * name. */
static int s_audio_output_refusal_noted;
#ifdef SR_HLE_THREAD_SELFTEST
/* Lets a fixture observe the once-per-run report from a known state. Test builds only. */
void sr_hle_test_audio_refusal_note_reset(void) { s_audio_output_refusal_noted = 0; }
#endif
static uint32_t audio_regular_output_refusal(const char *call, uint32_t ch) {
    uint32_t code = 0u;
    if (ch >= 8u) code = SCE_AUDIO_ERROR_INVALID_CH;
    else if (!s_audio_ch[ch]) code = SCE_AUDIO_ERROR_NOT_INITIALIZED;
    if (code && !s_audio_output_refusal_noted) {
        s_audio_output_refusal_noted = 1;
        fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: %s refuses channel 0x%08x with "
                        "0x%08x (a channel of 8 or more, or one not reserved)\n", call, ch, code);
    }
    return code;
}
/* A regular output's volume above 0xFFFF is refused before the channel is checked, nothing played.
 * PPSSPP-derived, not PSP-measured: hrydgard/ppsspp caa91b54b53585811b0fd84405ea04aec72a952b,
 * Core/HLE/sceAudio.cpp: sceAudioOutputBlocking and sceAudioOutputPanned compare each volume as a
 * signed int (a negative one is taken), sceAudioOutputPannedBlocking compares the two ORed as
 * unsigned (a negative one is refused). Corroborative only: PSPAutotests
 * tests/audio/sceaudio/output.expected at ea71108f00933712c4662276261b39cd42249b1e records
 * 0x8026000b for 65536 and up on all three, and for a negative volume on PannedBlocking alone. */

static uint32_t h_AudioOutputBlocking(CpuState *s) {
    /* sceAudioOutputBlocking(ch, vol, buf) */
    if (audio_regular_volume_bad(A1)) return SCE_AUDIO_ERROR_INVALID_VOL;
    const uint32_t refused = audio_regular_output_refusal("sceAudioOutputBlocking", A0);
    if (refused) return refused;
    return audio_output(s, A0, A2, (int)A1, (int)A1);
}
static uint32_t h_AudioOutputPannedBlocking(CpuState *s) {
    /* sceAudioOutputPannedBlocking(ch, leftvol, rightvol, buf) */
    if ((A1 | A2) > 0xFFFFu) return SCE_AUDIO_ERROR_INVALID_VOL;
    const uint32_t refused = audio_regular_output_refusal("sceAudioOutputPannedBlocking", A0);
    if (refused) return refused;
    return audio_output(s, A0, A3, (int)A1, (int)A2);
}
/* sceAudioOutputPanned(ch, leftvol, rightvol, buf): the non-blocking form. It hands the buffer over
 * and returns the sample count at once, or refuses it as busy (audio_output_mode); it never parks
 * the calling thread. */
static uint32_t h_AudioOutputPanned(CpuState *s) {
    if (audio_regular_volume_bad(A1) || audio_regular_volume_bad(A2)) return SCE_AUDIO_ERROR_INVALID_VOL;
    const uint32_t refused = audio_regular_output_refusal("sceAudioOutputPanned", A0);
    if (refused) return refused;
    return audio_output_mode(s, A0, A3, (int)A1, (int)A2, 0, 1u);
}
/* sceAudioOutput(ch, vol, buf): the same with one volume for both sides (PSPSDK
 * src/audio/pspaudio.h). PSPAutotests tests/audio/sceaudio/output.expected (49ed32cd, recorded on a
 * PSP; corroborative) gives the length for a first output, 0x80260002 for one straight after it, and
 * sceAudioOutputPanned's volume codes. */
static uint32_t h_AudioOutput(CpuState *s) {
    if (audio_regular_volume_bad(A1)) return SCE_AUDIO_ERROR_INVALID_VOL;
    const uint32_t refused = audio_regular_output_refusal("sceAudioOutput", A0);
    if (refused) return refused;
    return audio_output_mode(s, A0, A2, (int)A1, (int)A1, 0, 1u);
}
/* sceAudioChangeChannelConfig(ch, format). 0x80260008 on a channel that is not reserved is what
 * PSPAutotests tests/audio/blocking/errors.expected records (49ed32cd, recorded on a PSP;
 * corroborative). A change is refused with 0x80260002 while a buffer plays, whether a thread waits or not;
 * a new length and a new volume are taken then (PSP-measured, PSP-HLE-AUDIO-CHAN-001). */
static uint32_t h_AudioChangeChannelConfig(CpuState *s) {
    (void)s;
    if (A0 >= 8u) return SCE_AUDIO_ERROR_INVALID_CH;
    if (!s_audio_ch[A0]) return SCE_AUDIO_ERROR_NOT_RESERVED;
    if (audio_waiting(A0) || hle_audio_queued((int)A0) > 0) return SCE_AUDIO_ERROR_OUTPUT_BUSY;
    if (A1 != PSP_AUDIO_FORMAT_STEREO && A1 != PSP_AUDIO_FORMAT_MONO)
        return SCE_AUDIO_ERROR_INVALID_FORMAT;
    s_audio_fmt[A0] = (int)A1;
    return 0;
}
static uint32_t h_AudioRestLen(CpuState *s) {
    (void)s;
    if (A0 >= 8u) return SCE_AUDIO_ERROR_INVALID_CH;
    int q = hle_audio_queued((int)A0);
    return q > 0 ? (uint32_t)q : 0u;
}

/* sceAudioOneshotOutput(ch, samples, format, leftvol, rightvol, buf): plays one buffer on a channel
 * nobody reserved, and returns the channel at once. PSPAutotests tests/audio/blocking/oneshot.expected
 * at 49ed32cd5890d3817d18d253fa7ea95b7faa8279 (recorded on a PSP; corroborative, not measured by this
 * project) gives every code below, channel 7 for a negative channel with all of them free, and
 * the channel for sample counts of 1, 63, 100 and 65536, for a second call while the first buffer
 * plays and for a NULL buffer. The channel stays unreserved, so its reserved length,
 * format and volumes are not touched and audio_output_mode(), which plays a reservation, is not used.
 *
 * The recording reads a rest length of 0x3c0 (960) right after 1024 samples, 64 less, as a regular channel's
 * first output leaves it (audio_taken_frames, #6095). It is the same here.
 *
 * UNMEASURED: which code a call with two faults gets, an unreadable buffer (refused as in the other
 * outputs), whether a second buffer follows the first (it does here) or replaces it, the automatic
 * choice while some channels are taken: here the highest one neither reserved nor playing, and a count
 * above 65536, the largest recorded. This project takes such a count and queues it at once in blocks of
 * 65536; what does not fit the host mixer's queue (four such blocks) is dropped there with a log line. */
static uint32_t h_AudioOneshotOutput(CpuState *s) {
    const int32_t samples = (int32_t)A1;
    const uint32_t format = A2, left = A3, right = stack_arg(s, 0), buf = stack_arg(s, 1);
    int32_t ch = (int32_t)A0;
    if (left > 0xFFFFu || right > 0xFFFFu) return SCE_AUDIO_ERROR_INVALID_VOL;
    if (ch >= 8 || (ch >= 0 && s_audio_ch[ch])) return SCE_AUDIO_ERROR_INVALID_CH;
    if (samples <= 0) return SCE_AUDIO_ERROR_INVALID_SIZE;
    if (format != PSP_AUDIO_FORMAT_STEREO && format != PSP_AUDIO_FORMAT_MONO)
        return SCE_AUDIO_ERROR_INVALID_FORMAT;
    if (ch < 0) {
        for (ch = 7; ch >= 0; ch--)
            if (!s_audio_ch[ch] && audio_unplayed(ch) <= 0) break;   /* its last 64 frames still play */
        if (ch < 0) return SCE_AUDIO_ERROR_NOT_FOUND;
    }
    if (!buf) return (uint32_t)ch;

    const int mono = format == PSP_AUDIO_FORMAT_MONO;
    const uint32_t frame_bytes = mono ? 2u : 4u;
    uint32_t bytes = 0;
    if (!sr_size_mul_ok((uint32_t)samples, frame_bytes, &bytes) || !sr_guest_span_readable(buf, bytes)) {
        static int noted;
        if (!noted) {
            noted = 1;
            fprintf(stderr, "HLE: sceAudioOneshotOutput refused a buffer that cannot be read, 0x%08x "
                            "(0x%08x, not PSP-measured)\n", buf, (unsigned)SCE_KERNEL_ERROR_ILLEGAL_ADDR);
        }
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }
    if (audio_stat_on()) audio_note_buf((uint32_t)ch, buf);
    /* The whole buffer is queued here, so it needs no hold ahead of it (audio_host_hold_prime): the
     * silence would count as this channel's sound, which has no reserved length to tell them apart. */
    for (uint32_t done = 0; done < (uint32_t)samples;) {
        int16_t *const lr = s_output_lr;
        const uint32_t left_over = (uint32_t)samples - done;
        const uint32_t n = left_over < AUDIO_OUTPUT_BLOCK ? left_over : AUDIO_OUTPUT_BLOCK;
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t frame = buf + (done + i) * frame_bytes;
            lr[i * 2u] = (int16_t)MEM_R16(frame);
            lr[i * 2u + 1u] = mono ? lr[i * 2u] : (int16_t)MEM_R16(frame + 2u);
        }
        audio_auto_load_output(ch, lr, NULL, n, (int)left, (int)right);
        const uint64_t out_started = sr_perf_now_ns();
        sr_videorec_audio(ch, lr, (int)n, (int)left, (int)right, sched_vtime_us());
        if (!sched_fast_forward_on()) sr_audio_push(ch, lr, (int)n, (int)left, (int)right);
        audio_vq_pushed(ch, (int)n);
        if (out_started) sr_perf_audio_output(out_started, n);
        done += n;
    }
    return (uint32_t)ch;
}

/* Keep the executable audio contract harness on the exact production NID
 * mapping. The Output2 family is registered by hle_register_output2_audio_handlers(),
 * which both the harness and the production branch of sr_hle_init call. */
void hle_register_regular_audio_handlers(void) {
    sr_hle_register(0x7de61688u, "sceAudioInputInit", h_AudioInputInit);
    sr_hle_register(0x6d4bec68u, "sceAudioInput", h_AudioInput);
    sr_hle_register(0x086e5895u, "sceAudioInputBlocking", h_AudioInputBlocking);
    sr_hle_register(0x39240e7du, "sceAudioRoutingGetMode", h_AudioRoutingGetMode);
    sr_hle_register(0x28235c56u, "sceAudioRoutingGetVolumeMode", h_AudioRoutingGetVolumeMode);
    sr_hle_register(0x36fd8aa9u, "sceAudioRoutingSetMode", h_AudioRoutingSetMode);
    sr_hle_register(0xbb548475u, "sceAudioRoutingSetVolumeMode", h_AudioRoutingSetVolumeMode);
    sched_auto_load_audio_hooks(sr_audio_load_silent, audio_auto_load_transition);
    sr_hle_register(0x5ec81c55, "sceAudioChReserve", h_AudioChReserve);
    sr_hle_register(0x6fc46853, "sceAudioChRelease", h_AudioChRelease);
    sr_hle_register(0x136caf51, "sceAudioOutputBlocking", h_AudioOutputBlocking);
    sr_hle_register(0x13f592bc, "sceAudioOutputPannedBlocking", h_AudioOutputPannedBlocking);
    sr_hle_register(0x8c1009b2, "sceAudioOutput", h_AudioOutput);
    sr_hle_register(0xe2d56b2d, "sceAudioOutputPanned", h_AudioOutputPanned);
    sr_hle_register(0x41efade7, "sceAudioOneshotOutput", h_AudioOneshotOutput);
    sr_hle_register(0x95fd0c2d, "sceAudioChangeChannelConfig", h_AudioChangeChannelConfig);
    sr_hle_register(0xb011922f, "sceAudioGetChannelRestLength", h_AudioRestLen);
    /* sceAudioGetChannelRestLen (#2361) shares the handler. Measured on a PSP-3000
     * (PSP-HLE-AUDIO-REST-001): with the channel in $a0, read right after each of 32 blocking
     * outputs on stereo channels of F = 1024, 2048 and 4096 frames, the two calls agree and
     * return F or F - 64, and RestLen alone, polled after the last output, reaches 0. A blocking
     * output returns with one block queued here too (#6095), F in the guest-time model; a host
     * device takes its frames in blocks of its own, so without the deterministic clock the read
     * can be up to one such block lower.
     * The PSP-AUDIO-001 query cells also read both calls on channel 0 (before and after
     * output, just after release). UNMEASURED, for both calls, and taken from RestLength:
     * the invalid-channel code (negative or >= 8) and any other queue state. */
    sr_hle_register(0xe9d97901, "sceAudioGetChannelRestLen", h_AudioRestLen);
    sr_hle_register(0xb7e1d8e7, "sceAudioChangeChannelVolume", h_AudioChangeChannelVolume);
    sr_hle_register(0xcb2e439e, "sceAudioSetChannelDataLen", h_AudioSetChannelDataLen);
}

/* Slot 8 reserved through sceAudioOutput2Reserve, as opposed to sceAudioSRCChReserve. An output or
 * a release through one API on the other's reservation is refused here as "not reserved", which is
 * unmeasured. The rest query and the length change take any reservation: it is one channel, and
 * PSPAutotests tests/audio/output2/{rest,changelength}.expected (49ed32cd, recorded on a PSP;
 * corroborative) records both on an SRC reservation, and tests/audio/blocking/vaudio.expected the
 * rest query on a Vaudio one. */
static int audio_output2_reserved(void) {
    return s_audio_ch[AUDIO_OUTPUT2_CHANNEL] && !s_audio_src_owned;
}

static uint32_t h_AudioOutput2Reserve(CpuState *s) {
    const uint32_t samples = A0 & 0x7fffffffu;
    /* A slot held through sceAudioSRCChReserve refuses this with 0x80268002 (measured,
     * PSP-HLE-AUDIO-SRC-001). A second Output2 reserve over an Output2 one returns the same
     * code, and a sample count outside 17..4111 returns 0x80000104 (SCE_KERNEL_ERROR_INVALID_SIZE),
     * not a regular-channel code. Corroborative, not measured here: PSPAutotests
     * tests/audio/sceaudio/reserve.expected at ea71108f00933712c4662276261b39cd42249b1e (recorded
     * on a PSP) and PPSSPP (hrydgard/ppsspp caa91b54b53585811b0fd84405ea04aec72a952b,
     * Core/HLE/sceAudio.cpp, sceAudioOutput2Reserve) agree on both. Which of the two a call
     * failing both returns is unmeasured; the busy check stays first. */
    if (s_audio_src_owned || s_audio_ch[AUDIO_OUTPUT2_CHANNEL]) return SCE_AUDIO_ERROR_OUTPUT2_BUSY;
    if (samples < 17u || samples > 4111u) return SCE_AUDIO_ERROR_SRC_INVALID_SIZE;
    s_audio_ch[AUDIO_OUTPUT2_CHANNEL] = 1;
    s_audio_fmt[AUDIO_OUTPUT2_CHANNEL] = 0;
    s_audio_len[AUDIO_OUTPUT2_CHANNEL] = samples;
    return 0;
}
/* Measured on PSP-3001, firmware 6.6.1 (2026-10-01, issue #311): releasing while samples are
 * still queued returns 0x80268002 and leaves Output2 reserved; draining
 * sceAudioOutput2GetRestSample to 0 first lets the release succeed. The queue is read the
 * same way h_AudioOutput2Rest reads it. A thread waiting in an output has samples queued by
 * definition, also when the host reports no queue to read. */
static uint32_t h_AudioOutput2Release(CpuState *s) {
    (void)s;
    if (!audio_output2_reserved()) return SCE_AUDIO_ERROR_NOT_RESERVED;
    if (audio_waiting(AUDIO_OUTPUT2_CHANNEL) || hle_audio_queued(AUDIO_OUTPUT2_CHANNEL) > 0) return SCE_AUDIO_ERROR_OUTPUT2_BUSY;
    s_audio_ch[AUDIO_OUTPUT2_CHANNEL] = 0;
    s_audio_len[AUDIO_OUTPUT2_CHANNEL] = 0;
    s_pushed_period[AUDIO_OUTPUT2_CHANNEL] = s_output2_previous_period = 0u;
    return 0;
}
/* sceAudioOutput2ChangeLength(samples): the reserved channel takes a new block length of 17..4111
 * samples, which the next output plays. A length outside the range answers 0x80260006, also on a
 * channel that is not reserved, and leaves the length as it was; a good length on an unreserved
 * channel answers 0x80260008 (PSPAutotests tests/audio/blocking/errors.expected, 49ed32cd, recorded
 * on a PSP; corroborative). */
static uint32_t h_AudioOutput2ChangeLength(CpuState *s) {
    if (A0 < 17u || A0 > 4111u) return SCE_AUDIO_ERROR_INVALID_SIZE;
    if (!s_audio_ch[AUDIO_OUTPUT2_CHANNEL]) return SCE_AUDIO_ERROR_NOT_RESERVED;
    s_audio_len[AUDIO_OUTPUT2_CHANNEL] = A0;
    return 0;
}
/* A played block returns its sample count and a NULL buffer 0 (PSPAutotests
 * tests/audio/sceaudio/output.expected, 49ed32cd, recorded on a PSP; corroborative). */
static uint32_t h_AudioOutput2Blocking(CpuState *s) {
    if (!audio_output2_reserved()) return SCE_AUDIO_ERROR_NOT_RESERVED;
    if (A0 > SCE_AUDIO_OUTPUT2_VOLUME_MAX) return SCE_AUDIO_ERROR_INVALID_VOL;
    return audio_output_mode(s, AUDIO_OUTPUT2_CHANNEL, A1, (int)A0, (int)A0, 1, A1 != 0u);
}
/* PSPAutotests audio/output2/{rest,changelength}.expected (59f23c04): a partly played
 * block counts at the current length. Inferred for two blocks: while an output waits,
 * frames beyond its block belong to the preceding one, which can have a different length. */
static uint32_t h_AudioOutput2Rest(CpuState *s) {
    (void)s;
    if (!s_audio_ch[AUDIO_OUTPUT2_CHANNEL]) return SCE_AUDIO_ERROR_NOT_RESERVED;
    const int queued = hle_audio_queued(AUDIO_OUTPUT2_CHANNEL);
    if (queued <= 0) return 0u;
    const uint32_t last = s_pushed_period[AUDIO_OUTPUT2_CHANNEL];
    if (last && (audio_output2_reserved() || s_audio_src_owned == AUDIO_SRC_BY_SRC)) {
        const uint32_t prior = s_output2_previous_period ? s_output2_previous_period : last;
        const uint32_t older = (uint32_t)queued > last ? (uint32_t)queued - last : 0u;
        return (1u + (older + prior - 1u) / prior) * s_audio_len[AUDIO_OUTPUT2_CHANNEL];
    }
    if (!s_audio_src_owned || s_audio_src_freq == 44100u) return (uint32_t)queued;
    return (uint32_t)(((uint64_t)(uint32_t)queued * s_audio_src_freq + 44099u) / 44100u);
}

/* sceAudioSRCChReserve / sceAudioSRCOutputBlocking / sceAudioSRCChRelease (issue #339).
 *
 * The SRC channel is the same hardware slot Output2 uses (slot 8 here). Measured on PSP-3000,
 * firmware 6.6.1, 2026-10-15 (PSP-HLE-AUDIO-SRC-001): with nothing reserved Release and
 * OutputBlocking return 0x80260008; Reserve(1024, 44100, 2) returns 0, an identical second
 * Reserve returns 0x80268002, OutputBlocking then returns the sample count, Release returns
 * 0 and a second Release returns 0x80260008; a sample count of 0 and a channel count of 1 return
 * 0x80000104 and a channel count of 4 returns 0x80000003; sample counts 65 and 4096 and a rate
 * of 48000 Hz are accepted; and Output2 and SRC refuse each other's Reserve with 0x80268002 in
 * both orders.
 *
 * The rates are 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100 and 48000 Hz; any other is
 * refused with 0x8026000a, and a rate of 0 plays at 44100 Hz (#5650). PSPAutotests
 * tests/audio/output2/{reserve,frequency}.expected at 49ed32cd5890d3817d18d253fa7ea95b7faa8279
 * (recorded on a PSP; corroborative, not measured by this project) records these words, and 2048
 * samples at rate 0 taking 46 ms right after a 48000 Hz reservation was released.
 *
 * The same recording shows 17..4111 samples ignoring bit 31 for SRC and Output2. Only format
 * 4 gets 0x80000003. Other invalid formats get 0x80000104 (#5800).
 * Unmeasured here: the volume bound (SCE_AUDIO_OUTPUT2_VOLUME_MAX,
 * shared with Output2), and which refusal a call that fails several checks gets. The host mixer
 * runs at 44100 Hz; blocks at any other rate pass through a streaming band-limited converter, and
 * their blocking output paces against the mixer queue as audio_output does, a period counted in
 * mixer frames (audio_mixer_period). */
#define AUDIO_SRC_SAMPLES_MAX 4111u
#define AUDIO_SRC_RATE_MIN    8000u
/* The most mixer frames one block becomes: the longest one at the lowest rate, rounded up, and
 * one more for the converter's carried phase. */
#define AUDIO_SRC_CONVERTED_MAX \
    ((AUDIO_SRC_SAMPLES_MAX * SR_AUDIO_RESAMPLER_OUTPUT_RATE + AUDIO_SRC_RATE_MIN - 1u) / AUDIO_SRC_RATE_MIN + 1u)

static int audio_src_rate_valid(uint32_t freq) {
    static const uint32_t rates[] = {AUDIO_SRC_RATE_MIN, 11025u, 12000u, 16000u, 22050u,
                                     24000u, 32000u, 44100u, 48000u};
    for (size_t i = 0; i < sizeof(rates) / sizeof(rates[0]); i++)
        if (freq == rates[i]) return 1;
    return 0;
}

static uint32_t audio_src_reserve(int owner, uint32_t samples, uint32_t freq, uint32_t channels) {
    if (s_audio_ch[AUDIO_OUTPUT2_CHANNEL]) return SCE_AUDIO_ERROR_OUTPUT2_BUSY;
    if (samples < 17u || samples > AUDIO_SRC_SAMPLES_MAX) return SCE_AUDIO_ERROR_SRC_INVALID_SIZE;
    if (channels == 4u) return SCE_AUDIO_ERROR_SRC_INVALID_CHANNELS;
    if (channels != 2u) return SCE_AUDIO_ERROR_SRC_INVALID_SIZE;
    if (freq == 0u) freq = 44100u;
    if (!audio_src_rate_valid(freq)) {
        fprintf(stderr, "AUDIOSRC+ %u Hz is not a sample rate of the PSP's SRC channel: the "
                "reservation is refused\n", freq);
        return SCE_AUDIO_ERROR_INVALID_FREQ;
    }
    sr_audio_resampler_destroy(&s_audio_src_resampler);
    if (freq != SR_AUDIO_RESAMPLER_OUTPUT_RATE && !sr_audio_resampler_init(&s_audio_src_resampler, freq))
        return HLE_KERNEL_ERROR_NO_MEMORY;
    s_audio_ch[AUDIO_OUTPUT2_CHANNEL] = 1;
    s_audio_fmt[AUDIO_OUTPUT2_CHANNEL] = 0;
    s_audio_len[AUDIO_OUTPUT2_CHANNEL] = samples;
    s_audio_src_owned = owner;
    s_audio_src_freq = freq;
    return 0;
}
/* Both callers prevent new output while the guest's queue drains. With no host queue
 * (-1), each output already waited for its own block. */
static uint32_t audio_src_drain(void) {
    const uint32_t ch = AUDIO_OUTPUT2_CHANNEL;
    int q = hle_audio_queued(ch);
    while (q > 0) {
        const uint64_t before_us = now_usec();
        const int before = q;
        audio_wait(ch, audio_frames_to_us(ch, (uint32_t)q), SR_PARK_NONE, 0u, 0u);
        q = hle_audio_queued(ch);
        if (audio_wait_moved_nothing(ch, before_us, before, q)) return SCE_AUDIO_ERROR_OUTPUT_BUSY;
    }
    if (s_audio_src_owned == AUDIO_SRC_BY_SRC) audio_note_lead((int)ch, q);
    return 0;
}

/* PSPAutotests tests/audio/{output2/release,blocking/vaudio}.expected (49ed32cd,
 * corroboration, #5799): SRC stays busy with samples queued. Vaudio waits for them.
 * Cross-API releases and calls during that wait are unmeasured. Keep the slot
 * reserved and refuse further outputs and releases until the wait ends. */
static uint32_t audio_src_release(int owner) {
    if (s_audio_src_owned != owner) return SCE_AUDIO_ERROR_NOT_RESERVED;
    if (owner == AUDIO_SRC_BY_SRC) {
        if (audio_waiting(AUDIO_OUTPUT2_CHANNEL) || hle_audio_queued(AUDIO_OUTPUT2_CHANNEL) > 0)
            return SCE_AUDIO_ERROR_OUTPUT2_BUSY;
    } else {
        s_vaudio_releaser = sched_current_uid();
        s_audio_src_owned = AUDIO_VAUDIO_RELEASING;
        const uint32_t result = audio_src_drain();
        if (result) {
            s_audio_src_owned = AUDIO_SRC_BY_VAUDIO;
            return result;
        }
    }
    s_audio_ch[AUDIO_OUTPUT2_CHANNEL] = 0;
    s_audio_len[AUDIO_OUTPUT2_CHANNEL] = 0;
    s_pushed_period[AUDIO_OUTPUT2_CHANNEL] = s_output2_previous_period = 0u;
    s_audio_src_owned = AUDIO_SRC_FREE;
    s_audio_src_freq = 0;
    s_audio_waiter[AUDIO_OUTPUT2_CHANNEL].active = 0;
    sr_audio_resampler_destroy(&s_audio_src_resampler);
    return 0;
}
/* (vol, buf) blocking output: returns the reserved sample count. An SRC output with a NULL buffer
 * plays nothing, waits for the queued sound to end and returns 0: PSPAutotests
 * tests/audio/sceaudio/output.expected at 49ed32cd5890d3817d18d253fa7ea95b7faa8279 (recorded on a
 * PSP; corroborative, not measured by this project) shows it at 44100 Hz, with 0 samples remaining
 * after each, and the 0 at 48000 Hz (#5800). It has no Vaudio line, so a NULL Vaudio output keeps
 * the sample count and the one-period wait, unmeasured. */
static uint32_t audio_src_output(CpuState *s, int owner, uint32_t vol, uint32_t buf) {
    if (s_audio_src_owned != owner) return SCE_AUDIO_ERROR_NOT_RESERVED;
    if (vol > SCE_AUDIO_OUTPUT2_VOLUME_MAX) return SCE_AUDIO_ERROR_INVALID_VOL;
    if (audio_waiting(AUDIO_OUTPUT2_CHANNEL)) return SCE_AUDIO_ERROR_OUTPUT_BUSY;
    if (!buf && owner == AUDIO_SRC_BY_SRC) {
        s_audio_waiter[AUDIO_OUTPUT2_CHANNEL].thread = sched_current_uid();
        s_audio_waiter[AUDIO_OUTPUT2_CHANNEL].active = 1;
        const uint32_t result = audio_src_drain();
        s_audio_waiter[AUDIO_OUTPUT2_CHANNEL].active = 0;
        return result;
    }
    if (s_audio_src_freq == 44100u)
        return audio_output(s, AUDIO_OUTPUT2_CHANNEL, buf, (int)vol, (int)vol);

    /* Forward converted frames to the 44100 Hz mixer and pace against its queue as audio_output
     * does, one period being the reserved samples in mixer frames (audit 2026-11-17: an
     * open-loop sleep here drifted behind the device). The reserve contract limits n to 4111
     * stereo frames (AUDIO_SRC_SAMPLES_MAX). */
    const uint32_t n = s_audio_len[AUDIO_OUTPUT2_CHANNEL];
    const uint32_t period = audio_mixer_period(AUDIO_OUTPUT2_CHANNEL);
    size_t converted_frames = 0u;
    uint32_t bytes = 0;
    if (buf && n > 0u &&
        (!sr_size_mul_ok(n, 4u, &bytes) || !sr_guest_span_readable(buf, bytes)))
        return 0x80000103u; /* SCE_KERNEL_ERROR_ILLEGAL_ADDR */
    /* Fail closed if a reserved rate ever lacks its converter (Reserve builds one for every
     * accepted rate other than the mixer's own). */
    if (s_audio_src_resampler.input_rate != s_audio_src_freq)
        return SCE_AUDIO_ERROR_SRC_INVALID_CHANNELS;
    if (buf && n > 0u) {
        /* Shared scratch is safe: the SRC slot has one owner, and nothing between filling
         * these buffers and handing the frames to the mixer can yield to another thread. */
        static int16_t input[AUDIO_SRC_SAMPLES_MAX * 2u];
        static int16_t converted[AUDIO_SRC_CONVERTED_MAX * 2u];
        for (uint32_t i = 0; i < n; i++) {
            input[i * 2u] = (int16_t)MEM_R16(buf + i * 4u);
            input[i * 2u + 1u] = (int16_t)MEM_R16(buf + i * 4u + 2u);
        }
        if (!sr_audio_resampler_push(&s_audio_src_resampler, input, n))
            return HLE_KERNEL_ERROR_NO_MEMORY;
        psmf_av_audio_submit(AUDIO_OUTPUT2_CHANNEL, buf, bytes, 4u, s_audio_src_freq);
        converted_frames = sr_audio_resampler_pull(&s_audio_src_resampler, converted,
                                                   AUDIO_SRC_CONVERTED_MAX);
        if (converted_frames > 0u) {
            audio_auto_load_output(AUDIO_OUTPUT2_CHANNEL, converted, NULL, (uint32_t)converted_frames,
                                   (int)vol, (int)vol);
            audio_host_hold_prime((int)AUDIO_OUTPUT2_CHANNEL, period);
            uint64_t out_started = sr_perf_now_ns();
            sr_videorec_audio(AUDIO_OUTPUT2_CHANNEL, converted, (int)converted_frames,
                              (int)vol, (int)vol, sched_vtime_us());
            if (!sched_fast_forward_on())
                sr_audio_push(AUDIO_OUTPUT2_CHANNEL, converted, (int)converted_frames,
                              (int)vol, (int)vol);
            audio_vq_pushed(AUDIO_OUTPUT2_CHANNEL, (int)converted_frames);
            if (out_started)
                sr_perf_audio_output(out_started, (uint32_t)converted_frames);
        }
    }
    return audio_block_until_one_period(AUDIO_OUTPUT2_CHANNEL, period,
                                        converted_frames ? (uint32_t)converted_frames : period, n);
}

static uint32_t h_AudioSRCChReserve(CpuState *s) {
    return audio_src_reserve(AUDIO_SRC_BY_SRC, A0 & 0x7fffffffu, A1, A2);
}
static uint32_t h_AudioSRCChRelease(CpuState *s) {
    (void)s;
    return audio_src_release(AUDIO_SRC_BY_SRC);
}
static uint32_t h_AudioSRCOutputBlocking(CpuState *s) {
    /* sceAudioSRCOutputBlocking(vol, buf) */
    return audio_src_output(s, AUDIO_SRC_BY_SRC, A0, A1);
}

/* sceVaudioChReserve(samples, freq, format) / sceVaudioOutputBlocking(vol, buf) /
 * sceVaudioChRelease(), the voice-audio output of the av_vaudio utility module (#286: a title's
 * own PSMF player route reserves 1152 samples at 44100 Hz, format 2, before its movie). The
 * public behaviour reference, PPSSPP Core/HLE/sceVaudio.cpp, plays it through the SRC channel;
 * so does this model, with the SRC reserve's measured exclusion and its rates. UNMEASURED on a PSP,
 * taken from that reference: the sample counts 256, 576, 1024, 1152 and 2048 (others return
 * 0x80000104), stereo format 2 only (others 0x80000108) and a second reserve returning
 * 0x80000021. PSPAutotests tests/audio/sceaudio/reserve.expected (49ed32cd, recorded on a PSP)
 * takes the SRC rates and 0 for Vaudio too and refuses 64000 Hz with 0x8026000a. PPSSPP checks no
 * output volume; this model refuses one above SCE_AUDIO_OUTPUT2_VOLUME_MAX, by analogy with the SRC
 * output it shares (also unmeasured). PPSSPP marks a reservation before its later checks and
 * releases any SRC reservation; here a refused reserve marks nothing and each API releases only its
 * own (audio_src_release). */
#define PSP_VAUDIO_FORMAT_STEREO        2u
static uint32_t h_VaudioChReserve(CpuState *s) {
    const uint32_t samples = A0, freq = A1, format = A2;
    if (samples != 256u && samples != 576u && samples != 1024u && samples != 1152u &&
        samples != 2048u)
        return SCE_AUDIO_ERROR_SRC_INVALID_SIZE;
    if (format != PSP_VAUDIO_FORMAT_STEREO) return SCE_KERNEL_ERROR_INVALID_FORMAT;
    if (s_audio_src_owned == AUDIO_SRC_BY_VAUDIO) return SCE_KERNEL_ERROR_BUSY;
    return audio_src_reserve(AUDIO_SRC_BY_VAUDIO, samples, freq, 2u);
}
static uint32_t h_VaudioChRelease(CpuState *s) {
    (void)s;
    return audio_src_release(AUDIO_SRC_BY_VAUDIO);
}
static uint32_t h_VaudioOutputBlocking(CpuState *s) {
    return audio_src_output(s, AUDIO_SRC_BY_VAUDIO, A0, A1);
}

/* Output2, SRC and Vaudio registrations shared by the production mapping and the ThreadMan/audio
 * selftest harness, so the selftest drives these exact production handlers through sr_syscall. */
void hle_register_output2_audio_handlers(void) {
    sr_hle_register(0x38553111, "sceAudioSRCChReserve", h_AudioSRCChReserve);
    sr_hle_register(0x5c37c0ae, "sceAudioSRCChRelease", h_AudioSRCChRelease);
    sr_hle_register(0xe0727056, "sceAudioSRCOutputBlocking", h_AudioSRCOutputBlocking);
    sr_hle_register(0x03b6807d, "sceVaudioChReserve", h_VaudioChReserve);
    sr_hle_register(0x67585dfd, "sceVaudioChRelease", h_VaudioChRelease);
    sr_hle_register(0x8986295e, "sceVaudioOutputBlocking", h_VaudioOutputBlocking);
    sr_hle_register(0x01562ba3, "sceAudioOutput2Reserve", h_AudioOutput2Reserve);
    sr_hle_register(0x2d53f36e, "sceAudioOutput2OutputBlocking", h_AudioOutput2Blocking);
    sr_hle_register(0x43196845, "sceAudioOutput2Release", h_AudioOutput2Release);
    sr_hle_register(0x63f2889c, "sceAudioOutput2ChangeLength", h_AudioOutput2ChangeLength);
    sr_hle_register(0x647cef33, "sceAudioOutput2GetRestSample", h_AudioOutput2Rest);
}

/* ---- sceSasCore: bounded, stateful voice mixer -------------------------------------
 *
 * The real PSP keeps a 3616-byte SceSasCore object in guest memory.  The native
 * implementation keeps the decoded state host-side, but the guest pointer is still a
 * load-bearing handle: every operation validates the same aligned, readable core span
 * and the initialized core identity before touching a voice.  This prevents the old
 * ``A1 & 31`` aliases from turning malformed calls into writes to another voice.
 *
 * The mixer is intentionally modest (VAG ADPCM, mono PCM, the measured noise and waves and
 * a simple ADSR), but all successful setters retain the state consumed by later queries or
 * mixing. */
#define SAS_VOICES 32
#define SAS_CORE_BYTES 3616u
#define SAS_GRAIN_MIN 64
#define SAS_GRAIN_MAX 2048
#define SAS_SAMPLE_RATE 44100
#define SAS_VOLUME_MAX 0x1000
#define SAS_PITCH_MIN 0
#define SAS_PITCH_MAX 0x4000
#define SAS_NOISE_FREQ_MAX 0x3f
#define SAS_WAVE_MAX 100
#define SAS_ENVELOPE_MAX 0x40000000
#define SAS_ADSR_ATTACK  0x1u
#define SAS_ADSR_DECAY   0x2u
#define SAS_ADSR_SUSTAIN 0x4u
#define SAS_ADSR_RELEASE 0x8u
#define SAS_ADSR_ALL     (SAS_ADSR_ATTACK | SAS_ADSR_DECAY | SAS_ADSR_SUSTAIN | SAS_ADSR_RELEASE)

/* __sceSasInit's argument codes, which pspsascore.h does not name.  pspautotests
 * tests/audio/sascore/sascore.expected (recorded on a PSP, rev
 * ea71108f00933712c4662276261b39cd42249b1e; corroborative, not measured by this project) records
 * them: a bad grain 0x80420001, a bad voice count 0x80420002, a bad output mode 0x80420003 and a
 * sample rate other than 44100 0x80420004.  PPSSPP names them SCE_SAS_ERROR_INVALID_GRAIN,
 * _MAX_VOICES, _OUTPUT_MODE and _SAMPLE_RATE (hrydgard/ppsspp
 * caa91b54b53585811b0fd84405ea04aec72a952b, Core/HLE/ErrorCodes.h). */
#define SAS_ERROR_INVALID_GRAIN       0x80420001u
#define SAS_ERROR_INVALID_MAX_VOICES  0x80420002u
#define SAS_ERROR_INVALID_OUTPUT_MODE 0x80420003u
#define SAS_ERROR_INVALID_SAMPLE_RATE 0x80420004u
/* PSPSDK's public error values (pspsascore.h).  Keep these in one place so a rejected
 * call is distinguishable from a successful no-op in both production and selftests. */
#define SAS_ERROR_ADDRESS       0x80420005u
#define SAS_ERROR_VOICE_INDEX   0x80420010u
#define SAS_ERROR_NOISE_CLOCK   0x80420011u
#define SAS_ERROR_PITCH_VAL     0x80420012u
#define SAS_ERROR_ADSR_MODE     0x80420013u
#define SAS_ERROR_ADPCM_SIZE    0x80420014u
#define SAS_ERROR_LOOP_MODE     0x80420015u
#define SAS_ERROR_INVALID_STATE 0x80420016u
#define SAS_ERROR_WAVE_VAL      0x80420017u   /* pspsascore.h leaves it out; PSP-measured (sas_set_wave) */
#define SAS_ERROR_VOLUME_VAL    0x80420018u
#define SAS_ERROR_ADSR_VAL      0x80420019u
#define SAS_ERROR_PCM_SIZE      0x8042001au
#define SAS_ERROR_FX_TYPE       0x80420020u
#define SAS_ERROR_FX_FEEDBACK   0x80420021u
#define SAS_ERROR_FX_DELAY      0x80420022u
#define SAS_ERROR_FX_VOLUME_VAL 0x80420023u
#define SAS_ERROR_ATRAC_BOUND   0x80420040u
#define SAS_ERROR_NO_ATRAC      0x80420041u
#define SAS_ERROR_NOTINIT       0x80420100u
/* Not one of pspsascore.h's SAS errors: the value __sceSasCoreWithMix returns in raw output mode
 * (PSP-SAS-003, PSP-3000, system software 6.61). */
#define SAS_ERROR_WITHMIX_RAW_MODE 0x80000004u

typedef enum {
    SAS_VOICE_OFF = 0,
    SAS_VOICE_VAG,
    SAS_VOICE_PCM,
    SAS_VOICE_NOISE,
    SAS_VOICE_ATRAC3,
    SAS_VOICE_STEEP,
    SAS_VOICE_TRIANGLE,
} SasVoiceType;

typedef struct {
    int on;                       /* sounding: keyed on, a release included, and source not exhausted */
    int keyed;                    /* the key is down: from KeyOn to KeyOff, a new source or the voice's end */
    int waits;                    /* keyed on without a source, and no grain has run since */
    int falls;                    /* stopped by a sound of another kind: its next grain ends it (sas_voice_clear_source) */
    int paused;                   /* playback pause bit */
    SasAtrac atrac;
    SasVoiceType type;            /* explicit source kind; never inferred from vag */
    uint32_t vag, vag_size;       /* VAG stream base and byte size */
    uint32_t pos;                 /* byte offset of the next 16-byte block */
    int loop_requested;           /* guest loop policy; data markers cannot override 0 */
    int loop_start;               /* marked block offset to loop to (-1 = none) */
    uint32_t next_sound, next_size;   /* a VAG set on a playing VAG, or a PCM sound on a playing one, for the next */
    int next_loop;                /* key-on, with the last two arguments of its call (size 0 = none) */
    int hist1, hist2;             /* ADPCM filter state */
    int pitch;                    /* 0x1000 = native 44.1 kHz */
    int voll, volr;               /* dry L/R, -0x1000..0x1000; 0x1000 from __sceSasInit */
    int effect_l, effect_r;       /* send L/R, -0x1000..0x1000; 0x1000 from __sceSasInit */
    int16_t buf[28]; int bufn, bufi;
    uint32_t frac;                /* 12-bit fixed-point resample remainder */
    uint32_t pcm;                 /* mono signed-16 PCM source */
    uint32_t pcm_samples, pcm_pos;
    int pcm_loop_start;
    /* The ADSR envelope (sas_envelope.h) and its height after the last step, 0..0x40000000,
     * which the mixer scales by and the height getters return. */
    SasEnvelope envelope;
    int env_level;
    int noise;                    /* 0..63 (noise clock) */
    int wave;                     /* 0..100, the argument of __sceSasSetSteepWave or __sceSasSetTrianglarWave */
    int delay;                    /* output samples until the sound starts (SAS_KEY_ON_DELAY) */
    int prev;                     /* the source sample before the one the voice stands on, 0 at its start */
    int pcm_stays;                /* a PCM voice's last step reached no new sample (sas_between) */
    int fades;                    /* paused while it sounded: the next grain fades it (sas_mix_fade) */
    int old_fades;                /* keyed on while it sounded: the next grain fades s_sas_old */
    int32_t noise_wait;           /* sas_noise_sample: counts down to the next tick, */
    uint32_t noise_tick;          /* and the ticks so far */
    uint32_t generator;           /* the noise's register, or the phase of a wave */
    uint32_t noise_steps;         /* bit n: tick n of 32 moves the noise's register */
    /* Ace Mode's sas=sinc only (host-side, never read otherwise): the decoded samples before
     * the next grain's first one, oldest first (sas_mix_band_limited). */
    int16_t rs_hist[SAS_RS_REACH];
} SasVoice;

typedef struct {
    int initialized;
    uint32_t core;
    int grain;                    /* the voice count is s_sas_max_voices */
    int output_mode;              /* 0=interleaved stereo, 1=four planar channels (sas_four_channels) */
    int init_mode;                /* the output mode __sceSasInit was given */
    int sample_rate;
    int effect_type;              /* -1=off, 0..8 are the PSP effect types */
    int effect_l, effect_r;       /* these six are what the game set last; */
    int effect_delay, effect_feedback;
    int effect_dry, effect_wet;
    int effect_set;               /* whether it set one of them since the last grain; */
    int effect_now[3];            /* and what is heard: the volumes of 4096, left and right, and the wet switch of 32 */
    uint32_t end_flags;           /* voice end bits (bit N set = voice N off), per-cycle snapshot */
} SasCoreState;

static SasVoice s_sasv[SAS_VOICES];
static SasVoice s_sas_old[SAS_VOICES];   /* what a voice was when a key-on cut its sound off */
static SasCoreState s_sas_core;
static int s_sas_max_voices = SAS_VOICES;
/* __sceSasCoreWithMix reports its first gain refusal and its first raw-mode refusal of a process by
 * name (#2807). As with s_audio_output_refusal_noted, a guest reset does not clear the flags: a
 * program started by sceKernelLoadExec in the same process does not repeat a note. */
static int s_sas_withmix_raw_noted, s_sas_withmix_gain_noted;
static int s_sas_reverb_noted;   /* likewise, once per process */
static int s_sas_negative_size_noted;
static int s_sas_key_before_source_noted, s_sas_set_while_playing_noted;   /* likewise */
/* Ace Mode's sas=sinc for the run (sr_hle_sas_set_band_limited); 0 is authentic. */
static int s_sas_band_limited;
/* Nonzero while sas=sinc decodes ahead on a copy of a voice: no SR_SASLOG dumps. */
static int s_sas_lookahead;

int sr_hle_sas_set_band_limited(int on) { s_sas_band_limited = on ? 1 : 0; return 1; }

/* Ace Mode's peak=limit (#2137, docs/ENHANCEMENT_CONTRACT.md 10.22). The guest's grain stays what
 * the PSP writes, saturated, because a game may read it back. What changes is what the host hears:
 * the last few grains whose stereo sum saturated are kept here with the sum before saturation,
 * and an output (audio_output) that hands the host a span holding exactly the bytes such a grain
 * stored hands the host that sum instead, for the host's true-peak limiter (audio_sdl3.c). A span
 * the game changed after the mix (its own volume, its own mixing, a copy elsewhere) no longer holds
 * those bytes and plays as the guest has it. Raw (four-plane) output mode is not kept: its planes
 * are not what sceAudioOutput* plays. */
#define SAS_WIDE_RING 8
#define SAS_WIDE_LIMIT (1 << 24)   /* the widest sum kept; the host's own bound (audio_sdl3.c) */
typedef struct {
    uint32_t addr, frames;                 /* the grain: addr .. addr + frames * 4; 0 frames: free */
    int16_t stored[SAS_GRAIN_MAX * 2];     /* the bytes the store left, saturated */
    int32_t wide[SAS_GRAIN_MAX * 2];       /* the sum before saturation */
} SasWideGrain;
static int s_sas_wide_mix;
static SasWideGrain s_sas_wide[SAS_WIDE_RING];
static uint32_t s_sas_wide_next;

int sr_hle_sas_set_wide_mix(int on) {
    s_sas_wide_mix = on ? 1 : 0;
    for (int i = 0; i < SAS_WIDE_RING; i++) s_sas_wide[i].frames = 0;
    s_sas_wide_next = 0;
    return 1;
}

/* A mix into [out, out + bytes) makes every kept grain it overlaps stale. */
static void sas_wide_forget(uint32_t out, uint32_t bytes) {
    for (int i = 0; i < SAS_WIDE_RING; i++) {
        SasWideGrain *g = &s_sas_wide[i];
        if (g->frames && g->addr < out + bytes && out < g->addr + g->frames * 4u) g->frames = 0;
    }
}

/* The host's copy of an output of n stereo frames at buf (`lr`, as read from the guest): `lr`
 * widened, with every kept grain whose bytes the span still holds unchanged replaced by its sum.
 * NULL when no kept grain matches, so the output plays as the guest has it. */
static const int32_t *sas_wide_for_output(uint32_t buf, uint32_t n, const int16_t *lr) {
    static int32_t wide[65536 * 2];
    int matched = 0;
    if (!s_sas_wide_mix || !buf || !n) return NULL;
    const uint64_t end = (uint64_t)buf + (uint64_t)n * 4u;
    for (int i = 0; i < SAS_WIDE_RING; i++) {
        const SasWideGrain *g = &s_sas_wide[i];
        if (!g->frames) continue;
        const uint64_t g_end = (uint64_t)g->addr + (uint64_t)g->frames * 4u;
        const uint64_t lo = g->addr > buf ? g->addr : buf;
        const uint64_t hi = g_end < end ? g_end : end;
        if (lo >= hi || ((lo - buf) & 3u) || ((lo - g->addr) & 3u)) continue;
        const uint32_t at = (uint32_t)((lo - buf) / 4u), from = (uint32_t)((lo - g->addr) / 4u);
        const uint32_t count = (uint32_t)((hi - lo) / 4u);
        if (memcmp(lr + at * 2u, g->stored + from * 2u, (size_t)count * 4u) != 0) continue;
        if (!matched) {
            for (uint32_t k = 0; k < n * 2u; k++) wide[k] = lr[k];
            matched = 1;
        }
        memcpy(wide + at * 2u, g->wide + from * 2u, (size_t)count * 2u * sizeof(int32_t));
    }
    return matched ? wide : NULL;
}

void hle_sas_guest_reset(void) {
    memset(&s_sas_core, 0, sizeof(s_sas_core));
    memset(s_sasv, 0, sizeof(s_sasv));
    s_sas_max_voices = SAS_VOICES;
    for (int i = 0; i < SAS_WIDE_RING; i++) s_sas_wide[i].frames = 0;
    s_sas_wide_next = 0;
}

#ifdef SR_HLE_THREAD_SELFTEST
/* The selftest creates several independent synthetic cores in one process.  A
 * real guest would keep one initialized core until teardown; this explicit
 * fixture hook resets only the host-side model and never enters production
 * registration or dispatch paths. */
void sr_hle_test_sas_reset(void) {
    hle_sas_guest_reset();
    s_sas_withmix_raw_noted = s_sas_withmix_gain_noted = 0;   /* observe the once-per-process notes */
    s_sas_reverb_noted = 0;
    s_sas_negative_size_noted = 0;
    s_sas_key_before_source_noted = s_sas_set_while_playing_noted = 0;
}
/* The envelope cells count a curve's steps from the start of a grain: no key-on delay in front of them. */
void sr_hle_test_sas_skip_key_on_delay(uint32_t voice) { s_sasv[voice].delay = 0; }
int sr_hle_test_sas_voice_on(uint32_t voice) { return s_sasv[voice].on; }
#endif

/* SR_SASLOG: decay-gated trace of KeyOn events and SAS mixer active-voice counts, to determine
 * whether the game ever keys on a SAS voice during the silent-PCM window. */
static int s_sas_log = -1;
static int sas_log_on(void) {
    if (s_sas_log < 0) s_sas_log = getenv("SR_SASLOG") != NULL;
    return s_sas_log;
}
#ifdef SR_HLE_THREAD_SELFTEST
void sr_hle_test_sas_log(int on) { s_sas_log = on; }
#endif

static const int vag_f0[5] = { 0, 60, 115,  98, 122 };
static const int vag_f1[5] = { 0,  0, -52, -55, -60 };

/* Decode the next 16-byte VAG block into v->buf. Returns 0 when the stream ends. */
static int sas_vag_block(SasVoice *v) {
    /* Do subtraction before addition: a forged pos near UINT32_MAX must not wrap into
     * the apparently-valid [pos, pos+16) test.  SetVoice already checked the complete
     * source span, but the cursor still needs this per-block guard after every loop. */
    if (v->pos > v->vag_size || v->vag_size - v->pos < 16u) return 0;
    uint32_t a = v->vag + v->pos;
    int hdr = MEM_R8(a), flags = MEM_R8(a + 1);
    if (flags == 7) return 0;                            /* end marker block */
    if (sas_log_on() && !s_sas_lookahead) {
        /* Bounded per-voice VAG block dumps (two emissions max, matching the
         * docs): the first block (pos 0, first grain) and the block at +0x10,
         * which is the first data block after a legitimate zero prefix. The
         * 16-byte span is guaranteed by the pos+16 guard above; validate the
         * guest span anyway so the diagnostic never reads past mapped memory. */
        static uint32_t dumps[32];
        uint32_t vi = (uint32_t)(v - s_sasv);
        if (dumps[vi] < 2u && sr_guest_span_readable(v->vag + v->pos, 16u)) {
            uint8_t bh[16];
            for (uint32_t k = 0; k < 16; k++) bh[k] = MEM_R8(a + k);
            if (v->pos == 0u && v->bufn == 0) {
                fprintf(stderr, "SAS_VAG_B0: vbl=%u voice=%u vag=0x%08x pos=0x%x size=%u hdr=%02x flags=%02x b0=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x\n",
                        s_vcount, vi, v->vag, v->pos, v->vag_size, hdr, flags,
                        bh[0], bh[1], bh[2], bh[3], bh[4], bh[5], bh[6], bh[7],
                        bh[8], bh[9], bh[10], bh[11], bh[12], bh[13], bh[14], bh[15]);
                dumps[vi]++;
            } else if (v->pos == 0x10u) {
                fprintf(stderr, "SAS_VAG_B16: vbl=%u voice=%u vag=0x%08x pos=0x%x size=%u hdr=%02x flags=%02x b16=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x\n",
                        s_vcount, vi, v->vag, v->pos, v->vag_size, hdr, flags,
                        bh[0], bh[1], bh[2], bh[3], bh[4], bh[5], bh[6], bh[7],
                        bh[8], bh[9], bh[10], bh[11], bh[12], bh[13], bh[14], bh[15]);
                dumps[vi]++;
            }
        }
    }
    int pred = (hdr >> 4) & 0xF, shift = hdr & 0xF;
    if (pred > 4) {
        /* pspautotests audio/sascore/vag.expected shows that 7 differs from 0.
         * Its seven samples do not establish the general rule. */
        static int noted;
        if (!noted && !s_sas_lookahead) {
            noted = 1;
            fprintf(stderr, "HLE: SAS_VAG_PREDICTOR: unsupported predictor %d. Using 0 here.\n", pred);
        }
        pred = 0;
    }
    if (flags == 6 && v->loop_requested) v->loop_start = (int)v->pos; /* guest-enabled loop */
    for (int i = 0; i < 28; i++) {
        int byte = MEM_R8(a + 2 + (i >> 1));
        int nib = (i & 1) ? (byte >> 4) : (byte & 0xF);
        int samp = (int)((int16_t)((uint16_t)nib << 12)) >> shift;
        samp += (v->hist1 * vag_f0[pred] + v->hist2 * vag_f1[pred]) >> 6;
        if (samp > 32767) samp = 32767;
        if (samp < -32768) samp = -32768;
        v->buf[i] = (int16_t)samp;

        v->hist2 = v->hist1; v->hist1 = samp;
    }
    v->pos += 16;
    /* Data marker + guest policy. Without a loop start the sound goes back to its first block, of two the later one
     * counts, and one of the sound before is forgotten: PSP-measured (PSP-SAS-014, sas-generators, the loop- cells). */
    if (flags == 3 && v->loop_requested) v->pos = v->loop_start >= 0 ? (uint32_t)v->loop_start : 0u;
    v->bufn = 28; v->bufi = 0;
    return 1;
}
/* Stateful handlers for the public SAS registrations.  The host keeps the
 * decoded voice state here while the guest core pointer remains a validated
 * identity handle. */
static uint32_t sas_core_address_ok(uint32_t core) {
    if (!core || (core & 0x3fu) != 0 || !sr_guest_span_readable(core, SAS_CORE_BYTES))
        return SAS_ERROR_ADDRESS;
    return 0;
}

static uint32_t sas_require_core(uint32_t core) {
    uint32_t e = sas_core_address_ok(core);
    if (e) return e;
    if (!s_sas_core.initialized || core != s_sas_core.core) return SAS_ERROR_NOTINIT;
    return 0;
}

/* A voice for __sceSasSetVoice, __sceSasSetVoicePCM, __sceSasSetPitch and __sceSasSetVolume, which take all 32 after an
 * init with fewer: PSP-measured for voice 16 of 16 (PSP-SAS-003, sas-mix-a-volume, -voice and -pcm). The mixer does not
 * play one beyond the init's count, and the other calls refuse it; neither is measured. */
static uint32_t sas_any_voice_for(uint32_t core, uint32_t voice, SasVoice **out) {
    uint32_t e = sas_require_core(core);
    if (e) return e;
    if (voice >= SAS_VOICES) return SAS_ERROR_VOICE_INDEX;
    *out = &s_sasv[voice];
    return 0;
}

static uint32_t sas_voice_for(uint32_t core, uint32_t raw_voice, SasVoice **out) {
    uint32_t e = sas_require_core(core);
    int32_t voice = (int32_t)raw_voice;
    if (e) return e;
    if (voice < 0 || voice >= s_sas_max_voices) return SAS_ERROR_VOICE_INDEX;
    *out = &s_sasv[voice];
    return 0;
}

/* A multiple of 32: PSP-measured for 96 in __sceSasSetGrain (PSP-SAS-014, sas-generators, grain-096), and a run that was
 * not eligible has an init take it too. That the other odd multiples are taken as well is inferred. */
static int sas_grain_valid(int32_t grain) {
    return grain >= SAS_GRAIN_MIN && grain <= SAS_GRAIN_MAX && (grain % 32) == 0;
}

/* What __sceSasCore writes. After an init with four channels __sceSasSetOutputmode switches between the two (pspautotests
 * tests/audio/sascore/outputmode.expected, e37443a6). After one in stereo it stays stereo, with the reverb in it, although
 * __sceSasGetOutputmode answers 1 (PSP-SAS-013, sas-effect-raw). */
static int sas_four_channels(void) { return s_sas_core.output_mode && s_sas_core.init_mode; }

static int sas_output_bytes(uint32_t *bytes) {
    uint32_t channels = sas_four_channels() ? 4u : 2u;
    return sr_size_mul_ok((uint32_t)s_sas_core.grain, channels * 2u, bytes);
}

static uint32_t sas_output_validate(uint32_t out, int add) {
    uint32_t bytes = 0;
    if (!out || !sas_output_bytes(&bytes) || !sr_guest_span_writable(out, bytes))
        return SAS_ERROR_ADDRESS;
    if (add && !sr_guest_span_readable(out, bytes)) return SAS_ERROR_ADDRESS;
    return 0;
}

static int16_t sas_output_read(uint32_t out, uint32_t frame, int channel) {
    uint32_t off;
    if (sas_four_channels()) {
        off = (uint32_t)channel * (uint32_t)s_sas_core.grain * 2u + frame * 2u;
    } else {
        if (channel > 1) return 0;
        off = frame * 4u + (uint32_t)channel * 2u;
    }
    return (int16_t)MEM_R16(out + off);
}

static void sas_output_write(uint32_t out, uint32_t frame, int channel, int value) {
    uint32_t off;
    if (sas_four_channels()) {
        off = (uint32_t)channel * (uint32_t)s_sas_core.grain * 2u + frame * 2u;
    } else {
        if (channel > 1) return;
        off = frame * 4u + (uint32_t)channel * 2u;
    }
    if (value > 32767) value = 32767;
    if (value < -32768) value = -32768;
    MEM_W16(out + off, (uint16_t)(int16_t)value);
}

/* One sample's envelope step (sas_envelope.h). The configured rates and curves are used as
 * the game set them: a rate of 0 holds the height, it is not replaced by a default. A voice
 * whose envelope has ended (released to zero) stops. */
static void sas_advance_envelope(SasVoice *v) {
    sas_envelope_step(&v->envelope);
    v->env_level = sas_envelope_height(&v->envelope);
    if (sas_envelope_ended(&v->envelope)) v->on = v->keyed = 0;
}

/* The voice's sound data has run out: its envelope ends, so both height getters read 0
 * (PPSSPP ends the envelope there too), and the voice stops. */
static void sas_voice_data_ended(SasVoice *v) {
    sas_envelope_end(&v->envelope);
    v->env_level = 0;
    v->on = v->keyed = 0;
}

/* The band-limited path's stream positions for one grain. Index 0 is the first sample the grain plays; base is the
 * index of the current block's first sample and next that of the block after it; decoded counts the blocks the voice
 * decoded during the grain, first is the output sample the voice starts at and played how many it has played. */
typedef struct { int32_t base, next; int first, played, decoded; } SasRsGrain;

/* Noise (#5864). The low 16 bits of a register are heard as a signed sample. At each step it moves up one bit, and a 1
 * comes in where an even number of the bits 0x4e00 is set. The clock value of __sceSasSetNoise is 4 * a + r: a tick comes
 * every (0x4000 >> a) + 1 samples, and of eight ticks 4 + r step the register, always the same ones
 * (k_sas_noise_steps, bit n for tick n of the eight). With a = 15 every second sample is a step, whatever r is. A key-on
 * sets which ticks step; the register has 32 bits (both PSP-SAS-014, sas_generator_takes_over).
 *
 * PSP-measured on 2026-12-26 on one PSP-3000: every change of the first 11 and the number of them over up to 163840
 * samples, at all 64 clock values (case sas-rev-set, boot 430; test_sas_noise_all_64_clocks), statistics at ten
 * and sample runs at five (PSP-SAS-008, test_sas_noise_psp_sas_008). Each voice has a register
 * of its own, which a key-on starts anew (PSP-SAS-012, sas-voice-two-noise). */
static const uint8_t k_sas_noise_steps[5] = {0xaa, 0xea, 0xee, 0xfe, 0x55};

static int sas_noise_sample(SasVoice *v) {
    if (!v->noise_wait--) {
        if (v->noise_steps >> (v->noise_tick & 31u) & 1u) {
            const uint32_t taps = v->generator & 0x4e00u;
            const uint32_t odd = (taps >> 14 ^ taps >> 11 ^ taps >> 10 ^ taps >> 9) & 1u;
            v->generator = v->generator << 1 | (odd ^ 1u);
        }
        v->noise_tick++;
        v->noise_wait = 0x4000 >> (v->noise >> 2);
    }
    return (int16_t)v->generator;
}

/* The two waves (#6301). The pitch is the frequency in hertz: each sample moves the phase on by it, and a round has
 * 44100. Their argument, 0 to 100, is in percent.
 *   Steep: 8192 for that part of the round and -8192 for the rest.
 *   Triangle: up to 16384 in half of that part, down to -16384, and back up to 0 in the other half. The way down starts
 *   at a whole phase, the half rounded down. The last part is worked out from a phase below 0 of which only 17 bits are
 *   kept, so it lies 1228 phases too low and the sound has a step there. What leaves 16 bits comes round. With 0 the way
 *   down takes one phase less than the round.
 * PSP-measured (PSP-SAS-014): with these rules every sample of every wave cell of sas-generators is the PSP's, eleven
 * arguments and seven pitches, a new argument and a new pitch while the voice sounds among them. Nothing is left open on
 * the steepest edges. The phase below 0 after another sound is told apart by the signs here (sas_generator_takes_over). */
#define SAS_WAVE_ROUND 44100
static int sas_steep_sample(SasVoice *v) {
    const int high = v->generator < (uint32_t)v->wave * (SAS_WAVE_ROUND / 100u);
    v->generator += (uint32_t)v->pitch;
    if (v->generator >= SAS_WAVE_ROUND) v->generator -= SAS_WAVE_ROUND;
    return high ? 8192 : -8192;
}
static int sas_triangle_sample(SasVoice *v) {
    const int32_t phase = (int32_t)v->generator, rise = v->wave ? v->wave * (SAS_WAVE_ROUND / 100) : 1, top = rise / 2;
    int64_t value;
    if (phase >= top && phase < SAS_WAVE_ROUND - top)
        value = 16384 - ((int64_t)phase - top) * 32768 / (SAS_WAVE_ROUND - rise);
    else
        value = ((phase < top ? phase : phase - SAS_WAVE_ROUND) & 0x1ffff) * (int64_t)32768 / rise;
    v->generator += (uint32_t)v->pitch;
    if ((int32_t)v->generator >= SAS_WAVE_ROUND) v->generator -= SAS_WAVE_ROUND;
    return (int16_t)value;
}

/* A noise or a wave: the voice makes its samples itself, moves on as it does, and its sound has no end. */
static int sas_generates(const SasVoice *v) {
    return v->type == SAS_VOICE_NOISE || v->type == SAS_VOICE_STEEP || v->type == SAS_VOICE_TRIANGLE;
}

/* Sample `at` of a PCM sound, round its loop. */
static int sas_pcm_sample(const SasVoice *v, uint32_t at, int *sample) {
    if (at >= v->pcm_samples) {
        if (v->pcm_loop_start < 0 || (uint32_t)v->pcm_loop_start >= v->pcm_samples) return 0;
        at = (uint32_t)v->pcm_loop_start + (at - v->pcm_samples) % (v->pcm_samples - (uint32_t)v->pcm_loop_start);
    }
    *sample = (int16_t)MEM_R16(v->pcm + at * 2u);
    return 1;
}

/* The voice's current source sample, 0 at the end of its sound. */
static int sas_next_sample(SasVoice *v, int *sample) {
    if (sas_generates(v)) {
        *sample = v->type == SAS_VOICE_NOISE ? sas_noise_sample(v) : v->type == SAS_VOICE_STEEP ? sas_steep_sample(v)
                                                                                                : sas_triangle_sample(v);
        return 1;
    }
    if (v->type == SAS_VOICE_ATRAC3) {
        /* A pause fades a copy. It must not advance the shared decoder at a frame edge. */
        if (s_sas_lookahead && v->bufi >= v->bufn) { *sample = v->prev; return 1; }
        return hle_atrac_sas_sample(&v->atrac, &v->bufi, &v->bufn, sample);
    }
    if (v->type == SAS_VOICE_PCM) return sas_pcm_sample(v, v->pcm_pos + (uint32_t)v->pcm_stays, sample);
    if (v->type != SAS_VOICE_VAG) return 0;
    if (v->bufi >= v->bufn && !sas_vag_block(v)) return 0;
    *sample = v->buf[v->bufi];
    return 1;
}

/* A sound starts 32 output samples after the grain that follows its key-on: until then the voice is silent and its
 * envelope stands at 0. PSP-measured: 33 zeros, the 33rd because the line below starts at 0 (PSP-SAS-003, -005
 * and -006), and 224 envelope steps in the first 256 samples (PSP-SAS-002, sas-adsr-expatk-h00). */
#define SAS_KEY_ON_DELAY 32

/* The voice's current source sample, as sas_next_sample; `grain` keeps the band-limited path's count of the
 * blocks it decodes. */
static void sas_rs_decoded(const SasVoice *v, SasRsGrain *g);
static int sas_fetch_sample(SasVoice *v, SasRsGrain *grain, int *sample) {
    const int decodes = v->type == SAS_VOICE_VAG && v->bufi >= v->bufn;
    if (!sas_next_sample(v, sample)) return 0;
    if (decodes && grain) sas_rs_decoded(v, grain);
    return 1;
}

/* What a voice plays between two source samples: the straight line at the fraction of its position, rounded up. For a
 * VAG it goes from the sample before to the current one, so a sound at pitch 0x1000 is heard one sample behind its
 * position. For PCM it goes from the current one to the next, and one sample later in both ends whenever the last step
 * reached no new sample (pcm_stays). 0 where a sound has no sample to draw the line to: it ends there, so the last
 * sample of a sound that plays once is not heard.
 *
 * PSP-measured: every sample of 18 cells, VAG at nine pitches, PCM at four and sounds that play once at five
 * (PSP-SAS-012, sas-voice-vag-*, -pcm-* and -once-*). */
static int sas_between(const SasVoice *v, int sample, int *out) {
    int from = v->prev, to = sample;
    if (v->type == SAS_VOICE_PCM) {
        from = sample;
        if (!sas_pcm_sample(v, v->pcm_pos + (uint32_t)v->pcm_stays + 1u, &to)) return 0;
    }
    *out = sas_generates(v) ? sample : from - ((-(to - from) * (int)v->frac) >> 12);
    return 1;
}

/* A side's volume and the envelope's height as one factor, 0x4000 = 1, and a sample under it, both rounded down.
 * PSP-measured (PSP-SAS-012, sas-voice-volume-*). */
static int sas_gain(int volume, int height) { return (int)(((int64_t)volume * height) >> 28); }
static int sas_side(int sample, int gain) { return (sample * gain) >> 14; }

/* How far a voice moves through its source per output sample, 0x1000 = one source sample. A PCM
 * voice follows a pitch below 0x1000 and plays at 0x1000 above it. PSP-SAS-003 (PSP-3000, system
 * software 6.61; docs/HARDWARE_ORACLE.md) measures both sides: a PCM ramp of 8 per sample rises 4
 * per output sample on average at pitch 0x0800 and 8 at 0x2000. The other pitches below 0x1000
 * follow the same scale, which that record also shows for VAG voices; none is measured for PCM.
 * At pitch 0 the voice stays on its sample and is silent (h_SasSetPitch). */
static uint32_t sas_voice_step(const SasVoice *v) {
    uint32_t step = (uint32_t)v->pitch;
    return v->type == SAS_VOICE_PCM && step > 0x1000u ? 0x1000u : step;
}

/* Live end bits: bit N is set when voice N is off. PSPSDK (pspsascore.h) says the end flags
 * are refreshed only AFTER __sceSasCore runs, so the guest reads the snapshot captured at the
 * end of each cycle (see sas_mix_stateful), not this live value. */
static uint32_t sas_live_end_flags(void) {
    uint32_t m = 0;
    for (int i = 0; i < s_sas_max_voices; i++) if (!s_sasv[i].on) m |= 1u << i;
    return m;
}

/* ---- pitch and resampling ------------------------------------------------------------------
 *
 * The authentic path (every run without Ace Mode's sas=sinc) plays the straight line between two decoded
 * samples (sas_between, #5653), rounded up, as a PSP does. After each output sample a 12-bit fraction advances by the
 * pitch (0x1000 = one source sample per output sample) and every whole step moves to the next decoded
 * sample. A pitch above 0x1000 skips samples with no low-pass filter (aliasing), and one below draws the
 * line out. A PCM voice steps the same way but no faster than 0x1000 (sas_voice_step), a noise voice
 * ignores the pitch, and for a wave it is the frequency.
 *
 * With sas=sinc (#2054, docs/ENHANCEMENT_CONTRACT.md section 10.7) a VAG voice runs the same loop:
 * its decode position, fraction, envelope, end of sample and end flags are the authentic ones. The
 * loop records each output sample's stream position and envelope instead of mixing, and
 * sas_mix_band_limited mixes values from sas_resample.h. Samples ahead of the position come from a
 * copy of the voice decoded ahead; samples behind it are kept per voice in rs_hist. */
#define SAS_RS_SRC_MAX (SAS_RS_REACH + SAS_GRAIN_MAX * (SAS_RS_PITCH_MAX / 0x1000) + SAS_RS_REACH + 8)
static int16_t s_rs_src[SAS_RS_SRC_MAX];
static int32_t s_rs_k[SAS_GRAIN_MAX];
static uint16_t s_rs_frac[SAS_GRAIN_MAX];
static int s_rs_env[SAS_GRAIN_MAX];
static int16_t s_rs_out[SAS_GRAIN_MAX];

#ifdef SR_HLE_THREAD_SELFTEST
/* The most blocks one grain's lookahead decoded past the blocks the voice itself decoded. */
static int s_sas_rs_lead_max;
int sr_hle_test_sas_lookahead_lead(void) {
    int lead = s_sas_rs_lead_max;
    s_sas_rs_lead_max = 0;
    return lead;
}
#endif

static void sas_rs_begin(const SasVoice *v, SasRsGrain *g) {
    g->base = -v->bufi;
    g->next = v->bufi < v->bufn ? v->bufn - v->bufi : 0;
    g->first = g->played = 0;
    g->decoded = 0;
}

static void sas_rs_decoded(const SasVoice *v, SasRsGrain *g) {
    g->base = g->next; g->next = g->base + v->bufn; g->decoded++;
}

/* Output sample i plays the voice's position: between the sample before the current one and that one (sas_between). */
static void sas_rs_note(const SasVoice *v, SasRsGrain *g, int i) {
    if (!g->played) g->first = i;
    s_rs_k[g->played] = g->base + v->bufi - 1;
    s_rs_frac[g->played] = (uint16_t)v->frac;
    s_rs_env[g->played++] = v->env_level;
}

/* Mixes the grain the loop recorded. pre is the voice as the grain began. */
static void sas_mix_band_limited(SasVoice *v, const SasVoice *pre, const SasRsGrain *g, int32_t *mixl,
                                 int32_t *mixr, int32_t *mixsl, int32_t *mixsr) {
    if (!g->played) return;
    int32_t k_next = v->bufi < v->bufn ? g->base + v->bufi : g->next;
    /* One past the last source sample the last output's window can reach, plus one spare. */
    int32_t end = s_rs_k[g->played - 1] + sas_rs_reach(v->pitch) + 2;
    if (end < k_next + 1) end = k_next + 1;
    if (end > SAS_RS_SRC_MAX - SAS_RS_REACH) end = SAS_RS_SRC_MAX - SAS_RS_REACH;
    int16_t *src = s_rs_src + SAS_RS_REACH;
    memcpy(s_rs_src, pre->rs_hist, sizeof(pre->rs_hist));
    SasVoice ahead = *pre;
    int live = 1, ahead_blocks = 0;
    for (int32_t j = 0; j < end; j++) {
        int samp = 0;
        if (live && ahead.bufi >= ahead.bufn) {
            s_sas_lookahead = 1;
            live = sas_vag_block(&ahead);
            s_sas_lookahead = 0;
            ahead_blocks += live;
        }
        if (live) samp = ahead.buf[ahead.bufi++];
        src[j] = (int16_t)samp;
    }
#ifdef SR_HLE_THREAD_SELFTEST
    if (ahead_blocks - g->decoded > s_sas_rs_lead_max) s_sas_rs_lead_max = ahead_blocks - g->decoded;
#endif
    (void)ahead_blocks;
    sas_rs_render(src, end, s_rs_k, s_rs_frac, g->played, v->pitch, s_rs_out);
    for (int j = 0; j < g->played; j++) {
        const int i = g->first + j;
        mixl[i] += sas_side(s_rs_out[j], sas_gain(v->voll, s_rs_env[j]));
        mixr[i] += sas_side(s_rs_out[j], sas_gain(v->volr, s_rs_env[j]));
        mixsl[i] += sas_side(s_rs_out[j], sas_gain(v->effect_l, s_rs_env[j]));
        mixsr[i] += sas_side(s_rs_out[j], sas_gain(v->effect_r, s_rs_env[j]));
    }
    memcpy(v->rs_hist, src + k_next - SAS_RS_REACH, sizeof(v->rs_hist));
}

/* One output sample on: the voice's next position. A sound that ends does so at its next output sample. */
static void sas_voice_move(SasVoice *v, SasRsGrain *grain) {
    v->frac += sas_voice_step(v);
    if (v->type == SAS_VOICE_PCM) {
        v->pcm_stays = v->frac < 0x1000u;
        if (v->pcm_stays) return;
        v->frac -= 0x1000u;   /* sas_voice_step: never more than one sample */
        if (++v->pcm_pos >= v->pcm_samples && v->pcm_loop_start >= 0) v->pcm_pos = (uint32_t)v->pcm_loop_start;
        return;
    }
    for (int samp = 0; v->frac >= 0x1000u; v->frac -= 0x1000u) {
        if (!sas_fetch_sample(v, grain, &samp)) {
            v->frac &= 0xfffu;   /* the game may still bring the block: then the voice goes on from its first sample */
            return;
        }
        v->prev = samp;
        v->bufi++;
    }
}

/* A voice that is paused or keyed on again while it sounds does not stop at once: over the next samples what it
 * played goes on, each at 5/8 of the factor before, the first at the full one. A paused voice's sample stands still,
 * of a PCM sound the one after it from the second output sample on, and a noise or a wave runs on. Of a voice that is
 * keyed on again the old sound moves on at its pitch. The envelope stands still in both. After 21 samples the factor is
 * below 1/0x4000. The new sound starts after them (SAS_KEY_ON_DELAY).
 * `v` is a copy, so the voice goes on after a pause where it was.
 *
 * PSP-measured (PSP-SAS-012: sas-voice-pause, -pause-flat, -pause-release, -again-in-release, -again-at-once,
 * -two-noise; PSP-SAS-014 for PCM and the waves). A PCM sound set over a VAG, and a sound's own end, have no fade
 * (sas-voice-sound-pcm, -once-*). */
#define SAS_FADE_SAMPLES 21
static void sas_mix_fade(SasVoice v, int moves, int32_t *mixl, int32_t *mixr, int32_t *mixsl, int32_t *mixsr) {
    const int generates = sas_generates(&v);
    if (v.delay || (v.pitch == 0 && v.type != SAS_VOICE_NOISE)) return;   /* it was silent */
    int64_t gain[4] = {sas_gain(v.voll, v.env_level), sas_gain(v.volr, v.env_level), sas_gain(v.effect_l, v.env_level),
                       sas_gain(v.effect_r, v.env_level)};
    int32_t *const mix[4] = {mixl, mixr, mixsl, mixsr};
    int samp = 0, between = 0;
    s_sas_lookahead = 1;   /* `v` is not one of s_sasv, whose number the decoder's log works out */
    for (int i = 0; i < SAS_FADE_SAMPLES; i++) {
        if (!sas_fetch_sample(&v, NULL, &samp) || !sas_between(&v, samp, &between)) break;
        for (int side = 0; side < 4; side++) {
            mix[side][i] += sas_side(between, (int)(gain[side] >> (3 * i)));
            gain[side] *= 5;
        }
        if (moves && !generates) sas_voice_move(&v, NULL);
        v.pcm_stays |= !moves;   /* as after a step that reaches no new sample: sas_next_sample */
    }
    s_sas_lookahead = 0;
}

/* ---- the reverb (#3413) ---------------------------------------------------------------------------
 *
 * The effect sends of all voices go through two lines of delay a side, four taps of them summed, and two all-pass
 * filters, one step for two output frames. It is the reverb of the first PlayStation's sound chip with other filters
 * behind it. The preset values below were written from the public description of that chip: "SPU Reverb Examples" in the
 * chapter "Sound Processing Unit" of the PlayStation Specifications, psx-spx,
 * https://psx-spx.consoledev.net/soundprocessingunitspu/. They are its values but for two in the Room row: it has 0x0334
 * and 0x01b5 for dLSAME and dRSAME, and the PSP's records allow only 0x0336 and 0x01b7. They agree with the table in
 * PPSSPP's Core/HW/SasReverb.cpp at 22ceb12c0afa but for eight registers of the Room row, which are not heard.
 *
 * PSP-measured on 2026-12-26 and 2026-12-29 (UTC) on one PSP-3000 (cases sas-rev, sas-rev-set and sas-effect, boots 428,
 * 430 and 497). With these rules every sample of their 108 effect cells is the PSP's (test_sas_reverb_cells has most):
 *  - the send of the odd frame goes in, a quarter of it; the even frame gives the result, twice the value under the
 *    effect volume, and the odd one gives nothing. A sound on even frames alone has no reverb;
 *  - the sides are apart: nothing of the left is heard on the right;
 *  - types 6 and 7 are one echo, whose time is the delay and whose decay the feedback of __sceSasRevParam. The other
 *    types don't use them;
 *  - without a type (-1) the send passes at every frame, the voices' sum cut to 16 bits; with one the sum goes in uncut;
 *  - __sceSasRevVON switches the dry sound and the send into the effect, each for itself, so an effect that sounds dies
 *    away when it is switched off (sas-rev-set-dry-t4);
 *  - __sceSasRevType ends an effect that sounds, with the same type too;
 *  - these calls, __sceSasRevEVOL and __sceSasInit only store. The next grain makes one step towards what is stored, of
 *    however many calls (sas_effect_step). An init stores no type, both volumes 0, the wet switch off and the dry one on.
 *
 * Not measured: whether __sceSasRevParam ends an effect that sounds (it goes on here), and the effect with four-channel
 * output (sas_report_missing_reverb). The one record of the first, sas-effect-param-later, asks for a shorter echo: what is
 * new then covers the old sound before it is heard, whether the call ends it or not. */
enum {
    REV_dAPF1, REV_dAPF2, REV_vIIR, REV_vCOMB1, REV_vCOMB2, REV_vCOMB3, REV_vCOMB4, REV_vWALL, REV_vAPF1, REV_vAPF2,
    REV_mLSAME, REV_mRSAME, REV_mLCOMB1, REV_mRCOMB1, REV_mLCOMB2, REV_mRCOMB2, REV_dLSAME, REV_dRSAME, REV_mLDIFF,
    REV_mRDIFF, REV_mLCOMB3, REV_mRCOMB3, REV_mLCOMB4, REV_mRCOMB4, REV_dLDIFF, REV_dRDIFF, REV_mLAPF1, REV_mRAPF1,
    REV_mLAPF2, REV_mRAPF2, REV_REGISTERS
};
static const uint16_t k_sas_reverb[7][REV_REGISTERS] = {   /* types 0 to 5 and 8 */
    {0x007d, 0x005b, 0x6d80, 0x54b8, 0xbed0, 0x0000, 0x0000, 0xba80, 0x5800, 0x5300, 0x04d6, 0x0333, 0x03f0, 0x0227,
     0x0374, 0x01ef, 0x0336, 0x01b7, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x01b4, 0x0136,
     0x00b8, 0x005c},   /* Room */
    {0x0033, 0x0025, 0x70f0, 0x4fa8, 0xbce0, 0x4410, 0xc0f0, 0x9c00, 0x5280, 0x4ec0, 0x03e4, 0x031b, 0x03a4, 0x02af,
     0x0372, 0x0266, 0x031c, 0x025d, 0x025c, 0x018e, 0x022f, 0x0135, 0x01d2, 0x00b7, 0x018f, 0x00b5, 0x00b4, 0x0080,
     0x004c, 0x0026},   /* Small studio */
    {0x00b1, 0x007f, 0x70f0, 0x4fa8, 0xbce0, 0x4510, 0xbef0, 0xb4c0, 0x5280, 0x4ec0, 0x0904, 0x076b, 0x0824, 0x065f,
     0x07a2, 0x0616, 0x076c, 0x05ed, 0x05ec, 0x042e, 0x050f, 0x0305, 0x0462, 0x02b7, 0x042f, 0x0265, 0x0264, 0x01b2,
     0x0100, 0x0080},   /* Medium studio */
    {0x00e3, 0x00a9, 0x6f60, 0x4fa8, 0xbce0, 0x4510, 0xbef0, 0xa680, 0x5680, 0x52c0, 0x0dfb, 0x0b58, 0x0d09, 0x0a3c,
     0x0bd9, 0x0973, 0x0b59, 0x08da, 0x08d9, 0x05e9, 0x07ec, 0x04b0, 0x06ef, 0x03d2, 0x05ea, 0x031d, 0x031c, 0x0238,
     0x0154, 0x00aa},   /* Large studio */
    {0x01a5, 0x0139, 0x6000, 0x5000, 0x4c00, 0xb800, 0xbc00, 0xc000, 0x6000, 0x5c00, 0x15ba, 0x11bb, 0x14c2, 0x10bd,
     0x11bc, 0x0dc1, 0x11c0, 0x0dc3, 0x0dc0, 0x09c1, 0x0bc4, 0x07c1, 0x0a00, 0x06cd, 0x09c2, 0x05c1, 0x05c0, 0x041a,
     0x0274, 0x013a},   /* Hall */
    {0x033d, 0x0231, 0x7e00, 0x5000, 0xb400, 0xb000, 0x4c00, 0xb000, 0x6000, 0x5400, 0x1ed6, 0x1a31, 0x1d14, 0x183b,
     0x1bc2, 0x16b2, 0x1a32, 0x15ef, 0x15ee, 0x1055, 0x1334, 0x0f2d, 0x11f6, 0x0c5d, 0x1056, 0x0ae1, 0x0ae0, 0x07a2,
     0x0464, 0x0232},   /* Space */
    {0x0017, 0x0013, 0x70f0, 0x4fa8, 0xbce0, 0x4510, 0xbef0, 0x8500, 0x5f80, 0x54c0, 0x0371, 0x02af, 0x02e5, 0x01df,
     0x02b0, 0x01d7, 0x0358, 0x026a, 0x01d6, 0x011e, 0x012d, 0x00b1, 0x011f, 0x0059, 0x01a0, 0x00e3, 0x0058, 0x0040,
     0x0028, 0x0014},   /* Pipe */
};
#define SAS_REVERB_RING 8192u    /* more than the largest address, 0x1ed6; each line is a power of two long */
#define SAS_REVERB_APF1 4096u    /* 0x0ae0 */
#define SAS_REVERB_APF2 1024u    /* 0x0231 */
typedef struct {
    int16_t ring[2][SAS_REVERB_RING], apf1[2][SAS_REVERB_APF1], apf2[2][SAS_REVERB_APF2];
    uint32_t step;
} SasReverb;
static SasReverb s_sas_reverb;

/* One side's addresses and volumes. A volume of 0x7fff counts as 1. */
typedef struct {
    uint32_t same, same_from, diff, diff_from, comb[4], before_same, before_diff, apf1, apf2;
    int32_t wall, iir, vcomb[4], gapf1, gapf2;
} SasReverbTaps;

static int32_t sas_reverb_volume(uint16_t reg) { return reg == 0x7fffu ? 0x8000 : (int16_t)reg; }
static int32_t sas_cut16(int32_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : v; }

static void sas_reverb_taps(int type, int delay, int feedback, uint32_t side, SasReverbTaps *t) {
    uint16_t echo[REV_REGISTERS] = {0};
    const uint16_t *reg = echo;
    if (type == 6 || type == 7) {
        const uint16_t time = (uint16_t)((delay + 1) * 16);
        echo[REV_mLSAME] = (uint16_t)(2 * time - 3);
        echo[REV_mRSAME] = (uint16_t)(time - 3);
        echo[REV_mLCOMB1] = echo[REV_dLSAME] = (uint16_t)(time + 9);
        echo[REV_mRCOMB1] = echo[REV_dRSAME] = 9u;
        echo[REV_mLAPF1] = (uint16_t)(time + 8);
        echo[REV_mRAPF1] = (uint16_t)(time + 4);
        echo[REV_mLAPF2] = 8u;   /* 7 to 11 fit the records alike */
        echo[REV_dAPF2] = 3u;
        echo[REV_vIIR] = echo[REV_vCOMB1] = 0x7fffu;
        echo[REV_vWALL] = (uint16_t)(-feedback * 256);
    } else {
        reg = k_sas_reverb[type == 8 ? 6 : type];
    }
    memset(t, 0, sizeof(*t));
    t->same = reg[REV_mLSAME + side]; t->same_from = reg[REV_dLSAME + side];
    t->diff = reg[REV_mLDIFF + side]; t->diff_from = reg[REV_dLDIFF + side];
    /* What a line's low-pass takes as the value before: the sample at the smallest address that is read of it. */
    t->before_same = t->same_from; t->before_diff = t->diff_from;
    for (uint32_t i = 0; i < 4u; i++) {
        t->comb[i] = reg[i < 2u ? REV_mLCOMB1 + 2u * i + side : REV_mLCOMB3 + 2u * (i - 2u) + side];
        t->vcomb[i] = sas_reverb_volume(reg[REV_vCOMB1 + i]);
        uint32_t *before = i < 2u ? &t->before_same : &t->before_diff;
        if (t->vcomb[i] && t->comb[i] < *before) *before = t->comb[i];
    }
    t->wall = sas_reverb_volume(reg[REV_vWALL]);
    t->iir = sas_reverb_volume(reg[REV_vIIR]);
    t->apf1 = reg[REV_mLAPF1 + side];
    t->gapf1 = reg[REV_mLAPF2] - 2;   /* a gain out of an address register, as the records want it: not vAPF1 */
    t->apf2 = reg[REV_dAPF2];
    t->gapf2 = sas_reverb_volume(reg[REV_vAPF2]);
}

static int32_t sas_reverb_all_pass(int16_t *line, uint32_t mask, uint32_t step, uint32_t delay, int32_t gain, int32_t v) {
    const int32_t z = line[(step - delay) & mask], w = sas_cut16(v - (gain * z >> 15));
    line[step & mask] = (int16_t)w;
    return sas_cut16(z + (w * gain >> 15));
}

/* One step of one side. `in` is the send times the wet switch of 32, and a 128th of it goes in, so a quarter of the send at
 * most. The fraction is cut only after what comes back from the wall is added. */
static int32_t sas_reverb_step(uint32_t side, uint32_t step, const SasReverbTaps *t, int32_t in) {
    int16_t *const ring = s_sas_reverb.ring[side];
#define RING(address) ring[(step + (address)) & (SAS_REVERB_RING - 1u)]
#define LINE(from, before) \
    sas_cut16((int32_t)(((((int64_t)in * 256 + (int64_t)RING(from) * t->wall) >> 15) - RING(before)) * t->iir >> 15) + RING(before))
    const int32_t same = LINE(t->same_from, t->before_same), diff = t->diff ? LINE(t->diff_from, t->before_diff) : 0;
    int64_t sum = 0;
    for (uint32_t i = 0; i < 4u; i++) sum += (int64_t)t->vcomb[i] * RING(t->comb[i]);
    RING(t->same) = (int16_t)same;
    if (t->diff) RING(t->diff) = (int16_t)diff;
#undef LINE
#undef RING
    int32_t v = sas_cut16((int32_t)(sum >> 15));
    v = sas_reverb_all_pass(s_sas_reverb.apf1[side], SAS_REVERB_APF1 - 1u, step, t->apf1, t->gapf1, v);
    return sas_reverb_all_pass(s_sas_reverb.apf2[side], SAS_REVERB_APF2 - 1u, step, t->apf2, t->gapf2, v);
}

/* What the game set of the effect since the last grain comes into force, and not whole: each volume and the wet switch go
 * 31/32 of the way, rounded down. So a volume of 4096 is heard at 3968 after the first set-up and at 4095 at most. Without a
 * type they arrive. */
static void sas_effect_step(void) {
    SasCoreState *core = &s_sas_core;
    const int set[3] = {core->effect_l, core->effect_r, core->effect_wet ? 32 : 0};
    if (!core->effect_set) return;
    core->effect_set = 0;
    for (int i = 0; i < 3; i++) {
        int *const now = &core->effect_now[i];
        *now = core->effect_type < 0 ? set[i] : *now + ((set[i] - *now) * 31 >> 5);
    }
}

/* The sends of one stereo grain (`n` is even) become the effect's part of the output. */
static void sas_mix_effect(int32_t *left, int32_t *right, int n) {
    const SasCoreState *core = &s_sas_core;
    int32_t *const send[2] = {left, right};
    const int before[2] = {core->effect_now[0], core->effect_now[1]};   /* the volumes move over 32 frames */
    const int off = core->effect_type < 0;
    sas_effect_step();
    const int32_t wet = core->effect_now[2];
    for (uint32_t side = 0; side < 2u; side++) {
        const int32_t volume = core->effect_now[side];
        SasReverbTaps t;
        if (!off) sas_reverb_taps(core->effect_type, core->effect_delay, core->effect_feedback, side, &t);
        for (int i = 0; i < n; i += 2) {
            if (off) {
                for (int k = i; k < i + 2; k++)
                    send[side][k] = (int32_t)((int64_t)sas_cut16(send[side][k]) * wet * volume >> 17);
                continue;
            }
            const int32_t v = sas_reverb_step(side, s_sas_reverb.step + (uint32_t)i / 2u, &t, send[side][i + 1] * wet);
            const int32_t moving = i < 32 ? before[side] + (volume - before[side]) * (i / 2 + 1) / 16 : volume;
            send[side][i] = 2 * v * moving >> 12;
            send[side][i + 1] = 0;
        }
    }
    if (!off) s_sas_reverb.step += (uint32_t)n / 2u;
}

/* voice + in * gain >> 12, saturated to the s16 range the store clamps to anyway. */
static int sas_add_scaled_input(int voice, int16_t in, int32_t gain) {
    int64_t v = (int64_t)voice + (((int64_t)in * gain) >> 12);
    return v > 32767 ? 32767 : v < -32768 ? -32768 : (int)v;
}

/* Mix one grain into out (s16 stereo or four planar channels). add=0 overwrites; add=1 keeps the
 * caller's PCM in out, scaled by in_gain_l/in_gain_r on the two dry channels. */
static void sas_mix_stateful(uint32_t out, int add, int32_t in_gain_l, int32_t in_gain_r) {
    uint64_t perf_started = sr_perf_now_ns();
    int32_t mixl[2048], mixr[2048], mixsl[2048], mixsr[2048];
    int n = s_sas_core.grain;
    for (int i = 0; i < n; i++) mixl[i] = mixr[i] = mixsl[i] = mixsr[i] = 0;
    int stat = audio_stat_on(), pre_peak = 0;
    if (stat) {
        g_sas_calls++;
        if (add) g_sas_calls_add++;
        audio_note_sas_buf(out);
        int active = 0;
        for (int vi = 0; vi < s_sas_max_voices; vi++) if (s_sasv[vi].on) active++;
        if (!active) g_sas_no_voice++;
        if (!active && !add) g_sas_no_voice_overwrite++;
        for (int i = 0; i < n; i++) {
            int l = sas_output_read(out, (uint32_t)i, 0);
            int r = sas_output_read(out, (uint32_t)i, 1);
            if (l < 0) l = -l;
            if (r < 0) r = -r;
            if (l > pre_peak) pre_peak = l;
            if (r > pre_peak) pre_peak = r;
        }
        if (pre_peak) g_sas_pre_nonzero++;
        if (pre_peak > g_sas_pre_peak) g_sas_pre_peak = pre_peak;
    }
    if (sas_log_on()) {
        static uint32_t call;
        static int last_active = -1;
        call++;
        int active = 0; unsigned busy = 0;
        for (int vi = 0; vi < s_sas_max_voices; vi++) {
            if (s_sasv[vi].on) active++;
            if (s_sasv[vi].on) busy |= 1u << vi;
        }
        if (call <= 64u || (call & (call - 1u)) == 0u || active != last_active) {
            fprintf(stderr, "SAS_MIX: call=%u vbl=%u out=0x%08x add=%d active=%d busy=0x%x grain=%d\n",
                    call, s_vcount, out, add, active, busy, n);
            for (int vi = 0; vi < s_sas_max_voices; vi++) {
                SasVoice *v = &s_sasv[vi];
                if (v->on)
                    fprintf(stderr, "SAS_MIX_V: vbl=%u voice=%d type=%d pos=%u bufn=%d bufi=%d pitch=%d vol=%d/%d env=%d\n",
                            s_vcount, vi, v->type, v->pos, v->bufn, v->bufi, v->pitch, v->voll, v->volr, v->env_level);
            }
        }
        last_active = active;
    }
    for (int vi = 0; vi < s_sas_max_voices; vi++) {
        SasVoice *v = &s_sasv[vi];
        if (v->waits) v->waits = v->keyed = 0;   /* no sound came: the grain lifts the key (PSP-SAS-005, -007) */
        if (v->falls && !v->paused) {
            v->falls = 0;
            sas_voice_data_ended(v);
        }
        if (v->old_fades) sas_mix_fade(s_sas_old[vi], 1, mixl, mixr, mixsl, mixsr);
        if (v->fades && v->on) {
            sas_mix_fade(*v, 0, mixl, mixr, mixsl, mixsr);
            /* A pause that begins between two blocks of a VAG forgets the sample before it, so after the pause the next
             * block's first sample is heard twice: PSP-measured (PSP-SAS-014, paused-vag-vag). The voice stays between the
             * blocks, as a noise or a wave set in the pause shows (paused-vag-noise, -steep). */
            if (v->type == SAS_VOICE_VAG && !v->delay && v->bufi >= v->bufn) {
                SasVoice next = *v;
                s_sas_lookahead = 1;
                (void)sas_fetch_sample(&next, NULL, &v->prev);
                s_sas_lookahead = 0;
            }
        }
        v->old_fades = v->fades = 0;
        if (!v->on || v->paused) continue;
        const int stopped = v->pitch == 0 && v->type != SAS_VOICE_NOISE;   /* h_SasSetPitch */
        int rs = s_sas_band_limited && v->type == SAS_VOICE_VAG && !stopped;
        SasVoice pre;
        SasRsGrain grain;
        if (rs) { pre = *v; sas_rs_begin(v, &grain); }
        for (int i = 0; i < n; i++) {
            int samp = 0, between = 0;
            if (v->delay) {
                if (!--v->delay) v->env_level = 0;
                continue;
            }
            if (!sas_fetch_sample(v, rs ? &grain : NULL, &samp) || !sas_between(v, samp, &between)) {
                sas_voice_data_ended(v);
                break;
            }
            if (rs) {
                sas_rs_note(v, &grain, i);
            } else if (!stopped) {
                mixl[i] += sas_side(between, sas_gain(v->voll, v->env_level));
                mixr[i] += sas_side(between, sas_gain(v->volr, v->env_level));
                mixsl[i] += sas_side(between, sas_gain(v->effect_l, v->env_level));
                mixsr[i] += sas_side(between, sas_gain(v->effect_r, v->env_level));
            }
            if (stopped) continue;   /* its height stays too */
            sas_advance_envelope(v);
            if (!sas_generates(v)) sas_voice_move(v, rs ? &grain : NULL);
        }
        if (rs) sas_mix_band_limited(v, &pre, &grain, mixl, mixr, mixsl, mixsr);
    }
    const int four = sas_four_channels();
    if (!four) {   /* four channels: the game mixes them itself and gets its sends as they are */
        sas_mix_effect(mixsl, mixsr, n);
        for (int i = 0; i < n; i++) {
            mixl[i] = (s_sas_core.effect_dry ? mixl[i] : 0) + mixsl[i];
            mixr[i] = (s_sas_core.effect_dry ? mixr[i] : 0) + mixsr[i];
        }
    }
    /* peak=limit: the stereo sum before the store saturates it, for the host only. */
    static int32_t wide_sum[SAS_GRAIN_MAX * 2];
    int32_t *wide_grain = NULL;
    int wide_differs = 0;
    if (s_sas_wide_mix) {
        sas_wide_forget(out, (uint32_t)n * (four ? 8u : 4u));
        if (!four) wide_grain = wide_sum;
    }
    for (int i = 0; i < n; i++) {
        /* in_gain_l/in_gain_r scale the caller's PCM already in out (add only), never the voice
         * mix (#2135). The product is 64-bit and saturated before the store, so a volume of any
         * size clips instead of wrapping. */
        int l = mixl[i], r = mixr[i];
        int sl = mixsl[i], sr = mixsr[i];
        if (wide_grain) {
            int64_t wl = l, wr = r;
            if (add) {
                wl += ((int64_t)sas_output_read(out, (uint32_t)i, 0) * in_gain_l) >> 12;
                wr += ((int64_t)sas_output_read(out, (uint32_t)i, 1) * in_gain_r) >> 12;
            }
            wl = wl > SAS_WIDE_LIMIT ? SAS_WIDE_LIMIT : wl < -SAS_WIDE_LIMIT ? -SAS_WIDE_LIMIT : wl;
            wr = wr > SAS_WIDE_LIMIT ? SAS_WIDE_LIMIT : wr < -SAS_WIDE_LIMIT ? -SAS_WIDE_LIMIT : wr;
            wide_grain[i * 2] = (int32_t)wl;
            wide_grain[i * 2 + 1] = (int32_t)wr;
            if (wl > 32767 || wl < -32768 || wr > 32767 || wr < -32768) wide_differs = 1;
        }
        if (add) {
            l = sas_add_scaled_input(l, sas_output_read(out, (uint32_t)i, 0), in_gain_l);
            r = sas_add_scaled_input(r, sas_output_read(out, (uint32_t)i, 1), in_gain_r);
            /* add is never raw: __sceSasCoreWithMix refuses raw output mode (PSP-SAS-003, #2807). */
        }
        sas_output_write(out, (uint32_t)i, 0, l);
        sas_output_write(out, (uint32_t)i, 1, r);
        if (four) {
            sas_output_write(out, (uint32_t)i, 2, sl);
            sas_output_write(out, (uint32_t)i, 3, sr);
        }
    }
    /* Kept only when the store saturated, in the oldest slot: elsewhere the guest's bytes are the
     * sum already, and a grain that did not saturate leaves the kept ones alone. */
    if (wide_grain && wide_differs) {
        SasWideGrain *g = &s_sas_wide[s_sas_wide_next];
        memcpy(g->wide, wide_grain, (size_t)n * 2u * sizeof(int32_t));
        for (int i = 0; i < n; i++) {
            g->stored[i * 2] = sas_output_read(out, (uint32_t)i, 0);
            g->stored[i * 2 + 1] = sas_output_read(out, (uint32_t)i, 1);
        }
        g->addr = out;
        g->frames = (uint32_t)n;
        s_sas_wide_next = (s_sas_wide_next + 1u) % SAS_WIDE_RING;
    }
    if (stat) {
        int post_peak = 0;
        for (int i = 0; i < n; i++) {
            int l = sas_output_read(out, (uint32_t)i, 0);
            int r = sas_output_read(out, (uint32_t)i, 1);
            if (l < 0) l = -l;
            if (r < 0) r = -r;
            if (l > post_peak) post_peak = l;
            if (r > post_peak) post_peak = r;
        }
        if (post_peak) g_sas_post_nonzero++;
        if (post_peak > g_sas_post_peak) g_sas_post_peak = post_peak;
        if (pre_peak && !post_peak) g_sas_erased++;
    }
    s_sas_core.end_flags = sas_live_end_flags();
    if (perf_started) sr_perf_audio_mix(perf_started);
}

/* Direct save states (state_direct.h). A state is only taken under the deterministic clock, where the
 * queue the guest sees is the model above; the host mixer's own queue starts empty after a load. */
int hle_sound_state_possible(char *why, size_t cap) {
    if (s_audio_src_freq == 0u || s_audio_src_freq == 44100u) return 1;
    snprintf(why, cap, "sound at %u Hz is converted, and the converter has no exporter", s_audio_src_freq);
    return 0;
}

static void sas_voice_state_check(SrStateIo *io, const char *which, const SasVoice *v, int i) {
    /* It names its track by a host address and keeps a part of a frame in the track's own buffers. */
    if (v->atrac.id || v->type == SAS_VOICE_ATRAC3)
        sr_state_fail(io, "%s %d plays an ATRAC track, which has no exporter", which, i);
    /* A voice stands at most one past its block's last sample (sas_voice_move). */
    if ((uint32_t)v->type > SAS_VOICE_TRIANGLE || (v->bufn != 0 && v->bufn != 28) || v->bufi < 0 || v->bufi > v->bufn)
        sr_state_fail(io, "%s %d: type %d, sample %d of %d", which, i, (int)v->type, v->bufi, v->bufn);
    /* The factors of the mix, which is worked out in int. */
    const int volumes[] = {v->voll, v->volr, v->effect_l, v->effect_r};
    for (size_t k = 0; k < sizeof volumes / sizeof volumes[0]; k++)
        if (volumes[k] < -SAS_VOLUME_MAX || volumes[k] > SAS_VOLUME_MAX)
            sr_state_fail(io, "%s %d: volume %d", which, i, volumes[k]);
    if (v->env_level < 0 || v->env_level > SAS_ENVELOPE_MAX || v->pitch < 0 || v->pitch > SAS_PITCH_MAX ||
        v->frac >= 0x1000u || v->hist1 != (int16_t)v->hist1 || v->hist2 != (int16_t)v->hist2 ||
        v->prev != (int16_t)v->prev)
        sr_state_fail(io, "%s %d: height %d, pitch %d, step %u or its samples before", which, i, v->env_level,
                      v->pitch, v->frac);
    if (v->delay < 0 || v->delay > SAS_KEY_ON_DELAY || (v->pcm_stays & ~1) || v->noise < 0 ||
        v->noise > SAS_NOISE_FREQ_MAX || v->noise_wait < 0 || v->noise_wait > 0x4000 || v->wave < 0 || v->wave > SAS_WAVE_MAX)
        sr_state_fail(io, "%s %d: starts in %d, holds %d, noise clock %d, next tick in %d, wave %d", which, i, v->delay,
                      v->pcm_stays, v->noise, (int)v->noise_wait, v->wave);
}
void hle_sound_state_walk(SrStateIo *io) {
    SR_STATE_FIELD(io, s_input_ready);
    SR_STATE_FIELD(io, s_routing_mode);
    SR_STATE_FIELD(io, s_routing_volume);
    SR_STATE_FIELD(io, s_audio_ch);
    SR_STATE_FIELD(io, s_audio_fmt);
    SR_STATE_FIELD(io, s_audio_len);
    SR_STATE_FIELD(io, s_pushed_period);
    SR_STATE_FIELD(io, s_output2_previous_period);
    SR_STATE_FIELD(io, s_audio_volL);
    SR_STATE_FIELD(io, s_audio_volR);
    SR_STATE_FIELD(io, s_audio_src_owned);
    SR_STATE_FIELD(io, s_vaudio_releaser);
    SR_STATE_FIELD(io, s_audio_src_freq);
    SR_STATE_FIELD(io, s_audio_waiter);
    SR_STATE_FIELD(io, s_vq_frames);
    SR_STATE_FIELD(io, s_vq_last_us);
    SR_STATE_FIELD(io, s_vq_carry);
    SR_STATE_FIELD(io, s_audio_delay_carry);
    SR_STATE_FIELD(io, s_sasv);
    SR_STATE_FIELD(io, s_sas_old);
    SR_STATE_FIELD(io, s_sas_core);
    SR_STATE_FIELD(io, s_sas_max_voices);
    SR_STATE_FIELD(io, s_sas_reverb);
    if (io->failed) return;
    const SasCoreState *core = &s_sas_core;
    int good = s_sas_max_voices >= 1 && s_sas_max_voices <= SAS_VOICES &&
               (!core->initialized || sas_grain_valid(core->grain)) &&
               core->effect_type >= -1 && core->effect_type <= 8 &&
               core->effect_delay >= 0 && core->effect_delay <= 127 &&
               core->effect_feedback >= 0 && core->effect_feedback <= 127 &&
               core->effect_l >= 0 && core->effect_l <= SAS_VOLUME_MAX &&
               core->effect_r >= 0 && core->effect_r <= SAS_VOLUME_MAX &&
               core->effect_now[0] >= 0 && core->effect_now[0] <= SAS_VOLUME_MAX &&
               core->effect_now[1] >= 0 && core->effect_now[1] <= SAS_VOLUME_MAX &&
               core->effect_now[2] >= 0 && core->effect_now[2] <= 32 &&
               (s_audio_src_freq == 0u || s_audio_src_freq == 44100u);
    if (!good) sr_state_fail(io, "a sound channel or the mixer holds a value none has");
    for (int i = 0; i < SAS_VOICES; i++) {
        sas_voice_state_check(io, "mixer voice", &s_sasv[i], i);
        sas_voice_state_check(io, "fading mixer voice", &s_sas_old[i], i);
    }
}
#ifdef SR_HLE_THREAD_SELFTEST
/* How many of two changed states a load refuses by name: a voice on an ATRAC track without one, then one that
 * fades out so. The mixer has to be one that a state takes. */
int sr_hle_test_sas_lost_tracks_refused(void) {
    SasVoice *const voices[] = {&s_sasv[3], &s_sas_old[3]};
    int refused = 0;
    for (size_t i = 0; i < sizeof voices / sizeof voices[0]; i++) {
        const SasVoice before = *voices[i];
        SrStateIo saved = {0};
        voices[i]->type = SAS_VOICE_ATRAC3;
        voices[i]->on = 1;
        hle_sound_state_walk(&saved);
        SrStateIo loaded = {.loading = 1, .in = saved.out, .in_len = saved.out_len};
        hle_sound_state_walk(&loaded);
        refused += loaded.failed && strstr(loaded.why, "plays an ATRAC track") != NULL;
        free(saved.out);
        *voices[i] = before;
    }
    return refused;
}
/* The same for what is heard of the effect, each of the two volumes and the wet switch, and for the argument of a voice's
 * wave: below 0 and past its limit. */
int sr_hle_test_sas_heard_effect_refused(void) {
    int refused = 0;
    for (int i = 0; i < 8; i++) {
        int *const now = i < 6 ? &s_sas_core.effect_now[i / 2] : &s_sasv[3].wave;
        const int before = *now;
        SrStateIo changed = {0};
        *now = i % 2 ? -1 : i < 4 ? SAS_VOLUME_MAX + 1 : i < 6 ? 33 : SAS_WAVE_MAX + 1;
        hle_sound_state_walk(&changed);
        refused += changed.failed && strstr(changed.why, i < 6 ? "holds a value none has" : "wave") != NULL;
        free(changed.out);
        *now = before;
    }
    return refused;
}
#endif

/* An init on a core that is already initialized is a fresh init (measured on PSP-3000, firmware 6.61,
 * PSP-SAS-001, #1595): it returns 0, the new grain and output mode take effect, and every voice reads as
 * ended again. sceSasCore exports no exit call, so a game that stops its mixer for a movie re-inits the same
 * core this way. Initializing a second core leaves the first one's state alone on the PSP; this model keeps
 * one core, so the newest init is the live one. */
static uint32_t h_SasInit(CpuState *s) {
    uint32_t e = sas_core_address_ok(A0);
    int32_t grain = (int32_t)A1, max_voices = (int32_t)A2;
    int32_t output_mode = (int32_t)A3, sample_rate = (int32_t)stack_arg(s, 0);
    if (e) return e;
    /* The codes are the ones pspautotests sascore.expected records (SAS_ERROR_INVALID_GRAIN
     * above); they were 0x80420014, 0x80420010 and 0x80420016.  Each cell there has one bad
     * argument, so the order of these checks when several are bad is not measured. */
    if (!sas_grain_valid(grain)) return SAS_ERROR_INVALID_GRAIN;
    if (max_voices < 1 || max_voices > SAS_VOICES) return SAS_ERROR_INVALID_MAX_VOICES;
    if (output_mode != 0 && output_mode != 1) return SAS_ERROR_INVALID_OUTPUT_MODE;
    if (sample_rate != SAS_SAMPLE_RATE) return SAS_ERROR_INVALID_SAMPLE_RATE;
    /* The effect starts without a type, with both volumes at 0, the wet switch off and the dry one on, and a later init
     * sets that again (PSP-SAS-013: sas-effect-fresh-*, -init-echo and -init-dry). What is heard keeps its place for the
     * next step (sas_effect_step). The records have one core only; with another address that starts at 0 too. */
    const SasCoreState before = s_sas_core;
    memset(&s_sas_core, 0, sizeof(s_sas_core));
    s_sas_core.initialized = 1; s_sas_core.core = A0; s_sas_core.grain = grain;
    s_sas_core.output_mode = s_sas_core.init_mode = output_mode;
    s_sas_core.sample_rate = sample_rate; s_sas_core.effect_type = -1;
    if (before.initialized && before.core == A0)
        memcpy(s_sas_core.effect_now, before.effect_now, sizeof(before.effect_now));
    s_sas_core.effect_dry = s_sas_core.effect_set = 1;
    memset(&s_sas_reverb, 0, sizeof(s_sas_reverb));
    s_sas_max_voices = max_voices;
    memset(s_sasv, 0, sizeof(s_sasv));
    /* A voice starts at full dry and effect-send volume, and only __sceSasSetVolume changes it:
     * KeyOn leaves volumes alone, so an explicit 0/0 stays silent (#2135). Reference: PPSSPP,
     * hrydgard/ppsspp 0b30638e6571, Core/HW/SasAudio.h:234-237 (the SasVoice defaults);
     * SasVoice::KeyOn and SasVoice::Reset there touch no volume. PPSSPP builds its voices once
     * per boot and its sceSasInit resets only playing, loop and sample rate, so there a second
     * init keeps the volumes; this model treats every init as fresh (PSP-SAS-001 above), which
     * restores the defaults. PSP-SAS-003 (PSP-3000, system software 6.61, #2807) measures both:
     * with no __sceSasSetVolume after __sceSasInit the dry and send planes play at full scale, and
     * a second __sceSasInit after __sceSasSetVolume(0x800) plays at full scale again. */
    for (int i = 0; i < SAS_VOICES; i++) {
        s_sasv[i].pitch = 0x1000; s_sasv[i].loop_start = -1; s_sasv[i].pcm_loop_start = -1;
        s_sasv[i].voll = s_sasv[i].volr = SAS_VOLUME_MAX;
        s_sasv[i].effect_l = s_sasv[i].effect_r = SAS_VOLUME_MAX;
        sas_envelope_reset(&s_sasv[i].envelope);
    }
    s_sas_core.end_flags = sas_live_end_flags();
    return 0;
}

/* A voice's playback position and decoder state, back to the start of its source. */
static void sas_voice_restart(SasVoice *v) {
    v->generator = v->noise_tick = 0u; v->noise_wait = 1;
    v->noise_steps = k_sas_noise_steps[v->noise >= 60 ? 4 : v->noise & 3] * 0x01010101u;
    v->delay = SAS_KEY_ON_DELAY; v->prev = v->pcm_stays = 0;
    v->pos = 0; v->pcm_pos = 0; v->hist1 = v->hist2 = 0; v->bufn = v->bufi = 0; v->frac = 0;
    memset(v->rs_hist, 0, sizeof(v->rs_hist));
}

/* The voice's source plays from its start, its envelope with it. The height that a game reads is the one the last grain
 * left until the next grain: PSP-measured (PSP-SAS-014, the last key-on of the over- and release- cells). */
static void sas_voice_start(SasVoice *v) {
    sas_voice_restart(v);
    sas_envelope_key_on(&v->envelope); v->falls = 0; v->on = 1;
}

/* What a voice does whose sound is set while it sounds (#5651, #6301). PSP-measured on one PSP-3000: PSP-SAS-005 and
 * -006 on 2026-12-25, PSP-SAS-014 (sas-generators) on 2027-01-01.
 *
 *   The voice plays  | a VAG is set          | a PCM sound is set     | a noise or a wave is set
 *   a VAG            | plays on, new one later | stops                  | the new one sounds at once
 *   a PCM sound      | stops                 | plays on, new one later | the new one sounds at once
 *   a noise, a wave  | stops                 | stops                  | the new one sounds at once
 *
 * The same holds in the release and on a paused voice.
 *   "Plays on": nothing of the new sound is heard. The first one goes to its end or round its loop, and the next key-on
 *     that is accepted starts the new one (sas_sound_for_later).
 *   "Stops": the key is up at once here. The height, and the end flag until then, go with the next grain that the voice is
 *     not paused in, and that grain is silent. A key-on in front of that grain is taken (not measured).
 *   "Sounds at once": the key, the height and the pause stay, so a key-on is refused (sas_voice_generates).
 * A VAG on a voice keyed on without a sound: with no grain in between it starts by itself and the key stays down; after
 * two grains it is silent and the key is up. NOT measured: another sound for such a voice, and an ATRAC3 track on either
 * side of the table. Those drop the key-on or stop the voice, and its height stays. */

/* Before a setter gives a voice its new source: the voice stops, and no source, loop setting or decoder state is left
 * from the one before, and the key is up. That drops a key-on the voice took while it had no source. Where no record
 * shows that a PSP does so, it is noted, because the game was told the key-on succeeded. */
static void sas_voice_clear_source(SasVoice *v) {
    if (v->waits && !s_sas_key_before_source_noted) {
        s_sas_key_before_source_noted = 1;
        fputs("HLE: SAS_KEY_ON_BEFORE_SOURCE: a SAS voice was keyed on before its sound was set. It stays "
              "silent until the next key-on.\n", stderr);
    }
    v->on = v->keyed = v->waits = v->old_fades = v->fades = 0; v->type = SAS_VOICE_OFF;
    v->next_sound = v->next_size = 0; v->next_loop = 0;
    v->vag = v->vag_size = 0; v->loop_requested = 0; v->loop_start = -1;
    v->pcm = v->pcm_samples = 0; v->pcm_loop_start = -1;
    v->noise = v->wave = 0;
    v->atrac = (SasAtrac){0};
    sas_voice_restart(v);
}

/* A VAG on a voice that plays one, or a PCM sound on one that plays one: 1 when the voice keeps it for its next key-on. */
static int sas_sound_for_later(SasVoice *v, SasVoiceType type, uint32_t sound, uint32_t size, int loop) {
    if (v->type != type || !v->on || v->falls) return 0;
    v->next_sound = sound; v->next_size = size; v->next_loop = loop;
    if (!s_sas_set_while_playing_noted) {
        s_sas_set_while_playing_noted = 1;
        fputs("HLE: SAS_SOUND_SET_WHILE_PLAYING: a sound was set on a SAS voice that still plays another "
              "one. The first one plays on, and the new one starts with the next key-on that is "
              "accepted, as on a PSP.\n", stderr);
    }
    return 1;
}

/* A noise or a wave for a voice. On one that sounds nothing but the source changes, and the new sound goes on from what the
 * old one left in two words of the voice:
 *   after     | the noise's register, or the phase     | the ticks that move the register
 *   a VAG     | minus the samples left of its block, in 1/4096 | none
 *   PCM       | the fraction of its position           | the bits of the address it stands at
 *   a noise   | its register                           | its own
 *   a wave    | its phase                              | the bits of 441 times its argument
 * So a noise set on a playing VAG is heard as one constant level, or not at all, until the next key-on, and a wave mostly
 * as a level too. A game that wants to hear it lifts the key first.
 * PSP-measured (PSP-SAS-014): with these rules every sample of the 23 cells is the PSP's, all at pitch 0x1000 and with the
 * arguments 48 and 50. The fraction, the argument of a triangle and what a clock with other ticks does to a noise that
 * sounds are inferred. */
static void sas_voice_generates(SasVoice *v, SasVoiceType type) {
    if (!v->on || v->falls || v->type == SAS_VOICE_ATRAC3) {
        sas_voice_clear_source(v);
    } else if (v->type == SAS_VOICE_VAG) {
        v->generator = (uint32_t)((v->bufi - v->bufn) * 0x1000 + (int32_t)v->frac);
        v->noise_steps = 0u;
    } else if (v->type == SAS_VOICE_PCM) {
        v->generator = v->frac;
        v->noise_steps = v->pcm + v->pcm_pos * 2u;
    } else if (v->type != SAS_VOICE_NOISE) {
        v->noise_steps = (uint32_t)v->wave * (SAS_WAVE_ROUND / 100u);
    }
    v->next_sound = v->next_size = 0;
    v->type = type;
}

static uint32_t h_SasSetVoice(CpuState *s) {
    SasVoice *v; uint32_t e = sas_require_core(A0);
    const int32_t given = (int32_t)A3, loop = (int32_t)stack_arg(s, 0);
    if (e) return e;
    /* A bad size is named before a bad voice, and a negative size in whole blocks is taken (-16): PSP-measured
     * (PSP-SAS-003, sas-mix-a-voice). What a PSP plays then is not measured. Here it is a sound without a block,
     * which ends at once, so that nothing outside the guest's memory is read. */
    if (given == 0 || ((uint32_t)given & 15u) != 0) return SAS_ERROR_ADPCM_SIZE;
    e = sas_any_voice_for(A0, A1, &v);
    if (e) return e;
    if (v->type == SAS_VOICE_ATRAC3) return SAS_ERROR_ATRAC_BOUND;
    if (loop != 0 && loop != 1) return SAS_ERROR_LOOP_MODE;
    uint32_t size = given < 0 ? 1u : (uint32_t)given;   /* 1: less than a block */
    /* pspautotests audio/sascore/vag.expected accepts zero and sizes larger than RAM.
     * Playback is unrecorded. Keep the empty sound distinct from "no next sound" (size 0). */
    if (!A2 || (size > SR_GUEST_ARENA_SIZE && sr_guest_span_readable(A2, 16u))) {
        static int noted;
        if (!noted) {
            noted = 1;
            fputs("HLE: __sceSasSetVoice: null or oversized VAG. Playback is unmeasured. The sound is empty here.\n", stderr);
        }
        size = 1u;
    } else if (!sr_guest_span_readable(A2, size)) return SAS_ERROR_ADDRESS;
    if (given < 0 && !s_sas_negative_size_noted) {
        s_sas_negative_size_noted = 1;
        fprintf(stderr, "HLE: __sceSasSetVoice took the negative size %d, as a PSP does; the sound is empty here\n", (int)given);
    }
    if (sas_sound_for_later(v, SAS_VOICE_VAG, A2, size, loop)) return 0;
    const int stops = v->on, starts = v->waits && !v->paused;
    if (starts) v->waits = 0;
    sas_voice_clear_source(v);
    v->type = SAS_VOICE_VAG; v->vag = A2; v->vag_size = size; v->loop_requested = loop;
    if (stops) v->on = v->falls = 1;
    if (starts) { v->keyed = 1; sas_voice_start(v); }
    return 0;
}

static uint32_t h_SasSetVoicePCM(CpuState *s) {
    SasVoice *v; uint32_t e = sas_require_core(A0);
    const int32_t samples = (int32_t)A3;
    int32_t loop_start = (int32_t)stack_arg(s, 0);
    if (e) return e;
    /* PSP-measured (PSP-SAS-003, sas-mix-a-pcm): 0, -1 and 0x10001 samples answer 0x8042001a, before a bad voice, and
     * a loop start of -2 is taken. That it means no loop, like -1, is inferred. */
    if (samples <= 0 || samples > 0x10000) return SAS_ERROR_PCM_SIZE;
    e = sas_any_voice_for(A0, A1, &v);
    if (e) return e;
    if (v->type == SAS_VOICE_ATRAC3) return SAS_ERROR_ATRAC_BOUND;
    if (loop_start >= samples) return SAS_ERROR_LOOP_MODE;
    if (loop_start < 0) loop_start = -1;
    if (!A2 || !sr_guest_span_readable(A2, (uint32_t)samples * 2u)) return SAS_ERROR_ADDRESS;
    if (sas_sound_for_later(v, SAS_VOICE_PCM, A2, (uint32_t)samples, loop_start)) return 0;
    const int stops = v->on;
    sas_voice_clear_source(v);
    v->type = SAS_VOICE_PCM; v->pcm = A2; v->pcm_samples = (uint32_t)samples;
    v->pcm_loop_start = loop_start;
    if (stops) v->on = v->falls = 1;
    return 0;
}

/* A pitch is 0 to 0x4000. pspautotests tests/audio/sascore/pitch.expected (recorded on a PSP, rev
 * ea71108f00933712c4662276261b39cd42249b1e; corroborative, not measured by this project) accepts
 * 0 to 8, 0x100, 0x800, 0x3fff and 0x4000 and refuses -1, 0x4001, 0x8000 and 0x80000001 with
 * 0x80420012. A voice at pitch 0 is silent from the next sample on, stays on, and goes on where it was when
 * a pitch is set again: PSP-measured for VAG (PSP-SAS-008, sas-rest-pitch-stop and -zero), PCM and the waves (PSP-SAS-014,
 * the pcm- and -pitch cells of sas-generators). A noise has no pitch. The height stands still at pitch 0: a PCM voice
 * keyed on there is still at 0 after two grains (pcm-p0000, pcm-zero-first). For a VAG and the waves that is inferred. */
static uint32_t h_SasSetPitch(CpuState *s) {
    SasVoice *v; uint32_t e = sas_any_voice_for(A0, A1, &v);
    int32_t pitch = (int32_t)A2;
    if (e) return e;
    if (pitch < SAS_PITCH_MIN || pitch > SAS_PITCH_MAX) return SAS_ERROR_PITCH_VAL;
    v->pitch = pitch; return 0;
}

static uint32_t h_SasSetVolume(CpuState *s) {
    SasVoice *v; uint32_t e = sas_any_voice_for(A0, A1, &v);
    int32_t l = (int32_t)A2, r = (int32_t)A3;
    int32_t el = (int32_t)stack_arg(s, 0), er = (int32_t)stack_arg(s, 1);
    if (e) return e;
    /* A SAS volume is signed: |volume| <= 0x1000, and a negative side plays phase-inverted (the
     * mixer multiplies by it). Hot Shots Tennis gives three voices of each title-logo sound one
     * negative side; refusing them left those voices at 0/0, which a KeyOn rule (since removed)
     * raised to full volume (#2135). Measured over a 4 s title-logo window within the first 3,000
     * vblanks (about 49 s), against a PSP-3000 capture of the same moment: 11,491 full-scale samples
     * against 126, RMS -9.2 against -13.3 dBFS, and the first voice group's power -7.7 against
     * -16.8 dBFS. PSP-SAS-003 (PSP-3000, system software 6.61, #2807) measures the bound on every
     * side: -0x1000 returns 0 and plays inverted, and +0x1001 and -0x1001 return 0x80420018 and keep
     * the previous volume. */
    if (l < -SAS_VOLUME_MAX || l > SAS_VOLUME_MAX || r < -SAS_VOLUME_MAX || r > SAS_VOLUME_MAX ||
        el < -SAS_VOLUME_MAX || el > SAS_VOLUME_MAX || er < -SAS_VOLUME_MAX || er > SAS_VOLUME_MAX)
        return SAS_ERROR_VOLUME_VAL;
    v->voll = l; v->volr = r; v->effect_l = el; v->effect_r = er; return 0;
}

static uint32_t h_SasSetADSR(CpuState *s) {
    SasVoice *v; uint32_t e = sas_voice_for(A0, A1, &v);
    uint32_t mask = A2;
    int32_t a = (int32_t)A3, d = (int32_t)stack_arg(s, 0);
    int32_t sustain = (int32_t)stack_arg(s, 1), r = (int32_t)stack_arg(s, 2);
    if (e) return e;
    if (mask & ~SAS_ADSR_ALL) return SAS_ERROR_ADSR_VAL;
    if ((mask & SAS_ADSR_ATTACK && a < 0) || (mask & SAS_ADSR_DECAY && d < 0) ||
        (mask & SAS_ADSR_SUSTAIN && sustain < 0) || (mask & SAS_ADSR_RELEASE && r < 0))
        return SAS_ERROR_ADSR_VAL;
    sas_envelope_set_rates(&v->envelope, mask, a, d, sustain, r);
    return 0;
}

static uint32_t h_SasSetADSRmode(CpuState *s) {
    SasVoice *v; uint32_t e = sas_voice_for(A0, A1, &v);
    uint32_t mask = A2;
    int32_t a = (int32_t)A3, d = (int32_t)stack_arg(s, 0);
    int32_t sustain = (int32_t)stack_arg(s, 1), r = (int32_t)stack_arg(s, 2);
    if (e) return e;
    /* pspautotests tests/audio/sascore/setadsr, as read in issue #5681: -1 means every phase. */
    if (mask == 0xffffffffu) mask = SAS_ADSR_ALL;
    if (mask & ~SAS_ADSR_ALL) return SAS_ERROR_ADSR_MODE;
    /* The PSP ignores each value's top bit, then refuses a curve its phase cannot take
     * (sas_envelope.h); a refused call changes no curve. */
    a &= 0x7FFFFFFF; d &= 0x7FFFFFFF; sustain &= 0x7FFFFFFF; r &= 0x7FFFFFFF;
    if (sas_envelope_refused_curves(a, d, sustain, r) & mask) return SAS_ERROR_ADSR_MODE;
    sas_envelope_set_curves(&v->envelope, mask, a, d, sustain, r);
    return 0;
}

static uint32_t h_SasSetSimpleADSR(CpuState *s) {
    SasVoice *v; uint32_t e = sas_voice_for(A0, A1, &v);
    if (e) return e;
    if ((A3 >> 13) & 1u) return SAS_ERROR_ADSR_MODE;
    /* Two packed 16-bit words: rates, curves and the sustain level (sas_envelope.h). They
     * were stored here as raw per-sample steps, which made every SimpleADSR attack and
     * release the wrong length. */
    sas_envelope_set_simple(&v->envelope, A2, A3);
    return 0;
}

static uint32_t h_SasSetSL(CpuState *s) {
    SasVoice *v; uint32_t e = sas_voice_for(A0, A1, &v);
    int32_t level = (int32_t)A2;
    if (e) return e;
    if (level < 0 || level > SAS_ENVELOPE_MAX) return SAS_ERROR_ADSR_VAL;
    sas_envelope_set_sustain_level(&v->envelope, level); return 0;
}

static uint32_t h_SasSetNoise(CpuState *s) {
    SasVoice *v; uint32_t e = sas_voice_for(A0, A1, &v);
    int32_t freq = (int32_t)A2;
    if (e) return e;
    if (freq < 0 || freq > SAS_NOISE_FREQ_MAX) return SAS_ERROR_NOISE_CLOCK;
    sas_voice_generates(v, SAS_VOICE_NOISE);
    v->noise = freq;
    return 0;
}

/* __sceSasSetSteepWave and __sceSasSetTrianglarWave take 0 to 100. The voice is checked first: PSP-measured (PSP-SAS-014,
 * sg-scan-steep and -tri). */
static uint32_t sas_set_wave(CpuState *s, SasVoiceType type) {
    SasVoice *v; uint32_t e = sas_voice_for(A0, A1, &v);
    if (e) return e;
    if (A2 > SAS_WAVE_MAX) return SAS_ERROR_WAVE_VAL;
    sas_voice_generates(v, type);
    v->wave = (int)A2;
    return 0;
}
static uint32_t h_SasSetSteepWave(CpuState *s) { return sas_set_wave(s, SAS_VOICE_STEEP); }
static uint32_t h_SasSetTrianglarWave(CpuState *s) { return sas_set_wave(s, SAS_VOICE_TRIANGLE); }

/* The flags are the snapshot refreshed by the last __sceSasCore / __sceSasCoreWithMix cycle
 * (all voices off at init), as pspsascore.h specifies. */
static uint32_t h_SasGetEndFlag(CpuState *s) {
    uint32_t e = sas_require_core(A0);
    if (e) return e;
    return s_sas_core.end_flags;
}

/* __sceSasSetKeyOn puts the voice's key down. pspautotests tests/audio/sascore/keyon.expected
 * (recorded on a PSP, rev ea71108f00933712c4662276261b39cd42249b1e; corroborative, not measured by
 * this project) refuses it with 0x80420016 while the key is down and while the voice is paused, and
 * accepts it after a key-off and on a voice with no source, where a second one is refused too. A
 * refused call changes nothing, so a voice that plays plays on.
 * What a voice whose key is down does when the game then sets its sound: the note above
 * sas_voice_clear_source. */
static uint32_t h_SasSetKeyOn(CpuState *s) {
    SasVoice *v; uint32_t e = sas_voice_for(A0, A1, &v);
    if (e) return e;
    if (v->paused || v->keyed) return SAS_ERROR_INVALID_STATE;
    if (v->type == SAS_VOICE_ATRAC3) {
        if (v->atrac.started && !v->on) return 0;   /* PSP-SAS-004: no replay after release */
        for (int i = 0; i < SAS_VOICES; i++) {
            if (s_sasv[i].on && s_sasv[i].atrac.id == v->atrac.id)
                return hle_unmodelled_stop("__sceSasSetKeyOn", "SAS ATRAC decoder already playing");
        }
    }
    v->keyed = 1;
    if (v->on && !v->delay) { s_sas_old[A1] = *v; v->old_fades = 1; }   /* sas_mix_fade */
    if (v->type == SAS_VOICE_OFF) { v->waits = 1; return 0; }   /* nothing to play yet */
    if (v->next_size) {   /* a sound set while the last one played */
        if (v->type == SAS_VOICE_PCM) {
            v->pcm = v->next_sound; v->pcm_samples = v->next_size; v->pcm_loop_start = v->next_loop;
        } else {
            v->vag = v->next_sound; v->vag_size = v->next_size; v->loop_requested = v->next_loop; v->loop_start = -1;
        }
        v->next_sound = v->next_size = 0;
    }
    sas_voice_start(v);
    if (sas_log_on()) {
        static uint32_t calls; calls++;
        fprintf(stderr, "SAS_KEYON: call=%u vbl=%u voice=%u type=%d vag=0x%08x size=%u voll=%d volr=%d on=%d\n",
                calls, s_vcount, A1, v->type, v->vag, v->vag_size, v->voll, v->volr, v->on);
    }
    return 0;
}

/* __sceSasSetKeyOff lifts the voice's key; a voice that sounds goes into its release. With the key up, or
 * while the voice is paused, a PSP refuses it with 0x80420016 and changes nothing. Measured: a voice whose
 * sound had ended (PSP-SAS-006), one its envelope had stopped (PSP-SAS-002: 4 of 47 cells; a voice at
 * height 0 that is still on takes it), and in PSP-SAS-007 one never keyed on, with a sound or without, one
 * that a PCM sound stopped, one in its release, a paused one, and one keyed on without a sound two grains
 * before. Not measured, and 0 here: a key-off right after a key-on without a sound, with no grain between. */
static uint32_t h_SasSetKeyOff(CpuState *s) {
    SasVoice *v; uint32_t e = sas_voice_for(A0, A1, &v);
    if (e) return e;
    if (v->paused || !v->keyed) return SAS_ERROR_INVALID_STATE;
    v->keyed = v->waits = 0;
    if (v->on) sas_envelope_key_off(&v->envelope);
    return 0;
}

static uint32_t h_SasGetEnvelopeHeight(CpuState *s) {
    SasVoice *v; uint32_t e = sas_voice_for(A0, A1, &v);
    return e ? e : (uint32_t)v->env_level;
}

static uint32_t h_SasGetAllEnvelopeHeights(CpuState *s) {
    uint32_t e = sas_require_core(A0);
    if (e) return e;
    if (!A1 || !sr_guest_span_writable(A1, SAS_VOICES * 4u)) return SAS_ERROR_ADDRESS;
    for (int i = 0; i < SAS_VOICES; i++) MEM_W32(A1 + (uint32_t)i * 4u, (uint32_t)s_sasv[i].env_level);
    return 0;
}

/* __sceSasSetPause(core, voiceBits, pause) pauses (pause != 0) or resumes each voice whose bit is
 * set; __sceSasGetPauseFlag reads the paused voices back as a bit mask.  pspautotests
 * tests/audio/sascore/pause.expected (recorded on a PSP, rev ea71108f; corroborative, not measured
 * by this project): pause values 1, 2, -1 and 0x80000000 all pause, 0 resumes, either call twice
 * changes nothing, and a playing voice paused across a __sceSasCore keeps its envelope height.
 * A paused voice is not mixed: the mixer skips it (hrydgard/ppsspp
 * caa91b54b53585811b0fd84405ea04aec72a952b, Core/HLE/sceSas.cpp; PPSSPP-derived, not PSP-measured).
 * It also refuses __sceSasSetKeyOn, which keyon.expected records (h_SasSetKeyOn). */
static uint32_t h_SasGetPauseFlag(CpuState *s) {
    uint32_t e = sas_require_core(A0), m = 0;
    if (e) return e;
    for (int i = 0; i < s_sas_max_voices; i++) if (s_sasv[i].paused) m |= 1u << i;
    return m;
}

static uint32_t h_SasSetPause(CpuState *s) {
    uint32_t e = sas_require_core(A0);
    if (e) return e;
    for (int i = 0; i < s_sas_max_voices; i++)
        if (A1 & (1u << i)) {
            s_sasv[i].fades = A2 != 0 && (s_sasv[i].fades || !s_sasv[i].paused);
            s_sasv[i].paused = A2 != 0;
        }
    return 0;
}

/* The new grain is how many frames each __sceSasCore writes from the next one on, and the sound goes on without a gap:
 * PSP-measured with 64, 96 and 128 on a voice that sounds (PSP-SAS-014, sas-generators, the grain- cells). A run that was
 * not eligible has the first grain of a silent core still in the old length; that is open. That it takes the grains
 * __sceSasInit takes and refuses the others with the same code, leaving the grain as it was, is PPSSPP-derived, not
 * PSP-measured (hrydgard/ppsspp caa91b54b53585811b0fd84405ea04aec72a952b, Core/HLE/sceSas.cpp, sceSasSetGrain: "the same
 * bounds sceSasInit uses"). */
static uint32_t h_SasSetGrain(CpuState *s) {
    uint32_t e = sas_require_core(A0);
    int32_t grain = (int32_t)A1;
    if (e) return e;
    if (!sas_grain_valid(grain)) return SAS_ERROR_INVALID_GRAIN;
    s_sas_core.grain = grain; return 0;
}

static uint32_t h_SasGetGrain(CpuState *s) {
    uint32_t e = sas_require_core(A0);
    return e ? e : (uint32_t)s_sas_core.grain;
}

/* Any of the three effect setters below can complete an effect request (an effect type, the wet switch on and a
 * wet volume above 0). In four-channel output the game gets its effect sends as they are (#4575), as a PSP gives them
 * with an effect volume of 0 (outputmode.expected, mode 1): what it does above 0 is not measured. */
static void sas_report_missing_reverb(void) {
    const SasCoreState *core = &s_sas_core;
    if (s_sas_reverb_noted || !sas_four_channels() || core->effect_type == -1 || !core->effect_wet ||
        (core->effect_l == 0 && core->effect_r == 0)) return;
    s_sas_reverb_noted = 1;
    fputs("HLE: SAS_REVERB_UNMODELED: four-channel output gives the game its effect sends without reverb. What a PSP "
          "does there is not measured.\n", stderr);
}

static uint32_t h_SasSetOutputmode(CpuState *s) {
    uint32_t e = sas_require_core(A0);
    if (e) return e;
    if (A1 > 1u) return SAS_ERROR_INVALID_OUTPUT_MODE;   /* PSP-measured for 2 and -1 (PSP-SAS-008) */
    s_sas_core.output_mode = (int)A1;
    sas_report_missing_reverb();
    return 0;
}

static uint32_t h_SasGetOutputmode(CpuState *s) {
    uint32_t e = sas_require_core(A0);
    return e ? e : (uint32_t)s_sas_core.output_mode;
}

static uint32_t h_SasRevType(CpuState *s) {
    uint32_t e = sas_require_core(A0);
    int32_t type = (int32_t)A1;
    if (e) return e;
    if (type < -1 || type > 8) return SAS_ERROR_FX_TYPE;
    s_sas_core.effect_type = type; s_sas_core.effect_set = 1;
    memset(&s_sas_reverb, 0, sizeof(s_sas_reverb));   /* an effect that sounds ends, with the same type too */
    sas_report_missing_reverb();
    return 0;
}

/* Delay and feedback are 0 to 127: PSP-measured (PSP-SAS-008), 128, 129 and -1 are refused, the delay first. An echo that
 * sounds ends: PSP-measured for type 6 (PSP-SAS-013, sas-effect-param-later), and type 7 is the same echo. */
static uint32_t h_SasRevParam(CpuState *s) {
    uint32_t e = sas_require_core(A0);
    int32_t delay = (int32_t)A1, feedback = (int32_t)A2;
    if (e) return e;
    if (delay < 0 || delay > 127) return SAS_ERROR_FX_DELAY;
    if (feedback < 0 || feedback > 127) return SAS_ERROR_FX_FEEDBACK;
    s_sas_core.effect_delay = delay; s_sas_core.effect_feedback = feedback; s_sas_core.effect_set = 1;
    return 0;
}

static uint32_t h_SasRevEVOL(CpuState *s) {
    uint32_t e = sas_require_core(A0);
    int32_t l = (int32_t)A1, r = (int32_t)A2;
    if (e) return e;
    if (l < 0 || l > SAS_VOLUME_MAX || r < 0 || r > SAS_VOLUME_MAX) return SAS_ERROR_FX_VOLUME_VAL;
    s_sas_core.effect_l = l; s_sas_core.effect_r = r; s_sas_core.effect_set = 1;
    sas_report_missing_reverb();
    return 0;
}

static uint32_t h_SasRevVON(CpuState *s) {
    uint32_t e = sas_require_core(A0);
    if (e) return e;
    s_sas_core.effect_dry = A1 != 0; s_sas_core.effect_wet = A2 != 0; s_sas_core.effect_set = 1;
    sas_report_missing_reverb();
    return 0;
}

static uint32_t h_SasCore(CpuState *s) {
    uint32_t e = sas_require_core(A0);
    if (e) return e;
    e = sas_output_validate(A1, 0);
    if (e) return e;
    /* pspautotests intr/delays/delays.expected distinguishes a handler from a masked thread. */
    if (sched_servicing_interrupts()) return SCE_KERNEL_ERROR_ILLEGAL_CONTEXT;
    if (!sched_wait_permitted()) return SCE_KERNEL_ERROR_CAN_NOT_WAIT;
    sas_mix_stateful(A1, 0, SAS_VOLUME_MAX, SAS_VOLUME_MAX); return 0;
}

/* __sceSasCoreWithMix(core, inout, leftVol, rightVol): leftVol/rightVol scale the PCM the caller
 * left in inout, and the voices are added at their own volumes (#2135): inp * vol >> 12, then the
 * dry mix, then the s16 clamp, as in PPSSPP (hrydgard/ppsspp 0b30638e6571, Core/HW/SasAudio.cpp
 * WriteMixedOutput); here the product is 64-bit.
 * PSP-SAS-003 (one PSP-3000, system software 6.61, game context; docs/HARDWARE_ORACLE.md, #2807)
 * measures what PPSSPP does not check. With no voice keyed, (0x1000, 0x1000) returns 0 and leaves
 * the caller's PCM unchanged and (0x800, 0x800) returns 0 and halves it, while (0, -0x1000),
 * (0x2000, 0x3000) and (0x7fffffff, 0x80000000) return 0x80420018 and leave the buffer untouched.
 * In raw output mode (1, set at __sceSasInit), (0x1000, 0x1000) returns 0x80000004 and leaves the
 * buffer untouched. Of the four volume bounds that record isolates only the right side's lower one,
 * at (0, -0x1000); over and extreme are bad on both sides, and raw-unity uses good volumes.
 * This handler refuses a volume below 0 or above 0x1000 on either side with 0x80420018, and after
 * that raw mode with 0x80000004; both refusals come before any write and advance no voice. What
 * the record leaves open follows a later capture on the same console (2026-11-26, one boot, one
 * run of a sas-mix probe extension that is not in this tree yet: CAPTURED, not a manifest record;
 * docs/HARDWARE_ORACLE.md, "PSP-SAS-003 extension capture 2026-11-26"). There each bound alone is
 * refused: (-1, 0x1000), (0x1000, -1), (0x1001, 0x1000), (0x1000, 0x1001) and six more pairs with
 * one bad side return 0x80420018. The volume check answers before the raw-mode check: in raw mode
 * (0x2000, 0x3000) and (0, -0x1000) return 0x80420018, and (0x800, 0x800) and (0, 0) return
 * 0x80000004. Raw mode set by __sceSasSetOutputmode(1) is refused like raw mode set at init. A
 * refused call of either kind leaves a playing voice where it was, and an accepted one advances it
 * by one grain. Each side scales to floor(in * vol / 4096). Neither measured nor captured: the
 * order of these two checks against the core, address and dispatch checks.
 * The first refusal of each kind in a process is reported by name. */
static uint32_t h_SasCoreWithMix(CpuState *s) {
    uint32_t e = sas_require_core(A0);
    int32_t left_gain = (int32_t)A2, right_gain = (int32_t)A3;
    if (e) return e;
    e = sas_output_validate(A1, 1);
    if (e) return e;
    if (left_gain < 0 || left_gain > SAS_VOLUME_MAX || right_gain < 0 || right_gain > SAS_VOLUME_MAX) {
        if (!s_sas_withmix_gain_noted) {
            s_sas_withmix_gain_noted = 1;
            fprintf(stderr, "HLE: __sceSasCoreWithMix refuses volumes 0x%08x, 0x%08x with 0x%08x (each side "
                            "takes 0 to 0x1000, in raw output mode too): the grain is not mixed, the buffer "
                            "is left as it is and no voice advances (PSP-SAS-003 measures (0, -0x1000), "
                            "(0x2000, 0x3000) and (0x7fffffff, 0x80000000); each bound alone and the raw-mode "
                            "order are a 2026-11-26 PSP capture, CAPTURED, not a manifest record)\n",
                    (uint32_t)left_gain, (uint32_t)right_gain, SAS_ERROR_VOLUME_VAL);
        }
        return SAS_ERROR_VOLUME_VAL;
    }
    if (s_sas_core.output_mode) {
        if (!s_sas_withmix_raw_noted) {
            s_sas_withmix_raw_noted = 1;
            fprintf(stderr, "HLE: __sceSasCoreWithMix refuses raw output mode with 0x%08x (volumes 0x%08x, "
                            "0x%08x): the grain is not mixed, the buffer is left as it is and no voice "
                            "advances (PSP-SAS-003 measures this code at volumes 0x1000, 0x1000 with raw "
                            "mode set at __sceSasInit; (0x800, 0x800), (0, 0) and raw mode set by "
                            "__sceSasSetOutputmode are a 2026-11-26 PSP capture, CAPTURED, not a manifest "
                            "record)\n",
                    SAS_ERROR_WITHMIX_RAW_MODE, (uint32_t)left_gain, (uint32_t)right_gain);
        }
        return SAS_ERROR_WITHMIX_RAW_MODE;
    }
    if (!sched_wait_permitted()) return SCE_KERNEL_ERROR_CAN_NOT_WAIT;
    sas_mix_stateful(A1, 1, left_gain, right_gain); return 0;
}

/* PSP-SAS-004: a context can be bound more than once, a voice cannot. */
static uint32_t h_SasSetVoiceATRAC3(CpuState *s) {
    SasVoice *v; uint32_t e = sas_any_voice_for(A0, A1, &v);
    if (e) return e;
    if (v->type == SAS_VOICE_ATRAC3) return SAS_ERROR_ATRAC_BOUND;
    SasAtrac source;
    e = hle_atrac_sas_bind(&source, A2);
    if (e) return e;
    sas_voice_clear_source(v);
    v->type = SAS_VOICE_ATRAC3;
    v->atrac = source;
    return 0;
}

static uint32_t h_SasConcatenateATRAC3(CpuState *s) {
    SasVoice *v; uint32_t e = sas_any_voice_for(A0, A1, &v);
    if (e) return e;
    if (v->type != SAS_VOICE_ATRAC3) return SAS_ERROR_NO_ATRAC;
    return hle_atrac_sas_queue(&v->atrac, A2, A3);
}

static uint32_t h_SasUnsetATRAC3(CpuState *s) {
    SasVoice *v; uint32_t e = sas_any_voice_for(A0, A1, &v);
    if (e) return e;
    if (v->type != SAS_VOICE_ATRAC3) return SAS_ERROR_NO_ATRAC;
    sas_voice_clear_source(v);
    sas_voice_data_ended(v);
    return 0;
}

/* sceSasCore: stateful SAS registrations.  This helper is called outside the selftest
 * gate, exactly like the sceAtrac family, so the executable HLE harness dispatches the
 * same registrations the game does instead of carrying a second, drifting test mapping. */
void hle_register_sas_handlers(void) {
    sr_hle_register(0x68a46b95, "__sceSasGetEndFlag", h_SasGetEndFlag);
    sr_hle_register(0xa3589d81, "__sceSasCore", h_SasCore);
    sr_hle_register(0x50a14dfc, "__sceSasCoreWithMix", h_SasCoreWithMix);
    sr_hle_register(0x76f01aca, "__sceSasSetKeyOn", h_SasSetKeyOn);
    sr_hle_register(0xa0cf2fa4, "__sceSasSetKeyOff", h_SasSetKeyOff);
    sr_hle_register(0x42778a9f, "__sceSasInit", h_SasInit);
    sr_hle_register(0x99944089, "__sceSasSetVoice", h_SasSetVoice);
    sr_hle_register(0xad84d37f, "__sceSasSetPitch", h_SasSetPitch);
    sr_hle_register(0x440ca7d8, "__sceSasSetVolume", h_SasSetVolume);
    sr_hle_register(0x019b25eb, "__sceSasSetADSR", h_SasSetADSR);
    sr_hle_register(0x9ec3676a, "__sceSasSetADSRmode", h_SasSetADSRmode);
    sr_hle_register(0x33d4ab37, "__sceSasRevType", h_SasRevType);
    sr_hle_register(0x74ae582a, "__sceSasGetEnvelopeHeight", h_SasGetEnvelopeHeight);
    sr_hle_register(0x267a6dd2, "__sceSasRevParam", h_SasRevParam);
    sr_hle_register(0x2c8e6ab3, "__sceSasGetPauseFlag", h_SasGetPauseFlag);
    sr_hle_register(0x5f9529f6, "__sceSasSetSL", h_SasSetSL);
    sr_hle_register(0x787d04d5, "__sceSasSetPause", h_SasSetPause);
    sr_hle_register(0xb7660a23, "__sceSasSetNoise", h_SasSetNoise);
    sr_hle_register(0xcbcd4f79, "__sceSasSetSimpleADSR", h_SasSetSimpleADSR);
    sr_hle_register(0xd5a229c9, "__sceSasRevEVOL", h_SasRevEVOL);
    sr_hle_register(0xf983b186, "__sceSasRevVON", h_SasRevVON);
    sr_hle_register(0xe175ef66, "__sceSasGetOutputmode", h_SasGetOutputmode);
    sr_hle_register(0xe855bf76, "__sceSasSetOutputmode", h_SasSetOutputmode);
    sr_hle_register(0xd1e0a01e, "__sceSasSetGrain", h_SasSetGrain);
    sr_hle_register(0xbd11b7c2, "__sceSasGetGrain", h_SasGetGrain);
    sr_hle_register(0xd5ebbbcd, "__sceSasSetSteepWave", h_SasSetSteepWave);
    sr_hle_register(0xa232cbe6, "__sceSasSetTrianglarWave", h_SasSetTrianglarWave);
    sr_hle_register(0xe1cd9561, "__sceSasSetVoicePCM", h_SasSetVoicePCM);
    sr_hle_register(0x4aa9ead6, "__sceSasSetVoiceATRAC3", h_SasSetVoiceATRAC3);
    sr_hle_register(0x7497ea85, "__sceSasConcatenateATRAC3", h_SasConcatenateATRAC3);
    sr_hle_register(0xf6107f00, "__sceSasUnsetATRAC3", h_SasUnsetATRAC3);
    sr_hle_register(0x07f58c24, "__sceSasGetAllEnvelopeHeights", h_SasGetAllEnvelopeHeights);
}
