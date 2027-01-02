# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

FIXTURE_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
BUILD_DIR ?= build
TARGET = $(BUILD_DIR)/nakagawa_psp_oracle
OBJS = $(BUILD_DIR)/probe.o
PSP_EBOOT = $(BUILD_DIR)/EBOOT.PBP
PSP_EBOOT_SFO = $(BUILD_DIR)/PARAM.SFO

# Build one deterministic probe case at a time.  A physical session should
# rebuild with CASE=callback-notify-check, CASE=wait-cancel, or
# CASE=thread-lifecycle rather than mixing unrelated waits in one launch.  The
# Keep each Tier S/B launch isolated; an unexpected kernel response could
# terminate it before the complete record set is emitted.
CASE ?= smoke
# The hand-authored mutex imports are needed by mutex probes and cpu-timing's
# synchronization cells. Linking them into unrelated PRXs leaves PSP SDK
# import stubs out of order.
MUTEX_CASES = mutex-refer-unlocked mutex-timeout-quanta \
              mutex-priority-inheritance mutex-interrupt-context cpu-timing
ifneq ($(filter $(MUTEX_CASES),$(CASE)),)
OBJS += $(BUILD_DIR)/mutex_imports.o
endif

ifeq ($(CASE),smoke)
CASE_ID = 0
else ifeq ($(CASE),callback-notify-check)
CASE_ID = 1
else ifeq ($(CASE),wait-cancel)
CASE_ID = 2
else ifeq ($(CASE),thread-lifecycle)
CASE_ID = 3
else ifeq ($(CASE),thread-delete-lifecycle)
CASE_ID = 4
else ifeq ($(CASE),thread-delete-followup)
CASE_ID = 5
else ifeq ($(CASE),thread-delete-explicit)
CASE_ID = 6
else ifeq ($(CASE),thread-delete-boundary)
CASE_ID = 7
else ifeq ($(CASE),dma-concurrency)
CASE_ID = 8
else ifeq ($(CASE),dma-invalid-tail-memcpy-dst)
CASE_ID = 9
else ifeq ($(CASE),dma-invalid-tail-memcpy-src)
CASE_ID = 10
else ifeq ($(CASE),dma-invalid-tail-try-dst)
CASE_ID = 11
else ifeq ($(CASE),dma-invalid-tail-try-src)
CASE_ID = 12
else ifeq ($(CASE),dma-invalid-tail-s0)
CASE_ID = 60
else ifeq ($(CASE),display-mask-vcount)
CASE_ID = 13
else ifeq ($(CASE),display-mask-duty)
CASE_ID = 14
else ifeq ($(CASE),display-ge-mask)
CASE_ID = 15
else ifeq ($(CASE),display-wait-late)
CASE_ID = 16
else ifeq ($(CASE),display-wait-priority)
CASE_ID = 17
else ifeq ($(CASE),display-vblank-window)
CASE_ID = 18
else ifeq ($(CASE),mutex-refer-unlocked)
CASE_ID = 19
else ifeq ($(CASE),mutex-timeout-quanta)
CASE_ID = 20
else ifeq ($(CASE),mutex-priority-inheritance)
CASE_ID = 21
else ifeq ($(CASE),mutex-interrupt-context)
CASE_ID = 22
else ifeq ($(CASE),exception-a1)
CASE_ID = 23
else ifeq ($(CASE),exception-a2)
CASE_ID = 24
else ifeq ($(CASE),exception-a3)
CASE_ID = 25
else ifeq ($(CASE),exception-a3-mload)
CASE_ID = 29
else ifeq ($(CASE),exception-a3-mstore)
CASE_ID = 30
else ifeq ($(CASE),exception-a3-delayslot)
CASE_ID = 31
else ifeq ($(CASE),exception-a3-half-load)
CASE_ID = 32
else ifeq ($(CASE),exception-a3-half-store)
CASE_ID = 33
else ifeq ($(CASE),exception-a3-unaligned)
CASE_ID = 34
else ifeq ($(CASE),exception-a3-vfpu-lvs)
CASE_ID = 35
else ifeq ($(CASE),exception-a3-vfpu-lvq4)
CASE_ID = 36
else ifeq ($(CASE),exception-a3-vfpu-lvq8)
CASE_ID = 37
else ifeq ($(CASE),exception-a3-vfpu-svq4)
CASE_ID = 38
else ifeq ($(CASE),exception-a3-vfpu-aligned)
CASE_ID = 39
else ifeq ($(CASE),exception-a3-vfpu-svs)
CASE_ID = 40
else ifeq ($(CASE),exception-a3-vfpu-svq8)
CASE_ID = 41
else ifeq ($(CASE),exception-a3-vfpu-lvq-delay)
CASE_ID = 42
else ifeq ($(CASE),exception-a3-vfpu-lvl-odd)
CASE_ID = 43
else ifeq ($(CASE),exception-a3-fetch-zero)
CASE_ID = 132
else ifeq ($(CASE),exception-a3-fetch-08000000)
CASE_ID = 133
else ifeq ($(CASE),exception-a3-fetch-40000000)
CASE_ID = 134
else ifeq ($(CASE),kobj-b1)
CASE_ID = 26
else ifeq ($(CASE),wait-b2)
CASE_ID = 27
else ifeq ($(CASE),kernel-b3)
CASE_ID = 28
else ifeq ($(CASE),transport-write)
CASE_ID = 44
else ifeq ($(CASE),thread-exit-delete)
CASE_ID = 45
else ifeq ($(CASE),dmac-survey)
CASE_ID = 46
else ifeq ($(CASE),ctrl-clock)
CASE_ID = 47
else ifeq ($(CASE),fpu-vector)
CASE_ID = 48
else ifeq ($(CASE),teardown-test)
CASE_ID = 49
else ifeq ($(CASE),io-matrix)
CASE_ID = 50
else ifeq ($(CASE),audio-query)
CASE_ID = 51
else ifeq ($(CASE),cache-alias)
CASE_ID = 52
else ifeq ($(CASE),dma-size-matrix)
CASE_ID = 53
else ifeq ($(CASE),model-profile)
CASE_ID = 54
else ifeq ($(CASE),dma-size-matrix-cell)
CASE_ID = 55
else ifeq ($(CASE),mbx-delete-wait)
CASE_ID = 56
else ifeq ($(CASE),ge-nan)
CASE_ID = 57
else ifeq ($(CASE),dma-cells)
CASE_ID = 58
else ifeq ($(CASE),delay-zero)
CASE_ID = 59
else ifeq ($(CASE),kernel-alarm)
CASE_ID = 61
else ifeq ($(CASE),thread-scheduler)
CASE_ID = 62
else ifeq ($(CASE),wait-outcomes)
CASE_ID = 63
else ifeq ($(CASE),ge-break-continue)
CASE_ID = 64
# 78: #1374 GE sync results for unknown, completed and cancelled queue ids, poll and
# bounded blocking forms (probe.c, PSP-GE-SYNC-001).
else ifeq ($(CASE),ge-sync-ids)
CASE_ID = 78
# 181: GE SIGNAL handler behaviours 0x00-0x04 (callback, wait, pause, continue) and RJUMP/RCALL
# offset alignment, bounded per cell (probe.c, PSP-GE-SIGNAL-001).
else ifeq ($(CASE),ge-signal)
CASE_ID = 181
# 296: #2397, the cells of 181 that end, list calls inside a signal handler, SDK 2.00 programs (probe.c, run_ge_signal).
else ifeq ($(CASE),ge-signal-handlers)
CASE_ID = 296
else ifeq ($(CASE),refer-status-size)
CASE_ID = 65
else ifeq ($(CASE),registry-readonly)
CASE_ID = 66
else ifeq ($(CASE),kernel-misc)
CASE_ID = 67
else ifeq ($(CASE),sysclock-null)
CASE_ID = 195
# 214: #3429's NULL-output cells over more clocks (probe.c, run_sysclock_more).
else ifeq ($(CASE),sysclock-more)
CASE_ID = 214
# 237: WARNING: HANGS THE PSP at its ptr-both-null call (#3429, boot 292). It is refused below
# without SYSCLOCK_RISK_HANGS_PSP=1; never add it to a group of cases.
else ifeq ($(CASE),sysclock-risk)
CASE_ID = 237
# 238: #3363's Memory Stick size and free space (probe.c, run_ms_free), read-only.
else ifeq ($(CASE),ms-free)
CASE_ID = 238
else ifeq ($(CASE),vfpu-compare)
CASE_ID = 68
else ifeq ($(CASE),vfpu-transcendental-corpus)
CASE_ID = 71
# 90-103: the H-oracle HLE measurement families (probe_hle_measure.c). They are
# numbered apart from the sequential probe.c cases so that new sequential
# cases cannot collide with them; 97-103 are single-launch NOT_RUN cases.
else ifeq ($(CASE),hle-kernel-status)
CASE_ID = 90
else ifeq ($(CASE),hle-vtimer)
CASE_ID = 91
else ifeq ($(CASE),hle-power-clock)
CASE_ID = 92
else ifeq ($(CASE),hle-hprm)
CASE_ID = 93
# 213: #5678's calls that SDL and other PSPDEV libraries make: the remote's key and latches,
# scePowerTick, the Mt19937 pair and sceGeGetMtx (probe_hle_measure.c, PSP-HLE-HPRM-002).
else ifeq ($(CASE),hle-hprm-keys)
CASE_ID = 213
else ifeq ($(CASE),hle-ctrl-latch)
CASE_ID = 94
else ifeq ($(CASE),hle-sysparam)
CASE_ID = 95
else ifeq ($(CASE),hle-ge-edram)
CASE_ID = 96
else ifeq ($(CASE),hle-vtimer-unit)
CASE_ID = 97
else ifeq ($(CASE),hle-vtimer-errors)
CASE_ID = 98
else ifeq ($(CASE),hle-kernel-pool-bounds)
CASE_ID = 99
else ifeq ($(CASE),hle-power-float-v0)
CASE_ID = 100
else ifeq ($(CASE),hle-null-out-pointers)
CASE_ID = 101
else ifeq ($(CASE),hle-audio-src)
CASE_ID = 102
else ifeq ($(CASE),hle-timer-order)
CASE_ID = 103
else ifeq ($(CASE),hle-savedata-getsize)
CASE_ID = 104
else ifeq ($(CASE),hle-io-trunc)
CASE_ID = 105
# 180: savedata modes on a missing save, a directory without PARAM.SFO and a probe-made save.
else ifeq ($(CASE),hle-savedata-nodata)
CASE_ID = 180
# 140: #1386's utility dialog calls at NONE (no InitStart is imported).
else ifeq ($(CASE),hle-utility-none)
CASE_ID = 140
# 156: #341's standard handles, a write to each and a write after closing Stdout.
else ifeq ($(CASE),hle-std-handles)
CASE_ID = 156
# 167: #341's sceKernelSelfStopUnloadModule from a helper PRX the probe loads (case 172, the helper).
else ifeq ($(CASE),hle-self-stop-unload)
CASE_ID = 167
else ifeq ($(CASE),hle-self-stop-helper)
CASE_ID = 172
# 196: #3939's start, stop, unload and reload of modules with no start routine, loaded from host0
# (cases 197-199, the helpers, linked without crt0_prx).
else ifeq ($(CASE),hle-module-nostart)
CASE_ID = 196
else ifeq ($(CASE),hle-nostart-helper)
CASE_ID = 197
else ifeq ($(CASE),hle-stoponly-helper)
CASE_ID = 198
else ifeq ($(CASE),hle-nostart-lib-helper)
CASE_ID = 199
# 240-243: #6094's calls a tennis game makes and no PSP had answered for: 240 threads, exit callback,
# caches and libc clocks; 241 and 243 the module manager on a module of our own, which case 242 builds
# (probe_hle_nostart_helper.c) and both load from host0.
else ifeq ($(CASE),hle-thread-time-calls)
CASE_ID = 240
else ifeq ($(CASE),hle-module-calls)
CASE_ID = 241
else ifeq ($(CASE),hle-module-calls-helper)
CASE_ID = 242
else ifeq ($(CASE),hle-module-calls-edge)
CASE_ID = 243
# 244 and 245: 240 and 241 by a program that declares SDK 6.06 first, as a late game does.
else ifeq ($(CASE),hle-thread-time-calls-sdk6)
CASE_ID = 244
else ifeq ($(CASE),hle-module-calls-sdk6)
CASE_ID = 245
# 292: the helper of case 242 ends its own module while another thread of it is alive (#5656).
else ifeq ($(CASE),hle-module-self-live)
CASE_ID = 292
# 246: the same helper is unloaded with an alarm, a timer or a VBLANK handler armed (#5333).
else ifeq ($(CASE),hle-unload-armed)
CASE_ID = 246
# 247: the clock's callback list (#5334).
else ifeq ($(CASE),hle-rtc-callback)
CASE_ID = 247
# 159: #279's audio channel rest length at each blocking-output return (1024, 2048, 4096).
else ifeq ($(CASE),hle-audio-rest)
CASE_ID = 159
# 206: #2361's short-period audio: the rest at each blocking-output return on 256- and 768-frame
# stereo channels, the Output2 slot (256, 768) and the SRC channel (768 at 44100 Hz).
else ifeq ($(CASE),hle-audio-rest-short)
CASE_ID = 206
# 161: #1386's utility dialog status timing and wrong-state answers, in game context.
else ifeq ($(CASE),hle-utility-dialogs)
CASE_ID = 161
# 166: #1386's netconf and game sharing dialog cells of 161 only (no savedata, no gamedata install).
else ifeq ($(CASE),hle-utility-netconf-sharing)
CASE_ID = 166
# 189-191: #1386's attended dialog runs, one dialog type per launch, dismissed by a person.
else ifeq ($(CASE),hle-utility-attended-netconf)
CASE_ID = 189
else ifeq ($(CASE),hle-utility-attended-sharing)
CASE_ID = 190
else ifeq ($(CASE),hle-utility-attended-gamedata)
CASE_ID = 191
# 204: #4084's ad hoc control calls with the WLAN switch in the position the run finds it.
else ifeq ($(CASE),hle-adhocctl-switch)
CASE_ID = 204
# 207: #4740's lone-console ad hoc PDP sockets: arguments, loopback, receive buffer and lengths.
else ifeq ($(CASE),hle-adhoc-pdp)
CASE_ID = 207
# 162: #1380's flash0:/ms0:/disc0: seek cells and sceIoIoctl file commands (probe_hle_measure.c).
else ifeq ($(CASE),hle-io-seek)
CASE_ID = 162
# 186: #1380's remaining seek cells: flash0: SEEK_CUR and past-0x100000000 seeks, and ms0:
# open-flag and async-write cells on a probe-owned file (probe_hle_measure.c, PSP-HLE-IO-SEEK-002).
else ifeq ($(CASE),hle-io-seek-edges)
CASE_ID = 186
# 208: #2811's cells those two left open: ms0:/fatms0: open flags, seeks past 4 GiB off flash0:,
# flash0: async seeks and other fonts, ioctl forms (probe_hle_measure.c, PSP-HLE-IO-OPEN-001).
else ifeq ($(CASE),hle-io-open-cells)
CASE_ID = 208
# 212: #5619 to #5622's Memory Stick cells: renames, sceIoOpenAsync on a missing file, dates, modes,
# folder entries, sceIoChstat and ".." in paths (probe_hle_measure.c, PSP-HLE-IO-NAMES-001).
else ifeq ($(CASE),hle-io-names)
CASE_ID = 212
# 250: #6094's sceLibFont calls against a game's font library: the ordinary calls, limits and refusals
# (probe_hle_measure.c, PSP-HLE-FONT-CALLS-001).
# 251 HANGS THE PSP AND NEVER RUNS AGAIN (PSP-HLE-FONT-CALLS-002): it is not built, its number stays taken.
else ifeq ($(CASE),hle-font-calls)
CASE_ID = 250
else ifeq ($(CASE),hle-font-faults)
CASE_ID = 251
# 164: W-NET-1's nickname limit: owner_name key info and the system-parameter string length
# refusals, read-only (probe_hle_measure.c, PSP-HLE-NICKNAME-001).
else ifeq ($(CASE),hle-nickname-limit)
CASE_ID = 164
# 260: #6094's sceMpegInit and sceMpegFinish: twice, out of order, with a live handle and before the
# first Init (probe_hle_measure.c, PSP-HLE-MPEG-LIFECYCLE-001).
else ifeq ($(CASE),hle-mpeg-lifecycle)
CASE_ID = 260
# 261: #6094's scePsmfPlayer walk from Create to Delete, with the status after each call, over a movie
# the probe builds (probe_hle_measure.c, PSP-HLE-PSMF-PLAYER-001). SKIP rows where the console has no
# such library; PSMF_PLAYER_PATH and PSMF_LIB_PATH name the operator's own module files.
else ifeq ($(CASE),hle-psmf-player)
CASE_ID = 261
# 262: #302's YCbCr, colour conversion and decode-detail cells of case 151 on the project's own movie, with a
# fixed list of rows and one decode in mode 3 (probe_hle_measure.c, PSP-MPEG-YCBCR-001).
else ifeq ($(CASE),hle-mpeg-ycbcr)
CASE_ID = 262
else ifeq ($(CASE),hle-mpeg-feed)
CASE_ID = 263
# 305: #302's colour conversion of a whole picture into the three 16-bit pixel formats, on the set-up of 262
# (probe_hle_measure.c, PSP-MPEG-CSC16-001). Writes each destination to host0.
else ifeq ($(CASE),hle-mpeg-csc16)
CASE_ID = 305
# 301: #302's calls that no PSP had answered: PCM and data streams, skipping, flushes, the YCbCr copy and 16-bit
# pictures, on the same movie (probe_hle_measure.c, PSP-MPEG-REST-001).
else ifeq ($(CASE),hle-mpeg-rest)
CASE_ID = 301
# 230-232: #6094's user calls (probe_hle_measure.c): sceNet's address text and the ad hoc control
# library's Init, handlers and Term with no connection; small user calls; and the dialogs' refusals.
# 233: the HOME menu's language and button, set and put back.
else ifeq ($(CASE),hle-net-args)
CASE_ID = 230
else ifeq ($(CASE),hle-user-misc)
CASE_ID = 231
else ifeq ($(CASE),hle-utility-args)
CASE_ID = 232
else ifeq ($(CASE),hle-impose-language)
CASE_ID = 233
# 234: what the other dialogs answer while a savedata dialog that shows nothing is active.
else ifeq ($(CASE),hle-utility-busy)
CASE_ID = 234
# 236: kernel addresses of the probe's own memory for the libc clock calls (probe_hle_measure.c).
else ifeq ($(CASE),hle-libc-pointers)
CASE_ID = 236
# 291: a background read asked about again after its result was collected (#5868), and pool details (#2397).
else ifeq ($(CASE),hle-async-pools)
CASE_ID = 291
# 106-108: the HLE issue cells (probe_hle_issues.c). 106 is the #356 model-getter and
# #326 vrnd carry / vscmp batch; 107 the #325 interrupt and timer delivery cells; 108 the
# #326 VFPU form words (vh2f, vuc2i, vsocp, vwbn, vrndf1/2).
else ifeq ($(CASE),hle-issues-batch)
CASE_ID = 106
else ifeq ($(CASE),hle-intr-cells)
CASE_ID = 107
else ifeq ($(CASE),vfpu-forms)
CASE_ID = 108
# 109: the GE texture sample-point cells (probe_ge_sample.c, #282): which texel a
# through-mode triangle pair and sprite show, nearest and bilinear.
else ifeq ($(CASE),ge-sample)
CASE_ID = 109
# 123: the GE raster semantics corpus (probe_ge_sample.c, #343): blend, tests, texture
# functions and formats, wrap, coverage, framebuffer formats, dither, masks, logic, clear, fog.
else ifeq ($(CASE),ge-raster)
CASE_ID = 123
# 185: GE through-mode vertex z outside 0..65535, fractions, infinity and NaN: the depth
# word and whether colour is written (probe_ge_sample.c, PSP-GE-THROUGHZ-001).
else ifeq ($(CASE),ge-through-z)
CASE_ID = 185
# 126: the GE level-of-detail and mip cells (probe_ge_sample.c, #1373): constant, automatic
# and slope TEXLEVEL modes over a texture whose every level is one colour.
else ifeq ($(CASE),ge-mip)
CASE_ID = 126
# 139: the GE lighting cells (probe_ge_sample.c, #1732): the 8-bit specular and
# powered-diffuse colour per specular coefficient, one flat-shaded quad per pixel.
else ifeq ($(CASE),ge-light)
CASE_ID = 139
# 153: the GE overlap cells (probe_ge_sample.c, #2109): overlapping translucent layers in
# one PRIM and in one PRIM each, in 8888 and in 5650 with and without dithering.
else ifeq ($(CASE),ge-overlap)
CASE_ID = 153
# 154: the GE multi-CLUT mip cells (probe_ge_sample.c, #2031): which CLUT entry each mip
# level of an indexed texture reads, with TEXMODE bit 8 clear and set.
else ifeq ($(CASE),ge-clut-mip)
CASE_ID = 154
# 157: the GE weighted-vertex cells (probe_ge_sample.c, #343): weight formats, the weight
# count, the bone each slot selects and the weighted vertex layout.
else ifeq ($(CASE),ge-weight)
CASE_ID = 157
# 158: the GE render-to-texture cells (probe_ge_sample.c, #343): what a texture fetch
# reads of a framebuffer the GE just drew into, with and without TEXFLUSH and TEXSYNC.
else ifeq ($(CASE),ge-rtt)
CASE_ID = 158
else ifeq ($(CASE),solid-triangle-8888-v1)
CASE_ID = 193
# 187: #2193's raster bounds cells (probe_ge_sample.c, PSP-GE-RASTER-002): colour writes past
# the frame-buffer stride, depth writes past zbw, and a depth-only clear under a scissor.
else ifeq ($(CASE),ge-raster-bounds)
CASE_ID = 187
# 188: #343's depth rounding cells (probe_ge_sample.c, PSP-GE-RASTER-003): fractional
# through-mode and transform-mode depths read as colour through EQUAL and GREATER tests.
else ifeq ($(CASE),ge-depth-round)
CASE_ID = 188
# 270 to 274: #2808's exact pixel arithmetic (probe_ge_sample.c, PSP-GE-EXACT-001 to -005): every
# pair of 8-bit inputs of a blending, texture, filtering, dithering or fog rule in one cell.
else ifeq ($(CASE),ge-exact-blend)
CASE_ID = 270
else ifeq ($(CASE),ge-exact-texfunc)
CASE_ID = 271
else ifeq ($(CASE),ge-exact-filter)
CASE_ID = 272
else ifeq ($(CASE),ge-exact-target)
CASE_ID = 273
else ifeq ($(CASE),ge-exact-raster)
CASE_ID = 274
else ifeq ($(CASE),ge-exact-rest)
CASE_ID = 1272
# 289: how a colour and a texture in perspective step over a triangle (PSP-GE-EXACT-007, #6099).
else ifeq ($(CASE),ge-exact-steps)
CASE_ID = 289
# 290: strips after a state change, mirrored 2D pictures, sloped lines, clear mode (PSP-GE-EXACT-008).
else ifeq ($(CASE),ge-exact-prims)
CASE_ID = 290
# 294: where depth lies in VRAM beside each picture format, and what the GE reaches through the VRAM views (PSP-GE-DEPTHMAP-001).
else ifeq ($(CASE),ge-depth-views)
CASE_ID = 294
# 304: where a drawing region that does not start at 0 puts its pixels and their depth (PSP-GE-REGION-001).
else ifeq ($(CASE),ge-region)
CASE_ID = 304
# 311: drawing below the screen's last row (PSP-GE-TALL-001).
else ifeq ($(CASE),ge-tall)
CASE_ID = 311
# 192: #2193's depth bounds cells (probe_ge_sample.c, PSP-GE-RASTER-004): depth writes and the
# depth test at columns at or past zbw and a depth-only clear under a scissor, read as colour
# through depth tests at columns inside the depth buffer.
else ifeq ($(CASE),ge-depth-bounds)
CASE_ID = 192
# 201: #3578's GE block transfers through the swizzled VRAM mirrors (probe_ge_sample.c), game
# context only; each cell's window saved and restored, every 256-byte granule checksummed.
else ifeq ($(CASE),ge-transfer-mirror)
CASE_ID = 201
# 210: #2808's GE family cells (probe_ge_sample.c): culling, scissor, index buffers, vertex
# formats, swizzled, wide-index and DXT textures, the drawing area's edge and the depth planes.
else ifeq ($(CASE),ge-family)
CASE_ID = 210
# 215: what the family cells left open (probe_ge_sample.c): the row steps of long sloped lines, a
# drawing region that does not start at 0, flat triangles cut by the depth planes, PRIM type 7.
else ifeq ($(CASE),ge-family-edges)
CASE_ID = 215
# 217: how the corners of triangles and sprites are rounded to sixteenths of a pixel (probe_ge_sample.c).
else ifeq ($(CASE),ge-corner-grid)
CASE_ID = 217
# 280: #5676 and #3311's texture cache cells (probe_ge_sample.c): when a rewritten texture, palette
# or picture shows, in the same list and the next, and which texels stay old. Game context only.
else ifeq ($(CASE),ge-tex-cache)
CASE_ID = 280
# 275 to 279: the GE time of the classes ge-timing did not cover (probe_ge_sample.c,
# PSP-GE-TIME-001 to -005, #6092).
else ifeq ($(CASE),ge-time-vertex)
CASE_ID = 275
else ifeq ($(CASE),ge-time-through)
CASE_ID = 276
else ifeq ($(CASE),ge-time-texture)
CASE_ID = 277
else ifeq ($(CASE),ge-time-fill)
CASE_ID = 278
else ifeq ($(CASE),ge-time-misc)
CASE_ID = 279
else ifeq ($(CASE),ge-time-all)
CASE_ID = 1275
# 281: the same cache, its size and lines (probe_ge_sample.c, PSP-GE-TEXCACHE-002).
else ifeq ($(CASE),ge-tex-cache-2)
CASE_ID = 281
# 194: #3325's antialiased-line cells (probe_ge_aa_line.c, PSP-GE-AALINE-001): the coverage alpha
# of an antialiased line pixel and where an antialiased textured line takes its texel from.
else ifeq ($(CASE),ge-aa-line)
CASE_ID = 194
else ifeq ($(CASE),llsc-link)
CASE_ID = 69
else ifeq ($(CASE),fpu-cc)
CASE_ID = 70
else ifeq ($(CASE),registry-font)
CASE_ID = 72
else ifeq ($(CASE),font-files)
CASE_ID = 73
else ifeq ($(CASE),umd-io)
CASE_ID = 74
else ifeq ($(CASE),umd-raw-read)
CASE_ID = 77
else ifeq ($(CASE),font-list)
CASE_ID = 75
else ifeq ($(CASE),vram-mirror)
CASE_ID = 76
else ifeq ($(CASE),late-prx-target)
CASE_ID = 110
else ifeq ($(CASE),at3-decode)
CASE_ID = 111
else ifeq ($(CASE),at3-delay-sweep)
CASE_ID = 150
# #3703: synthetic non-silent AT3 tracks built in RAM, swept over fact delays (probe.c).
else ifeq ($(CASE),at3-synth-sweep)
CASE_ID = 177
else ifeq ($(CASE),mpeg-ycbcr)
CASE_ID = 151
else ifeq ($(CASE),fake-success)
CASE_ID = 112
else ifeq ($(CASE),font-userpgf)
CASE_ID = 113
else ifeq ($(CASE),ge-timing)
CASE_ID = 114
else ifeq ($(CASE),cpu-timing)
CASE_ID = 115
# 122: the #326 VFPU funnel add and average words (vfad, vavg; probe_hle_issues.c),
# measured as case 118 before dma-timing took that number.
else ifeq ($(CASE),vfpu-funnel)
CASE_ID = 122
# 125: the #326 VFPU sort words (vsrt1-vsrt4; probe_hle_issues.c), measured as case 120
# before intr-cause took that number.
else ifeq ($(CASE),vfpu-sort)
CASE_ID = 125
# 121: the #326 second VFPU forms batch (vrnds, wide vrndi/vrndf1/vrndf2, vf2h, vc2i;
# probe_hle_issues.c).
else ifeq ($(CASE),vfpu-forms2)
CASE_ID = 121
# 163: the #326 VFPU forms the runtime refuses as unmodeled (vcrs widths, vcmov imm3 7,
# mfvc/mtvc of control 255, rejected VFPU9 widths; probe_hle_issues.c). POWER RISK: a refused
# form may raise an exception that stops the launch.
else ifeq ($(CASE),vfpu-unmodeled)
CASE_ID = 163
# 165: #326 lv.q/sv.q with the write-back flag, in a probe-owned buffer (probe_hle_issues.c).
# POWER RISK: nothing catches an exception the flag may raise.
else ifeq ($(CASE),vfpu-quad-wb)
CASE_ID = 165
# 170: the #326 VFPU float/integer conversions (vf2iz/vf2in/vf2iu/vf2id, vi2f, vi2s/vi2us/vi2c/vi2uc;
# probe_hle_issues.c), register-only.
else ifeq ($(CASE),vfpu-convert)
CASE_ID = 170
# 169: the #326 VFPU condition codes and conditional moves (vcmp, vcmovt/vcmovf, mfvc/mtvc of
# VFPU_CC; probe_hle_issues.c). Owner present.
else ifeq ($(CASE),vfpu-cc-cmov)
CASE_ID = 169
# 171: the #326 vus2i/vs2i double-width unpack, vsgn and vflush cells (probe_hle_issues.c),
# register-only.
else ifeq ($(CASE),vfpu-vus2i)
CASE_ID = 171
# 168: the #326 basic VFPU arithmetic forms (vadd/vsub/vmul/vmin/vmax .s-.q, vscl, vdiv.s, vneg/vabs/
# vmov/vzero/vone/vidt; probe_hle_issues.c). POWER RISK: vidt.s is not an assembler form and may
# raise a reserved-instruction exception; it runs last.
else ifeq ($(CASE),vfpu-basic-arith)
CASE_ID = 168
# 173: the #326 wide dot-product and matrix VFPU forms (vdot, vhdp, vcrsp, vqmul, vtfm, vhtfm, vmmul, vmscl,
# vmzero/vmidt/vmone/vmmov, vrot; probe_hle_issues.c), register-only.
else ifeq ($(CASE),vfpu-wide-dot-matrix)
CASE_ID = 173
# 174: #326 mtv.s/mfv.s word round trip through two VFPU registers (probe_hle_issues.c); register-only.
else ifeq ($(CASE),vfpu-mfv-mtv)
CASE_ID = 174
# 175: #326 vcst.s/vcst.q for indices 0-31 (probe_hle_issues.c); register-only. POWER RISK: the
# reserved indices 20-31 may raise an exception; they run last.
else ifeq ($(CASE),vfpu-constants)
CASE_ID = 175
# 176: the #326 rounding separation of vdot.q, vmscl.q, vmul.s, vadd.s and vsub.s (probe_hle_issues.c),
# register-only.
else ifeq ($(CASE),vfpu-round-sep)
CASE_ID = 176
# 182: the #326 VFPU prefix state (non-identity vpfxs/vpfxt/vpfxd, prefix lifetime, vfim.s/viim.s;
# probe_hle_issues.c), register-only.
else ifeq ($(CASE),vfpu-prefix-state)
CASE_ID = 182
# 183: the #326 wider VFPU forms (vdiv, vsin/vcos/vrcp/vrsq/vsqrt/vocp, the .p/.t dot and matrix
# forms, vidt into every column and row register; probe_hle_issues.c), register-only.
else ifeq ($(CASE),vfpu-wider-ops)
CASE_ID = 183
# 184: the #326 vus2i/vs2i words at the reserved widths .t and .q (probe_hle_issues.c), hand-encoded,
# register-only. POWER RISK: reserved encodings; owner present. Run it last, in its own launch.
else ifeq ($(CASE),vfpu-reserved-widths)
CASE_ID = 184
# 293: the #326 VFPU forms that case 182 left out, each under vpfxs, vpfxt and vpfxd
# (probe_hle_issues.c), register-only.
else ifeq ($(CASE),vfpu-prefix-forms)
CASE_ID = 293
# 298: the other widths of those forms, and two forms written over an operand (probe_hle_issues.c),
# register-only.
else ifeq ($(CASE),vfpu-prefix-widths)
CASE_ID = 298
# 303: what those two left open: vcmp, lanes from outside the width, scalars in rows 1 to 3, forms of
# several steps over an operand, vsbz.s and vlgb.s (probe_hle_issues.c), register-only.
else ifeq ($(CASE),vfpu-prefix-rest)
CASE_ID = 303
else ifeq ($(CASE),vfpu-overlap)
CASE_ID = 309
else ifeq ($(CASE),thread-k0-block)
CASE_ID = 116
else ifeq ($(CASE),sas-init)
CASE_ID = 117
# 152: the #1296 SimpleADSR envelope heights per grain (probe.c, run_sas_adsr).
else ifeq ($(CASE),sas-adsr)
CASE_ID = 152
# 155: the #2135/#2054 SAS volume, WithMix and pitch cells (probe.c, run_sas_mix).
else ifeq ($(CASE),sas-mix)
CASE_ID = 155
# 218: #5651, a SAS voice whose sound is set while its key is down (probe.c, run_sas_key).
else ifeq ($(CASE),sas-key)
CASE_ID = 218
# 219: #5651, what comes after a VAG set over a playing VAG (probe.c, run_sas_next).
else ifeq ($(CASE),sas-next)
CASE_ID = 219
# 220: #5651, a key-off on a voice that is off, released, paused or without a sound (probe.c, run_sas_off).
else ifeq ($(CASE),sas-off)
CASE_ID = 220
# 221: #6094, #5864, SAS noise, pitch limits, pause, effects and argument limits (probe.c, run_sas_rest).
else ifeq ($(CASE),sas-rest)
CASE_ID = 221
# 222: #6094, the sceAtrac calls a game streams and loops with (probe.c, run_at3_calls).
else ifeq ($(CASE),at3-calls)
CASE_ID = 222
# 295: #5634, #5685, where a track starts and loops for each shape of its fact chunk (probe.c, run_at3_starts).
else ifeq ($(CASE),at3-starts)
CASE_ID = 295
# 297: #5930, #5634, tracks with a wrong size, a cut header or a frame without sound units (probe.c, run_at3_refusals).
else ifeq ($(CASE),at3-refusals)
CASE_ID = 297
# 223: #6094, format, volume and length changes of a regular audio channel (probe.c, run_audio_chan).
else ifeq ($(CASE),audio-chan)
CASE_ID = 223
# 300: #2807, the outputs, reservations and one-shot sounds that audio-chan left out (probe.c, run_audio_calls).
else ifeq ($(CASE),audio-calls)
CASE_ID = 300
# 224 and 225: #3413, #5864, the samples of the SAS effects and their settings, and the noise clock (probe.c,
# run_sas_rev).
else ifeq ($(CASE),sas-rev)
CASE_ID = 224
else ifeq ($(CASE),sas-rev-set)
CASE_ID = 225
# 226: #1296, #5653, one SAS voice sample by sample (probe.c, run_sas_rev).
else ifeq ($(CASE),sas-voice)
CASE_ID = 226
# 302: #3413, the SAS effect after each of its calls (probe.c, run_sas_rev).
else ifeq ($(CASE),sas-effect)
CASE_ID = 302
# 235: #6094, when the SAS end flags change (probe.c, run_sas_end).
else ifeq ($(CASE),sas-end)
CASE_ID = 235
# 227: #322's ATRAC3 voices in SAS over synthetic frames (probe.c, run_sas_atrac3).
else ifeq ($(CASE),sas-atrac3)
CASE_ID = 227
# 160: the #286 Media Engine boundary words: sceVideocodec, sceMpegbase and sceAudiocodec
# CheckNeedMem on synthetic input (probe.c, run_vcodec_words).
else ifeq ($(CASE),vcodec-words)
CASE_ID = 160
# 118: the #303 DMAC transfer-time and busy-channel cells (probe_dmac_timing.c).
else ifeq ($(CASE),dma-timing)
CASE_ID = 118
# 211: #303 again (probe_dmac_timing.c): DMAC times up to 8 MiB at both bus clocks, main RAM.
else ifeq ($(CASE),dma-timing-large)
CASE_ID = 211
# 138: the #303/#1380 memory-edge cells and the placement fixture mem_edge.h (probe_memory_edge.c).
else ifeq ($(CASE),memory-edge)
CASE_ID = 138
# 119: the #312 real-PSP instruction trace (probe_insn_trace.c, insn_trace_tramp.S).
else ifeq ($(CASE),insn-trace)
CASE_ID = 119
# 135: #312's standalone delay-slot exception fixture; the frame is captured from exprint.
else ifeq ($(CASE),insn-trace-exception)
CASE_ID = 135
# 120: the #325 COP0 interrupt state (probe_hle_issues.c): Cause, Status, Count and the
# interrupt-enable word read in kernel mode across a suspended VBLANK.
else ifeq ($(CASE),intr-cause)
CASE_ID = 120
# 209: #3915's CPU edges (probe_hle_issues.c): div/divu, ll/sc across events, mtic, Count rate
# and sceRegCloseRegistry on a closed or forged handle.
else ifeq ($(CASE),cpu-edges)
CASE_ID = 209
# 216: #325's two interrupt sources at once (probe_hle_issues.c): the order after a masked window,
# a rescheduling alarm that fell behind, and an interrupt that comes due inside a handler.
else ifeq ($(CASE),hle-intr-order)
CASE_ID = 216
# 285 and 286: #6092's costs in CPU cycles at 222 and 333 MHz (probe_hle_issues.c): memory, latencies
# and VFPU operations; then thread switches, a thread's life and real delays.
else ifeq ($(CASE),cpu-costs)
CASE_ID = 285
else ifeq ($(CASE),thread-costs)
CASE_ID = 286
# The scratchpad's costs, in a launch of their own: direct access to it is not measured yet.
else ifeq ($(CASE),scratch-costs)
CASE_ID = 287
# How long the other ways to wait really take, and a semaphore wait without a limit (#6092).
else ifeq ($(CASE),wait-kinds)
CASE_ID = 288
# What each instruction costs, from loops that last one reading of system time (#6092).
else ifeq ($(CASE),cpu-loops)
CASE_ID = 248
# How long the Memory Stick and the flash take to answer (#6092).
else ifeq ($(CASE),io-times)
CASE_ID = 299
# 124: the module_start thread cell (probe_module_start.c): does the kernel delete the thread
# that ran module_start, and free its stack, once module_start returns.
else ifeq ($(CASE),module-start)
CASE_ID = 124
# 127: the v0.0.2 kernel semantics cells (probe_kernel_semantics.c): VBLANK sub-interrupt order,
# controller sampling, volatile-lock types, Memory Stick exclusive create and 64-bit seeks,
# WLAN state.
else ifeq ($(CASE),kernel-semantics)
CASE_ID = 127
# 136: #1380's Memory Stick open-without-create, negative-seek and past-end write/read cells
# (probe_kernel_semantics.c, its own probe-owned directory).
else ifeq ($(CASE),io-seek-eof)
CASE_ID = 136
# 137: #1380's UMD cells: seeks and reads past the end of disc0: files and the raw umd0:
# device, read-only (probe_kernel_semantics.c).
else ifeq ($(CASE),io-umd-eof)
CASE_ID = 137
# 141: #2640's safe-scalar cells (probe_kernel_semantics.c): RTC edge dates, the thread-list
# classes 9 and 10, and where a TLS pool lies with and without attribute 0x4000. No device,
# dialog, GE or radio call and no handler.
else ifeq ($(CASE),safe-scalar)
CASE_ID = 141
else ifeq ($(CASE),rtc-zero)
CASE_ID = 313
# 348: #6328, #1986: sceVaudio, sceNp, scePauth and sceUsb, the calls at which four games stop
# (probe_hle_measure.c, PSP-HLE-FIRST-CALLS-001).
else ifeq ($(CASE),hle-first-calls)
CASE_ID = 348
# 349: #5679, #4323: how sceNet, sceNetInet, sceNetResolver and sceNetApctl end, in the right and the wrong order, and
# the unload of their modules while they run (probe_hle_measure.c, PSP-HLE-NET-TEARDOWN-001).
else ifeq ($(CASE),hle-net-teardown)
CASE_ID = 349
# 350: #6331, #6326: what sceIoGetstat and sceIoDread write for a game disc, path forms, seeks and the UMD callback. It
# needs a game disc in the drive (probe_hle_measure.c, PSP-HLE-DISC-STAT-001).
else ifeq ($(CASE),hle-disc-stat)
CASE_ID = 350
# 351: #286, #2807: the parameter words that sceAudiocodec takes, and sceMp3 over whole songs, with times and wrong calls
# (probe_hle_measure.c, PSP-HLE-SOUND-CODECS-001).
else ifeq ($(CASE),hle-sound-codecs)
CASE_ID = 351
# 352: #302, #286, #6301: movie pictures of other sizes, where sceMpegAvcCsc reads them, mode 2 buffers, a feed that ends early,
# and what the movie calls cost (probe_hle_measure.c, PSP-HLE-MPEG-SIZES-001).
else ifeq ($(CASE),hle-mpeg-sizes)
CASE_ID = 352
# 353: #1386, #3511, #6398: the savedata utility's answers to bad sizes, empty names and damaged files, GETSIZE for a save that
# exists, LIST's patterns, and how long each step lasts (probe_hle_measure.c, PSP-HLE-SAVEDATA-CODES-001).
else ifeq ($(CASE),hle-savedata-codes)
CASE_ID = 353
else ifeq ($(CASE),hle-mpeg-atrac)
CASE_ID = 310
else ifeq ($(CASE),hle-printf)
CASE_ID = 314
else ifeq ($(CASE),hle-callback-nids)
CASE_ID = 315
else ifeq ($(CASE),sas-grain-step)
CASE_ID = 316
else ifeq ($(CASE),hle-mpeg-size)
CASE_ID = 317
else ifeq ($(CASE),hle-atrac-end)
CASE_ID = 318
else ifeq ($(CASE),hle-icache)
CASE_ID = 319
else ifeq ($(CASE),hle-icache-range)
CASE_ID = 320
else ifeq ($(CASE),hle-loadexec)
CASE_ID = 321
else ifeq ($(CASE),hle-module-id)
CASE_ID = 322
else ifeq ($(CASE),hle-mpeg-restart)
CASE_ID = 323
else ifeq ($(CASE),hle-mpeg-unreg)
CASE_ID = 324
else ifeq ($(CASE),hle-printf-null)
CASE_ID = 325
else ifeq ($(CASE),hle-printf-bad)
CASE_ID = 326
else ifeq ($(CASE),hle-kprintf-null)
CASE_ID = 327
else ifeq ($(CASE),hle-kprintf-bad)
CASE_ID = 328
else ifeq ($(CASE),hle-mpeg-size-header)
CASE_ID = 329
else ifeq ($(CASE),hle-mpeg-size-out)
CASE_ID = 330
else ifeq ($(CASE),hle-icache-null)
CASE_ID = 331
else ifeq ($(CASE),hle-icache-odd)
CASE_ID = 332
else ifeq ($(CASE),hle-icache-end)
CASE_ID = 333
else ifeq ($(CASE),hle-loadexec-null)
CASE_ID = 334
else ifeq ($(CASE),hle-loadexec-size)
CASE_ID = 335
# 200: #3908's partition placement cells (probe_kernel_semantics.c): where Low, High,
# LowAligned and HighAligned blocks land in the user partition, and the refused alignments.
else ifeq ($(CASE),partition-place)
CASE_ID = 200
# 202: the follow-up to #3908 (probe_kernel_semantics.c): which free range Low, High, LowAligned
# and HighAligned blocks take when the user partition's free memory is fragmented.
else ifeq ($(CASE),partition-frag)
CASE_ID = 202
# 203: the High and HighAligned rows partition-frag could not make, sized from the free layout
# the probe reads first (probe_kernel_semantics.c).
else ifeq ($(CASE),partition-high-frag)
CASE_ID = 203
# 128: #1375 P1 plus non-invoking P2 registrations; 129/130 are separately guarded NULL invokes.
else ifeq ($(CASE),null-code-registration)
CASE_ID = 128
else ifeq ($(CASE),null-thread-invocation)
CASE_ID = 129
else ifeq ($(CASE),null-callback-invocation)
CASE_ID = 130
else
$(error unsupported CASE=$(CASE); see tests/fixtures/psp_oracle/README.md for the supported case names)
endif

CFLAGS = -O2 -G0 -Wall -Wextra -std=c11 -DPSP_ORACLE_CASE=$(CASE_ID)
ifeq ($(CASE),hle-stoponly-helper)
CFLAGS += -DNK_HELPER_WITH_STOP=1
else ifeq ($(CASE),hle-nostart-lib-helper)
CFLAGS += -DNK_HELPER_LIBRARY=1
else ifeq ($(CASE),hle-module-calls-helper)
CFLAGS += -DNK_HELPER_MODULE_CALLS=1
endif
# These carry an import block in their C source or in probe_hle_harness.h, which includes the SDK's pspimport.s.
ifneq ($(filter ge-signal-handlers hle-module-calls hle-module-calls-edge hle-module-calls-helper hle-module-calls-sdk6 hle-module-self-live hle-rtc-callback hle-thread-time-calls-sdk6 hle-unload-armed,$(CASE)),)
CFLAGS += -Wa,-I$(shell psp-config --pspsdk-path)/include
endif
ifeq ($(CASE),sysclock-risk)
ifneq ($(SYSCLOCK_RISK_HANGS_PSP),1)
$(error CASE=sysclock-risk hangs the PSP (issue 3429, boot 292); its other results are measured. To build it anyway, set SYSCLOCK_RISK_HANGS_PSP=1)
endif
endif
ifeq ($(CASE),dma-size-matrix-cell)
ifeq ($(strip $(DMAC_SIZE_REQUEST)),)
$(error CASE=dma-size-matrix-cell requires DMAC_SIZE_REQUEST=<supported size>)
endif
endif
ifneq ($(filter dma-size-matrix dma-size-matrix-cell,$(CASE)),)
ifneq ($(strip $(DMAC_SIZE_REQUEST)),)
CFLAGS += -DDMAC_SIZE_REQUEST=$(DMAC_SIZE_REQUEST)
endif
endif

# Cases 23-28 and 31-43 are standalone probes, each in its own source file, that
# record the build commit in their output. The exception probes raise exactly
# one exception and never return, except exception-a3-unaligned,
# exception-a3-vfpu-aligned and exception-a3-vfpu-lvl-odd which are the negative
# controls that return and write a results file; the kernel-object
# probes use their own complete ThreadManForUser import block
# (threadman_user_imports.S). CASE_IDs 29/30 are reserved for open PR #244
# (exception-a3-mload/mstore) so a future merge cannot collide.
PROBE_BUILD_COMMIT ?= $(shell git rev-parse --short HEAD)
# The main probe emits this full object id in source_commit for host comparison.
# Refuse an unknown, overridden, or dirty source tree instead of producing a
# PRX that claims to represent a commit it does not contain.
PROBE_BUILD_COMMIT_FULL ?= $(shell git rev-parse --verify HEAD 2>/dev/null)
PROBE_BUILD_COMMIT_HEAD := $(shell git rev-parse --verify HEAD 2>/dev/null)
PROBE_BUILD_TREE_STATUS := $(shell git status --porcelain --untracked-files=normal 2>/dev/null || echo __GIT_STATUS_UNAVAILABLE__)
ifeq ($(strip $(PROBE_BUILD_COMMIT_FULL)),)
$(error PROBE_BUILD_COMMIT could not be determined; refusing probe build)
endif
ifneq ($(PROBE_BUILD_COMMIT_FULL),$(PROBE_BUILD_COMMIT_HEAD))
$(error PROBE_BUILD_COMMIT must match the clean checkout HEAD)
endif
ifneq ($(filter __GIT_STATUS_UNAVAILABLE__,$(PROBE_BUILD_TREE_STATUS)),)
$(error source tree status could not be determined; refusing probe build)
endif
ifneq ($(strip $(PROBE_BUILD_TREE_STATUS)),)
$(error source tree is dirty; refusing to embed PROBE_BUILD_COMMIT)
endif
$(shell mkdir -p "$(BUILD_DIR)")
CFLAGS += -DPROBE_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT_FULL)\"
ifeq ($(CASE),exception-a1)
TARGET = $(BUILD_DIR)/psp_a1
OBJS = $(BUILD_DIR)/probe_exception_a1.o
CFLAGS += -DA1_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT)\"
else ifeq ($(CASE),exception-a2)
TARGET = $(BUILD_DIR)/psp_a2
OBJS = $(BUILD_DIR)/probe_exception_a2.o
CFLAGS += -DA2_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT)\"
else ifeq ($(CASE),exception-a3)
TARGET = $(BUILD_DIR)/psp_a3
OBJS = $(BUILD_DIR)/probe_exception_a3.o
CFLAGS += -DA3_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT)\"
else ifeq ($(CASE),exception-a3-mload)
TARGET = $(BUILD_DIR)/psp_a3_mload
OBJS = $(BUILD_DIR)/probe_exception_a3.o
CFLAGS += -DA3_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT)\" -DA3_CASE=2
else ifeq ($(CASE),exception-a3-mstore)
TARGET = $(BUILD_DIR)/psp_a3_mstore
OBJS = $(BUILD_DIR)/probe_exception_a3.o
CFLAGS += -DA3_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT)\" -DA3_CASE=3
else ifeq ($(CASE),exception-a3-delayslot)
TARGET = $(BUILD_DIR)/psp_a3_delayslot
OBJS = $(BUILD_DIR)/probe_exception_a3.o
CFLAGS += -DA3_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT)\" -DA3_CASE=4
else ifeq ($(CASE),exception-a3-half-load)
TARGET = $(BUILD_DIR)/psp_a3_half_load
OBJS = $(BUILD_DIR)/probe_exception_a3.o
CFLAGS += -DA3_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT)\" -DA3_CASE=5
else ifeq ($(CASE),exception-a3-half-store)
TARGET = $(BUILD_DIR)/psp_a3_half_store
OBJS = $(BUILD_DIR)/probe_exception_a3.o
CFLAGS += -DA3_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT)\" -DA3_CASE=6
else ifeq ($(CASE),exception-a3-unaligned)
TARGET = $(BUILD_DIR)/psp_a3_unaligned
OBJS = $(BUILD_DIR)/probe_exception_a3.o
CFLAGS += -DA3_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT)\" -DA3_CASE=7
else ifeq ($(CASE),exception-a3-vfpu-lvs)
TARGET = $(BUILD_DIR)/psp_a3_vfpu_lvs
OBJS = $(BUILD_DIR)/probe_exception_a3.o
CFLAGS += -DA3_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT)\" -DA3_CASE=8
else ifeq ($(CASE),exception-a3-vfpu-lvq4)
TARGET = $(BUILD_DIR)/psp_a3_vfpu_lvq4
OBJS = $(BUILD_DIR)/probe_exception_a3.o
CFLAGS += -DA3_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT)\" -DA3_CASE=9
else ifeq ($(CASE),exception-a3-vfpu-lvq8)
TARGET = $(BUILD_DIR)/psp_a3_vfpu_lvq8
OBJS = $(BUILD_DIR)/probe_exception_a3.o
CFLAGS += -DA3_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT)\" -DA3_CASE=10
else ifeq ($(CASE),exception-a3-vfpu-svq4)
TARGET = $(BUILD_DIR)/psp_a3_vfpu_svq4
OBJS = $(BUILD_DIR)/probe_exception_a3.o
CFLAGS += -DA3_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT)\" -DA3_CASE=11
else ifeq ($(CASE),exception-a3-vfpu-aligned)
TARGET = $(BUILD_DIR)/psp_a3_vfpu_aligned
OBJS = $(BUILD_DIR)/probe_exception_a3.o
CFLAGS += -DA3_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT)\" -DA3_CASE=12
else ifeq ($(CASE),exception-a3-vfpu-svs)
TARGET = $(BUILD_DIR)/psp_a3_vfpu_svs
OBJS = $(BUILD_DIR)/probe_exception_a3.o
CFLAGS += -DA3_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT)\" -DA3_CASE=13
else ifeq ($(CASE),exception-a3-vfpu-svq8)
TARGET = $(BUILD_DIR)/psp_a3_vfpu_svq8
OBJS = $(BUILD_DIR)/probe_exception_a3.o
CFLAGS += -DA3_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT)\" -DA3_CASE=14
else ifeq ($(CASE),exception-a3-vfpu-lvq-delay)
TARGET = $(BUILD_DIR)/psp_a3_vfpu_lvq_delay
OBJS = $(BUILD_DIR)/probe_exception_a3.o
CFLAGS += -DA3_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT)\" -DA3_CASE=15
else ifeq ($(CASE),exception-a3-vfpu-lvl-odd)
TARGET = $(BUILD_DIR)/psp_a3_vfpu_lvl_odd
OBJS = $(BUILD_DIR)/probe_exception_a3.o
CFLAGS += -DA3_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT)\" -DA3_CASE=16
else ifeq ($(CASE),exception-a3-fetch-zero)
TARGET = $(BUILD_DIR)/psp_a3_fetch_zero
OBJS = $(BUILD_DIR)/probe_exception_a3.o
CFLAGS += -DA3_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT_FULL)\" -DA3_CASE=17
else ifeq ($(CASE),exception-a3-fetch-08000000)
TARGET = $(BUILD_DIR)/psp_a3_fetch_08000000
OBJS = $(BUILD_DIR)/probe_exception_a3.o
CFLAGS += -DA3_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT_FULL)\" -DA3_CASE=18
else ifeq ($(CASE),exception-a3-fetch-40000000)
TARGET = $(BUILD_DIR)/psp_a3_fetch_40000000
OBJS = $(BUILD_DIR)/probe_exception_a3.o
CFLAGS += -DA3_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT_FULL)\" -DA3_CASE=19
else ifeq ($(CASE),kobj-b1)
TARGET = $(BUILD_DIR)/psp_b1
OBJS = $(BUILD_DIR)/psp_b1.o $(BUILD_DIR)/threadman_user_imports.o
CFLAGS += -DB1_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT)\"
else ifeq ($(CASE),wait-b2)
TARGET = $(BUILD_DIR)/psp_b2
OBJS = $(BUILD_DIR)/psp_b2.o $(BUILD_DIR)/threadman_user_imports.o
CFLAGS += -DB2_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT)\"
else ifeq ($(CASE),kernel-b3)
TARGET = $(BUILD_DIR)/psp_b3
OBJS = $(BUILD_DIR)/psp_b3.o $(BUILD_DIR)/threadman_user_imports.o
CFLAGS += -DB3_BUILD_COMMIT=\"$(PROBE_BUILD_COMMIT)\"
# HLE measurement families (hle-*): one PRX per family, all in
# probe_hle_measure.c. Each links the complete ThreadManForUser block (module
# lifecycle, and the ReferSystemStatus / VTimer / FPL NIDs) plus only its own
# library block, so every PRX's import table is exactly its family's.
else ifeq ($(CASE),hle-kernel-status)
TARGET = $(BUILD_DIR)/hle_kernel_status
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-vtimer)
TARGET = $(BUILD_DIR)/hle_vtimer
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-power-clock)
TARGET = $(BUILD_DIR)/hle_power_clock
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_power_imports.o
else ifeq ($(CASE),hle-hprm)
TARGET = $(BUILD_DIR)/hle_hprm
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_hprm_imports.o
else ifeq ($(CASE),hle-hprm-keys)
TARGET = $(BUILD_DIR)/hle_hprm_keys
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_hprm_imports.o
else ifeq ($(CASE),hle-ctrl-latch)
TARGET = $(BUILD_DIR)/hle_ctrl_latch
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_ctrl_imports.o
else ifeq ($(CASE),hle-sysparam)
TARGET = $(BUILD_DIR)/hle_sysparam
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_utility_imports.o
else ifeq ($(CASE),hle-ge-edram)
TARGET = $(BUILD_DIR)/hle_ge_edram
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_ge_imports.o
else ifeq ($(CASE),hle-vtimer-unit)
TARGET = $(BUILD_DIR)/hle_vtimer_unit
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-vtimer-errors)
TARGET = $(BUILD_DIR)/hle_vtimer_errors
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-kernel-pool-bounds)
TARGET = $(BUILD_DIR)/hle_kernel_pool_bounds
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-power-float-v0)
TARGET = $(BUILD_DIR)/hle_power_float_v0
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_power_imports.o
else ifeq ($(CASE),hle-null-out-pointers)
TARGET = $(BUILD_DIR)/hle_null_out_pointers
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-audio-src)
TARGET = $(BUILD_DIR)/hle_audio_src
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-timer-order)
TARGET = $(BUILD_DIR)/hle_timer_order
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-savedata-getsize)
TARGET = $(BUILD_DIR)/hle_savedata_getsize
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_utility_imports.o
else ifeq ($(CASE),hle-io-trunc)
TARGET = $(BUILD_DIR)/hle_io_trunc
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_utility_imports.o
else ifeq ($(CASE),hle-savedata-nodata)
TARGET = $(BUILD_DIR)/hle_savedata_nodata
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_utility_imports.o
else ifneq ($(filter 310 314 315 316 317 318 319 320 321 322 323 324 325 326 327 328 329 330 331 332 333 334 335,$(CASE_ID)),)
STEM = $(subst -,_,$(CASE))
TARGET = $(BUILD_DIR)/$(STEM)
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
CFLAGS += -DHLE_PENDING -DHLE_TEST_ID=\"PSP-HLE-$(CASE_ID)\" -DHLE_CAMPAIGN_ID=\"$(CASE)\" -DHLE_LOG=\"host0:/$(STEM)_log.txt\"
else ifeq ($(CASE),hle-first-calls)
TARGET = $(BUILD_DIR)/hle_first_calls
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-net-teardown)
TARGET = $(BUILD_DIR)/hle_net_teardown
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-disc-stat)
TARGET = $(BUILD_DIR)/hle_disc_stat
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-sound-codecs)
TARGET = $(BUILD_DIR)/hle_sound_codecs
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-mpeg-sizes)
TARGET = $(BUILD_DIR)/hle_mpeg_sizes
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-savedata-codes)
TARGET = $(BUILD_DIR)/hle_savedata_codes
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-mpeg-lifecycle)
TARGET = $(BUILD_DIR)/hle_mpeg_lifecycle
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-mpeg-ycbcr)
TARGET = $(BUILD_DIR)/hle_mpeg_ycbcr
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-mpeg-feed)
TARGET = $(BUILD_DIR)/hle_mpeg_feed
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-mpeg-csc16)
TARGET = $(BUILD_DIR)/hle_mpeg_csc16
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-mpeg-rest)
TARGET = $(BUILD_DIR)/hle_mpeg_rest
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-psmf-player)
TARGET = $(BUILD_DIR)/hle_psmf_player
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-utility-none)
TARGET = $(BUILD_DIR)/hle_utility_none
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_utility_imports.o
else ifeq ($(CASE),hle-std-handles)
TARGET = $(BUILD_DIR)/hle_std_handles
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-self-stop-unload)
TARGET = $(BUILD_DIR)/hle_self_stop_unload
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
# The helper PRX that case loads from host0 (probe_hle_self_stop_helper.c); built as its own CASE,
# so build_probe_batch.sh copies it as hle_self_stop_helper.prx next to the probe.
else ifeq ($(CASE),hle-self-stop-helper)
TARGET = $(BUILD_DIR)/hle_self_stop_helper
OBJS = $(BUILD_DIR)/probe_hle_self_stop_helper.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-module-nostart)
TARGET = $(BUILD_DIR)/hle_module_nostart
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
# The three helper PRXs that case loads from host0 (probe_hle_nostart_helper.c), each built as
# its own CASE. -nostartfiles drops crt0_prx (and with it module_start and the main thread),
# and -e 0xffffffff leaves the ELF with no entry point (linkfile.prx's ENTRY(module_start)
# would name a symbol that no longer exists). Each has its own export table below.
else ifeq ($(CASE),hle-nostart-helper)
TARGET = $(BUILD_DIR)/hle_nostart_helper
OBJS = $(BUILD_DIR)/probe_hle_nostart_helper.o
LDFLAGS += -nostartfiles -Wl,-e,0xffffffff
else ifeq ($(CASE),hle-stoponly-helper)
TARGET = $(BUILD_DIR)/hle_stoponly_helper
OBJS = $(BUILD_DIR)/probe_hle_nostart_helper.o
LDFLAGS += -nostartfiles -Wl,-e,0xffffffff
else ifeq ($(CASE),hle-nostart-lib-helper)
TARGET = $(BUILD_DIR)/hle_nostart_lib_helper
OBJS = $(BUILD_DIR)/probe_hle_nostart_helper.o
LDFLAGS += -nostartfiles -Wl,-e,0xffffffff
else ifeq ($(CASE),hle-thread-time-calls)
TARGET = $(BUILD_DIR)/hle_thread_time_calls
OBJS = $(BUILD_DIR)/probe_kernel_semantics.o
else ifeq ($(CASE),hle-module-calls)
TARGET = $(BUILD_DIR)/hle_module_calls
OBJS = $(BUILD_DIR)/probe_kernel_semantics.o
else ifeq ($(CASE),hle-thread-time-calls-sdk6)
TARGET = $(BUILD_DIR)/hle_thread_time_calls_sdk6
OBJS = $(BUILD_DIR)/probe_kernel_semantics.o
else ifeq ($(CASE),hle-module-calls-sdk6)
TARGET = $(BUILD_DIR)/hle_module_calls_sdk6
OBJS = $(BUILD_DIR)/probe_kernel_semantics.o
else ifeq ($(CASE),hle-module-calls-edge)
TARGET = $(BUILD_DIR)/hle_module_calls_edge
OBJS = $(BUILD_DIR)/probe_kernel_semantics.o
else ifeq ($(CASE),hle-module-self-live)
TARGET = $(BUILD_DIR)/hle_module_self_live
OBJS = $(BUILD_DIR)/probe_kernel_semantics.o
else ifeq ($(CASE),hle-unload-armed)
TARGET = $(BUILD_DIR)/hle_unload_armed
OBJS = $(BUILD_DIR)/probe_kernel_semantics.o
else ifeq ($(CASE),hle-rtc-callback)
TARGET = $(BUILD_DIR)/hle_rtc_callback
OBJS = $(BUILD_DIR)/probe_kernel_semantics.o
# Their helper PRX: module_start and module_stop are its own, so no crt0_prx.
else ifeq ($(CASE),hle-module-calls-helper)
TARGET = $(BUILD_DIR)/hle_module_calls_helper
OBJS = $(BUILD_DIR)/probe_hle_nostart_helper.o
LDFLAGS += -nostartfiles
else ifeq ($(CASE),hle-audio-rest)
TARGET = $(BUILD_DIR)/hle_audio_rest
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-audio-rest-short)
TARGET = $(BUILD_DIR)/hle_audio_rest_short
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-utility-dialogs)
TARGET = $(BUILD_DIR)/hle_utility_dialogs
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_utility_imports.o
else ifeq ($(CASE),hle-utility-netconf-sharing)
TARGET = $(BUILD_DIR)/hle_utility_netconf_sharing
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_utility_imports.o
else ifeq ($(CASE),hle-utility-attended-netconf)
TARGET = $(BUILD_DIR)/hle_utility_attended_netconf
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_utility_imports.o
else ifeq ($(CASE),hle-utility-attended-sharing)
TARGET = $(BUILD_DIR)/hle_utility_attended_sharing
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_utility_imports.o
else ifeq ($(CASE),hle-utility-attended-gamedata)
TARGET = $(BUILD_DIR)/hle_utility_attended_gamedata
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_utility_imports.o
else ifeq ($(CASE),hle-net-args)
TARGET = $(BUILD_DIR)/hle_net_args
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_utility_imports.o
else ifeq ($(CASE),hle-user-misc)
TARGET = $(BUILD_DIR)/hle_user_misc
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_utility_imports.o
else ifeq ($(CASE),hle-impose-language)
TARGET = $(BUILD_DIR)/hle_impose_language
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_utility_imports.o
else ifeq ($(CASE),hle-utility-busy)
TARGET = $(BUILD_DIR)/hle_utility_busy
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_utility_imports.o
else ifeq ($(CASE),hle-libc-pointers)
TARGET = $(BUILD_DIR)/hle_libc_pointers
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-async-pools)
TARGET = $(BUILD_DIR)/hle_async_pools
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-utility-args)
TARGET = $(BUILD_DIR)/hle_utility_args
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_utility_imports.o
else ifeq ($(CASE),hle-adhocctl-switch)
TARGET = $(BUILD_DIR)/hle_adhocctl_switch
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_utility_imports.o
else ifeq ($(CASE),hle-adhoc-pdp)
TARGET = $(BUILD_DIR)/hle_adhoc_pdp
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_utility_imports.o
else ifeq ($(CASE),hle-io-seek)
TARGET = $(BUILD_DIR)/hle_io_seek
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-io-seek-edges)
TARGET = $(BUILD_DIR)/hle_io_seek_edges
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-io-open-cells)
TARGET = $(BUILD_DIR)/hle_io_open_cells
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-io-names)
TARGET = $(BUILD_DIR)/hle_io_names
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifneq ($(filter hle-font-calls hle-font-faults,$(CASE)),)
TARGET = $(BUILD_DIR)/$(subst -,_,$(CASE))
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-nickname-limit)
TARGET = $(BUILD_DIR)/hle_nickname_limit
OBJS = $(BUILD_DIR)/probe_hle_measure.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/hle_utility_imports.o
# HLE issue cells: their own source, which installs and removes interrupt and timer
# handlers (107) and reaches a kernel getter through the kernel bridge (106), so they
# stay out of probe_hle_measure.c. Same ThreadManForUser block and module lifecycle.
else ifeq ($(CASE),hle-issues-batch)
TARGET = $(BUILD_DIR)/hle_issues_batch
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-intr-cells)
TARGET = $(BUILD_DIR)/hle_intr_cells
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),vfpu-forms)
TARGET = $(BUILD_DIR)/vfpu_forms
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),intr-cause)
TARGET = $(BUILD_DIR)/intr_cause
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),hle-intr-order)
TARGET = $(BUILD_DIR)/hle_intr_order
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),cpu-edges)
TARGET = $(BUILD_DIR)/cpu_edges
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifneq ($(filter cpu-costs thread-costs scratch-costs wait-kinds cpu-loops io-times,$(CASE)),)
TARGET = $(BUILD_DIR)/$(subst -,_,$(CASE))
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),vfpu-funnel)
TARGET = $(BUILD_DIR)/vfpu_funnel
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),vfpu-sort)
TARGET = $(BUILD_DIR)/vfpu_sort
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),vfpu-forms2)
TARGET = $(BUILD_DIR)/vfpu_forms2
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),vfpu-unmodeled)
TARGET = $(BUILD_DIR)/vfpu_unmodeled
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),vfpu-quad-wb)
TARGET = $(BUILD_DIR)/vfpu_quad_wb
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),vfpu-convert)
TARGET = $(BUILD_DIR)/vfpu_convert
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),vfpu-cc-cmov)
TARGET = $(BUILD_DIR)/vfpu_cc_cmov
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),vfpu-vus2i)
TARGET = $(BUILD_DIR)/vfpu_vus2i
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),vfpu-basic-arith)
TARGET = $(BUILD_DIR)/vfpu_basic_arith
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),vfpu-wide-dot-matrix)
TARGET = $(BUILD_DIR)/vfpu_wide_dot_matrix
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),vfpu-mfv-mtv)
TARGET = $(BUILD_DIR)/vfpu_mfv_mtv
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),vfpu-constants)
TARGET = $(BUILD_DIR)/vfpu_constants
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),vfpu-round-sep)
TARGET = $(BUILD_DIR)/vfpu_round_sep
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),vfpu-prefix-state)
TARGET = $(BUILD_DIR)/vfpu_prefix_state
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),vfpu-wider-ops)
TARGET = $(BUILD_DIR)/vfpu_wider_ops
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),vfpu-reserved-widths)
TARGET = $(BUILD_DIR)/vfpu_reserved_widths
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),vfpu-prefix-forms)
TARGET = $(BUILD_DIR)/vfpu_prefix_forms
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),vfpu-prefix-widths)
TARGET = $(BUILD_DIR)/vfpu_prefix_widths
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),vfpu-prefix-rest)
TARGET = $(BUILD_DIR)/vfpu_prefix_rest
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),vfpu-overlap)
TARGET = $(BUILD_DIR)/vfpu_overlap
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
# The GE sample-point cells: their own source (raw display lists, no libpspgu) with the
# same writer, ThreadManForUser block and module lifecycle as the HLE issue cells.
else ifeq ($(CASE),ge-sample)
TARGET = $(BUILD_DIR)/ge_sample
OBJS = $(BUILD_DIR)/probe_ge_sample.o $(BUILD_DIR)/threadman_user_imports.o
# The kernel semantics cells: their own source (they write and remove a Memory Stick
# directory and allocate partition memory, which the HLE issue cells may not) with the same
# writer, ThreadManForUser block and module lifecycle.
else ifeq ($(CASE),kernel-semantics)
TARGET = $(BUILD_DIR)/kernel_semantics
OBJS = $(BUILD_DIR)/probe_kernel_semantics.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),partition-place)
TARGET = $(BUILD_DIR)/partition_place
OBJS = $(BUILD_DIR)/probe_kernel_semantics.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),partition-frag)
TARGET = $(BUILD_DIR)/partition_frag
OBJS = $(BUILD_DIR)/probe_kernel_semantics.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),partition-high-frag)
TARGET = $(BUILD_DIR)/partition_high_frag
OBJS = $(BUILD_DIR)/probe_kernel_semantics.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),io-seek-eof)
TARGET = $(BUILD_DIR)/io_seek_eof
OBJS = $(BUILD_DIR)/probe_kernel_semantics.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),io-umd-eof)
TARGET = $(BUILD_DIR)/io_umd_eof
OBJS = $(BUILD_DIR)/probe_kernel_semantics.o $(BUILD_DIR)/threadman_user_imports.o
# safe-scalar also links its own complete Kernel_Library block, for sceKernelGetTlsAddr.
else ifeq ($(CASE),safe-scalar)
TARGET = $(BUILD_DIR)/safe_scalar
OBJS = $(BUILD_DIR)/probe_kernel_semantics.o $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/kernel_library_tls_imports.o
else ifeq ($(CASE),rtc-zero)
TARGET = $(BUILD_DIR)/rtc_zero
OBJS = $(BUILD_DIR)/probe_kernel_semantics.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),null-code-registration)
TARGET = $(BUILD_DIR)/null_code_registration
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),null-thread-invocation)
TARGET = $(BUILD_DIR)/null_thread_invocation
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),null-callback-invocation)
TARGET = $(BUILD_DIR)/null_callback_invocation
OBJS = $(BUILD_DIR)/probe_hle_issues.o $(BUILD_DIR)/threadman_user_imports.o
# The DMAC transfer-time cells: their own source with the same writer, ThreadManForUser
# block and module lifecycle as the HLE issue cells.
else ifeq ($(CASE),dma-timing)
TARGET = $(BUILD_DIR)/dma_timing
OBJS = $(BUILD_DIR)/probe_dmac_timing.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),dma-timing-large)
TARGET = $(BUILD_DIR)/dma_timing_large
OBJS = $(BUILD_DIR)/probe_dmac_timing.o $(BUILD_DIR)/threadman_user_imports.o
# The memory-edge cells: their own source with the same writer, ThreadManForUser block and
# module lifecycle as the HLE issue cells, plus the placement header mem_edge.h.
else ifeq ($(CASE),memory-edge)
TARGET = $(BUILD_DIR)/memory_edge
OBJS = $(BUILD_DIR)/probe_memory_edge.o $(BUILD_DIR)/threadman_user_imports.o
# The GE raster corpus: the same source as the sample-point cells, case 123.
else ifeq ($(CASE),ge-raster)
TARGET = $(BUILD_DIR)/ge_raster
OBJS = $(BUILD_DIR)/probe_ge_sample.o $(BUILD_DIR)/threadman_user_imports.o
# The GE through-mode depth cells: the same source as the sample-point cells, case 185.
else ifeq ($(CASE),ge-through-z)
TARGET = $(BUILD_DIR)/ge_through_z
OBJS = $(BUILD_DIR)/probe_ge_sample.o $(BUILD_DIR)/threadman_user_imports.o
# The GE mip cells: the same source as the sample-point cells, case 126.
else ifeq ($(CASE),ge-mip)
TARGET = $(BUILD_DIR)/ge_mip
OBJS = $(BUILD_DIR)/probe_ge_sample.o $(BUILD_DIR)/threadman_user_imports.o
# The GE lighting cells: the same source as the sample-point cells, case 139.
else ifeq ($(CASE),ge-light)
TARGET = $(BUILD_DIR)/ge_light
OBJS = $(BUILD_DIR)/probe_ge_sample.o $(BUILD_DIR)/threadman_user_imports.o
# The GE overlap cells: the same source as the sample-point cells, case 153.
else ifeq ($(CASE),ge-overlap)
TARGET = $(BUILD_DIR)/ge_overlap
OBJS = $(BUILD_DIR)/probe_ge_sample.o $(BUILD_DIR)/threadman_user_imports.o
# The GE family cells: the same source as the sample-point cells, case 210.
else ifeq ($(CASE),ge-corner-grid)
TARGET = $(BUILD_DIR)/ge_corner_grid
OBJS = $(BUILD_DIR)/probe_ge_sample.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),ge-family-edges)
TARGET = $(BUILD_DIR)/ge_family_edges
OBJS = $(BUILD_DIR)/probe_ge_sample.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),ge-family)
TARGET = $(BUILD_DIR)/ge_family
OBJS = $(BUILD_DIR)/probe_ge_sample.o $(BUILD_DIR)/threadman_user_imports.o
# The GE multi-CLUT mip cells: the same source as the sample-point cells, case 154.
else ifeq ($(CASE),ge-clut-mip)
TARGET = $(BUILD_DIR)/ge_clut_mip
OBJS = $(BUILD_DIR)/probe_ge_sample.o $(BUILD_DIR)/threadman_user_imports.o
# The GE weighted-vertex cells: the same source as the sample-point cells, case 157.
else ifeq ($(CASE),ge-weight)
TARGET = $(BUILD_DIR)/ge_weight
OBJS = $(BUILD_DIR)/probe_ge_sample.o $(BUILD_DIR)/threadman_user_imports.o
# The GE render-to-texture cells: the same source as the sample-point cells, case 158.
else ifeq ($(CASE),ge-rtt)
TARGET = $(BUILD_DIR)/ge_rtt
OBJS = $(BUILD_DIR)/probe_ge_sample.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),solid-triangle-8888-v1)
TARGET = $(BUILD_DIR)/solid_triangle_8888_v1
OBJS = $(BUILD_DIR)/probe_ge_sample.o $(BUILD_DIR)/threadman_user_imports.o
CFLAGS += -I$(BUILD_DIR)
# The GE raster bounds cells: the same source as the sample-point cells, case 187.
else ifeq ($(CASE),ge-raster-bounds)
TARGET = $(BUILD_DIR)/ge_raster_bounds
OBJS = $(BUILD_DIR)/probe_ge_sample.o $(BUILD_DIR)/threadman_user_imports.o
# The GE time cells: the same source as the sample-point cells, cases 275 to 279.
else ifneq ($(filter ge-time-vertex ge-time-through ge-time-texture ge-time-fill ge-time-misc ge-time-all,$(CASE)),)
TARGET = $(BUILD_DIR)/$(subst -,_,$(CASE))
OBJS = $(BUILD_DIR)/probe_ge_sample.o $(BUILD_DIR)/threadman_user_imports.o
# The GE depth rounding cells: the same source as the sample-point cells, case 188.
else ifeq ($(CASE),ge-depth-round)
TARGET = $(BUILD_DIR)/ge_depth_round
OBJS = $(BUILD_DIR)/probe_ge_sample.o $(BUILD_DIR)/threadman_user_imports.o
# The GE exact-arithmetic cells: the same source as the sample-point cells, cases 270 to 274, 289 and 1272.
else ifneq ($(filter ge-exact-blend ge-exact-texfunc ge-exact-filter ge-exact-target ge-exact-raster ge-exact-rest ge-exact-steps ge-exact-prims ge-depth-views ge-region ge-tall,$(CASE)),)
TARGET = $(BUILD_DIR)/$(subst -,_,$(CASE))
OBJS = $(BUILD_DIR)/probe_ge_sample.o $(BUILD_DIR)/threadman_user_imports.o
# The GE depth bounds cells: the same source as the sample-point cells, case 192.
else ifeq ($(CASE),ge-depth-bounds)
TARGET = $(BUILD_DIR)/ge_depth_bounds
OBJS = $(BUILD_DIR)/probe_ge_sample.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),ge-transfer-mirror)
TARGET = $(BUILD_DIR)/ge_transfer_mirror
OBJS = $(BUILD_DIR)/probe_ge_sample.o $(BUILD_DIR)/threadman_user_imports.o
# The GE texture cache cells: the same source as the sample-point cells, case 280.
else ifeq ($(CASE),ge-tex-cache)
TARGET = $(BUILD_DIR)/ge_tex_cache
OBJS = $(BUILD_DIR)/probe_ge_sample.o $(BUILD_DIR)/threadman_user_imports.o
else ifeq ($(CASE),ge-tex-cache-2)
TARGET = $(BUILD_DIR)/ge_tex_cache_2
OBJS = $(BUILD_DIR)/probe_ge_sample.o $(BUILD_DIR)/threadman_user_imports.o
# The GE antialiased-line cells: their own source with the same writer, ThreadManForUser
# block and module lifecycle as the GE sample-point cells, case 194.
else ifeq ($(CASE),ge-aa-line)
TARGET = $(BUILD_DIR)/ge_aa_line
OBJS = $(BUILD_DIR)/probe_ge_aa_line.o $(BUILD_DIR)/threadman_user_imports.o
# The instruction trace: its own source, the single-step trampoline and the fixtures
# header, with the same writer, ThreadManForUser block and module lifecycle as the HLE
# issue cells.
else ifeq ($(CASE),insn-trace)
TARGET = $(BUILD_DIR)/insn_trace
OBJS = $(BUILD_DIR)/probe_insn_trace.o $(BUILD_DIR)/insn_trace_tramp.o $(BUILD_DIR)/threadman_user_imports.o
# The exception fixture uses the same logger and module lifecycle, without the trampoline.
else ifeq ($(CASE),insn-trace-exception)
TARGET = $(BUILD_DIR)/insn_trace_exception
OBJS = $(BUILD_DIR)/probe_insn_trace.o $(BUILD_DIR)/threadman_user_imports.o
# The module_start thread cell: no main thread. Its own module_start replaces crt0's: the
# source gives it the assembler name __wrap_module_start, --wrap=module_start points the export
# table's reference there, and -e makes it the ELF entry point (the linker script's
# ENTRY(module_start) would name crt0's). Same writer and ThreadManForUser block as the HLE
# issue cells; the helper thread stands in for the main thread at teardown.
else ifeq ($(CASE),module-start)
TARGET = $(BUILD_DIR)/module_start
OBJS = $(BUILD_DIR)/probe_module_start.o $(BUILD_DIR)/threadman_user_imports.o
LDFLAGS += -Wl,--wrap=module_start -Wl,-e,__wrap_module_start
endif
CXXFLAGS = $(CFLAGS)
ASFLAGS = $(CFLAGS)
BUILD_PRX = 1
PSP_FW_VERSION = 500
# Keep only the invalid-tail variants at the bounded public memory baseline.
# They discover and reserve a page-aligned high block at runtime, then prove
# that an allocation beginning at the next address is rejected before issuing
# the syscall. Existing probes and the concurrency case retain their prior
# memory request.
ifneq ($(filter dma-invalid-tail-%,$(CASE)),)
PSP_LARGE_MEMORY = 0
endif
PSP_EBOOT_TITLE = Nakagawa PSP Oracle
PSP_EBOOT_ICON = NULL
LIBS = -lpspdmac -lpsppower -lpspge -lpspaudio
ifeq ($(CASE),sas-grain-step)
LIBS += -lpspsascore
else ifeq ($(CASE),hle-atrac-end)
LIBS += -lpspatrac3
else ifneq ($(filter hle-callback-nids hle-icache,$(CASE)),)
LIBS += -lpspsystemctrl_user
USER_MODE_IMPORT_GATE_ARGS += --exact-library SystemCtrlForUser=0x159AF5CC
else ifeq ($(CASE),hle-printf)
LIBS += -lpspkubridge -lpspsystemctrl_user
USER_MODE_IMPORT_GATE_ARGS += --exact-library KUBridge=0x9060F69D --exact-library SystemCtrlForUser=0x159AF5CC
endif
ifneq ($(filter 310 316 317 318 323 324 329 330,$(CASE_ID)),)
LIBS += -lpsputility
endif
ifneq ($(filter ge-nan vram-mirror ge-timing cpu-timing,$(CASE)),)
LIBS := -lpspgum -lpspgu $(LIBS)
endif
# #1096: the AT3 decode probes link the user-mode ATRAC and utility stubs they call.
ifneq ($(filter at3-decode at3-delay-sweep at3-synth-sweep,$(CASE)),)
LIBS += -lpspatrac3 -lpsputility
endif
# #302: the sceMpeg probe carries its own complete sceMpeg import block (probe.c: PSPSDK's
# libpspmpeg.a lacks the YCbCr, CSC and decode-detail stubs) and links only the utility stubs.
ifeq ($(CASE),mpeg-ycbcr)
LIBS += -lpsputility
endif
# #286: the Media Engine boundary probe carries its own sceVideocodec, sceMpegbase and sceAudiocodec
# import blocks (probe.c; the PSPSDK libraries are not linked) and links only the utility stubs. The
# gate pins each library to exactly the calls the case makes: eight videocodec, three mpegbase (no
# PESpacketCopy, no YCrCb copy) and CheckNeedMem from the audio codec.
ifeq ($(CASE),vcodec-words)
LIBS += -lpsputility
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceVideocodec=0xC01EC829,0x2D31F5B1,0x17099F0A,0x745A7B7A,0xDBA273FA,0xA2F0564E,0x4F160BF4,0x307E6E1C
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceMpegbase=0x492B5E4B,0x91929A21,0x0530BE4E
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceAudiocodec=0x9D3F790C
endif
# #1595: the SAS re-init probe links the user-mode sceSasCore and utility stubs it calls.
ifeq ($(CASE),sas-init)
LIBS += -lpspsascore -lpsputility
endif
# #1296: the SimpleADSR envelope probe links the same stubs.
ifeq ($(CASE),sas-adsr)
LIBS += -lpspsascore -lpsputility
endif
# #2135, #2054: the SAS volume and pitch probe links the same stubs.
ifeq ($(CASE),sas-mix)
LIBS += -lpspsascore -lpsputility
endif
# #5651: the SAS key probe links the same stubs.
ifeq ($(CASE),sas-key)
LIBS += -lpspsascore -lpsputility
endif
ifeq ($(CASE),sas-next)
LIBS += -lpspsascore -lpsputility
endif
ifeq ($(CASE),sas-off)
LIBS += -lpspsascore -lpsputility
endif
ifeq ($(CASE),sas-rest)
LIBS += -lpspsascore -lpsputility
endif
ifeq ($(CASE),sas-rev)
LIBS += -lpspsascore -lpsputility
endif
ifeq ($(CASE),sas-rev-set)
LIBS += -lpspsascore -lpsputility
endif
ifeq ($(CASE),sas-voice)
LIBS += -lpspsascore -lpsputility
endif
ifeq ($(CASE),sas-effect)
LIBS += -lpspsascore -lpsputility
endif
ifeq ($(CASE),sas-end)
LIBS += -lpspsascore -lpsputility
endif
# #6094: at3-calls carries its own sceAtrac3plus import block (probe.c) and links only the utility stubs.
ifeq ($(CASE),at3-calls)
LIBS += -lpsputility
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceAtrac3plus=0x0E2A73AB,0x132F1ECA,0x36FAABFB,0x5D268707,0x61EB33F5,0x6A8C3CD5,0x780F88D1,0x7DB31251,0x868120B5,0x9AE849A7,0xE23E3A35,0xFAA4F89B
endif
# #5634: at3-starts the same, without sceAtracReinit and with two calls more.
ifeq ($(CASE),at3-starts)
LIBS += -lpsputility
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceAtrac3plus=0x0E2A73AB,0x36FAABFB,0x5D268707,0x61EB33F5,0x644E5607,0x6A8C3CD5,0x780F88D1,0x7DB31251,0x868120B5,0x9AE849A7,0xA2BBA8BE,0xE23E3A35,0xFAA4F89B
endif
# #5930: at3-refusals adds the three other calls that set a track, the second buffer's and the internal error.
ifeq ($(CASE),at3-refusals)
LIBS += -lpsputility
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceAtrac3plus=0x0E2A73AB,0x0FAE370E,0x36FAABFB,0x3F6E26B5,0x5D268707,0x61EB33F5,0x644E5607,0x6A8C3CD5,0x780F88D1,0x7A20E7AF,0x7DB31251,0x83BF7AFD,0x83E85EA0,0x868120B5,0x9AE849A7,0xA2BBA8BE,0xE23E3A35,0xE88F759B,0xECA32A99,0xFAA4F89B
endif
# #322: the SAS ATRAC3 probe links the same stubs and carries its own sceAtrac3plus import block
# (probe.c: PSPSDK's libpspatrac3.a has no _sceAtracGetContextAddress stub).
ifeq ($(CASE),sas-atrac3)
LIBS += -lpspsascore -lpsputility
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceAtrac3plus=0x780F88D1,0x0E2A73AB,0x6A8C3CD5,0x9AE849A7,0x36FAABFB,0x61EB33F5,0x231FC6B7
endif
# Fake-success audit: the OSK calls live in libpsputility; the volatile-memory calls are in SuspendForUser.
ifeq ($(CASE),fake-success)
LIBS += -lpsputility
# FAKE_SUCCESS_OSK_CYCLE=1 adds the attended on-screen-keyboard cycle (a person must finish the dialog).
ifeq ($(FAKE_SUCCESS_OSK_CYCLE),1)
CFLAGS += -DFAKE_SUCCESS_OSK_CYCLE
endif
endif
# #1049 caveat: an extra depth-buffer offset for CASE=vram-mirror (default 0 = the measured zbp 0x0cc000).
VRAM_MIRROR_DEPTH_BIAS ?= 0x00000000
ifeq ($(CASE),vram-mirror)
CFLAGS += -DVRAM_MIRROR_DEPTH_BIAS=$(VRAM_MIRROR_DEPTH_BIAS)
ifeq ($(VRAM_MIRROR_FULL_SCAN),1)
CFLAGS += -DVRAM_MIRROR_FULL_SCAN
endif
endif
ifeq ($(CASE),model-profile)
LIBS += -lpspkubridge
endif
# hle-issues-batch: kuKernelGetModel, the hand-written sceKernelGetModel user import, and the
# kernel getter through ARK's sctrlHENFindFunction + kuKernelCall.
ifeq ($(CASE),hle-issues-batch)
LIBS += -lpspkubridge -lpspsystemctrl_user
# Exactly kuKernelGetModel + kuKernelCall, sctrlHENFindFunction, and SysMemUserForUser's
# sceKernelGetModel (the hand stub) and sceKernelDevkitVersion plus the four memory calls
# the PSPSDK libc glue imports; no interrupt-manager import at all.
USER_MODE_IMPORT_GATE_ARGS += --exact-library KUBridge=0x24331850,0x9060F69D
USER_MODE_IMPORT_GATE_ARGS += --exact-library SystemCtrlForUser=0x159AF5CC
USER_MODE_IMPORT_GATE_ARGS += --exact-library SysMemUserForUser=0x6373995D,0x3FC9AE6A,0xA291F107,0x237DBD4F,0xB6D61D02,0x9D9A5BA1
USER_MODE_IMPORT_GATE_ARGS += --forbid-library InterruptManager
endif
# hle-intr-cells: exactly the four VBLANK sub-interrupt calls, and from Kernel_Library the
# suspend/resume pair plus the two LwMutex calls the PSPSDK libc glue imports; nothing from
# the kernel bridge.
ifeq ($(CASE),hle-intr-cells)
USER_MODE_IMPORT_GATE_ARGS += --exact-library InterruptManager=0xCA04A2B9,0xD61E6961,0xFB8E22EC,0x8A389411
USER_MODE_IMPORT_GATE_ARGS += --exact-library Kernel_Library=0x092968F4,0x5F10D406,0xBEA46419,0x15B6446B
USER_MODE_IMPORT_GATE_ARGS += --forbid-library KUBridge --forbid-library SystemCtrlForUser
endif
ifeq ($(CASE),null-code-registration)
USER_MODE_IMPORT_GATE_ARGS += --exact-library InterruptManager=0xCA04A2B9,0xD61E6961,0xFB8E22EC,0x8A389411
USER_MODE_IMPORT_GATE_ARGS += --exact-library Kernel_Library=0xBEA46419,0x15B6446B
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceGe_user=0xB287BD61,0xA4FC06A4,0x05DB22CE
USER_MODE_IMPORT_GATE_ARGS += --forbid-library KUBridge --forbid-library SystemCtrlForUser
endif
ifneq ($(filter null-thread-invocation null-callback-invocation,$(CASE)),)
USER_MODE_IMPORT_GATE_ARGS += --forbid-library InterruptManager --forbid-library KUBridge --forbid-library SystemCtrlForUser
endif
# kernel-semantics: exactly the four VBLANK sub-interrupt calls, the six sceCtrl sampling calls,
# the three volatile-lock calls, and from sceWlanDrv only the switch and power state: the gate
# refuses sceWlanGetEtherAddr (the console's MAC) and any sceOpenPSID import, so the probe can
# never read a console-bound value. Nothing from the kernel bridge.
ifeq ($(CASE),kernel-semantics)
LIBS += -lpspctrl -lpspwlan
USER_MODE_IMPORT_GATE_ARGS += --exact-library InterruptManager=0xCA04A2B9,0xD61E6961,0xFB8E22EC,0x8A389411
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceCtrl=0x1F803938,0x3A622550,0x1F4011E6,0xDA6B76A1,0x6A2774F3,0x02BAAD91
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceSuspendForUser=0x3E0271D3,0xA14F40B2,0xA569E425
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceWlanDrv=0xD7763699,0x93440B11
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceOpenPSID --forbid-library KUBridge --forbid-library SystemCtrlForUser
endif
# partition-place, partition-frag, partition-high-frag: memory and file calls only; none of
# kernel-semantics' interrupt, controller, suspend or WLAN imports, nothing from the bridge.
ifneq ($(filter $(CASE),partition-place partition-frag partition-high-frag),)
USER_MODE_IMPORT_GATE_ARGS += --forbid-library InterruptManager --forbid-library sceCtrl
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceSuspendForUser --forbid-library sceWlanDrv
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceOpenPSID --forbid-library KUBridge --forbid-library SystemCtrlForUser
endif
# io-seek-eof: file calls only (IoFileMgrForUser and the shared ThreadManForUser block); none
# of kernel-semantics' interrupt, controller, suspend or WLAN imports, nothing from the bridge.
ifeq ($(CASE),io-seek-eof)
USER_MODE_IMPORT_GATE_ARGS += --forbid-library InterruptManager --forbid-library sceCtrl
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceSuspendForUser --forbid-library sceWlanDrv
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceOpenPSID --forbid-library KUBridge --forbid-library SystemCtrlForUser
endif
# io-umd-eof: read-only file calls and exactly the two UMD state reads (sceUmdCheckMedium and
# sceUmdGetDriveStat), so a build that imported sceUmdActivate or any other UMD call fails the
# gate; none of kernel-semantics' interrupt, controller, suspend or WLAN imports.
ifeq ($(CASE),io-umd-eof)
LIBS += -lpspumd
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUmdUser=0x46EBB729,0x6B4A146C
USER_MODE_IMPORT_GATE_ARGS += --forbid-library InterruptManager --forbid-library sceCtrl
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceSuspendForUser --forbid-library sceWlanDrv
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceOpenPSID --forbid-library KUBridge --forbid-library SystemCtrlForUser
endif
# safe-scalar: exactly the four sceRtc date calls, the five partition-memory calls and, from
# Kernel_Library, sceKernelGetTlsAddr beside the two LwMutex calls the PSPSDK libc glue
# imports; none of kernel-semantics' interrupt, controller, suspend or WLAN imports, no
# registry, GE, display, audio, power or UMD library, nothing from the bridge.
ifneq ($(filter hle-thread-time-calls hle-thread-time-calls-sdk6,$(CASE)),)
LIBS += -lpsprtc
endif
ifeq ($(CASE),rtc-zero)
LIBS += -lpsprtc
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceRtc=0x27C4594C,0xE1C93E47,0x6FF40ACC,0x4B1B5E82,0x36075567
endif
ifeq ($(CASE),safe-scalar)
LIBS += -lpsprtc
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceRtc=0x4B1B5E82,0x57726BC1,0x27C4594C,0x42842C77
USER_MODE_IMPORT_GATE_ARGS += --exact-library SysMemUserForUser=0x237DBD4F,0xB6D61D02,0x9D9A5BA1,0xA291F107,0xF919F628
USER_MODE_IMPORT_GATE_ARGS += --exact-library Kernel_Library=0xBEA46419,0x15B6446B,0xFA835CDE
USER_MODE_IMPORT_GATE_ARGS += --forbid-library InterruptManager --forbid-library sceCtrl
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceSuspendForUser --forbid-library sceWlanDrv
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceOpenPSID --forbid-library KUBridge --forbid-library SystemCtrlForUser
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceReg --forbid-library sceGe_user --forbid-library sceDisplay
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceAudio --forbid-library scePower --forbid-library sceUmdUser
endif
# memory-edge: partition-memory, file and DMAC calls only; none of the interrupt, controller,
# suspend or WLAN imports, nothing from the kernel bridge, and no OpenPSID.
ifeq ($(CASE),memory-edge)
USER_MODE_IMPORT_GATE_ARGS += --forbid-library InterruptManager --forbid-library sceCtrl
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceSuspendForUser --forbid-library sceWlanDrv
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceOpenPSID --forbid-library KUBridge --forbid-library SystemCtrlForUser
endif
# intr-cause: exactly kuKernelCall from the kernel bridge, the two sceDisplay reads, and from
# Kernel_Library the suspend/resume pair plus the two LwMutex calls the PSPSDK libc glue
# imports; nothing from the interrupt manager or SystemCtrlForUser.
ifeq ($(CASE),intr-cause)
LIBS += -lpspkubridge
USER_MODE_IMPORT_GATE_ARGS += --exact-library KUBridge=0x9060F69D
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceDisplay=0x984C27E7,0x9C6EAAD7
USER_MODE_IMPORT_GATE_ARGS += --exact-library Kernel_Library=0x092968F4,0x5F10D406,0xBEA46419,0x15B6446B
USER_MODE_IMPORT_GATE_ARGS += --forbid-library InterruptManager --forbid-library SystemCtrlForUser
endif
# hle-intr-order: the same two libraries as hle-intr-cells, nothing from the kernel bridge.
ifeq ($(CASE),hle-intr-order)
USER_MODE_IMPORT_GATE_ARGS += --exact-library InterruptManager=0xCA04A2B9,0xD61E6961,0xFB8E22EC,0x8A389411
USER_MODE_IMPORT_GATE_ARGS += --exact-library Kernel_Library=0x092968F4,0x5F10D406,0xBEA46419,0x15B6446B
USER_MODE_IMPORT_GATE_ARGS += --forbid-library KUBridge --forbid-library SystemCtrlForUser
endif
# dma-timing-large: the clock set and the two getters, all volatile, and nothing else of scePower.
ifeq ($(CASE),dma-timing-large)
LIBS += -lpsppower
USER_MODE_IMPORT_GATE_ARGS += --exact-library scePower=0x737486F2,0xFDB5BFE9,0xBD681969
endif
# cpu-edges: kuKernelCall, the registry's open and close only, the clock set and its two getters,
# and from Kernel_Library the same four calls as intr-cause.
ifeq ($(CASE),cpu-edges)
LIBS += -lpspkubridge -lpspreg -lpsppower
USER_MODE_IMPORT_GATE_ARGS += --exact-library KUBridge=0x9060F69D
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceReg=0x92E41280,0xFA8A5739
USER_MODE_IMPORT_GATE_ARGS += --exact-library scePower=0x737486F2,0xFDB5BFE9,0xBD681969
USER_MODE_IMPORT_GATE_ARGS += --exact-library Kernel_Library=0x092968F4,0x5F10D406,0xBEA46419,0x15B6446B
USER_MODE_IMPORT_GATE_ARGS += --forbid-library InterruptManager --forbid-library SystemCtrlForUser
endif
# The cost cases: kuKernelCall, the clock set and its two getters, the displayed buffer's getter for
# cpu-costs, and from Kernel_Library the calls cpu-edges has; thread-costs and wait-kinds suspend no interrupt.
ifneq ($(filter cpu-costs thread-costs scratch-costs wait-kinds,$(CASE)),)
LIBS += -lpspkubridge -lpsppower -lpspdisplay
USER_MODE_IMPORT_GATE_ARGS += --exact-library KUBridge=0x9060F69D
USER_MODE_IMPORT_GATE_ARGS += --exact-library scePower=0x737486F2,0xFDB5BFE9,0xBD681969
USER_MODE_IMPORT_GATE_ARGS += --forbid-library InterruptManager --forbid-library SystemCtrlForUser --forbid-library sceReg
endif
ifneq ($(filter cpu-costs scratch-costs,$(CASE)),)
USER_MODE_IMPORT_GATE_ARGS += --exact-library Kernel_Library=0x092968F4,0x5F10D406,0xBEA46419,0x15B6446B
endif
ifneq ($(filter thread-costs wait-kinds,$(CASE)),)
USER_MODE_IMPORT_GATE_ARGS += --exact-library Kernel_Library=0xBEA46419,0x15B6446B
endif
# cpu-loops: the clock set and its two getters, and nothing in kernel mode.
ifeq ($(CASE),cpu-loops)
LIBS += -lpsppower
USER_MODE_IMPORT_GATE_ARGS += --exact-library scePower=0x737486F2,0xFDB5BFE9,0xBD681969
USER_MODE_IMPORT_GATE_ARGS += --forbid-library KUBridge --forbid-library InterruptManager --forbid-library SystemCtrlForUser
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceReg
endif
# io-times: the same three clock calls, and of the file calls its own ten and the C library's five.
ifeq ($(CASE),io-times)
LIBS += -lpsppower
USER_MODE_IMPORT_GATE_ARGS += --exact-library scePower=0x737486F2,0xFDB5BFE9,0xBD681969
USER_MODE_IMPORT_GATE_ARGS += --exact-library IoFileMgrForUser=0x109F50BC,0x27EB27B8,0x42EC03AC,0x54F5FB11,0x55F4717D,0x68963324,0x6A638D83,0x810C4BC3,0xA0B5A7C2,0xACE946E8,0xB29DDF9C,0xE23EEC33,0xE3EB004C,0xEB092469,0xF27A9C51
USER_MODE_IMPORT_GATE_ARGS += --forbid-library KUBridge --forbid-library InterruptManager --forbid-library SystemCtrlForUser
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceReg
endif
# hle_utility_imports.S declares the two system-parameter Get calls (the CRT's timezone
# setup calls the Int one in every PRX) and, for hle-savedata-getsize (case 104) and
# hle-savedata-nodata (case 180) only, the four savedata dialog calls. Each build is pinned to exactly its own sceUtility set, so
# hle-sysparam cannot import a savedata call and neither can import a Set call.
ifeq ($(CASE),hle-sysparam)
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0x34B78343
endif
ifeq ($(CASE),hle-savedata-getsize)
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0x34B78343,0x50C4CD57,0x8874DBE0,0xD4B95FFB,0x9790B33C
endif
# hle-io-trunc (case 105) takes the CRT's pair and nothing else from sceUtility: no dialog.
ifeq ($(CASE),hle-io-trunc)
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0x34B78343
endif
ifeq ($(CASE),hle-savedata-nodata)
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0x34B78343,0x50C4CD57,0x8874DBE0,0xD4B95FFB,0x9790B33C
endif
# hle-first-calls (348): five weak libraries and the calls of sceUtility that load them, each pinned. No sceNpAuth,
# sign-in, lookup or connection call can be linked, and of sceUsb neither Activate nor Deactivate.
ifeq ($(CASE),hle-first-calls)
LIBS += -lpspkubridge -lpspsystemctrl_user -lpsputility
USER_MODE_IMPORT_GATE_ARGS += --exact-library KUBridge=0x9060F69D --exact-library SystemCtrlForUser=0x159AF5CC
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceVaudio=0x03B6807D,0x67585DFD,0x8986295E,0xCBD4AC51,0x346FBE94
USER_MODE_IMPORT_GATE_ARGS += --exact-library SysMemUserForUser=0x237DBD4F,0xB6D61D02,0x9D9A5BA1,0xA291F107,0xFC114573,0x358CA1BB
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNet=0x39AF39A6,0x281928A9
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNp=0x857B47D3,0x37E1E274,0xBB069A87,0x1D60AE4B,0x4B5C71C8,0x633B5F71,0x7E0864DF,0xA0BE3C4B,0xCDCC21D3
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNpService=0x0F8F5821,0x00ACFAC3,0x250488F9
USER_MODE_IMPORT_GATE_ARGS += --exact-library scePauth=0x98B83B5D
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUsb=0xAE5DE6AF,0xC2464FA0,0xC21645A4,0x112CC951
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0x2A2B3DE0,0xE49BFE92,0x0D5BC6D2,0xF64910F0
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetInet=0x8D7284EA,0xCDA85C99,0x7AA671BC,0xFBABE411
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNpAuth --forbid-library sceNpMatching2 --forbid-library sceNpCommerce2
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetApctl --forbid-library sceNetAdhocctl --forbid-library sceNetResolver
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceHttp --forbid-library sceSsl
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceReg --forbid-library sceUmdUser --forbid-library sceOpenPSID
endif
# hle-net-teardown (349): Init and Term of the four offline libraries, Apctl's state, the local address (recorded only as
# zero or not), the net module pair and the WLAN switch pair. No connect, scan, create or resolver object can be linked;
# the four other sceNetInet calls are the C library's.
ifeq ($(CASE),hle-net-teardown)
LIBS += -lpspwlan -lpsputility
USER_MODE_IMPORT_GATE_ARGS += --exact-library SysMemUserForUser=0x237DBD4F,0xB6D61D02,0x9D9A5BA1,0xA291F107,0xF919F628,0xFC114573,0x358CA1BB
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0x1579A159,0x64D50C56
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceWlanDrv=0xD7763699,0x93440B11
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNet=0x39AF39A6,0x281928A9,0x0BF0A3AE
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetInet=0x8D7284EA,0xCDA85C99,0x7AA671BC,0xFBABE411,0x17943399,0xA9ED66B9
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetResolver=0xF3370E61,0x6138194A
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetApctl=0xE2F91F9B,0xB3EDD0EC,0x5DEAC81B
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetAdhoc --forbid-library sceNetAdhocctl --forbid-library sceNetAdhocMatching
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceHttp --forbid-library sceSsl --forbid-library sceNp
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceReg --forbid-library sceUmdUser --forbid-library sceOpenPSID
endif
# hle-disc-stat (350): eight calls of the drive, the file calls by name (no rename, no change of attributes, no device
# command) and the SDK version pair.
ifeq ($(CASE),hle-disc-stat)
LIBS += -lpspumd
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUmdUser=0x46EBB729,0x4A9E5E29,0x56202973,0x6B4A146C,0xAEE7404D,0xBD2BDE07,0xC6183D47,0xE83742BA
USER_MODE_IMPORT_GATE_ARGS += --exact-library IoFileMgrForUser=0x06A70004,0x109F50BC,0x1117C65F,0x27EB27B8,0x42EC03AC,0x55F4717D,0x68963324,0x6A638D83,0x810C4BC3,0xACE946E8,0xB29DDF9C,0xE3EB004C,0xEB092469,0xF27A9C51
USER_MODE_IMPORT_GATE_ARGS += --exact-library SysMemUserForUser=0x237DBD4F,0xB6D61D02,0x9D9A5BA1,0xA291F107,0xFC114573,0x358CA1BB
USER_MODE_IMPORT_GATE_ARGS += --forbid-library KUBridge --forbid-library InterruptManager --forbid-library SystemCtrlForUser
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceReg --forbid-library sceOpenPSID --forbid-library sceNet
endif
# hle-sound-codecs (351): the five decoder calls and twenty-two of sceMp3, the load and unload of their modules, the clock set
# and its two getters, and the SDK version pair. Nothing that plays a sound; the one other sceUtility call is the C library's.
ifeq ($(CASE),hle-sound-codecs)
LIBS += -lpsputility
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceAudiocodec=0x9D3F790C,0x3A20A200,0x5B37EB1D,0x70A703F8,0x29681260
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceMp3=0x35750070,0x3C2FA058,0x07EC321A,0xF5478233,0x44E07129,0xD021C0FB,0xD0A56296,0xA703FE0F,0x0DB149F4,0x2A368661,0x0840E808,0x354D27EA,0xD8F54A51,0x3CEF484F,0x87C263D1,0x7F696782,0x87677E40,0x8F450998,0x3548AEC8,0xAE6D2027,0x1B839B83,0xE3EE2C81
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0xC629AF26,0xF7D8D092
USER_MODE_IMPORT_GATE_ARGS += --exact-library scePower=0x737486F2,0xFDB5BFE9,0xBD681969
USER_MODE_IMPORT_GATE_ARGS += --exact-library SysMemUserForUser=0x237DBD4F,0xB6D61D02,0x9D9A5BA1,0xA291F107,0xFC114573,0x358CA1BB
USER_MODE_IMPORT_GATE_ARGS += --forbid-library KUBridge --forbid-library InterruptManager --forbid-library SystemCtrlForUser
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceReg --forbid-library sceOpenPSID --forbid-library sceNet
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceUmdUser --forbid-library sceAudio
endif
# hle-mpeg-sizes (352): sceMpeg's calls for a movie in RAM and its sound, the load and unload of their modules, the clock set and
# its two getters, and the SDK version pair. Nothing that shows a picture or plays a sound.
ifeq ($(CASE),hle-mpeg-sizes)
LIBS += -lpsputility
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceMpeg=0x682A619B,0x874624D6,0xD7A29F46,0x37295ED8,0x13407F13,0xC132E22F,0xD8C5F121,0x606A4649,0xB240A59E,0xB5F6DC87,0x21FF80E4,0x611E9E11,0x42560F23,0x591A4AA2,0xA780CF7E,0xCEB870B1,0x167AFD9E,0xFE246728,0xA11C7026,0x0E3C2E9D,0x740FCCD1,0x0F6C18D7,0x211A057C,0x67179B1B,0xF0EB1125,0xF2930C9C,0x31BD0272,0xF8DCB679,0xE1CE83A7,0x800C44DF,0x0558B075
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0xC629AF26,0xF7D8D092
USER_MODE_IMPORT_GATE_ARGS += --exact-library scePower=0x737486F2,0xFDB5BFE9,0xBD681969
USER_MODE_IMPORT_GATE_ARGS += --exact-library SysMemUserForUser=0x237DBD4F,0xB6D61D02,0x9D9A5BA1,0xA291F107,0xFC114573,0x358CA1BB
USER_MODE_IMPORT_GATE_ARGS += --forbid-library KUBridge --forbid-library InterruptManager --forbid-library SystemCtrlForUser
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceReg --forbid-library sceOpenPSID --forbid-library sceNet
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceUmdUser --forbid-library sceAudio --forbid-library sceDisplay
endif
# hle-savedata-codes (353): the four savedata calls and no other dialog, the file calls by name (no rename, no change of
# attributes, no device command), the two clock getters and the SDK version pair. The linker's own -lpsputility at the end
# gives the savedata stubs: a second one here splits them from the libc glue's sceUtility stub.
ifeq ($(CASE),hle-savedata-codes)
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0x50C4CD57,0x8874DBE0,0xD4B95FFB,0x9790B33C
USER_MODE_IMPORT_GATE_ARGS += --exact-library IoFileMgrForUser=0x06A70004,0x109F50BC,0x1117C65F,0x27EB27B8,0x42EC03AC,0x55F4717D,0x6A638D83,0x810C4BC3,0xACE946E8,0xB29DDF9C,0xE3EB004C,0xEB092469,0xF27A9C51
USER_MODE_IMPORT_GATE_ARGS += --exact-library scePower=0xFDB5BFE9,0xBD681969
USER_MODE_IMPORT_GATE_ARGS += --exact-library SysMemUserForUser=0x237DBD4F,0xB6D61D02,0x9D9A5BA1,0xA291F107,0xFC114573,0x358CA1BB
USER_MODE_IMPORT_GATE_ARGS += --forbid-library KUBridge --forbid-library InterruptManager --forbid-library SystemCtrlForUser
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceReg --forbid-library sceOpenPSID --forbid-library sceNet
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceUmdUser --forbid-library sceAudio
endif
# hle-mpeg-lifecycle, hle-psmf-player, hle-mpeg-ycbcr, hle-mpeg-csc16: each media library pinned to the calls its case makes (its own
# weak import blocks); no registry and no UMD call.
ifeq ($(CASE),hle-mpeg-lifecycle)
LIBS += -lpsputility
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceMpeg=0x682A619B,0x874624D6,0xD7A29F46,0x37295ED8,0x13407F13,0xC132E22F,0xD8C5F121,0x606A4649
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceReg --forbid-library sceUmdUser
endif
ifneq ($(filter hle-mpeg-ycbcr hle-mpeg-csc16,$(CASE)),)
LIBS += -lpsputility
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceMpeg=0x682A619B,0x874624D6,0xD7A29F46,0x37295ED8,0x13407F13,0xC132E22F,0xD8C5F121,0x606A4649,0xB240A59E,0xB5F6DC87,0x21FF80E4,0x611E9E11,0x42560F23,0x591A4AA2,0xA780CF7E,0xCEB870B1,0x167AFD9E,0xFE246728,0xA11C7026,0x0E3C2E9D,0x740FCCD1,0x0F6C18D7,0x211A057C,0x67179B1B,0xF0EB1125,0xF2930C9C,0x31BD0272
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceReg --forbid-library sceUmdUser
endif
ifeq ($(CASE),hle-mpeg-feed)
LIBS += -lpsputility
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceMpeg=0x682A619B,0x874624D6,0xD7A29F46,0x37295ED8,0x13407F13,0xC132E22F,0xD8C5F121,0x606A4649,0xB240A59E,0xB5F6DC87,0x21FF80E4,0x611E9E11,0x42560F23,0x591A4AA2,0xA780CF7E,0xCEB870B1,0x167AFD9E,0xFE246728,0xA11C7026,0x0E3C2E9D,0x740FCCD1
else ifeq ($(CASE),hle-mpeg-rest)
LIBS += -lpsputility
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceMpeg=0x682A619B,0x874624D6,0xD7A29F46,0x37295ED8,0x13407F13,0xC132E22F,0xD8C5F121,0x606A4649,0xB240A59E,0xB5F6DC87,0x21FF80E4,0x611E9E11,0x42560F23,0x591A4AA2,0xA780CF7E,0xCEB870B1,0x167AFD9E,0xFE246728,0xA11C7026,0x0E3C2E9D,0x740FCCD1,0x0F6C18D7,0x211A057C,0x67179B1B,0xF0EB1125,0xF2930C9C,0x31BD0272,0xC02CF6B5,0x8C1E027D,0x01977054,0x9DCFB7EA,0x500F0429,0x707B7629,0x0558B075,0x4571CC64
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceReg --forbid-library sceUmdUser
endif
ifeq ($(CASE),hle-psmf-player)
LIBS += -lpsputility
USER_MODE_IMPORT_GATE_ARGS += --exact-library scePsmfPlayer=0x235D8787,0x9B71A274,0x58B83577,0x2D0E4E0A,0x1E57A8E7,0x95A84EE5,0xA0B8CA55,0xF8EF08A6,0x3EA82A4B,0x1078C008,0x2BEB1569,0xE792CD94,0x46F61F8B
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceReg
# The operator's own module file: with one named, the drive can be started for a file on the disc.
ifneq ($(strip $(PSMF_PLAYER_PATH)),)
CFLAGS += '-DPSMF_PLAYER_PATH="$(PSMF_PLAYER_PATH)"'
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUmdUser=0x46EBB729,0xC6183D47,0x56202973
else
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceUmdUser
endif
ifneq ($(strip $(PSMF_LIB_PATH)),)
CFLAGS += '-DPSMF_LIB_PATH="$(PSMF_LIB_PATH)"'
endif
endif
# hle-utility-none: GetStatus, Update and ShutdownStart of five dialogs and no InitStart, so no
# dialog can be opened by this build.
ifeq ($(CASE),hle-utility-none)
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0x34B78343,0x8874DBE0,0xD4B95FFB,0x9790B33C,0x9A1C91D7,0x95FC253B,0x67AF3428,0x6332AA39,0x91E70E35,0xF88155F6,0xB57E95D9,0x4AECD179,0x32E32DCB,0x946963F3,0x7853182D,0xEFC6F80F
endif
# hle-utility-dialogs: the four calls of savedata, netconf, game sharing and the gamedata install
# dialog, the message dialog's InitStart, and the net module load/unload pair (sceUtility); the
# UMD presence check; and from each net library only its Init and Term call. No connect, create,
# join or scan call can be linked: each net library is pinned to that pair, and the libraries
# with no Init/Term use here (matching, resolver, HTTP, SSL, the registry) are forbidden.
# sceNetInet also carries the four calls every PRX imports from the PSPSDK libc glue's socket
# fallback (Close, Recv, Send, GetErrno, used only on a socket descriptor, which this case never
# opens). Only the two ad hoc libraries are added here: build.mak appends -lpspnet and
# -lpspnet_apctl, and psp-gcc's lib spec appends -lpspnet_inet after the libc group. Naming
# -lpspnet_inet here too would pull InetInit/InetTerm in an earlier link pass than the glue's
# four calls, split the sceNetInet stubs into two runs, and psp-fixup-imports refuses that
# ("stubs out of order").
ifeq ($(CASE),hle-utility-dialogs)
LIBS += -lpspumd -lpspnet_adhocctl -lpspnet_adhoc
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0x34B78343,0x50C4CD57,0x8874DBE0,0xD4B95FFB,0x9790B33C,0x2AD8E239,0x4DB1E739,0x6332AA39,0x91E70E35,0xF88155F6,0x24AC31EB,0xB57E95D9,0x4AECD179,0x32E32DCB,0xC492F751,0x946963F3,0x7853182D,0xEFC6F80F,0x1579A159,0x64D50C56
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUmdUser=0x46EBB729
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNet=0x39AF39A6,0x281928A9
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetInet=0x17943399,0xA9ED66B9,0x8D7284EA,0xCDA85C99,0x7AA671BC,0xFBABE411
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetApctl=0xE2F91F9B,0xB3EDD0EC
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetAdhoc=0xE1D621D7,0xA62C6F57
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetAdhocctl=0xE26F226E,0x9D689E13
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetAdhocMatching --forbid-library sceNetResolver
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceHttp --forbid-library sceSsl --forbid-library sceReg
endif
# hle-utility-netconf-sharing: case 161's netconf and game sharing calls and net module pair only.
# No savedata call, no gamedata install call and no UMD call is linked.
ifeq ($(CASE),hle-utility-netconf-sharing)
LIBS += -lpspnet_adhocctl -lpspnet_adhoc
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0x34B78343,0x2AD8E239,0x4DB1E739,0x6332AA39,0x91E70E35,0xF88155F6,0xC492F751,0x946963F3,0x7853182D,0xEFC6F80F,0x1579A159,0x64D50C56
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNet=0x39AF39A6,0x281928A9
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetInet=0x17943399,0xA9ED66B9,0x8D7284EA,0xCDA85C99,0x7AA671BC,0xFBABE411
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetApctl=0xE2F91F9B,0xB3EDD0EC
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetAdhoc=0xE1D621D7,0xA62C6F57
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetAdhocctl=0xE26F226E,0x9D689E13
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetAdhocMatching --forbid-library sceNetResolver
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceHttp --forbid-library sceSsl --forbid-library sceReg
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceUmdUser
endif
# hle-utility-attended-netconf (189): netconf's four calls, the net module pair, and from sceNet,
# sceNetInet and sceNetApctl only their Init and Term calls (sceNetInet with the libc glue's four,
# as for 161). No ad hoc library, UMD call or other dialog can be linked.
ifeq ($(CASE),hle-utility-attended-netconf)
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0x34B78343,0x4DB1E739,0x6332AA39,0x91E70E35,0xF88155F6,0x1579A159,0x64D50C56
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNet=0x39AF39A6,0x281928A9
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetInet=0x17943399,0xA9ED66B9,0x8D7284EA,0xCDA85C99,0x7AA671BC,0xFBABE411
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetApctl=0xE2F91F9B,0xB3EDD0EC
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetAdhoc --forbid-library sceNetAdhocctl
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetAdhocMatching --forbid-library sceNetResolver
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceHttp --forbid-library sceSsl --forbid-library sceReg
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceUmdUser
endif
# hle-utility-attended-sharing (190): game sharing's four calls, the net module pair, and from
# sceNet, sceNetAdhoc and sceNetAdhocctl only their Init and Term calls. No apctl, UMD or other
# dialog call can be linked.
ifeq ($(CASE),hle-utility-attended-sharing)
LIBS += -lpspnet_adhocctl -lpspnet_adhoc
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0x34B78343,0xC492F751,0x946963F3,0x7853182D,0xEFC6F80F,0x1579A159,0x64D50C56
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNet=0x39AF39A6,0x281928A9
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetInet=0x8D7284EA,0xCDA85C99,0x7AA671BC,0xFBABE411
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetAdhoc=0xE1D621D7,0xA62C6F57
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetAdhocctl=0xE26F226E,0x9D689E13
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetApctl
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetAdhocMatching --forbid-library sceNetResolver
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceHttp --forbid-library sceSsl --forbid-library sceReg
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceUmdUser
endif
# hle-utility-attended-gamedata (191): the gamedata install dialog's four calls, the UMD presence
# check of its precheck, and no net call or other dialog.
ifeq ($(CASE),hle-utility-attended-gamedata)
LIBS += -lpspumd
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0x34B78343,0x24AC31EB,0xB57E95D9,0x4AECD179,0x32E32DCB
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUmdUser=0x46EBB729
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetInet=0x8D7284EA,0xCDA85C99,0x7AA671BC,0xFBABE411
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNet --forbid-library sceNetApctl
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetAdhoc --forbid-library sceNetAdhocctl
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetAdhocMatching --forbid-library sceNetResolver
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceHttp --forbid-library sceSsl --forbid-library sceReg
endif
# hle-adhocctl-switch (204): the WLAN switch and power state (never sceWlanGetEtherAddr, the
# console's MAC), the net module pair, Init and Term of sceNet and sceNetAdhoc, and from
# sceNetAdhocctl its Init, Term, AddHandler, DelHandler, GetState, Create, Connect, Scan,
# Disconnect and GetScanInfo. No socket, matching, game mode, access point, resolver, HTTP or
# registry call and no dialog can be linked (sceNetInet carries only the libc glue's four).
ifeq ($(CASE),hle-adhocctl-switch)
LIBS += -lpspnet_adhocctl -lpspnet_adhoc -lpspwlan
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0x34B78343,0x1579A159,0x64D50C56
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceWlanDrv=0xD7763699,0x93440B11
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNet=0x39AF39A6,0x281928A9
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetInet=0x8D7284EA,0xCDA85C99,0x7AA671BC,0xFBABE411
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetAdhoc=0xE1D621D7,0xA62C6F57
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetAdhocctl=0xE26F226E,0x9D689E13,0x20B317A0,0x6402490B,0x75ECD386,0xEC0635C1,0x0AD043ED,0x08FFF7A0,0x34401D65,0x81AEE1BE
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetApctl --forbid-library sceNetAdhocMatching
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetResolver --forbid-library sceHttp --forbid-library sceSsl
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceReg --forbid-library sceUmdUser --forbid-library sceOpenPSID
endif
# hle-net-args (230): the net module pair, the WLAN switch pair, sceNet's Init, Term and address text
# calls, Init and Term of sceNetAdhoc, and from sceNetAdhocctl Init, Term, AddHandler, DelHandler and
# GetState. No create, join, connect, scan, disconnect or socket call can be linked, and none that
# reads the console's address.
ifeq ($(CASE),hle-net-args)
LIBS += -lpspnet_adhocctl -lpspnet_adhoc -lpspwlan
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0x34B78343,0x1579A159,0x64D50C56
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceWlanDrv=0xD7763699,0x93440B11
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNet=0x39AF39A6,0x281928A9,0xD27961C9,0x89360950
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetInet=0x8D7284EA,0xCDA85C99,0x7AA671BC,0xFBABE411
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetAdhoc=0xE1D621D7,0xA62C6F57
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetAdhocctl=0xE26F226E,0x9D689E13,0x20B317A0,0x6402490B,0x75ECD386
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetApctl --forbid-library sceNetAdhocMatching
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetResolver --forbid-library sceHttp --forbid-library sceSsl
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceReg --forbid-library sceUmdUser --forbid-library sceOpenPSID
endif
# hle-user-misc (231): the console ID call (its bytes are never recorded) and the CRT's two sceUtility
# calls. No net, registry, disc or menu setting call.
ifeq ($(CASE),hle-user-misc)
LIBS += -lpspopenpsid
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0x34B78343
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceOpenPSID=0xC69BEBCE --forbid-library sceImpose
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetInet=0x8D7284EA,0xCDA85C99,0x7AA671BC,0xFBABE411
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNet --forbid-library sceNetApctl --forbid-library sceNetAdhoc
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetAdhocctl --forbid-library sceReg --forbid-library sceUmdUser
endif
# hle-impose-language (233): the language pair of sceImpose and the CRT's two sceUtility calls.
ifeq ($(CASE),hle-impose-language)
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0x34B78343
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceImpose=0x24FD7BCF,0x36AA6E91
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetInet=0x8D7284EA,0xCDA85C99,0x7AA671BC,0xFBABE411
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNet --forbid-library sceNetApctl --forbid-library sceNetAdhoc
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetAdhocctl --forbid-library sceReg --forbid-library sceUmdUser
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceOpenPSID
endif
# hle-utility-args (232): the four calls of the six dialogs, which get only sizes they refuse. No net
# module, disc or registry call.
ifeq ($(CASE),hle-utility-args)
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0x34B78343,0x50C4CD57,0x8874DBE0,0xD4B95FFB,0x9790B33C,0x2AD8E239,0x9A1C91D7,0x95FC253B,0x67AF3428,0xF6269B82,0xF3F76017,0x4B85C861,0x3DFAEBA9,0x4DB1E739,0x6332AA39,0x91E70E35,0xF88155F6,0x24AC31EB,0xB57E95D9,0x4AECD179,0x32E32DCB,0xC492F751,0x946963F3,0x7853182D,0xEFC6F80F
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetInet=0x8D7284EA,0xCDA85C99,0x7AA671BC,0xFBABE411
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNet --forbid-library sceNetApctl --forbid-library sceNetAdhoc
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetAdhocctl --forbid-library sceReg --forbid-library sceUmdUser
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceOpenPSID
endif
# hle-utility-busy (234): the same calls; only savedata is started, in a mode that shows nothing. No net
# module, disc or registry call.
ifeq ($(CASE),hle-utility-busy)
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0x34B78343,0x50C4CD57,0x8874DBE0,0xD4B95FFB,0x9790B33C,0x2AD8E239,0x9A1C91D7,0x95FC253B,0x67AF3428,0xF6269B82,0xF3F76017,0x4B85C861,0x3DFAEBA9,0x4DB1E739,0x6332AA39,0x91E70E35,0xF88155F6,0x24AC31EB,0xB57E95D9,0x4AECD179,0x32E32DCB,0xC492F751,0x946963F3,0x7853182D,0xEFC6F80F
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetInet=0x8D7284EA,0xCDA85C99,0x7AA671BC,0xFBABE411
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNet --forbid-library sceNetApctl --forbid-library sceNetAdhoc
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetAdhocctl --forbid-library sceReg --forbid-library sceUmdUser
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceOpenPSID
endif
# hle-libc-pointers (236): the CRT's sceUtility call. No net, registry, disc or menu setting call.
ifeq ($(CASE),hle-libc-pointers)
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetInet=0x8D7284EA,0xCDA85C99,0x7AA671BC,0xFBABE411
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNet --forbid-library sceNetApctl --forbid-library sceNetAdhoc
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetAdhocctl --forbid-library sceReg --forbid-library sceUmdUser
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceOpenPSID --forbid-library sceImpose
endif
# hle-async-pools (291): the same.
ifeq ($(CASE),hle-async-pools)
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetInet=0x8D7284EA,0xCDA85C99,0x7AA671BC,0xFBABE411
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNet --forbid-library sceNetApctl --forbid-library sceNetAdhoc
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetAdhocctl --forbid-library sceReg --forbid-library sceUmdUser
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceOpenPSID --forbid-library sceImpose
endif
# hle-adhoc-pdp (207): case 204's set plus sceNetGetLocalEtherAddr and, from sceNetAdhoc, the PDP
# Create, Delete, Send, Recv and GetPdpStat calls. The WLAN MAC call (sceWlanGetEtherAddr), PTP,
# game mode, matching, access point, resolver, HTTP, registry and dialog calls cannot be linked.
# It runs unattended, so its whole import list is pinned (--only-exact-libraries): the fourteen
# libraries below with exactly these NIDs, and nothing from any other library. The display
# call is the case's vblank wait; the threadman set is threadman_user_imports.S; the file,
# Kernel_Library, stdio, memory, module and load-exec sets are the harness's host0 logger and
# the PSPSDK C runtime glue. The file set has no remove, rename, mkdir or rmdir call.
ifeq ($(CASE),hle-adhoc-pdp)
LIBS += -lpspnet_adhocctl -lpspnet_adhoc -lpspwlan
USER_MODE_IMPORT_GATE_ARGS += --only-exact-libraries
USER_MODE_IMPORT_GATE_ARGS += --exact-library ThreadManForUser=0xB7D098C6,0xF8170FBE,0xB011B11F,0x5BF4DD27,0x0DDCD2C9,0x6B30100F,0x87D9223C,0xA9C2CB9A,0x349D6D6C,0xE81CAF8F,0x19CFF145,0xD6DA4BA1,0x446D8DE6,0xCEADEB47,0xEDBA5844,0x60107536,0xF0B7DA1C,0x28B6489C,0x9FA03CD3,0x809CE29B,0xAA73C935,0x293B45B8,0xC11BA8C4,0x74829B76,0x33BE4024,0x17C1684E,0x730ED8BC,0x876DBFAD,0x3F53E640,0xF475845D,0xDF52098F,0x884C9F90,0x4E3A1105,0x278C0DF5,0x2A3D44FF,0x58B1F937,0xBC6FEBC5,0x55C20A00,0x1FB15A32,0x812346E4,0x30FD48F0,0xA66B0120,0xEF9E4C70,0xC07BB470,0xD979E9BF,0x623AE665,0xF6414A71,0xD8199E4C,0xED1410E0,0x56C039B5,0xBED27435,0xAF36D708,0xB736E9FF,0x39810265,0x89B3D48C,0x20FFF560,0xC68D9437,0xD0AEEE87,0x5F32BEAA,0x328F9E52,0x383F7BCC,0x8FFDF9A2,0x402FCF22,0xCD203292,0x94AA61EE,0x7C0DC2A0,0x8125221D,0x86255ADA,0xE9B3061E,0x18260574,0x0D81716A,0x87D4DD36,0xA8E8C846,0x9ACE131E,0xD59EAD2F,0xFCCFAD26,0x2C34E053,0x369ED59D,0x82BC5777,0x6652B8CA,0x7E65B999,0x71BC9871,0x9944F31F,0x75156E8F,0x3B183E26,0x616403BA,0x034A921F,0xB3A59970,0x68DA9E36,0xBD123D9E,0x1181E963,0xD8B299AE,0x627E6F3A,0x64D4540E,0x8218B4DD,0x912354A7,0xE1619D7C,0x94416130,0x8DAFF657,0x32BF938E,0x4A719FB2,0x721067F3
USER_MODE_IMPORT_GATE_ARGS += --exact-library IoFileMgrForUser=0x810C4BC3,0x109F50BC,0x6A638D83,0x42EC03AC,0x27EB27B8,0xB29DDF9C,0xE3EB004C,0xEB092469,0x55F4717D,0xACE946E8
USER_MODE_IMPORT_GATE_ARGS += --exact-library Kernel_Library=0xBEA46419,0x15B6446B
USER_MODE_IMPORT_GATE_ARGS += --exact-library ModuleMgrForUser=0xD675EBB8
USER_MODE_IMPORT_GATE_ARGS += --exact-library StdioForUser=0x172D316E,0xA6BAB2E9,0xF78BA90A
USER_MODE_IMPORT_GATE_ARGS += --exact-library SysMemUserForUser=0xA291F107,0x237DBD4F,0xB6D61D02,0x9D9A5BA1
USER_MODE_IMPORT_GATE_ARGS += --exact-library LoadExecForUser=0x05572A5F
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceDisplay=0x984C27E7
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0x34B78343,0x1579A159,0x64D50C56
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceWlanDrv=0xD7763699,0x93440B11
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNet=0x39AF39A6,0x281928A9,0x0BF0A3AE
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetInet=0x8D7284EA,0xCDA85C99,0x7AA671BC,0xFBABE411
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetAdhoc=0xE1D621D7,0xA62C6F57,0x6F92741B,0x7F27BB5E,0xABED3790,0xDFE53E03,0xC7C1FC57
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceNetAdhocctl=0xE26F226E,0x9D689E13,0x20B317A0,0x6402490B,0x75ECD386,0xEC0635C1,0x34401D65
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetApctl --forbid-library sceNetAdhocMatching
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceNetResolver --forbid-library sceHttp --forbid-library sceSsl
USER_MODE_IMPORT_GATE_ARGS += --forbid-library sceReg --forbid-library sceUmdUser --forbid-library sceOpenPSID
endif
ifeq ($(CASE),cpu-timing)
# The shared probe cleanup checks interrupt state; cpu-timing also calls the
# lightweight-mutex lock/unlock pair through Kernel_Library.
USER_MODE_IMPORT_GATE_ARGS += --exact-library Kernel_Library=0x092968F4,0x5F10D406,0x47A0B729,0xB55249D2,0xBEA46419,0x15B6446B
endif
# The registry cases may import only the eight read-only sceReg calls, exactly: the gate
# below fails the build on any other sceReg NID (a set, create, remove or flush call).
REGISTRY_CASES = registry-readonly registry-font
ifneq ($(filter $(REGISTRY_CASES),$(CASE)),)
LIBS += -lpspreg
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceReg=0x92E41280,0xFA8A5739,0x1D8A762E,0x0CAE832B,0x2C0DB9DD,0x2D211135,0xD4475AA8,0x28A8E98A
endif
# hle-nickname-limit: the two system-parameter Get calls only (the nickname string is read for its
# return and length, never written), and from the registry exactly the seven read calls the guarded
# walk makes: open and close of the registry and of a category, GetKeysNum, GetKeys and GetKeyInfo.
# sceRegGetKeyValue (the nickname bytes) and every set, create, remove and flush call are not
# importable: the gate fails the build on any other sceReg NID.
ifeq ($(CASE),hle-nickname-limit)
LIBS += -lpspreg
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUtility=0xA5DA2406,0x34B78343
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceReg=0x92E41280,0xFA8A5739,0x1D8A762E,0x0CAE832B,0x2C0DB9DD,0x2D211135,0xD4475AA8
endif
# The UMD case reads the drive state only: exactly sceUmdCheckMedium and sceUmdGetDriveStat,
# so a build that imported sceUmdActivate (or any other UMD call) fails the gate.
ifeq ($(CASE),umd-io)
LIBS += -lpspumd
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUmdUser=0x46EBB729,0x6B4A146C
endif
# Raw UMD reads are read-only on the UMD descriptor. The IoFileMgrForUser pin covers the case's
# seek/read/async/stat calls, the durable host0 logger and round-trip cleanup, and the four
# IoFileMgr stubs pulled by PSPSDK libc glue. The source test forbids write/control calls in the
# raw UMD case itself, and the emulator devctl/stdout route is compiled out for this PSP-only case.
ifeq ($(CASE),umd-raw-read)
LIBS += -lpspumd
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceUmdUser=0x46EBB729,0x6B4A146C
USER_MODE_IMPORT_GATE_ARGS += --exact-library IoFileMgrForUser=0x109F50BC,0x27EB27B8,0x3251EA56,0x42EC03AC,0x55F4717D,0x68963324,0x6A638D83,0x810C4BC3,0xA0B5A7C2,0xACE946E8,0xB29DDF9C,0xE23EEC33,0xE3EB004C,0xEB092469,0xF27A9C51
endif
# The font-list case asks the console's own font library for the system font list. It links
# the hand-authored sceLibFont stubs (libfont_imports.S) and may import exactly those five
# calls; it may import nothing from sceReg, so the probe itself can neither open nor create a
# registry category (the only registry reads are the library's own).
ifeq ($(CASE),font-list)
OBJS += $(BUILD_DIR)/libfont_imports.o
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceLibFont=0x67F17ED7,0x574B6FBC,0x27F6E642,0xBC75D85B,0x5333322D --forbid-library sceReg
endif
# The font-userpgf case (#1055) opens project and console PGFs in the resident font library and
# draws glyphs. libfont_imports.S gains its eight extra imports only under -DLIBFONT_USERPGF, so
# the font-list pin above is unchanged; this case is pinned to exactly the thirteen NIDs it calls.
ifeq ($(CASE),font-userpgf)
OBJS += $(BUILD_DIR)/libfont_imports.o
LIBFONT_ASFLAGS = -DLIBFONT_USERPGF
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceLibFont=0x67F17ED7,0x574B6FBC,0x27F6E642,0xBC75D85B,0x5333322D,0xA834319D,0x57FCB733,0xBB8E7FE6,0x3AEA8CB6,0x0DA7535E,0xDCC80C2F,0x980F4895,0xAA3DE7B5 --forbid-library sceReg
endif
# The #6094 font cases link the same thirteen imports and call eight of them.
ifneq ($(filter hle-font-calls hle-font-faults,$(CASE)),)
OBJS += $(BUILD_DIR)/libfont_imports.o
LIBFONT_ASFLAGS = -DLIBFONT_USERPGF
USER_MODE_IMPORT_GATE_ARGS += --exact-library sceLibFont=0x67F17ED7,0x574B6FBC,0x27F6E642,0xBC75D85B,0x5333322D,0xA834319D,0x57FCB733,0xBB8E7FE6,0x3AEA8CB6,0x0DA7535E,0xDCC80C2F,0x980F4895,0xAA3DE7B5 --forbid-library sceReg
endif
ifeq ($(CASE),kernel-misc)
OBJS += $(BUILD_DIR)/threadman_user_imports.o $(BUILD_DIR)/display_user_imports.o
LIBS += -lpspctrl
endif
ifeq ($(CASE),wait-outcomes)
OBJS += $(BUILD_DIR)/threadman_user_imports.o
endif

# The main probe exports module_stop (see "Module lifecycle" in probe.c), so it
# replaces the SDK default syslib export table, which names only module_start
# and module_info. The table is generated into the ignored build directory and
# compiled by the SDK's %.c: %.exp and %.o: %.c rules.
ifneq ($(filter $(BUILD_DIR)/probe.o,$(OBJS)),)
PRX_EXPORTS = $(BUILD_DIR)/probe_exports.exp
endif
# The HLE measurement probe (probe_hle_measure.c) has the same lifecycle, so it
# exports module_stop from the same generated table.
ifneq ($(filter $(BUILD_DIR)/probe_hle_measure.o,$(OBJS)),)
PRX_EXPORTS = $(BUILD_DIR)/probe_exports.exp
endif
# The HLE issue cells (probe_hle_issues.c) repeat that lifecycle.
ifneq ($(filter $(BUILD_DIR)/probe_hle_issues.o,$(OBJS)),)
PRX_EXPORTS = $(BUILD_DIR)/probe_exports.exp
endif
# So do the GE sample-point cells (probe_ge_sample.c).
ifneq ($(filter $(BUILD_DIR)/probe_ge_sample.o,$(OBJS)),)
PRX_EXPORTS = $(BUILD_DIR)/probe_exports.exp
endif
# And the GE antialiased-line cells (probe_ge_aa_line.c).
ifneq ($(filter $(BUILD_DIR)/probe_ge_aa_line.o,$(OBJS)),)
PRX_EXPORTS = $(BUILD_DIR)/probe_exports.exp
endif
# And the kernel semantics cells (probe_kernel_semantics.c).
ifneq ($(filter $(BUILD_DIR)/probe_kernel_semantics.o,$(OBJS)),)
PRX_EXPORTS = $(BUILD_DIR)/probe_exports.exp
endif
# And the memory-edge cells (probe_memory_edge.c).
ifneq ($(filter $(BUILD_DIR)/probe_memory_edge.o,$(OBJS)),)
PRX_EXPORTS = $(BUILD_DIR)/probe_exports.exp
endif
# And the DMAC transfer-time cells (probe_dmac_timing.c).
ifneq ($(filter $(BUILD_DIR)/probe_dmac_timing.o,$(OBJS)),)
PRX_EXPORTS = $(BUILD_DIR)/probe_exports.exp
endif
# And the instruction trace (probe_insn_trace.c).
ifneq ($(filter $(BUILD_DIR)/probe_insn_trace.o,$(OBJS)),)
PRX_EXPORTS = $(BUILD_DIR)/probe_exports.exp
endif
# The self stop-unload helper (probe_hle_self_stop_helper.c) exports module_stop too.
ifneq ($(filter $(BUILD_DIR)/probe_hle_self_stop_helper.o,$(OBJS)),)
PRX_EXPORTS = $(BUILD_DIR)/probe_exports.exp
endif
# And the module_start thread cell (probe_module_start.c), which defines its own module_stop.
ifneq ($(filter $(BUILD_DIR)/probe_module_start.o,$(OBJS)),)
PRX_EXPORTS = $(BUILD_DIR)/probe_exports.exp
endif
# #6094's helper module (case 242) has both entries.
ifeq ($(CASE),hle-module-calls-helper)
PRX_EXPORTS = $(BUILD_DIR)/probe_exports.exp
endif
# The #3939 helpers (probe_hle_nostart_helper.c) have no module_start: each export table names
# only what that helper defines.
ifeq ($(CASE),hle-nostart-helper)
PRX_EXPORTS = $(BUILD_DIR)/nostart_exports.exp
else ifeq ($(CASE),hle-stoponly-helper)
PRX_EXPORTS = $(BUILD_DIR)/stoponly_exports.exp
else ifeq ($(CASE),hle-nostart-lib-helper)
PRX_EXPORTS = $(BUILD_DIR)/nostart_lib_exports.exp
endif

PSPSDK = $(shell psp-config --pspsdk-path)
ifeq ($(strip $(PSPSDK)),)
$(error PSPDEV/PSPSDK is not available: psp-config --pspsdk-path failed)
endif
include $(PSPSDK)/lib/build.mak

# Fail closed if psp-fixup-imports reports out-of-order stubs (issue #400),
# then run the user-mode import gate on the fixed-up ELF: a user-mode probe
# that imports a kernel-only library (*_driver, *ForKernel, ...) cannot load
# on the PSP, so the build stops and names the library and its NIDs.
# .DELETE_ON_ERROR removes a rejected ELF so a later make cannot package it.
PYTHON ?= python3
USER_MODE_IMPORT_GATE = $(FIXTURE_DIR)../../../tools/psp_oracle/user_mode_imports.py
FIXUP = bash -c 'out=$$(psp-fixup-imports "$$1" 2>&1); rc=$$?; test -n "$$out" && echo "$$out"; echo "$$out" | grep -q "stubs out of order" && exit 1; test $$rc -eq 0 || exit $$rc; exec "$(PYTHON)" "$(USER_MODE_IMPORT_GATE)" $(USER_MODE_IMPORT_GATE_ARGS) "$$1"' --
# The #3939 helpers call no import, so they have no .lib.stub section for psp-fixup-imports to
# fix up (it stops with "no .lib.stub section found"); the user-mode import gate still runs.
ifneq ($(filter hle-nostart-helper hle-stoponly-helper hle-nostart-lib-helper,$(CASE)),)
FIXUP = bash -c 'exec "$(PYTHON)" "$(USER_MODE_IMPORT_GATE)" $(USER_MODE_IMPORT_GATE_ARGS) "$$1"' --
endif
.DELETE_ON_ERROR:

# Make judges staleness by file times alone, but the case selects the flags every
# object is compiled with (PSP_ORACLE_CASE, the embedded build commit, A3_CASE,
# DMAC_SIZE_REQUEST), the libraries the ELF links, and the PARAM.SFO memory size.
# Without a dependency on that selection, `make CASE=a` then `make CASE=b` linked
# case a's objects into case b's PRX, or failed to link when case b dropped a
# library case a's objects import. The stamp holds the selection and the FORCE
# rule rewrites it only when its content changes, so a new CASE (or commit)
# rebuilds every linked object and PARAM.SFO while an unchanged rebuild stays a
# no-op; the ELF and PRX follow from the objects. The stamp is not an ELF
# prerequisite, so the SDK link rule's $^ still names only objects.
BUILD_CONFIG = CASE=$(CASE) CFLAGS=$(CFLAGS) LIBS=$(LIBS) SFOFLAGS=$(SFOFLAGS)
BUILD_CONFIG_STAMP = $(BUILD_DIR)/build-config.stamp
EXTRA_CLEAN += $(BUILD_CONFIG_STAMP)
$(OBJS) $(PSP_EBOOT_SFO): $(BUILD_CONFIG_STAMP)
$(BUILD_CONFIG_STAMP): FORCE
	@printf '%s\n' '$(subst ','\'',$(BUILD_CONFIG))' > $@.tmp; \
	if cmp -s $@.tmp $@; then rm -f $@.tmp; \
	else echo "build configuration changed (CASE=$(CASE)): rebuilding objects"; mv -f $@.tmp $@; fi
.PHONY: FORCE
FORCE:

# The SDK's generic `%.o: %.c` rule expects source and object to share a
# directory. Keep the source at the fixture root while placing all generated
# objects under the ignored build directory.
$(BUILD_DIR)/probe.o: probe.c registry_walk.h font_files.h umd_io.h font_list.h
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/probe_exports.exp: Makefile
	printf '%s\n' 'PSP_BEGIN_EXPORTS' 'PSP_EXPORT_START(syslib, 0, 0x8000)' \
		'PSP_EXPORT_FUNC_HASH(module_start)' 'PSP_EXPORT_FUNC_HASH(module_stop)' \
		'PSP_EXPORT_VAR_HASH(module_info)' 'PSP_EXPORT_END' 'PSP_END_EXPORTS' > $@

$(BUILD_DIR)/nostart_exports.exp: Makefile
	printf '%s\n' 'PSP_BEGIN_EXPORTS' 'PSP_EXPORT_START(syslib, 0, 0x8000)' \
		'PSP_EXPORT_VAR_HASH(module_info)' 'PSP_EXPORT_END' 'PSP_END_EXPORTS' > $@

$(BUILD_DIR)/stoponly_exports.exp: Makefile
	printf '%s\n' 'PSP_BEGIN_EXPORTS' 'PSP_EXPORT_START(syslib, 0, 0x8000)' \
		'PSP_EXPORT_FUNC_HASH(module_stop)' 'PSP_EXPORT_VAR_HASH(module_info)' 'PSP_EXPORT_END' \
		'PSP_END_EXPORTS' > $@

$(BUILD_DIR)/nostart_lib_exports.exp: Makefile
	printf '%s\n' 'PSP_BEGIN_EXPORTS' 'PSP_EXPORT_START(syslib, 0, 0x8000)' \
		'PSP_EXPORT_VAR_HASH(module_info)' 'PSP_EXPORT_END' \
		'PSP_EXPORT_START(NkNoStartHelper, 0, 0x0001)' 'PSP_EXPORT_FUNC_HASH(nk_nostart_value)' \
		'PSP_EXPORT_END' 'PSP_END_EXPORTS' > $@

$(BUILD_DIR)/mutex_imports.o: mutex_imports.S
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD_DIR)/threadman_user_imports.o: threadman_user_imports.S
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD_DIR)/kernel_library_tls_imports.o: kernel_library_tls_imports.S
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD_DIR)/display_user_imports.o: display_user_imports.S
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD_DIR)/libfont_imports.o: libfont_imports.S
	$(CC) $(ASFLAGS) $(LIBFONT_ASFLAGS) -c $< -o $@

$(BUILD_DIR)/probe_hle_measure.o: probe_hle_measure.c probe_hle_harness.h
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/probe_hle_issues.o: probe_hle_issues.c hle_vfpu_cells.h probe_hle_harness.h
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/probe_ge_sample.o: probe_ge_sample.c probe_hle_harness.h
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/probe_ge_aa_line.o: probe_ge_aa_line.c probe_hle_harness.h
	$(CC) $(CFLAGS) -c $< -o $@

ifeq ($(CASE),solid-triangle-8888-v1)
GE_SOLID_PROTOCOL_DIR = $(FIXTURE_DIR)../../../tools
$(BUILD_DIR)/probe_ge_sample.o: $(BUILD_DIR)/ge_solid_triangle_inputs.h
$(BUILD_DIR)/ge_solid_triangle_inputs.h: ge_corpus.json $(GE_SOLID_PROTOCOL_DIR)/psp_oracle/protocol.py
	"$(PYTHON)" -B -c 'import sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); from psp_oracle.protocol import ge_solid_triangle_header; print(ge_solid_triangle_header(Path(sys.argv[2])))' "$(GE_SOLID_PROTOCOL_DIR)" "$<" > "$@.tmp" && mv "$@.tmp" "$@"
EXTRA_CLEAN += $(BUILD_DIR)/ge_solid_triangle_inputs.h
endif

$(BUILD_DIR)/probe_dmac_timing.o: probe_dmac_timing.c probe_hle_harness.h
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/probe_insn_trace.o: probe_insn_trace.c insn_trace_fixtures.h probe_hle_harness.h
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/probe_hle_self_stop_helper.o: probe_hle_self_stop_helper.c
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/probe_hle_nostart_helper.o: probe_hle_nostart_helper.c probe_hle_harness.h
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/probe_module_start.o: probe_module_start.c probe_hle_harness.h
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD_DIR)/probe_kernel_semantics.o: probe_kernel_semantics.c probe_hle_harness.h
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/probe_memory_edge.o: probe_memory_edge.c mem_edge.h probe_hle_harness.h
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/insn_trace_tramp.o: insn_trace_tramp.S
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD_DIR)/hle_power_imports.o: hle_power_imports.S
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD_DIR)/hle_hprm_imports.o: hle_hprm_imports.S
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD_DIR)/hle_ctrl_imports.o: hle_ctrl_imports.S
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD_DIR)/hle_utility_imports.o: hle_utility_imports.S
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD_DIR)/hle_ge_imports.o: hle_ge_imports.S
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD_DIR)/probe_exception_a1.o: probe_exception_a1.c
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/probe_exception_a2.o: probe_exception_a2.c
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/probe_exception_a3.o: probe_exception_a3.c
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/psp_b3.o: psp_b3.c
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/psp_b2.o: psp_b2.c
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/psp_b1.o: psp_b1.c
	$(CC) $(CFLAGS) -c $< -o $@

# Keep the documented `make EBOOT.PBP` invocation while storing generated files
# under the ignored build directory.
.PHONY: EBOOT.PBP
EBOOT.PBP: $(PSP_EBOOT)
