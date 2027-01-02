# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Curated classification metadata for the HLE registration manifest.

Plain Python data module on purpose, matching tools/compat_overrides.py: this
file is meant to be read and reviewed by humans in diffs, without a
serialization round-trip. tools/hle_manifest.py cross-checks every
entry here against the registrations actually extracted from every runtime HLE
source file (the src/rt/hle*.c files tools/hle_sources.py lists: src/rt/hle.c,
one src/rt/hle_<subsystem>.c per subsystem, and hle_host.c, hle_data.c and
hle_route.c), so stale handler names or NIDs fail the gate instead of rotting
silently.

Classification model (per registered NID):
  fake_success           -- routed to a generic always-success handler (h_ok
                            family), a handler curated as `stub`, or a handler
                            mechanically detected by tools/hle_manifest.py as
                            doing nothing but `(void)s` / logging / `return 0`.
                            The call reports success but performs none of the
                            API's contract. These are the silent-corruption risks
                            issue #71 exists to surface.
  controlled_unsupported -- a dedicated handler that deliberately refuses the
                            operation with the API's own documented error
                            (e.g. the PSMF getters returning PSMF_ERR_NO_DATA
                            until the real demux is connected). Static refusals
                            registered with an explicit PSP error code are also
                            controlled_unsupported. Unsupported, but honest.
  dedicated              -- a handler written for this API. NOT a claim of
                            completeness; see HANDLER_STATUS.

Handler implementation-status values (HANDLER_STATUS):
  complete       -- believed to implement the exercised contract.
  partial        -- real implementation with known gaps.
  compatibility  -- works for the shipped title's usage; not general.
  stub           -- fabricates success; forces classification fake_success.
  controlled_unsupported -- refuses with the API's documented error; forces
                            classification controlled_unsupported.
  unreviewed     -- default for handlers nobody has yet audited. Reported
                    as `dedicated` with status `unreviewed`.
Only deviations from `unreviewed` are listed; keep entries evidence-based and
cite the issue that tracks finishing the handler where one exists.
"""

from typing import NotRequired, TypedDict


class HandlerMetadata(TypedDict):
    status: str
    description: NotRequired[str]
    evidence: NotRequired[list[str]]
    limitation: NotRequired[str]

# Handlers that unconditionally fabricate success for every NID routed to
# them. Anything registered to one of these is classified fake_success.
GENERIC_SUCCESS_HANDLERS = {
    "h_ok",
}

HANDLER_STATUSES = {
    "complete",
    "partial",
    "compatibility",
    "stub",
    "controlled_unsupported",
    "unreviewed",
}

# Curated metadata per reviewed handler. Every handler named here must exist in
# hle.c's extracted registrations (tools/test_hle_manifest.py enforces it).
#
# Semantic status invariants enforced by tools/hle_manifest.py:
#   - 'complete': MUST carry a non-empty 'evidence' list citing contract source
#     (public ABI/doc, source-owned test name, hardware oracle id, or guest-module takeover).
#     Any referenced source files must exist in the repository tree.
#   - 'partial' and 'compatibility': MUST carry a non-empty 'limitation' string.
#     Handlers without recorded limitations must cite a factual gap from code or
#     be marked "limitation not yet reviewed (#341)".
HANDLER_METADATA: dict[str, HandlerMetadata] = {
    # This marker handler is intercepted by sr_syscall; each registration
    # carries its PSP-visible refusal code in sr_hle_register_unsupported.
    "h_ControlledUnsupported": {
        "status": "controlled_unsupported",
        "description": "Intercepted by sr_syscall; carries refusal code in sr_hle_register_unsupported.",
    },
    # Stores g_sdk_version for SDK-dependent paths; the retained-state
    # contract for the variants routed to it is implemented.
    # ReferSemaStatus reads the modeled semaphore: live count, create-time initCount,
    # maxCount, attr and name recorded at create, and the blocked-waiter count.
    "h_ReferSemaStatus": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/semaphores/refer.expected at e614d1e0 (0x80020199 for id 0, an invalid and a deleted one; a size of 0 writes nothing and any other reads back as 0x38)",
            "docs/HARDWARE_ORACLE.md (PSP-KERNEL-STATUS-001: sema-size-zero, sema-size-8, sema-size-40 and sema-size-full)",
            "tests/native/hle_thread_selftest.c:test_sema_refer_status",
        ],
        "limitation": "reports the modeled count, create-time initCount, maxCount, attr, name and blocked-waiter count, and writes as many bytes as the caller's size word asks for, as recorded; the refusal of a bad pointer is the runtime's own",
    },
    "h_SetCompiledSdkVersion": {
        "status": "complete",
        "evidence": [
            "tests/native/sdkver_selftest.c",
            "tools/test_sdkver_c.py",
            "public ABI (PSPSDK sdkver.h: sceKernelSetCompiledSdkVersion)",
        ],
        "description": "Stores g_sdk_version for SDK-dependent paths; retained-state contract verified across all registered variants.",
    },
    "h_GetCompiledSdkVersion": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_kernel_import_sweep_memory_blocks_and_sdk_alias",
            "PSPAutotests tests/misc/sdkver.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "returns the number the last Set call stored; the value before any Set call is 0 here and not measured",
    },
    "h_SysClock2USec": {
        "status": "partial",
        "evidence": [
            "PSP-3000 measured, case sysclock-null (#3429): one NULL output returns 0 and writes the other. Boot 292 measured NULL seconds at 2^32, 0x8000000000000001 and all-ones us, writing the clock's low 32 bits; the unsigned split at 2^32, 0x8000000000000001 and all-ones us; one input alias arrangement at 1234567890 us (seconds into clock.low and microseconds into clock.hi)",
            "PPSSPP 3bc60270eae3069f13dfbfdb7292a7e1375de6f6 Core/HLE/sceKernelTime.cpp sceKernelSysClock2USec, unsigned split with 32-bit outputs",
            "tests/native/hle_thread_selftest.c:test_kernel_import_sweep_sysclock_conversion",
        ],
        "limitation": "Splits the unsigned 64-bit clock bit pattern into 32-bit seconds and remaining microseconds. PSP-3000 measured, case sysclock-null: one NULL output returns 0 and writes the other. With NULL seconds the microseconds output receives the clock's low 32 bits, measured in boot 292 at 2^32, 0x8000000000000001 and all-ones us; the split at 1234567890, 2^32, 0x8000000000000001 and all-ones us; one input alias arrangement at 1234567890 us (seconds into clock.low and microseconds into clock.hi). Other clocks are PPSSPP-derived, not PSP-measured. Both outputs NULL hung the PSP in boot 292 and stops the run by name. A NULL or unreadable clock pointer and an unwritable output are refused by runtime policy.",
    },
    "h_USec2SysClock": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/misc/timeconv.expected at e614d1e0 (0, 0x1337 and 0xffffffff become the low word, the high word is 0, and the call returns 0)",
            "tests/native/hle_thread_selftest.c:test_kernel_usec_sysclock_conversions",
            "tests/native/hle_thread_selftest.c:test_pinned_handlers_1814_1815_1816",
        ],
        "limitation": "writes the microseconds as the low word of the clock and 0 as its high word, as recorded; the refusal of a bad output pointer is the runtime's own",
    },
    "h_USec2SysClockWide": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/misc/timeconv.expected at e614d1e0 (0, 0x1337 and 0xffffffff come back as they are, with a high word of 0)",
            "tests/native/hle_thread_selftest.c:test_kernel_usec_sysclock_conversions",
        ],
        "limitation": "returns the microseconds with a high word of 0, as recorded for three values; no other value is recorded",
    },
    # Suspend/Resume/Rotate are scheduler operations: suspension is a flag on a thread
    # that keeps its wait semantics, rotation moves the head of one priority's ready
    # queue behind its peers.  Measured cells are the DORMANT, double-suspend and
    # resume-of-a-non-suspended-thread codes; the rest is project-defined.
    "h_SuspendThread": {
        "status": "partial",
        "limitation": "suspend is a scheduler flag (no nesting count); a waiting thread still completes its wait while suspended and runs only after resume; DORMANT and double-suspend codes are hardware measured, while the code for suspending UID 0 or the calling thread reuses the thread-object refusal code without a suspend-specific measurement, and interrupt/dispatch-context precedence is unmeasured",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_suspend_resume_errors_and_ready_thread",
            "tests/native/hle_thread_selftest.c:test_suspended_waiter_keeps_wait_semantics",
            "tests/native/sched_selftest.c:test_suspended_wait_still_completes",
        ],
    },
    "h_ResumeThread": {
        "status": "partial",
        "limitation": "resume clears the scheduler suspension flag and applies strict-priority preemption; resume of UID 0 and of a thread that has ended are hardware measured (PSP-THREAD-003), the running caller and a thread that never started answer as pspautotests tests/threads/threads/suspend records (issue #5681), and interrupt/dispatch-context precedence is unmeasured",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_suspend_resume_errors_and_ready_thread",
            "tests/native/sched_selftest.c:test_suspend_resume_error_codes",
        ],
    },
    "h_RotateThreadReadyQueue": {
        "status": "partial",
        "limitation": "moves the head of one priority's first-in, first-out ready queue to its back (0 selects the caller's priority) and yields when the caller leads that queue; the three recorded pspautotests readyqueue.expected cells are reproduced, and a rotation made while dispatch or interrupts are suspended, which puts the caller at the back when it is next interrupted, is not measured",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_ready_queue_recorded_orders",
            "tests/native/hle_thread_selftest.c:test_rotate_ready_queue_selection_order",
            "tests/native/hle_thread_selftest.c:test_rotate_equal_priority_yields_to_peers",
            "tests/native/sched_selftest.c:test_rotate_ready_queue_moves_head_behind_peers",
        ],
    },
    "h_SysClock2USecWide": {
        "status": "partial",
        "evidence": [
            "PSP-KERNEL-MISC-001 sysclock-wide, public confirmation in PR #3078: by-value 1234567890 us returned 0 and wrote 1234 and 567890 to valid outputs",
            "PSP-3000 measured, case sysclock-null (#3429): one NULL output returns 0 and writes the other. Boot 292 measured NULL seconds at 2^32, 0x8000000000000001 and all-ones us, writing the clock's low 32 bits; the split at 2^32, 0x8000000000000001 and all-ones us matches the pointer form",
            "PPSSPP 3bc60270eae3069f13dfbfdb7292a7e1375de6f6 Core/HLE/sceKernelTime.cpp sceKernelSysClock2USecWide, unsigned arithmetic outside the measured values",
            "tests/native/hle_thread_selftest.c:test_unregistered_batch_sysclock_wide",
        ],
        "limitation": "PSP-KERNEL-MISC-001 measures by-value 1234567890 us with valid outputs: it returns 0 and writes seconds 1234 and remaining microseconds 567890. PSP-3000 measured, case sysclock-null: one NULL output returns 0 and writes the other. With NULL seconds the microseconds output receives the clock's low 32 bits, measured in boot 292 at 2^32, 0x8000000000000001 and all-ones us; the split at 2^32, 0x8000000000000001 and all-ones us. Other clocks are PPSSPP-derived, not PSP-measured. The Wide both-NULL case was not run after the pointer form hung the PSP. Both outputs NULL stops the run by name. Unwritable outputs are refused by runtime policy. Ordered alias writes are runtime policy.",
    },
    **{
        "h_Jpeg" + name + "MJpeg": {
            "status": "complete",
            "evidence": [
                f"pspautotests 59f23c04 tests/jpeg/{name.lower()}.expected",
                "tests/native/hle_thread_selftest.c:test_jpeg",
            ],
        }
        for name in ("Init", "Finish", "Create", "Delete")
    },
    "h_JpegDecode": {
        "status": "partial",
        "evidence": [
            "pspautotests 59f23c04 tests/jpeg getoutputinfo, decode, decodes, decodeycbcr and decodeycbcrs",
            "ITU-T T.81 Annexes A, B, C and F",
        ],
        "limitation": "One interleaved 8-bit baseline 4:2:0 scan with tables. Odd edges, damaged streams and exact RGB rounding are unmeasured. Null YCbCr output does not reproduce stray writes.",
    },
    "h_JpegCsc": {
        "status": "partial",
        "evidence": [
            "pspautotests 59f23c04 tests/jpeg csc.expected and mjpegcsc.expected",
            "xerpi, sceJpegMJpegCscWithColorOption, <https://pastebin.com/u846zvbK> (signature and formats)",
        ],
        "limitation": "Planar full-range conversion. MJpeg edge writes and rounding are approximate. A width of 0 stops by name: which pixels a PSP writes then is unmeasured. ColorOption formats 0 through 3 are unmeasured. Other options stop by name.",
    },
    "h_JpegUnknown": {
        "status": "controlled_unsupported",
        "description": "DecompressAllImage and 9B36444C stop by name. Neither has a recorded contract.",
    },
    # sceMp3 low-level pair (#2640): the second tier of AGENTS.md section 7.
    "h_Mp3LowLevelInit": {
        "status": "partial",
        "evidence": [
            "PPSSPP 0028f30da6784570264a41ef6cce1c3963692ea7 Core/HLE/sceMp3.cpp sceMp3LowLevelInit, a context under any caller-chosen handle number, replacing one already held there",
            "JPCSP 00ac4d6daedd src/jpcsp/HLE/modules/sceMp3.java checkInitId: both low-level calls require a reserved handle",
            "tests/native/hle_thread_selftest.c:test_mp3_low_level",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured. Takes any handle number without sceMp3InitResource and ignores its second argument, as the #2640 checklist asks; JPCSP instead requires a reserved handle 0 or 1. A low-level context does not count against the two reserved handles, and the stream and format calls answer its number as an unused one.",
    },
    "h_Mp3LowLevelDecode": {
        "status": "partial",
        "evidence": [
            "PPSSPP 0028f30da6784570264a41ef6cce1c3963692ea7 Core/HLE/sceMp3.cpp sceMp3LowLevelDecode, one frame from at most 4096 source bytes into stereo s16, the bytes used and PCM bytes written, result 0",
            "PPSSPP v2.0 (30ac244e) Core/HLE/sceMp3.cpp and Core/HW/SimpleAudioDec.cpp: up to 4096 readable bytes, with the count depending on the decoder",
            "PPSSPP bundled FFmpeg b87f7c6d522d (libavcodec 57.24.102) libavcodec/mpegaudiodec_template.c decode_frame: leading zero bytes plus one complete frame",
            "JPCSP 00ac4d6daedd src/jpcsp/HLE/modules/sceMp3.java and src/jpcsp/media/codec/mp3/Mp3Decoder.java: input length, frame byte count and error handling",
            "tests/native/hle_thread_selftest.c:test_mp3_low_level",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured. For a complete frame, the count includes leading zeros and the frame, as in PPSSPP's bundled FFmpeg and JPCSP. With libavcodec 57.48.101 or later, PPSSPP counts the whole input packet when it receives a frame. A bad header, fewer than four bytes after leading zeros or an ID3v1 tag gives 0 with no PCM here. JPCSP passes 10000 bytes to its decoder and returns 0x80672001 on decoder error. A frame running past the 4096-byte window stops by name. A reserved handle without low-level Init decodes with its own decoder. Bad pointers return -1, and the 4096 source bytes and 4608 PCM bytes must be mapped (runtime safety policy).",
    },
    "h_Mp3InitResource": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/mp3/initresource.expected (e37443a6, recorded on a PSP): 0 once and twice",
            "tests/native/hle_thread_selftest.c:test_mp3_stream_lifecycle",
            "tests/native/hle_thread_selftest.c:test_mp3_error_paths",
        ],
        "limitation": "both recorded results are reproduced; the caller's wait of 200 us is PPSSPP's, not measured",
    },
    "h_Mp3TermResource": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/mp3/initresource.expected (e37443a6, recorded on a PSP): 0 once, twice and three times; a reserve after it 0x80671201",
            "tests/native/hle_thread_selftest.c:test_mp3_stream_lifecycle",
            "tests/native/hle_thread_selftest.c:test_mp3_error_paths",
        ],
        "limitation": "the recorded results are reproduced and every handle is freed; the caller's wait of 100 us is PPSSPP's, not measured",
    },
    "h_Mp3ReserveMp3Handle": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/mp3/reserve.expected (e37443a6, recorded on a PSP): two handles, then 0x80671201; a start at or past the end 0x80671003; a NULL block reserves a bare handle",
            "tests/native/hle_thread_selftest.c:test_mp3_error_paths",
            "tests/native/hle_thread_selftest.c:test_mp3_stream_lifecycle",
        ],
        "limitation": "the recorded handles and refusals are reproduced; an unreadable block, which crashes a PSP, answers 0x80000103, PPSSPP's choice",
    },
    "h_Mp3ReleaseMp3Handle": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/mp3/release.expected (e37443a6, recorded on a PSP): 0 for a handle, a second release and an unused number; 0x80671001 for -1 and 2",
            "tests/native/hle_thread_selftest.c:test_mp3_error_paths",
            "tests/native/hle_thread_selftest.c:test_mp3_stream_lifecycle",
        ],
        "limitation": "the recorded results are reproduced; releasing a low-level handle is PPSSPP-derived",
    },
    "h_Mp3Init": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/mp3/init.expected (e37443a6, recorded on a PSP): 0x80671102 for an unreserved or bare handle, 0x807F00FD with no frame header, 0 for MPEG-1 layer III",
            "tests/native/hle_thread_selftest.c:test_mp3_error_paths",
            "tests/native/hle_thread_selftest.c:test_mp3_stream_lifecycle",
        ],
        "limitation": "the recorded handle and header refusals are reproduced; the sample rates each SDK version accepts and the caller's wait follow PPSSPP",
    },
    "h_Mp3Decode": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/mp3/stream.expected (e37443a6, recorded on a PSP): 4608 bytes a frame, alternating halves, 0x480 samples more each time",
            "tests/native/hle_thread_selftest.c:test_mp3_stream_lifecycle",
            "tests/native/hle_thread_selftest.c:test_mp3_error_paths",
        ],
        "limitation": "the frame size, the halves and the sample count follow the recording; the samples come from the host decoder, an unmapped output pointer is refused without a measurement, and the caller's wait is PPSSPP's",
    },
    "h_Mp3CheckStreamDataNeeded": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/mp3/checkneeded.expected (e37443a6, recorded on a PSP): 1 on an empty buffer, 0 on a full one, 0x80671102 for an unreserved or bare handle, 0x80671001 for -1 and 2",
            "tests/native/hle_thread_selftest.c:test_mp3_stream_lifecycle",
            "tests/native/hle_thread_selftest.c:test_mp3_error_paths",
        ],
        "limitation": "the recorded results are reproduced; a handle opened by the low-level calls is recorded, and has no test here",
    },
    "h_Mp3GetInfoToAddStreamData": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/mp3/infotoadd.expected (e37443a6, recorded on a PSP): the place, size and file position before and after adding half and the rest; NULL pointers accepted",
            "tests/native/hle_thread_selftest.c:test_mp3_stream_lifecycle",
        ],
        "limitation": "the recorded sequence is reproduced on the project's own tone file; an unmapped pointer is skipped, PPSSPP's choice",
    },
    "h_Mp3NotifyAddStreamData": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/mp3/notifyadd.expected (e37443a6, recorded on a PSP): 0 for sizes 0, -1 and 1, which move the count by that much; 0x80671102 for an unreserved or bare handle",
            "tests/native/hle_thread_selftest.c:test_mp3_notify_past_area_end_reported",
            "tests/native/hle_thread_selftest.c:test_mp3_stream_lifecycle",
        ],
        "limitation": "the count follows the size as recorded; bytes past the stream area are not taken and are reported by name, which is not measured",
    },
    "h_Mp3ResetPlayPosition": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/mp3/stream.expected (e37443a6, recorded on a PSP): the file read to its end and played again",
            "tests/native/hle_thread_selftest.c:test_mp3_stream_lifecycle",
        ],
        "limitation": "rewinds to the stream's start and clears the sample count; the refusals before sceMp3Init follow PPSSPP and have no recorded cell cited here",
    },
    "h_Mp3ResetPlayPositionByFrame": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/mp3/resetposbyframe.expected (e37443a6, recorded on a PSP): frame 0 starts at the first byte, any other one byte before its nominal place",
            "tests/native/hle_thread_selftest.c:test_mp3_stream_lifecycle",
        ],
        "limitation": "the byte positions follow the recording for the tested frame; the refusal of a frame past the end is source-tested",
    },
    "h_Mp3SetLoopNum": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/mp3/setloopnum.expected (e37443a6, recorded on a PSP): 0, with values below 0 read back as -1; 0x80671102 for an unreserved or bare handle",
            "tests/native/hle_thread_selftest.c:test_mp3_stream_lifecycle",
        ],
        "limitation": "0 is pinned; the negative values are implemented as recorded and have no test; a handle opened by the low-level calls is recorded, and has no test here",
    },
    "h_Mp3GetLoopNum": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/mp3/getloopnum.expected (e37443a6, recorded on a PSP): -1 for a new handle, the value set otherwise; 0x80671102 for an unreserved or bare handle",
            "tests/native/hle_thread_selftest.c:test_mp3_stream_lifecycle",
        ],
        "limitation": "the new handle's -1 and a set 0 are pinned; a handle opened by the low-level calls is recorded, and has no test here",
    },
    "h_Mp3GetFrameNum": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/mp3/getframenum.expected (e37443a6, recorded on a PSP): 875 frames for the test file; 0x80671103 before sceMp3Init",
            "tests/native/hle_thread_selftest.c:test_mp3_stream_lifecycle",
        ],
        "limitation": "the count is estimated from the stream's size and the first frame's bit rate, which agrees with the recording's headers; a variable bit rate is not covered; a handle opened by the low-level calls is recorded, and has no test here",
    },
    "h_Mp3GetSumDecodedSample": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/mp3/getsumdecoded.expected (e37443a6, recorded on a PSP): 0 after init and 1152 more for each frame",
            "tests/native/hle_thread_selftest.c:test_mp3_stream_lifecycle",
            "tests/native/hle_thread_selftest.c:test_mp3_error_paths",
        ],
        "limitation": "the recorded counts are reproduced; a handle opened by the low-level calls is recorded, and has no test here",
    },
    "h_Mp3GetMp3ChannelNum": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/mp3/getchannel.expected (e37443a6, recorded on a PSP): 2 for stereo, joint stereo and dual channel, 1 for mono; 0x80671103 before sceMp3Init",
            "tests/native/hle_thread_selftest.c:test_mp3_stream_lifecycle",
            "tests/native/hle_thread_selftest.c:test_mp3_error_paths",
        ],
        "limitation": "stereo and the refusal are pinned; a handle opened by the low-level calls is recorded, and has no test here",
    },
    "h_Mp3GetBitRate": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/mp3/getbitrate.expected (e37443a6, recorded on a PSP): the header's bit rate in kbps; 0x80671103 before sceMp3Init",
            "tests/native/hle_thread_selftest.c:test_mp3_stream_lifecycle",
        ],
        "limitation": "one bit rate is pinned; the recorded table's other rates and the refused free format have no test; a handle opened by the low-level calls is recorded, and has no test here",
    },
    "h_Mp3GetMaxOutputSample": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/mp3/getmaxoutput.expected (e37443a6, recorded on a PSP): 1152 for every MPEG-1 channel mode; 0x80671103 before sceMp3Init",
            "tests/native/hle_thread_selftest.c:test_mp3_stream_lifecycle",
        ],
        "limitation": "1152 is pinned; the value for MPEG-2 is not recorded; a handle opened by the low-level calls is recorded, and has no test here",
    },
    "h_Mp3GetSamplingRate": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/mp3/getsamplerate.expected (e37443a6, recorded on a PSP): 44100 for a 44.1 kHz stream; 0x80671103 before sceMp3Init",
            "tests/native/hle_thread_selftest.c:test_mp3_stream_lifecycle",
            "tests/native/hle_thread_selftest.c:test_mp3_error_paths",
        ],
        "limitation": "44100 and, with a newer SDK version set, 48000 are pinned; the 48000 cell is PPSSPP-derived; a handle opened by the low-level calls is recorded, and has no test here",
    },
    "h_Mp3GetMPEGVersion": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/mp3/getmpegversion.expected (e37443a6, recorded on a PSP): 3 for MPEG-1; 0x80671102 before sceMp3Init",
            "tests/native/hle_thread_selftest.c:test_mp3_stream_lifecycle",
        ],
        "limitation": "the version 3 and the refusal are pinned; a handle opened by the low-level calls is recorded, and has no test here",
    },
    # sceMp4 lifecycle init/finish (PPSSPP-derived, not PSP-measured).
    "h_Mp4Init": {
        "status": "partial",
        "evidence": [
            "PPSSPP 22ceb12c0afa96a801a48feb4f9f69bcbb986d19 Core/HLE/sceMp4.cpp sceMp4Init",
            "tests/native/hle_thread_selftest.c:test_mp4_init_finish_lifecycle",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured. Lifecycle init/finish state only; demux/decode sceMp4 NIDs remain unregistered visible stops.",
    },
    "h_Mp4Finish": {
        "status": "partial",
        "evidence": [
            "PPSSPP 22ceb12c0afa96a801a48feb4f9f69bcbb986d19 Core/HLE/sceMp4.cpp sceMp4Finish",
            "tests/native/hle_thread_selftest.c:test_mp4_init_finish_lifecycle",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured. Lifecycle init/finish state only; demux/decode sceMp4 NIDs remain unregistered visible stops.",
    },
    "h_ReferProfilerNull": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/threads/profiler.expected at e614d1e0 (both calls give NULL, eight times each)",
            "docs/HARDWARE_ORACLE.md (PSP-KERNEL-MISC-001: thread-profiler and global-profiler)",
            "tests/native/hle_thread_selftest.c:test_unregistered_batch_profiler_refer_null",
        ],
        "limitation": "no profiler is modeled, so both sceKernelReferThreadProfiler and sceKernelReferGlobalProfiler always give NULL, as recorded on a PSP without a profiler running",
    },
    "h_CtrlGetSamplingMode": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/ctrl/sampling/sampling.expected at e614d1e0 (returns 0 and gives the mode that the last accepted call set)",
            "docs/HARDWARE_ORACLE.md (PSP-KERNEL-MISC-001: ctrl-sampling-mode)",
            "tests/native/hle_thread_selftest.c:test_unregistered_batch_ctrl_sampling_getter",
            "tests/native/hle_thread_selftest.c:test_ctrl_sampling_mode_cycle_matrix",
        ],
        "limitation": "reports the mode retained by sceCtrlSetSamplingMode but does not change the sampled SceCtrlData; the invalid-pointer error code (ILLEGAL_ADDR) is not hardware measured",
    },
    # The sampling setters' accepted ranges and error codes follow PSPAutotests
    # tests/ctrl/sampling and tests/ctrl/sampling2 (.expected files recorded on a PSP);
    # the stored values do not yet drive sampling (#1390).
    "h_CtrlSetSamplingMode": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_ctrl_sampling_mode_cycle_matrix",
            "PSPAutotests tests/ctrl/sampling (modes 2 and -1 refused with 0x80000107, mode kept)",
        ],
        "limitation": "validates and stores the mode, but digital mode does not yet centre the sampled analog axes (#1390); whether firmware truncates the argument to 8 bits before the range check is not measured",
    },
    "h_CtrlSetSamplingCycle": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_ctrl_sampling_mode_cycle_matrix",
            "PSPAutotests tests/ctrl/sampling2 (0 and 5555..20000 accepted, other cycles refused with 0x800001FE, cycle kept)",
        ],
        "limitation": "validates and stores the cycle, but samples are still latched once per VBLANK whatever the cycle (#1390)",
    },
    "h_CtrlGetSamplingCycle": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_ctrl_sampling_mode_cycle_matrix",
            "PSPAutotests tests/ctrl/sampling (power-on cycle 0, set/get round trip)",
        ],
        "limitation": "reports the cycle retained by sceCtrlSetSamplingCycle; PSPAutotests leaves the NULL out-pointer call out as crashing a PSP, so the ILLEGAL_ADDR refusal used here instead is the runtime's fail-closed choice, not a measured code",
    },
    "h_SetSysClockAlarm": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_sysclock_alarm",
            "PSPAutotests 59f23c04 tests/threads/alarm/set/set.expected and refer/refer.expected",
        ],
        "limitation": "uses the scheduler clock. An invalid clock or status span stops by name. Status during a handler is unmeasured",
    },
    "h_ReferAlarmStatus": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_sysclock_alarm",
            "PSPAutotests 59f23c04 tests/threads/alarm/set/set.expected and refer/refer.expected",
        ],
        "limitation": "uses the scheduler clock. An invalid clock or status span stops by name. Status during a handler is unmeasured",
    },
    "h_PowerUnregitserCallback": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_power_unregister_callback_slots",
            "hrydgard/ppsspp 5116eb341614 scePower table",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, logged once per run. Shares the callback slots of scePowerUnregisterCallback",
    },
    "h_AudioInputInit": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_audio_routing",
            "PSPAutotests 59f23c04 tests/audio/sceaudio/input.expected",
        ],
        "limitation": "first zero-argument values and validation only. Requests for microphone samples stop by name",
    },
    "h_AudioInput": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_audio_routing",
            "PSPAutotests 59f23c04 tests/audio/sceaudio/input.expected",
        ],
        "limitation": "first zero-argument values and validation only. Requests for microphone samples stop by name",
    },
    "h_AudioInputBlocking": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_audio_routing",
            "PSPAutotests 59f23c04 tests/audio/sceaudio/input.expected",
        ],
        "limitation": "first zero-argument values and validation only. Requests for microphone samples stop by name",
    },
    "h_AudioRoutingGetMode": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_audio_routing",
            "PSPAutotests 59f23c04 tests/audio/sceaudio/routing.expected",
        ],
        "limitation": "mode readback and setter results only. The host audio route does not change",
    },
    "h_AudioRoutingSetMode": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_audio_routing",
            "PSPAutotests 59f23c04 tests/audio/sceaudio/routing.expected",
        ],
        "limitation": "mode readback and setter results only. The host audio route does not change",
    },
    "h_AudioRoutingGetVolumeMode": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_audio_routing",
            "PSPAutotests 59f23c04 tests/audio/sceaudio/routing.expected",
        ],
        "limitation": "mode readback and setter results only. The host audio route does not change",
    },
    "h_AudioRoutingSetVolumeMode": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_audio_routing",
            "PSPAutotests 59f23c04 tests/audio/sceaudio/routing.expected",
        ],
        "limitation": "mode readback and setter results only. The host audio route does not change",
    },
    # The scheduler runs alarm handlers in interrupt context at the next service point.
    "h_SetAlarm": {
        "status": "partial",
        "limitation": "the handler runs in interrupt context at the next interrupt-service point once the guest-time deadline passes (so it can run later than the deadline, and only while CPU interrupts are enabled) and a non-zero return re-arms the alarm that many microseconds after the call's scheduled time, as measured (PSP-HLE-INTR-001), so a late call owes the scheduled points it fell behind; whether a return below 100 us is raised to 100 us, as a VTimer handler return is, is not measured; a NULL handler returns the invalid-address code without a measurement, the table holds 4286 alarms before the measured out-of-resources code (PSP-ALARM-001 counted 4289 and 4286; the console's count follows its free kernel memory, which is not modelled), SetAlarm(0) is accepted without a measurement, the interrupt-context rules for blocking waits made from a handler are the per-API ones (unmeasured for most waits)",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_alarm_one_shot_fires_once_at_its_time_with_its_argument",
            "tests/native/hle_thread_selftest.c:test_alarm_rearm_by_return_value",
            "tests/native/sched_selftest.c:test_alarm_rearm_counts_from_the_scheduled_time",
            "tests/native/hle_thread_selftest.c:test_alarm_handler_runs_under_interrupt_context_rules",
            "tests/native/hle_thread_selftest.c:test_alarm_idle_scheduler_advances_to_the_deadline",
            "tests/native/sched_selftest.c:test_alarm_runs_at_its_deadline_in_interrupt_context",
            "tests/native/sched_selftest.c:test_alarm_is_a_wake_source_for_the_idle_scheduler",
        ],
    },
    "h_CancelAlarm": {
        "status": "partial",
        "limitation": "an unknown, cancelled or already-finished alarm UID returns the hardware-measured unknown-alarm code; treating a one-shot that has already fired as unknown (its UID is released when the handler returns 0) is the project's model and is not separately measured",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_alarm_registration_and_error_codes",
            "tests/native/hle_thread_selftest.c:test_alarm_cancel_before_firing_prevents_the_handler",
            "tests/native/sched_selftest.c:test_alarm_cancel_and_ordering",
        ],
    },
    "h_AllocMemoryBlock": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_kernel_import_sweep_memory_blocks_and_sdk_alias",
            "PSPAutotests tests/sysmem/memblock.expected (2ed7c9c5, recorded on a PSP): names, types, sizes, option sizes and type-1 placement deltas",
            "uOFW src/kd/sysmem/memblock.c (MIT): validation order and the AllocPartitionMemory call",
            "tests/native/hle_thread_selftest.c:test_memory_block_high_in_low_based_partition",
            "tests/native/hle_thread_selftest.c:test_memory_blocks_past_256_live",
            "PSPAutotests tests/sysmem/memblock.expected lines 9 and 25 to 33 (774dfddc467ae0cbb7d3d8b22fc271f74135cd38, a third-party recording made on a PSP): type 1 allocates, and a second type-1 block lies its size rounded up to 0x100 below the first",
        ],
        "limitation": "types 0 (Low, the partition's bump and free-list path) and 1 (High, from the top of the arena thread stacks share, 0x100 granularity) allocate, and the type, size, option-size and NULL-name codes are pspautotests-recorded; in a partition based below the runtime stacks a High block lies above the bump region, so the free sizes, which measure that region, do not count it (#2640); the code for an unmapped name or option pointer is uOFW's 0x800200D3, not measured; memory-block UIDs are separate from partition-block UIDs here, while the PSP shares them (memblock.expected Partition usage); the runtime records at most 4096 live blocks, and a request past that stops by name because how many blocks a PSP allows is not measured (#4614)",
    },
    "h_AtracGetAtracID": {
        "status": "partial",
        "evidence": [
            "tools/psp_oracle/manifest.json:PSP-AT3-004",
            "tests/native/hle_thread_selftest.c:test_at3_calls_psp_at3_004",
            "PSPAutotests tests/audio/atrac/ids.expected (e37443a6, recorded on a PSP): after sceAtracReinit(n, m) that many ids of each kind, lowest first",
            "tests/native/hle_thread_selftest.c:test_atrac_context_abi",
            "tests/native/hle_thread_selftest.c:test_atrac_aa3_and_reinit_1379",
        ],
        "limitation": "after a sceAtracReinit the ids follow the recording; before one there are two for ATRAC3+ and two for ATRAC3, as measured",
    },
    "h_AtracReinit": {
        "status": "partial",
        "evidence": [
            "tools/psp_oracle/manifest.json:PSP-AT3-004",
            "tests/native/hle_thread_selftest.c:test_at3_calls_psp_at3_004",
            "PSPAutotests tests/audio/atrac/ids.expected (e37443a6, recorded on a PSP): 0 inside the budget, 0x80000022 beyond it with the ids that fit, 0x80000021 while an id is in use",
            "tests/native/hle_thread_selftest.c:test_atrac_aa3_and_reinit_1379",
        ],
        "limitation": "the recorded budget, grants and busy code are reproduced, a request beyond the budget and a negative count too; the memory the library takes for its contexts is not modeled",
    },
    "h_AtracReleaseAtracID": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/atrac/ids.expected (e37443a6, recorded on a PSP): a released id is handed out again",
            "tests/native/hle_thread_selftest.c:test_atrac_context_abi",
            "tests/native/hle_thread_selftest.c:test_sas_atrac3_322",
        ],
        "limitation": "0x80630005 for an unused id or a SAS track in state 0x10. Release during a decode is unmeasured.",
    },
    "h_AtracSetData": {
        "status": "partial",
        "evidence": [
            "tools/psp_oracle/manifest.json:PSP-AT3-004",
            "tests/native/hle_thread_selftest.c:test_at3_calls_psp_at3_004",
            "PSPAutotests tests/audio/atrac/setdata.expected (e37443a6, recorded on a PSP): 0x80630005 for an id not in use, 0x80630011 for no bytes, 0x80630006 for zeroed data",
            "tests/native/hle_thread_selftest.c:test_atrac_context_abi",
            "tests/native/hle_thread_selftest.c:test_at3_set_data_delay_2048_1096",
            "tests/native/hle_thread_selftest.c:test_atrac_first_piece_too_short_5930",
            "tests/native/hle_thread_selftest.c:test_atrac_riff_size_too_small_5930",
        ],
        "limitation": "the recorded refusals are reproduced for RIFF tracks; 0x80630011 for a first piece that ends before the data chunk, 0x80630006 for a file without one, and playing the data behind a RIFF size that is too small are inferred, not measured (#5930); a buffer of fewer than three frames of a longer track is refused for ATRAC3 as measured, and not for ATRAC3+, which no record covers",
    },
    "h_AtracSetDataAndGetID": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/atrac/setdata.expected (e37443a6, recorded on a PSP): 0x80630006 for zeroed data, an id otherwise",
            "tests/native/hle_thread_selftest.c:test_atrac_context_abi",
            "tests/native/hle_thread_selftest.c:test_atrac_first_piece_too_short_5930",
            "tests/native/hle_thread_selftest.c:test_atrac_stream_ring_wrap",
        ],
        "limitation": "a refused track keeps no id; tracks other than RIFF ATRAC3 and ATRAC3+ are refused; fewer than 44 bytes answer 0x80630011 for ATRAC3 (maintainer report, boot 462, #6158)",
    },
    "h_AtracSetHalfwayBuffer": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK pspatrac3.h)",
            "tests/native/hle_thread_selftest.c:test_atrac_set_entry_points_1379",
        ],
        "limitation": "no recorded cell: the prefix and buffer sizes are kept apart, a prefix larger than the buffer answers 0x80630013 and a refusal changes nothing, all source-tested",
    },
    "h_AtracSetHalfwayBufferAndGetID": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/atrac/getremainframe.expected (e37443a6, recorded on a PSP): the frames left for each halfway size",
            "tests/native/hle_thread_selftest.c:test_atrac_first_piece_too_short_5930",
            "tests/native/hle_thread_selftest.c:test_atrac_set_entry_points_1379",
        ],
        "limitation": "six recorded halfway sizes give the recorded frames on the project's own track of the same shape; fewer than 44 bytes answer 0x80630011 for ATRAC3 (maintainer report, boot 462, #6158); the buffer's completion and its other refusals are source-tested",
    },
    "h_AtracSetMOutData": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK pspatrac3.h)",
            "tests/native/hle_thread_selftest.c:test_atrac_set_entry_points_1379",
        ],
        "limitation": "no recorded cell: a mono track gives mono output and a stereo one answers 0x80630019, source-tested",
    },
    "h_AtracSetMOutDataAndGetID": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK pspatrac3.h)",
            "tests/native/hle_thread_selftest.c:test_atrac_set_entry_points_1379",
            "tests/native/hle_thread_selftest.c:test_atrac_mono_track_decodes_stereo",
        ],
        "limitation": "no recorded cell: a mono track gives mono output and a stereo one answers 0x80630019, source-tested",
    },
    "h_AtracSetMOutHalfwayBuffer": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK pspatrac3.h)",
            "tests/native/hle_thread_selftest.c:test_atrac_set_entry_points_1379",
        ],
        "limitation": "no recorded cell: a halfway buffer with mono output, and 0x80630019 for a stereo track, source-tested",
    },
    "h_AtracSetMOutHalfwayBufferAndGetID": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK pspatrac3.h)",
            "tests/native/hle_thread_selftest.c:test_atrac_set_entry_points_1379",
        ],
        "limitation": "no recorded cell: a halfway buffer with mono output, and 0x80630019 for a stereo track, source-tested",
    },
    "h_AtracAddStreamData": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-AT3-004)",
            "PSPAutotests tests/audio/atrac/addstreamdata.expected and ids.expected (59f23c04)",
            "tests/native/hle_thread_selftest.c:test_atrac_add_halfway",
            "tests/native/hle_thread_selftest.c:test_at3_calls_psp_at3_004",
        ],
        "limitation": "An invalid id returns 0x80630005 and a live id without data returns 0x80630010. A full track refuses even zero with 0x80630009. Overflow returns 0x80630018 without consuming space. Refills after the last queued loop are unmeasured. Interrupt and suspended dispatch calls are unmeasured.",
    },
    "h_AtracDecodeData": {
        "status": "partial",
        "evidence": [
            "at3-decode in tests/fixtures/psp_oracle/README.md",
            "docs/HARDWARE_ORACLE.md (PSP-AT3-004)",
            "PSPAutotests tests/audio/atrac/decode.expected and stream.expected (59f23c04)",
            "tests/native/hle_thread_selftest.c:test_at3_calls_psp_at3_004",
        ],
        "limitation": "Bad ids, unset data and the measured missing second buffer leave outputs alone. Empty (0x80630023) and past-end (0x80630024) calls write zero samples and flags 0 and 1 respectively, leaving remaining frames alone. Successful decodes can block. PCM hashes, bad pointers, interrupts and suspended dispatch are unverified.",
    },
    "h_AtracGetLoopStatus": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-AT3-004)",
            "PSPAutotests tests/audio/atrac/stream.expected (59f23c04, recorded on a PSP)",
            "tests/native/hle_thread_selftest.c:test_at3_calls_psp_at3_004",
        ],
        "limitation": "Status drops to zero past the loop end on the last pass. Bad output addresses and larger loop counts are unmeasured.",
    },
    "h_AtracGetNextDecodePosition": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-AT3-004)",
            "PSPAutotests tests/audio/atrac/stream.expected (59f23c04, recorded on a PSP)",
            "tests/native/hle_thread_selftest.c:test_atrac3plus_start_and_end_5685",
            "tests/native/hle_thread_selftest.c:test_at3_calls_psp_at3_004",
        ],
        "limitation": "Reports the next sample. ATRAC3 with no data gives 0x80630010 and past the end gives 0x80630024. Bad output pointers are unmeasured.",
    },
    "h_AtracResetPlayPosition": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/atrac/resetpos.expected (59f23c04, recorded on a PSP)",
            "tests/native/hle_thread_selftest.c:test_atrac3plus_seek_5685",
            "tests/native/hle_thread_selftest.c:test_atrac_reset_refill_stream",
        ],
        "limitation": "Covers the ATRAC3+ refill and next sample. Damaged frames and a seek with two buffers are unverified.",
    },
    "h_AtracSetSecondBuffer": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/atrac/second/setbuffer.expected (59f23c04, recorded on a PSP)",
            "tests/native/hle_thread_selftest.c:test_atrac_second_buffer_5686",
        ],
        "limitation": "A streamed middle loop takes a second buffer. An end loop gives 0x80630022. Bad spans and replacing a live buffer are unverified.",
    },
    "h_AtracGetNextSample": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-AT3-004)",
            "PSPAutotests tests/audio/atrac/atractest.expected and stream.expected (59f23c04)",
            "tests/native/hle_thread_selftest.c:test_atrac3plus_start_and_end_5685",
            "tests/native/hle_thread_selftest.c:test_at3_calls_psp_at3_004",
        ],
        "limitation": "Checks id and data before writing. The recorded ATRAC3+ track starts at 1680 samples and ends at zero. The bad pointer result and unusual first-frame delays lack a GetNextSample record here. Interrupt and suspended dispatch calls are unmeasured.",
    },
    "h_AtracGetRemainFrame": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/atrac/getremainframe.expected (e37443a6, recorded on a PSP): -1 with all data in memory, the frames left otherwise, 0x80630005 for an unused id",
            "tests/native/hle_thread_selftest.c:test_atrac_context_abi",
            "tests/native/hle_thread_selftest.c:test_atrac_reset_refill_stream",
            "tests/native/hle_thread_selftest.c:test_sas_atrac3_322",
        ],
        "limitation": "all-data, halfway and streamed counts are source-tested, and a context with no data answers 0x80630010 as recorded; a bound SAS track in state 0x10 answers 0x80630040. The low-level API is separate and the recorded code 0x80630031 is not produced here",
    },
    "h_AtracGetSoundSample": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/atrac/getsoundsample.expected (e37443a6, recorded on a PSP): the end sample, with the loop's start and end or -1 for each",
            "tests/native/hle_thread_selftest.c:test_atrac_context_abi",
        ],
        "limitation": "the end sample is pinned, and a context with no data answers 0x80630010 as recorded; an unused id answers 0x80630005 here where the PSP recorded 0x80630010, and the recorded codes for a low-level context (0x80630031, 0x80630040) are not produced here",
    },
    "h_AtracGetStreamDataInfo": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/atrac/replay.expected (e37443a6, recorded on a PSP): the write place, room and file position through a streamed file",
            "tests/native/hle_thread_selftest.c:test_atrac_stream_ring_wrap",
            "tests/native/hle_thread_selftest.c:test_atrac_reset_refill_stream",
            "tests/native/hle_thread_selftest.c:test_atrac_context_abi",
        ],
        "limitation": "the ring's wrap and refill are source-tested on the project's own track; of the recorded offsets only the refill at a loop is replayed, what it answers once the last loop is queued is not measured, and an unmapped pointer is skipped",
    },
    "h_AtracGetSecondBufferInfo": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/atrac/second/getinfo.expected (e37443a6, recorded on a PSP): 0x80630022 with 0 and 0 when no second buffer is needed, 0x80630005 for an unused id",
            "tests/native/hle_thread_selftest.c:test_td24d_hle_batch",
        ],
        "limitation": "the not-needed, unused-id and no-data cells and the recorded positions and sizes of tracks looping in their middle are pinned; the recorded codes for a low-level context (0x80630031, 0x80630040) are not produced here",
    },
    "h_AtracIsSecondBufferNeeded": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/atrac/second/needed.expected (e37443a6, recorded on a PSP): 0 for halfway, unlooped and end-looped tracks, 1 for a track looping in its middle",
            "tests/native/hle_thread_selftest.c:test_td24c_atrac_info_batch",
            "tests/native/hle_thread_selftest.c:test_atrac_set_entry_points_1379",
        ],
        "limitation": "the recorded answers are pinned, 0x80630010 for a context with no data among them; the recorded codes for a low-level context (0x80630031, 0x80630040) are not produced here, and plain ATRAC3 follows ATRAC3+, inferred",
    },
    "h_AtracGetBufferInfoForResetting": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/atrac/resetpos.expected (e37443a6, recorded on a PSP): 0x80630005 with the record untouched for an id not in use, the refill's record otherwise",
            "tests/native/hle_thread_selftest.c:test_atrac_reset_refill_stream",
            "tests/native/hle_thread_selftest.c:test_td24d_hle_batch",
        ],
        "limitation": "the recorded refills of nine samples of a stream and one of a halfway buffer are replayed on the project's own ATRAC3+ track of the same shape; plain ATRAC3 follows the same rule, inferred; both spellings share this handler",
    },
    "h_AtracGetChannel": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/atrac/c0mono.expected (e37443a6, recorded on a PSP): 1 for a mono header, 2 for a stereo one",
            "tests/native/hle_thread_selftest.c:test_td24c_atrac_info_batch",
            "tests/native/hle_thread_selftest.c:test_atrac_mono_track_decodes_stereo",
        ],
        "limitation": "the header's count is reported; a context with no track answers 0 with a count of 0, which is not measured",
    },
    "h_AtracGetOutputChannel": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK pspatrac3.h)",
            "tests/native/hle_thread_selftest.c:test_td24c_atrac_info_batch",
            "tests/native/hle_thread_selftest.c:test_atrac_mono_track_decodes_stereo",
        ],
        "limitation": "no recorded cell cited: 1 for a mono track set by an MOut call and 2 otherwise, matching the samples the decoder writes, source-tested",
    },
    "h_AtracGetBitrate": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/atrac/replay.expected (e37443a6, recorded on a PSP): 64 for the 64 kbps test file",
            "tests/native/hle_thread_selftest.c:test_td24c_atrac_info_batch",
        ],
        "limitation": "taken from the header's bytes per second; whether the PSP derives it from the frame size instead is not measured",
    },
    "h_AtracGetInternalErrorInfo": {
        "status": "partial",
        "evidence": [
            "tools/psp_oracle/manifest.json:PSP-AT3-006",
            "docs/HARDWARE_ORACLE.md (PSP-AT3-006): 0, and 386 after an ATRAC3 frame without sound units",
            "tests/native/hle_thread_selftest.c:test_at3_refusals",
            "tests/native/hle_thread_selftest.c:test_atrac3plus_broken_frame_6251",
            "tests/native/hle_thread_selftest.c:test_td24c_atrac_info_batch",
        ],
        "limitation": "386 is measured for one kind of broken ATRAC3 frame and given for every other one too; 0x20b is recorded for one kind of broken ATRAC3+ frame (PSPAutotests tests/audio/atrac/stream.expected) and given for every other one too; a null or unwritable pointer answers 0x80000103, unmeasured",
    },
    "h_AtracGetMaxSample": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/atrac/replay.expected (e37443a6, recorded on a PSP): 2048 for an ATRAC3+ track",
            "tests/native/hle_thread_selftest.c:test_at3_synthetic_decode_bookkeeping",
            "tests/native/hle_thread_selftest.c:test_atrac_set_entry_points_1379",
        ],
        "limitation": "2048 for ATRAC3+ is recorded, 1024 for ATRAC3 is source-tested",
    },
    "h_AtracSetLoopNum": {
        "status": "partial",
        "evidence": [
            "tools/psp_oracle/manifest.json:PSP-AT3-004",
            "tests/native/hle_thread_selftest.c:test_at3_calls_psp_at3_004",
            "PSPAutotests tests/audio/atrac/replay.expected (e37443a6, recorded on a PSP): 0x80630021 for a track with no loop",
            "tests/native/hle_thread_selftest.c:test_atrac_loop_after_end_6158",
            "tests/native/hle_thread_selftest.c:test_atrac_loop_end_follows_loop_num",
            "tests/native/hle_thread_selftest.c:test_atrac_set_loop_num_bad_id",
        ],
        "limitation": "the count drives the loop, an unused id answers 0x80630005 and a track with no loop 0x80630021, as recorded and measured. A looped track that has ended also answers 0x80630021 (maintainer report, boot 462, whole ATRAC3 track, count 1, #6158). This last answer is inferred for streams, ATRAC3+ and other counts",
    },
    "h_AtracGetContextAddress": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/atrac/reset2.expected (e37443a6, recorded on a PSP): fields read through the context address",
            "tests/native/hle_thread_selftest.c:test_atrac_guest_context_322",
            "tests/native/hle_thread_selftest.c:test_atrac_context_ids_loadexec_322",
            "tests/native/hle_thread_selftest.c:test_atrac_context_state_write_322",
        ],
        "limitation": "the fields SAS and games read are kept in guest memory; an unused id answers 0x80630003, which is not measured, and the rest of the record is not modeled",
    },
    "h_AtracSetAA3DataAndGetID": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK pspatrac3.h)",
            "tests/native/hle_thread_selftest.c:test_atrac_aa3_and_reinit_1379",
        ],
        "limitation": "no AA3 track plays: a well-formed one is refused with 0x80630006 and a malformed one with its own code, and no id is kept; nothing here is measured",
    },
    "h_AtracSetAA3HalfwayBufferAndGetID": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK pspatrac3.h)",
            "tests/native/hle_thread_selftest.c:test_atrac_aa3_and_reinit_1379",
        ],
        "limitation": "no AA3 track plays: a well-formed one is refused with 0x80630006 and a malformed one with its own code, and no id is kept; nothing here is measured",
    },
    "h_GetMemoryBlockAddr": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/sysmem/memblock.expected at e614d1e0 (the addresses of blocks of 1 to 0x10001 bytes)",
            "tests/native/hle_thread_selftest.c:test_kernel_import_sweep_memory_blocks_and_sdk_alias",
            "tests/native/hle_thread_selftest.c:test_memory_blocks_past_256_live",
        ],
        "limitation": "takes only the ids of sceKernelAllocMemoryBlock: that recording gives 0 for an id of sceKernelAllocPartitionMemory, also after it was freed, where this gives 0x800200cb; the refusal of a bad output pointer is not measured",
    },
    "h_FreeMemoryBlock": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/sysmem/memblock.expected at e614d1e0 (0 for a block and 0x800200cb for the same id again)",
            "tests/native/hle_thread_selftest.c:test_kernel_import_sweep_memory_blocks_and_sdk_alias",
            "tests/native/hle_thread_selftest.c:test_memory_blocks_past_256_live",
        ],
        "limitation": "takes only the ids of sceKernelAllocMemoryBlock: that recording frees a block of sceKernelAllocPartitionMemory with it too, where this gives 0x800200cb",
    },
    "h_DisplayWaitVblankStartMulti": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/display/waitcontext.expected (59f23c04, recorded on a PSP)",
            "tests/native/hle_thread_selftest.c:test_alarm_handler_runs_under_interrupt_context_rules",
            "PSPAutotests tests/display/vblankmulti.expected (the Multi block: a count of 3 waits three VBLANK starts)",
            "PSPAutotests tests/display/multiphase.expected (recorded on a PSP: the count starts at the end of the thread's last VBLANK wait, and at least one VBLANK is waited for)",
            "tests/native/hle_thread_selftest.c:test_wc_display_multi_count_signed",
            "tests/native/hle_thread_selftest.c:test_display_multi_wait_counts_from_the_last_wait",
            "tests/native/sched_selftest.c:test_multi_vblank_wait_counts_from_the_last_wait",
        ],
        "limitation": "waits the requested positive count of scheduler VBLANK periods, counted from the end of the thread's last VBLANK wait, and at least one; in an alarm 2 gives 0x80020064 and 0 gives 0x800001fe in either phase. Hardware timing is unmeasured.",
    },
    "h_DisplayWaitVblankStartMultiCB": {
        "status": "partial",
        "limitation": "the requested positive count of scheduler VBLANK periods, counted as the non-CB form does, servicing the caller's callbacks in each; the zero-count and wait-context refusals follow the non-CB form; hardware timing is not measured",
        "evidence": [
            "PSPAutotests tests/display/multiphase.expected (the MultiCB block, as the Multi block)",
            "tests/native/hle_thread_selftest.c:test_display_multi_cb_wait",
            "tests/native/hle_thread_selftest.c:test_display_multi_wait_counts_from_the_last_wait",
            "tests/native/sched_selftest.c:test_multi_vblank_wait_counts_from_the_last_wait",
        ],
    },
    # sceDisplayGetFramePerSec: writes the measured 60000/1001 float refresh
    # rate (59.9400599f) into $f0 under the unified display clock. The API has
    # no parameters; the full observable contract is the float bits.
    "h_DisplayGetFramePerSec": {
        "status": "complete",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_display_frame_per_sec_float_return",
            "tools/test_hle_manifest.py:FindingRuleTests.test_float_return_metadata_is_live_and_dedicated",
            "hardware oracle / issue #80 display-clock measurement (59.9400599f in $f0)",
        ],
        "description": "Writes measured 60000/1001 float refresh rate (59.9400599f) into $f0 under unified display clock.",
    },
    # scePower clock getters, the devkit version word and sceCtrlPeekLatch, measured on the PSP-3000
    # 6.61 oracle 2026-10-15. Defaults are measured; values after a Set call and the non-clearing peek
    # are modelled and say so in their limitations.
    "h_PowerGetPllClockFrequencyFloat": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_power_identity_getters_measured",
            "hardware oracle 2026-10-15 PSP-HLE-POWER-001 case pll-clock-float (0x435E0000 = 222.0)",
            "hardware oracle 2026-10-15 PSP-HLE-POWER-002 case pll-clock-float-v0 ($f0 0x435E0000; $v0 not modelled)",
        ],
        "limitation": "returns the float of the retained PLL clock in $f0: the 222.0 default is measured on PSP-3000 6.61 (PSP-HLE-POWER-001, PSP-HLE-POWER-002), while values after scePowerSetClockFrequency follow the modelled request and are not hardware measured; $v0 is 0, a runtime choice: PSP-HLE-POWER-002 read a different word in $v0 after each call, neither 0 nor the clock, which is not modelled",
    },
    "h_PowerGetCpuClockFrequencyFloat": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_power_identity_getters_measured",
            "hardware oracle 2026-10-15 PSP-HLE-POWER-001 case cpu-clock-float (0x435E0000 = 222.0)",
            "hardware oracle 2026-10-15 PSP-HLE-POWER-002 case cpu-clock-float-v0 ($f0 0x435E0000; $v0 not modelled)",
        ],
        "limitation": "returns the float of the retained CPU clock in $f0: the 222.0 default is measured on PSP-3000 6.61 (PSP-HLE-POWER-001, PSP-HLE-POWER-002), while values after scePowerSetClockFrequency follow the modelled request and are not hardware measured; $v0 is 0, a runtime choice: PSP-HLE-POWER-002 read a different word in $v0 after each call, neither 0 nor the clock, which is not modelled",
    },
    "h_PowerGetBusClockFrequencyFloat": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_power_identity_getters_measured",
            "hardware oracle 2026-10-15 PSP-HLE-POWER-001 case bus-clock-float (0x42DE0000 = 111.0)",
            "hardware oracle 2026-10-15 PSP-HLE-POWER-002 case bus-clock-float-v0 ($f0 0x42DE0000; $v0 not modelled)",
        ],
        "limitation": "returns the float of the retained bus clock in $f0: the 111.0 default is measured on PSP-3000 6.61 (PSP-HLE-POWER-001, PSP-HLE-POWER-002), while values after scePowerSetClockFrequency follow the modelled request and are not hardware measured; $v0 is 0, a runtime choice: PSP-HLE-POWER-002 read a different word in $v0 after each call, neither 0 nor the clock, which is not modelled",
    },
    "h_PowerSetCpuClockFrequency": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_psp_measured_cpu_clock_user_mode_20261024",
            "hardware measurement 2026-10-24, PSP-3000 6.61 user mode at PLL 222 (1 and 222 accepted; 0, 333, 334 and 223 refused with 0x800001fe)",
        ],
        "limitation": "accepts 1..retained PLL and refuses the rest with 0x800001fe, measured only at PLL 222; the clock the getters report after an accepted request is the retained request, not measured",
    },
    "h_PowerSetClockFrequency": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_power_set_clock_frequency_range_checks",
            "PSPAutotests tests/power/freq.expected (2ed7c9c5, recorded on a PSP): (n, n, n / 2) returns 0 for 19..333 and 0x800001fe for -1..18 and 334",
            "PPSSPP scePower.cpp (c9e2afb6): the ranges, and one function behind 0x737486f2, 0xebd177d6 and 0x469989ad",
        ],
        "limitation": "the PLL range is recorded for (n, n, n / 2) only; the independent CPU and bus limits are PPSSPP's and not measured; an accepted request is retained verbatim, while the recording shows the PSP stepping it (19 reads back as PLL 190, CPU 18, bus 95), and PPSSPP's delay on a PLL change is not modelled (#341)",
    },
    "h_PowerSetBusClockFrequency": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_power_set_bus_clock_frequency_autotest",
            "PSPAutotests tests/power/freq.expected (2ed7c9c5, recorded on a PSP): at PLL 222, 1..111 return 0 and -1, 0, 112 return 0x800001fe, and no request moves any clock",
        ],
        "limitation": "validates 1..111 against the measured range at PLL 222 and changes no clock, as measured; at any other retained PLL the range is not measured and the run stops by name",
    },
    "h_CheckThreadStack": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_check_thread_stack_contract",
            "PSPAutotests tests/threads/threads/stackfree.expected (2ed7c9c5, recorded on a PSP): 0xEB0 and 0xAB0 on 0x1000-byte stacks, 0x10 above GetThreadStackFreeSize, main thread above 0x30000",
        ],
        "limitation": "returns the caller's $sp minus its stack's low end, the quantity the recorded cells follow; a $sp outside the calling thread's stack and a call with no current thread are not measured and stop the run by name",
    },
    "h_FontGetNumFontList": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_font_list_contract",
            "PSPAutotests tests/font/fontlist.expected (2ed7c9c5, the console's libfont on a PSP): 18 and error 0 for a live library, 0 and 0x80460002 for a NULL library",
            "hardware measurement 2026-10-15, PSP-3000 6.6.1: the system font list holds 18 fonts (src/rt/flash0_font.c registry rows)",
        ],
        "limitation": "returns the measured 18 for a live library whether or not every index has a served font; a library handle that is not live and a NULL error pointer are not measured and stop the run by name",
    },
    "h_FontNewLib": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/font/newlib.expected (e37443a6, recorded on a PSP): counts above 9 ask for the block of 9 fonts; missing callbacks answer 0x80460003 and a failed allocation 0x80460001",
            "hardware oracle 2026-12-29 PSP-HLE-FONT-CALLS-001: four blocks of 0x4C, 0x4C n, 0x230 n and 0xBD0 bytes for n fonts",
            "tests/native/hle_thread_selftest.c:test_font_lib_lifecycle",
            "tests/native/hle_thread_selftest.c:test_font_measured_contract",
        ],
        "limitation": "the clamped font count, the four blocks and the refused allocation are pinned and missing callbacks answer 0x80460003 as recorded; a block that overlaps a live library or ends past memory is refused without a measurement, and the library's layout beyond the words the tests read is not PSP-checked",
    },
    "h_FontDoneLib": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/font/resolution.expected (e37443a6, recorded on a PSP): a library that was closed is still accepted by later calls",
            "tests/native/hle_thread_selftest.c:test_font_lib_lifecycle",
            "tests/native/hle_thread_selftest.c:test_font_error_ptr_and_done_lib",
        ],
        "limitation": "retires the library and any open font and gives each block back once, the library's four in the measured order; that the open fonts' memory goes back first and that a second call answers 0x80460002 are not measured, and later calls on the closed library are refused or stop by name here where the recording still accepts them",
    },
    "h_FontOpen": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/font/open.expected (e37443a6, recorded on a PSP): 0x80460002 for a NULL library, 0x80460003 for index -1 and 50, 0x80460009 for a fifth open",
            "hardware oracle 2026-12-29 PSP-HLE-FONT-CALLS-001: a handle for each open, as many as the library has fonts, and the memory shared by opens of the same font",
            "tests/native/hle_thread_selftest.c:test_font_measured_contract",
        ],
        "limitation": "the recorded refusals, the handles and the blocks of modes 0 and 1 are reproduced; the blocks have the sizes of the served font, at most those of the console's largest font of its kind, and the order of the last four of the nine is not measured",
    },
    "h_FontOpenUserMemory": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/font/openmem.expected (e37443a6, recorded on a PSP): 0x80460002 for a NULL library, 0x80460003 for a NULL buffer or size 0; sizes -1 and half the file open",
            "tests/native/hle_thread_selftest.c:test_font_lib_lifecycle",
        ],
        "limitation": "the recorded refusals and the block of 0x0C bytes are reproduced, and a size of -1 opens; a size shorter than the font opens on the PSP and is refused here with 0x8046000A",
    },
    "h_FontOpenUserFile": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/font/openfile.expected (e37443a6, recorded on a PSP): 0x80460002 for a NULL library, and mode 0 reads through the library's callbacks",
            "tests/native/hle_thread_selftest.c:test_font_lib_lifecycle",
        ],
        "limitation": "mode 1 opens a file the runtime serves; mode 0, which the recording reads through the game's own open, seek and read callbacks, is refused by name with 0x80010086",
    },
    "h_FontClose": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/font/open.expected (e37443a6, recorded on a PSP): an open font closes and its number of opens goes down",
            "hardware oracle 2026-12-29 PSP-HLE-FONT-CALLS-001: a closed font closes again with 0, and the last close of a font gives its memory back",
            "tests/native/hle_thread_selftest.c:test_font_measured_contract",
            "tests/native/hle_thread_selftest.c:test_font_glyph_image_and_handles",
        ],
        "limitation": "one close per open, and the last one frees the font's memory once; a closed font and the library's own handle answer 0; any other handle answers 0x80460003, which is not measured",
    },
    "h_FontGetFontInfo": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/font/fontinfo.expected (e37443a6, recorded on a PSP): 0x80460003 for a NULL font or a missing output; a closed font still answers",
            "tests/native/hle_thread_selftest.c:test_font_lib_lifecycle",
        ],
        "limitation": "the NULL refusals are reproduced, and a closed font answers until its place is taken; after sceFontDoneLib it is refused, and the 0x108-byte record's values are those of the served font file",
    },
    "h_FontGetCharInfo": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/font/charinfo.expected (e37443a6, recorded on a PSP): 0x80460003 for a NULL font or a missing output; characters the font lacks take the alternate character",
            "tests/native/hle_thread_selftest.c:test_font_measured_contract",
            "tests/native/hle_thread_selftest.c:test_font_lib_lifecycle",
        ],
        "limitation": "the NULL refusals are reproduced, and a closed font answers until its place is taken; after sceFontDoneLib it is refused, and the metrics are those of the served font file",
    },
    "h_FontGetCharGlyphImage": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/font/charglyphimage.expected (e37443a6, recorded on a PSP): 0x80460003 for a NULL font; the drawn pixels of the system font",
            "hardware oracle 2026-12-29 PSP-HLE-FONT-CALLS-001: the letter is added to the buffer, a row is cut at the buffer's width, and only the pixel formats 0 and 2 draw",
            "tests/native/hle_thread_selftest.c:test_font_glyph_image_and_handles",
        ],
        "limitation": "the NULL refusal and the drawing are reproduced; adding with 4 bits a pixel and Korean letters of several parts are not measured, the pixels are those of the served font file, a closed font draws until its place is taken, and an unusable image or bitmap stops by name",
    },
    "h_FontFindOptimumFont": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/font/optimum.expected (e37443a6, recorded on a PSP): 0 with 0x80460002 for a NULL library or style, and the index chosen for each size and style",
            "tests/native/hle_thread_selftest.c:test_font_measured_contract",
        ],
        "limitation": "the recorded refusals and the tested choices are reproduced among the fonts this runtime serves; a closed library, which the recording still answers, stops by name",
    },
    "h_FontSetResolution": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/font/resolution.expected (e37443a6, recorded on a PSP): 1 and infinity answer 0, -1, 0, -1/128 and -infinity 0x80460003, a NULL library 0x80460002",
            "tests/native/hle_thread_selftest.c:test_font_measured_contract",
        ],
        "limitation": "the recorded values are reproduced; a pair with one bad value and NaN are refused without a measurement, and a closed library, which the recording still answers, stops by name",
    },
    "h_FontSetAltCharacterCode": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_font_alt_char_contract",
            "PSPAutotests tests/font/altcharcode.expected (2ed7c9c5, the console's libfont on a PSP): initial 0x005F, codes stored as 16 bits, 0x80460002 for a NULL library, and the GetCharInfo fallback heights",
        ],
        "limitation": "the fallback is kept host-side and used by GetCharInfo and GetCharGlyphImage; the PSP library struct field that holds it is not part of this runtime's library layout, and a library handle that is not live stops the run by name",
    },
    "h_OskUpdate": {
        "status": "partial",
        "evidence": [
            "#363 (PSP-3000 measurements, comments 6330742629 and 6331070692): WRONG_TYPE 0x80110005 before a keyboard starts; 0 in VISIBLE for speed 0 and 1; INVALID_STATUS 0x80110001 in INIT, QUIT and NONE after use",
            "tests/native/hle_thread_selftest.c:test_osk_update_and_shutdown_init_states",
            "tests/native/hle_thread_selftest.c:test_utility_dialog_frame_driven_status",
        ],
        "limitation": "the return codes follow the measured states, and INIT ends on the vblank after InitStart (#1386); Update does not drive the keyboard, whose text is collected from GetStatus (#281), and Update in FINISHED returns 0, which is not measured (#341)",
    },
    "h_OskInitStart": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/utility/dialog/sizes.expected (e37443a6, recorded on a PSP): only 0x40 and 0x44 are accepted from 0 to 0x800, the rest answer INVALID_PARAM_SIZE",
            "tests/native/hle_thread_selftest.c:test_osk_parameter_sizes",
            "tests/native/hle_thread_selftest.c:test_utility_dialog_single_slot",
        ],
        "limitation": "the recorded sizes and the claim on the one dialog slot are reproduced; a refusal while another dialog is active is recorded for the message and Game Sharing dialogs, not for this one, and the parameter block's fields are not measured",
    },
    "h_OskGetStatus": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/utility/dialog/status.expected (e37443a6, recorded on a PSP): WRONG_TYPE while no keyboard has started",
            "#363 (PSP-3000 measurements, comments 6330742629 and 6331070692): the keyboard's states around Update and ShutdownStart",
            "tests/native/hle_thread_selftest.c:test_osk_update_and_shutdown_init_states",
        ],
        "limitation": "the states follow the measured sequence; how many frames each lasts, and the text the player's own keyboard returns, are the runtime's",
    },
    "h_OskShutdown": {
        "status": "partial",
        "evidence": [
            "#363 (PSP-3000 measurements, comments 6330742629 and 6331070692): 0x80110005 before a keyboard starts, 0x80110001 in INIT, VISIBLE and NONE after use, 0 in QUIT",
            "tests/native/hle_thread_selftest.c:test_osk_update_and_shutdown_init_states",
        ],
        "limitation": "the return codes follow the measured states; a second ShutdownStart in FINISHED answers 0 here, which is not measured",
    },
    "h_MsgDialogInit": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/utility/dialog/sizes.expected (e37443a6, recorded on a PSP): only 0x23C, 0x244 and 0x2C4 are accepted from 0 to 0x800, the rest answer INVALID_PARAM_SIZE",
            "PSPAutotests tests/utility/dialog/status.expected (e37443a6, recorded on a PSP): INVALID_STATUS while a savedata dialog is active, a bad size changes no dialog",
            "tests/native/hle_thread_selftest.c:test_utility_dialog_single_slot",
            "tests/native/hle_thread_selftest.c:test_msg_dialog_abort_sequence",
        ],
        "limitation": "the recorded sizes, the one dialog slot and the refusal while another dialog is active are reproduced; sizes above 0x800 and the dialog's option bits are not measured",
    },
    "h_NetDialogInit": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/utility/dialog/sizes.expected (e37443a6, recorded on a PSP): only 0x38, 0x40 and 0x44 are accepted from 0 to 0x800, the rest answer INVALID_PARAM_SIZE",
            "tests/native/hle_thread_selftest.c:test_netconf_parameter_sizes",
            "tests/native/hle_thread_selftest.c:test_utility_dialog_single_slot",
        ],
        "limitation": "the recorded sizes and the one dialog slot are reproduced; the refusal while another dialog is active is recorded for the message and Game Sharing dialogs only, and the timing captures of PSP-HLE-UTILITY-DIALOG-002 are not measurements",
    },
    "h_GamedataDialogInit": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/utility/dialog/sizes.expected (e37443a6, recorded on a PSP): only 0x590 and 0x598 are accepted from 0 to 0x800, the rest answer INVALID_PARAM_SIZE",
            "tests/native/hle_thread_selftest.c:test_storage_dialog_parameter_sizes",
            "tests/native/hle_thread_selftest.c:test_utility_dialog_single_slot",
        ],
        "limitation": "the recorded sizes and the one dialog slot are reproduced; the parameter block's fields and the refusal while another dialog is active are not measured for this dialog",
    },
    "h_SharingDialogInit": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/utility/dialog/sizes.expected (e37443a6, recorded on a PSP): only 0x50, 0x54 and 0x64 are accepted from 0 to 0x800, the rest answer INVALID_PARAM_SIZE",
            "PSPAutotests tests/utility/dialog/status.expected (e37443a6, recorded on a PSP): a bad size answers INVALID_PARAM_SIZE when idle and INVALID_STATUS while a savedata dialog is active",
            "tests/native/hle_thread_selftest.c:test_storage_dialog_parameter_sizes",
            "tests/native/hle_thread_selftest.c:test_utility_dialog_single_slot",
            "tests/native/hle_thread_selftest.c:test_game_sharing_dialog_refused",
        ],
        "limitation": "the recorded sizes and the busy check before the size check are reproduced; no program is ever shared, so the dialog always finishes as a PSP's did with no receiver, 0x80110703 in both result words (PSP-HLE-UTILITY-DIALOG-004, boot 280)",
    },
    "h_SavedataInitStart": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/utility/dialog/sizes.expected (e37443a6, recorded on a PSP): only 0x5C8, 0x5DC and 0x600 are accepted from 0 to 0x800, the rest answer INVALID_PARAM_SIZE",
            "PSPAutotests tests/utility/dialog/status.expected (e37443a6, recorded on a PSP): INVALID_STATUS while a savedata dialog is running or finished",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-SAVEDATA-GETSIZE-001: getsize-missing-secure, getsize-missing-null)",
            "tests/native/hle_thread_selftest.c:test_utility_dialog_single_slot",
        ],
        "limitation": "the recorded sizes, the one dialog slot and the refusal while it is taken are reproduced; the mode's work and result belong to the later calls, and the other fields of the parameter block are not checked here",
    },
    "h_ImposeGetUMDPopup": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_impose_language_mode_pair",
            "PSPSDK 7a228d4b pspimpose.h, hrydgard/ppsspp 5116eb341614 sceImpose.cpp",
        ],
        "limitation": "readback only. Defaults are PPSSPP-derived, not PSP-measured, logged once per run. No host popup or dimming",
    },
    "h_ImposeSetUMDPopup": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_impose_language_mode_pair",
            "PSPSDK 7a228d4b pspimpose.h, hrydgard/ppsspp 5116eb341614 sceImpose.cpp",
        ],
        "limitation": "readback only. Defaults are PPSSPP-derived, not PSP-measured, logged once per run. No host popup or dimming",
    },
    "h_ImposeGetBacklightOffTime": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_impose_language_mode_pair",
            "PSPSDK 7a228d4b pspimpose.h, hrydgard/ppsspp 5116eb341614 sceImpose.cpp",
        ],
        "limitation": "readback only. Defaults are PPSSPP-derived, not PSP-measured, logged once per run. No host popup or dimming",
    },
    "h_ImposeSetBacklightOffTime": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_impose_language_mode_pair",
            "PSPSDK 7a228d4b pspimpose.h, hrydgard/ppsspp 5116eb341614 sceImpose.cpp",
        ],
        "limitation": "readback only. Defaults are PPSSPP-derived, not PSP-measured, logged once per run. No host popup or dimming",
    },
    "h_ImposeGetLanguageMode": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK pspimpose_driver.h: sceImposeGetLanguageMode)",
            "tests/native/hle_thread_selftest.c:test_impose_language_mode_pair",
        ],
        "limitation": "no PSP measurement: reports the language and confirm button of the system settings, or the pair last set; an unwritable pointer is skipped and the call answers 0",
    },
    "h_ImposeSetLanguageMode": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK pspimpose_driver.h: sceImposeSetLanguageMode)",
            "tests/native/hle_thread_selftest.c:test_impose_language_mode_pair",
        ],
        "limitation": "no PSP measurement: stores any language and button value without a range check, and no menu reads it",
    },
    "h_NetInit": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_core_without_network",
            "PSPAutotests tests/net (70e72391, recorded on a PSP): sceNetInit(0x20000, 0x20, 0x1000, 0x20, 0x1000) returns 0 in every net test with no access point connected, and again after sceNetTerm (net/adhoc/socketids)",
        ],
        "limitation": "the library's state and its pool (from the user partition) only: no network stack, no socket and no host network API; the SceNetCallout and SceNetNetintr threads are not created; the PSP results were recorded with the WLAN switch on, and with the console profile's switch off sceNetInit still returns 0 (UNMEASURED; PPSSPP does not consult the switch either); the pool-size and priority codes, the pool's placement and the Init failure codes follow PPSSPP (a behaviour reference, UNMEASURED); a second Init without Term starts over with one pool, but checks its arguments before releasing the first pool, unlike PPSSPP (the PSP's order is UNMEASURED); a pool size whose 256-byte rounding passes 4 GB is refused with NO_MEMORY; core re-Init while Inet is active stops by name",
    },
    "h_NetAdhocctlInit": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/net/adhoc/adhocctl.expected (e37443a6, recorded on a PSP): stacks under 0xC00 0x80410B13, priorities 0 and 0x80 0x80020193, a NULL id or type 3 0x80410B04, a second init 0x80410B07",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-ADHOCCTL-SWITCH-001: adhocsw-init)",
            "issue #6232 (PSP-HLE-NET-ARGS-001 on a PSP-3000, system software 6.61): id type 1 answers 0, type -1 0x80410B04; the stack is checked first, then the type, then the priority",
            "tests/native/hle_thread_selftest.c:test_adhocctl_lone_console",
        ],
        "limitation": "the recorded results are reproduced, except that id type 2 (Game Sharing), which a PSP accepts, stops by name on purpose: Nakagawa never sends a program from the game disc to another console; whether type 1 differs from type 0 after init is not measured, and the id types that no recording has stop by name",
    },
    "h_NetAdhocctlTerm": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/net/adhoc/adhocctl.expected (e37443a6, recorded on a PSP): 0 before init, after init and again",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-ADHOCCTL-SWITCH-001: adhocsw-term)",
            "tests/native/hle_thread_selftest.c:test_adhocctl_lone_console",
            "tests/native/hle_thread_selftest.c:test_adhocctl_teardown",
        ],
        "limitation": "the recorded results are reproduced; a term while a request is in flight is not measured and stops by name",
    },
    "h_NetAdhocctlAddHandler": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/net/adhoc/adhocctl.expected (e37443a6, recorded on a PSP): ids from 0, four in all, then 0x80410B12; NULL 0x80410B04; 0x80410B08 before init",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-ADHOCCTL-SWITCH-001: adhocsw-handler)",
            "tests/native/hle_thread_selftest.c:test_adhocctl_lone_console",
        ],
        "limitation": "the recorded results are reproduced; which id a freed place gives back is not measured",
    },
    "h_NetAdhocctlDelHandler": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/net/adhoc/adhocctl.expected (e37443a6, recorded on a PSP): 0 for a registered id, 0x80410B06 for 100 and -1, 0x80410B08 when not initialized",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-ADHOCCTL-SWITCH-001: adhocsw-term)",
            "issue #6232 (PSP-HLE-NET-ARGS-001 on a PSP-3000, system software 6.61): 0x80410B06 for an id from 0 to 3 that holds no handler",
            "tests/native/hle_thread_selftest.c:test_adhocctl_lone_console",
        ],
        "limitation": "the recorded results are reproduced",
    },
    "h_NetAdhocctlGetState": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/net/adhoc/adhocctl.expected (e37443a6, recorded on a PSP): 0x80410B08 with the output untouched before init, then 0 out of a group and 1 in one",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-ADHOCCTL-SWITCH-001: adhocsw-handler)",
            "tests/native/hle_thread_selftest.c:test_adhocctl_lone_console",
        ],
        "limitation": "the recorded results are reproduced; an unusable output pointer is not measured and stops by name",
    },
    "h_NetAdhocctlGetAdhocId": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/net/adhoc/adhocctl.expected (e37443a6, recorded on a PSP): the 13 bytes passed to init",
            "tests/native/hle_thread_selftest.c:test_adhocctl_lone_console",
        ],
        "limitation": "the recorded bytes are reproduced; the padding after them and an unusable pointer are not measured",
    },
    "h_NetAdhocctlCreate": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/net/adhoc/adhocctl.expected (e37443a6, recorded on a PSP): 0, then event 1 and state 1; dashes, spaces and underscores 0x80410B04; an error event when already in a group",
            "PSPAutotests tests/net/adhoc/ctlinit.expected (e37443a6, recorded on a PSP): a second request while one is in flight 0x80410B10",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-ADHOCCTL-SWITCH-001: adhocsw-create)",
            "tests/native/hle_thread_selftest.c:test_adhocctl_lone_console",
            "tests/native/hle_thread_selftest.c:test_adhocctl_switch_off",
        ],
        "limitation": "a lone console's results and event are reproduced, the event's time within the recorded range; online play and Local play go through the project's own transport, whose timing is not a PSP's; with the WLAN switch off the results are that run's and the error event is an earlier capture's (boot 315)",
    },
    "h_NetAdhocctlConnect": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/net/adhoc/adhocctl.expected (e37443a6, recorded on a PSP): 0, then event 1 and state 1; an error event when already in a group",
            "PSPAutotests tests/net/adhoc/abandon.expected (e37443a6, recorded on a PSP): a disconnect right after it 0x80410B10, and the connect still completes",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-ADHOCCTL-SWITCH-001: adhocsw-connect)",
            "tests/native/hle_thread_selftest.c:test_adhocctl_lone_console",
            "tests/native/hle_thread_selftest.c:test_adhocctl_switch_off",
        ],
        "limitation": "a lone console's results and event are reproduced; joining another console goes through the project's own transport, whose timing is not a PSP's; with the WLAN switch off the results are that run's and the error event is an earlier capture's (boot 315)",
    },
    "h_NetAdhocctlScan": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/net/adhoc/adhocctl.expected (e37443a6, recorded on a PSP): 0, then event 3 and state 0 with an empty list",
            "PSPAutotests tests/net/adhoc/scanstate.expected (e37443a6, recorded on a PSP): state 2 until the event, 772 to 781 ms after the call",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-ADHOCCTL-SWITCH-001: adhocsw-scan)",
            "tests/native/hle_thread_selftest.c:test_adhocctl_lone_console",
            "tests/native/hle_thread_selftest.c:test_adhocctl_switch_off",
        ],
        "limitation": "an empty scan's results, states and event are reproduced; found groups come from the project's own transport and are not measured; with the WLAN switch off the results are that run's and the error event is an earlier capture's (boot 315)",
    },
    "h_NetAdhocctlDisconnect": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/net/adhoc/adhocctl.expected (e37443a6, recorded on a PSP): 0, then event 2 and state 0, in and out of a group",
            "PSPAutotests tests/net/adhoc/abandon.expected (e37443a6, recorded on a PSP): 0x80410B10 while a create or connect is in flight",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-ADHOCCTL-SWITCH-001: adhocsw-create-leave, adhocsw-connect-leave)",
            "tests/native/hle_thread_selftest.c:test_adhocctl_lone_console",
        ],
        "limitation": "the recorded results are reproduced; how long the event takes out of a group is known only as under 500 ms; with the WLAN switch off its result is that run's, and whether it then has an event is not measured",
    },
    "h_NetAdhocctlGetScanInfo": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/net/adhoc/adhocctl.expected (e37443a6, recorded on a PSP): 0 with a size of 0 when nothing was found",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-ADHOCCTL-SWITCH-001: adhocsw-scan-info)",
            "tests/native/hle_thread_selftest.c:test_adhocctl_lone_console",
        ],
        "limitation": "the empty list is recorded; the 28-byte entries of a found group follow PPSSPP and are not measured",
    },
    "h_NetAdhocctlGetPeerList": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/net/adhoc/adhocctl.expected (e37443a6, recorded on a PSP): 0x80410682 with a size of 0 out of a group, 0 with a size of 0 alone in one",
            "tests/native/hle_thread_selftest.c:test_adhocctl_lone_console",
        ],
        "limitation": "a lone console's list is recorded; the entries of other players follow PPSSPP and are not measured",
    },
    "h_NetAdhocctlGetPeerInfo": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/net/adhoc/adhocctl.expected (e37443a6, recorded on a PSP): 0x80410716 for the console's own address and for an unknown one",
            "tests/native/hle_thread_selftest.c:test_adhocctl_lone_console",
        ],
        "limitation": "a lone console's results are recorded; another player's record follows PPSSPP and is not measured",
    },
    "h_WlanGetEtherAddr": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/net/adhoc/scanstate.expected (e37443a6, recorded on a PSP): 0 with the switch on",
            "tests/native/hle_thread_selftest.c:test_console_profile_identity",
        ],
        "limitation": "answers 0 with the profile address. VSH stops without a supplied identity. The refusal of NULL or an unwritable output is unmeasured.",
    },
    "h_OpenPSIDGetOpenPSID": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK pspopenpsid.h: sceOpenPSIDGetOpenPSID)",
            "probe case hle-user-misc, row misc-psid (one PSP-3000, 2026-12-26, boot 436; its record comes with the PSP probes of #6094): answers 0, writes 16 bytes and nothing behind them, the same both times; the bytes were not recorded",
            "tests/native/hle_thread_selftest.c:test_console_profile_identity",
        ],
        "limitation": "answers 0 with the 16 profile bytes. VSH stops without a supplied identity. The refusal of NULL or an unwritable output is the runtime's.",
    },
    "h_NetTerm": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_core_without_network",
            "PSPAutotests tests/net (70e72391, recorded on a PSP): sceNetTerm returns 0 after sceNetInit (net/adhoc/apctl, apctlinit, loopback)",
        ],
        "limitation": "frees the pool and clears the library state; sceNetTerm before sceNetInit returns 0 as PPSSPP does (UNMEASURED); core Term while Inet is active stops by name",
    },
    **{
        "h_" + name: {
            "status": "partial",
            "evidence": [
                "tests/native/hle_thread_selftest.c:" + (
                    "test_net_apctl_lifecycle_without_network" if name.startswith("NetApctl") else "test_inet_sockets"
                ),
                *(f"PSPAutotests tests/net/inet/{case}.expected (49ed32cd, recorded on a PSP)" for case in cases.split()),
            ],
            "limitation": limit,
        }
        for name, cases, limit in (
            ("NetInetSocket", "errors states errnothread", "IPv4 TCP and UDP only. Descriptors 1 to 255 stay in guest state."),
            ("NetInetClose", "errors", "Frees the descriptor and its port. A bad descriptor sets errno 9."),
            ("NetInetBind", "errors bind reuse", "Fixed ports on ANY or loopback. Port zero needs a PSP port allocator."),
            ("NetInetConnect", "errors", "Only TCP to a closed loopback port. No offline result for an internet host."),
            ("NetInetSend", "errors", "Unconnected TCP or UDP without flags. No data leaves the guest."),
            ("NetInetRecv", "errors", "Unconnected TCP with MSG_DONTWAIT. Other reads need a queue or a wait."),
            ("NetInetSelect", "blocking", "Invalid timeout of 1000000 microseconds. Other calls need readiness and waits."),
            ("NetInetGetErrno", "errnothread", "Per guest thread. A short stack returns 0x80410005."),
            ("NetInetGetPspError", "errnothread errors", "Fresh thread, success, bad descriptor and short stack only."),
            ("NetApctlScan", "offline", "Unlinked while disconnected. ScanUser is a separate import."),
            ("NetApctlGetBSSDescIDList", "offline", "Unlinked while disconnected. No list is written."),
            ("NetApctlGetBSSDescEntry", "offline", "Unlinked while disconnected. No entry is written."),
            ("NetGetMallocStat", "offline", "NULL returns 0x80410103. The recording gives no exact peak or free size."),
        )
    },
    "h_HttpGetNetworkPspError": {
        "status": "controlled_unsupported",
        "description": "Named stop. No recorded error word after an offline HTTP request.",
    },
    "h_NetInetInit": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_inet_lifecycle_without_network",
            "PSPAutotests tests/net/adhoc/apctlinit and tests/net/inet/apscan (e37443a681c6a4d562f32b6b48e1f4e36cd69c97, source and expected captures): fresh sceNetInetInit returns 0 after utility module and core Net setup",
        ],
        "limitation": "models only Inet lifecycle state after core Net and both COMMON and INET modules are ready; duplicate Init and unmet setup stop by name; guest pool and thread effects beyond core Net are unmeasured. Socket descriptors are local to this Inet lifetime",
    },
    "h_NetInetTerm": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_inet_lifecycle_without_network",
            "PSPAutotests tests/net/adhoc/apctlinit and tests/net/inet/apscan (e37443a681c6a4d562f32b6b48e1f4e36cd69c97, source and expected captures): active sceNetInetTerm returns 0 before core Net Term and module unload",
        ],
        "limitation": "clears active Inet state before core Net teardown; early or repeated Term and Term with open sockets or active Resolver or Apctl stop by name; LoadExec clears Inet with the process's core Net and module state",
    },
    "h_HttpInit": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/ids.expected (49ed32cd, recorded on a PSP)",
            "PSPAutotests tests/net/http/http.expected (49ed32cd, recorded on a PSP)",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
        ],
        "limitation": "0 after sceNetInit is recorded; a second Init is PPSSPP-derived; Init without core Net, or with a size below 1, stops by name; no memory is taken; unloading its module without an End ends the library too (assumed, not measured)",
    },
    "h_HttpEnd": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/ids.expected (49ed32cd, recorded on a PSP)",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
        ],
        "limitation": "0 with every id deleted is recorded; End without Init or with an id alive is PPSSPP-derived and logged once",
    },
    "h_HttpCreateTemplate": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/ids.expected (49ed32cd, recorded on a PSP)",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
        ],
        "limitation": "offline only; calls before sceHttpInit stop by name; a NULL agent is PPSSPP-derived; the PSP's limit on templates is not measured and the 65th stops",
    },
    "h_HttpCreateConnection": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/ids.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "offline only; calls before sceHttpInit stop by name; an unreadable or empty host stops",
    },
    "h_HttpCreateConnectionWithURL": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/ids.expected (49ed32cd, recorded on a PSP)",
            "PSPAutotests tests/net/http/http.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "offline only; calls before sceHttpInit stop by name; a URL without a scheme stops",
    },
    "h_HttpCreateRequest": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/ids.expected (49ed32cd, recorded on a PSP)",
            "PSPAutotests tests/net/http/http.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "offline only; calls before sceHttpInit stop by name; any method is accepted (recorded); an unreadable path stops",
    },
    "h_HttpCreateRequestWithURL": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/ids.expected (49ed32cd, recorded on a PSP)",
            "PSPAutotests tests/net/http/http.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "offline only; calls before sceHttpInit stop by name; any method is accepted (recorded); an unreadable path stops",
    },
    "h_HttpDeleteTemplate": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/ids.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "offline only; calls before sceHttpInit stop by name",
    },
    "h_HttpDeleteConnection": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/ids.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "offline only; calls before sceHttpInit stop by name",
    },
    "h_HttpDeleteRequest": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/ids.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "offline only; calls before sceHttpInit stop by name",
    },
    "h_HttpSetResolveTimeOut": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/ids.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "offline only; calls before sceHttpInit stop by name; the value has no effect, because a send fails at the host lookup",
    },
    "h_HttpSetResolveRetry": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/ids.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "offline only; calls before sceHttpInit stop by name; the value has no effect, because a send fails at the host lookup",
    },
    "h_HttpSetConnectTimeOut": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/ids.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "offline only; calls before sceHttpInit stop by name; the value has no effect, because a send fails at the host lookup",
    },
    "h_HttpSetSendTimeOut": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/ids.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "offline only; calls before sceHttpInit stop by name; the value has no effect, because a send fails at the host lookup",
    },
    "h_HttpSetRecvTimeOut": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/ids.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "offline only; calls before sceHttpInit stop by name; the value has no effect, because a send fails at the host lookup",
    },
    "h_HttpAddExtraHeader": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/ids.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "offline only; calls before sceHttpInit stop by name; adding a name that is already there stops, because what the mode argument does is not measured",
    },
    "h_HttpDeleteHeader": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/ids.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "offline only; calls before sceHttpInit stop by name",
    },
    "h_HttpSendRequest": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/http.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "always 0x80410402 and never sent, logged each time; recorded with http and a host name; a numeric host stops by name",
    },
    "h_HttpGetStatusCode": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/ids.expected (49ed32cd, recorded on a PSP)",
            "PSPAutotests tests/net/http/http.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "offline only; calls before sceHttpInit stop by name; no request is ever sent, so a live one is 0x80431065; after a failed send only GetContentLength is recorded",
    },
    "h_HttpGetContentLength": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/ids.expected (49ed32cd, recorded on a PSP)",
            "PSPAutotests tests/net/http/http.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "offline only; calls before sceHttpInit stop by name; no request is ever sent, so a live one is 0x80431065; after a failed send only GetContentLength is recorded",
    },
    "h_HttpGetAllHeader": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/ids.expected (49ed32cd, recorded on a PSP)",
            "PSPAutotests tests/net/http/http.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "offline only; calls before sceHttpInit stop by name; no request is ever sent, so a live one is 0x80431065; after a failed send only GetContentLength is recorded",
    },
    "h_HttpReadData": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PSPAutotests tests/net/http/ids.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "offline only; calls before sceHttpInit stop by name; no request is ever sent, so a live one is 0x80431065",
    },
    "h_HttpEnableCookie": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
            "public PSPSDK contract (psphttp.h: 0 on success)",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, and logged once: 0 for a live template or connection; any other id stops by name",
    },
    "h_HttpDisableCookie": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
            "public PSPSDK contract (psphttp.h: 0 on success)",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, and logged once: 0 for a live template or connection; any other id stops by name",
    },
    "h_HttpEnableKeepAlive": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
            "public PSPSDK contract (psphttp.h: 0 on success)",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, and logged once: 0 for a live template or connection; any other id stops by name",
    },
    "h_HttpDisableKeepAlive": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
            "public PSPSDK contract (psphttp.h: 0 on success)",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, and logged once: 0 for a live template or connection; any other id stops by name",
    },
    "h_HttpEnableRedirect": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
            "public PSPSDK contract (psphttp.h: 0 on success)",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, and logged once: 0 for a live template or connection; any other id stops by name",
    },
    "h_HttpDisableRedirect": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
            "public PSPSDK contract (psphttp.h: 0 on success)",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, and logged once: 0 for a live template or connection; any other id stops by name",
    },
    "h_HttpsInit": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
            "public PSPSDK contract (psphttp.h: 0 on success)",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, and logged once: 0; no certificate or cookie is loaded, because no connection is ever made",
    },
    "h_HttpsEnd": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
            "public PSPSDK contract (psphttp.h: 0 on success)",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, and logged once: 0; no certificate or cookie is loaded, because no connection is ever made",
    },
    "h_HttpsLoadDefaultCert": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
            "public PSPSDK contract (psphttp.h: 0 on success)",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, and logged once: 0; no certificate or cookie is loaded, because no connection is ever made",
    },
    "h_HttpEnableCache": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, and logged once: 0 for a live template or connection; any other id stops by name",
    },
    "h_HttpDisableCache": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, and logged once: 0 for a live template or connection; any other id stops by name",
    },
    "h_HttpEnableAuth": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, and logged once: 0 for a live template or connection; any other id stops by name",
    },
    "h_HttpDisableAuth": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, and logged once: 0 for a live template or connection; any other id stops by name",
    },
    "h_HttpInitCache": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, and logged once: 0; nothing is prepared or saved, because no connection is ever made",
    },
    "h_HttpEndCache": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, and logged once: 0; nothing is prepared or saved, because no connection is ever made",
    },
    "h_HttpSaveSystemCookie": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, and logged once: 0; nothing is prepared or saved, because no connection is ever made",
    },
    "h_HttpsInitWithPath": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, and logged once: 0; nothing is prepared or saved, because no connection is ever made",
    },
    "h_HttpLoadSystemCookie": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
            "public PSPSDK contract (psphttp.h: 0 on success)",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, and logged once: 0; no certificate or cookie is loaded, because no connection is ever made",
    },
    "h_HttpsDisableOption": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PPSSPP Core/HLE/sceHttp.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, its argument included, and logged once: 0; no connection is ever made",
    },
    "h_SslInit": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PPSSPP Core/HLE/sceSsl.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
            "public PSPSDK contract (pspssl.h: 0 on success)",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, errors included, and logged once; tracks only whether the library is started; no memory is taken; unloading its module without an End ends the library too (assumed, not measured)",
    },
    "h_SslEnd": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_http_without_network",
            "PPSSPP Core/HLE/sceSsl.cpp (6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655)",
            "public PSPSDK contract (pspssl.h: 0 on success)",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, errors included, and logged once; tracks only whether the library is started; no memory is taken",
    },
    "h_NetResolverInit": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_resolver_lifecycle_without_network",
            "PSPAutotests tests/net/inet/offline (e37443a681c6a4d562f32b6b48e1f4e36cd69c97, source and expected capture): after normal Net/Inet setup, AP Term and a preceding resolver Create/lookup/Stop/Delete, first Init returns 0 and duplicate Init returns 0x80000020",
            "PPSSPP Core/HLE/sceNetResolver.cpp:sceNetResolverInit (cdf563b85c42c275ec2835a0883f48d63a9c9406): Init consults only the initialized flag; equivalence of Init without prior resolver object operations is reference-derived",
        ],
        "limitation": "tracks only lifecycle in the disconnected Inet stack with WLAN on; first Init without prior object operations, and Init after a Term in the same or a later Inet lifetime, are PPSSPP-derived and each logs once; Init outside that stack stops by name",
    },
    "h_NetResolverTerm": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_resolver_lifecycle_without_network",
            "PSPAutotests tests/net/inet/offline (e37443a681c6a4d562f32b6b48e1f4e36cd69c97, source and expected capture): first and repeated Resolver Term return 0 after Init and deletion of the resolver objects",
        ],
        "limitation": "clears active Resolver and permits repeated Term in the same disconnected Inet lifetime with WLAN on; Term without successful Init in this lifetime stops by name; LoadExec resets the lifecycle state",
    },
    "h_NetResolverCreate": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_offline_utilities",
            "PSPAutotests tests/net/inet/offline.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "only the disconnected Inet stack with WLAN on; any other state stops by name; ids count from 1 here, which the recording does not print; the 33rd live resolver stops",
    },
    "h_NetResolverDelete": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_offline_utilities",
            "PSPAutotests tests/net/inet/offline.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "only the disconnected Inet stack with WLAN on; any other state stops by name; with an asynchronous lookup not collected it stops",
    },
    "h_NetResolverStartNtoA": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_offline_utilities",
            "PSPAutotests tests/net/inet/offline.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "only the disconnected Inet stack with WLAN on; any other state stops by name; every lookup fails with 0x80410402 and is logged; no query is made",
    },
    "h_NetResolverStartAtoN": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_offline_utilities",
            "PSPAutotests tests/net/inet/offline.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "only the disconnected Inet stack with WLAN on; any other state stops by name; every lookup fails with 0x80410402 and is logged; NULL pointers stop",
    },
    "h_NetResolverStartNtoAAsync": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_offline_utilities",
            "PSPAutotests tests/net/inet/offline.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "only the disconnected Inet stack with WLAN on; any other state stops by name; the failure is ready at once; an empty or NULL name stops",
    },
    "h_NetResolverStartAtoNAsync": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_offline_utilities",
            "PSPAutotests tests/net/inet/offline.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "only the disconnected Inet stack with WLAN on; any other state stops by name; the failure is ready at once; NULL pointers stop",
    },
    "h_NetResolverPollAsync": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_offline_utilities",
            "PSPAutotests tests/net/inet/offline.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "only the disconnected Inet stack with WLAN on; any other state stops by name; a NULL status is recorded only with nothing to collect and stops otherwise",
    },
    "h_NetResolverWaitAsync": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_offline_utilities",
            "PSPAutotests tests/net/inet/offline.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "only the disconnected Inet stack with WLAN on; any other state stops by name; never waits, because a failed lookup is ready at once; a NULL status stops",
    },
    "h_NetResolverStop": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_offline_utilities",
            "PSPAutotests tests/net/inet/offline.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "only the disconnected Inet stack with WLAN on; any other state stops by name; no lookup is ever running, so 0x8041040a; with an asynchronous lookup not collected it stops",
    },
    "h_NetApctlGetInfo": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_apctl_lifecycle_without_network",
            "PSPAutotests tests/net/inet/offline.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "0x80410a05 while disconnected, recorded for codes 0, 1, 2, 8, 10, 11 and 20 and applied to the others; a call before Init stops by name",
    },
    "h_NetApctlConnect": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_apctl_lifecycle_without_network",
            "PSPAutotests tests/net/inet/offline.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "recorded for profiles 10, 11, 100 and -1, and inferred for 12 to 99; no connection is ever made; profiles 0 to 9 and any other stop by name",
    },
    "h_NetApctlDisconnect": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_apctl_lifecycle_without_network",
            "PSPAutotests tests/net/inet/offline.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "0 while disconnected (recorded), which is the only state here; a call before Init stops by name",
    },
    "h_NetThreadAbort": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_offline_utilities",
            "PSPAutotests tests/net/inet/offline.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "offline only: no call modelled here waits, so an abort of a live thread returns 0 and ends nothing; with ad hoc play on it stops by name",
    },
    "h_NetFreeThreadinfo": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_offline_utilities",
            "PSPAutotests tests/net/inet/offline.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "0 for a live or ended thread and 0x80410104 for an unknown id (recorded); the model discards the thread's Inet error record",
    },
    "h_NetEtherStrton": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_offline_utilities",
            "PSPAutotests tests/net/inet/offline.expected (49ed32cd, recorded on a PSP)",
            "PSPAutotests tests/net/primary/ether.expected (49ed32cd, recorded on a PSP)",
            "issue #6232 (PSP-HLE-NET-ARGS-001 on a PSP-3000, system software 6.61): ten texts and the rule that gives all ten answers",
        ],
        "limitation": "any text follows the rule of the ten recorded ones, which reads 17 characters behind the end of the text too; a text that runs out of guest memory or an unwritable output stops by name",
    },
    "h_NetInetInetAddr": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_offline_utilities",
            "PSPAutotests tests/net/inet/addr.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "the 18 recorded texts and their rule; a part past 32 bits or an unreadable text stops by name",
    },
    "h_NetInetInetAton": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_offline_utilities",
            "PSPAutotests tests/net/inet/addr.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "the 18 recorded texts and their rule; a part past 32 bits or an unreadable text stops by name",
    },
    "h_NetInetInetPton": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_offline_utilities",
            "PSPAutotests tests/net/inet/addr.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "IPv4 only. Families 0 and 23 fail with errno 106. Other families stop by name",
    },
    "h_NetInetInetNtop": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_offline_utilities",
            "PSPAutotests tests/net/inet/addr.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "IPv4 only. Family 0 and short buffers fail with errno 106 and 28. Other families and invalid buffers stop by name",
    },
    "h_NetApctlInit": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_apctl_lifecycle_without_network",
            "PSP #4323 case 205 (PSP-3000, 6.61, WLAN on, Resolver first): with stack 0x1600 priorities 0x08, 0x30 and 0x77 succeed, 0x07 and 0x78 return 0x80020193. At priority 0x30 stacks 0x1ff and 0x200 return 0x80410a0e",
            "PSPAutotests tests/net/adhoc/apctlinit and tests/net/inet/offline (e37443a681c6a4d562f32b6b48e1f4e36cd69c97, source and expected captures): after Net and Inet setup with no access point, sceNetApctlInit(0x1600, 0x30) returns 0, again 0x80410a01, and Init after Term 0 in the same Inet lifetime",
            "PPSSPP Core/HLE/sceNet.cpp:sceNetApctlInit (3bc60270eae3069f13dfbfdb7292a7e1375de6f6): Init consults only the initialized flag, whatever its stack size and priority",
        ],
        "limitation": "disconnected Inet with WLAN on only. No thread is created. The smallest successful stack is unknown. Other successes above 0x200 within priorities 0x08-0x77 are PPSSPP-derived and log once. Init in a later Inet lifetime is PPSSPP-derived and logs once. Unsupported arguments and Inet Term while active stop by name",
    },
    "h_NetApctlTerm": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_apctl_lifecycle_without_network",
            "PSP #4323 case 205 (PSP-3000, 6.61, WLAN on, Resolver first): Term before the first Init returns 0",
            "PSPAutotests tests/net/adhoc/apctlinit and tests/net/inet/offline (e37443a681c6a4d562f32b6b48e1f4e36cd69c97, source and expected captures): Term after Init returns 0 and Term again returns 0, with no handler left added",
        ],
        "limitation": "disconnected Inet with WLAN on only. Term with handlers still added drops them, which is PPSSPP-derived and logs once. Term before Init in a later Inet lifetime stops by name. LoadExec resets Apctl and its handlers",
    },
    "h_NetApctlGetState": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_apctl_lifecycle_without_network",
            "PSP #4323 case 205 (PSP-3000, 6.61, WLAN on, Resolver first): GetState returns 0 and writes state 0",
        ],
        "limitation": "disconnected with WLAN on. 0x80410a0d before Init and after Term, NULL output included, and 0x80410a03 for NULL after Init are recorded (PSPAutotests tests/net/adhoc/apctlinit.expected, 49ed32cd). A call before core Net or the modules are ready, or an invalid output span, stops by name",
    },
    "h_NetApctlAddHandler": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_apctl_lifecycle_without_network",
            "PSP #4323 case 205 (PSP-3000, 6.61, WLAN on, Resolver first): the same callback gets ids 0 and 1. After deleting id 1 a distinct callback gets 1, then a third returns 0x80410a0f",
            "PSPAutotests tests/net/inet/offline (e37443a681c6a4d562f32b6b48e1f4e36cd69c97, source and expected capture): with Apctl initialized and disconnected, a first and a second handler get ids; with those two added, the second function again and NULL return 0x80410a0f; a freed id is given again",
            "PPSSPP Core/HLE/sceNet.cpp:sceNetApctlAddHandler and NetApctl_AddHandler (3bc60270eae3069f13dfbfdb7292a7e1375de6f6): two handlers for a game, checked first, and the lowest free id from 0",
        ],
        "limitation": "callbacks never run while disconnected. A full table takes precedence even over an unmapped handler (PPSSPP-derived). NULL or unmapped handlers with space available and calls outside initialized Apctl stop by name",
    },
    "h_NetApctlDelHandler": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_apctl_lifecycle_without_network",
            "PSP #4323 case 205 (PSP-3000, 6.61, WLAN on, Resolver first): ids 2 and 99 return 0x80410a82. Deleting the duplicate registration succeeds",
            "PSPAutotests tests/net/inet/offline (e37443a681c6a4d562f32b6b48e1f4e36cd69c97, source and expected capture): DelHandler of an added id returns 0, again on the freed id 0x80410a09, and ids 100 and -1 return 0x80410a82",
            "PPSSPP Core/HLE/sceNet.cpp:sceNetApctlDelHandler (3bc60270eae3069f13dfbfdb7292a7e1375de6f6): every id from the two-handler limit up returns 0x80410a82",
        ],
        "limitation": "0x80410a82 for ids from 2 up other than 2, 99, 100 and -1 is PPSSPP-derived. Each modelled error logs once. Outside initialized Apctl it returns 0x80010086, a project decision (UNMEASURED), and deletes nothing",
    },
    "h_NetGetLocalEtherAddr": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_core_without_network",
            "PSPAutotests tests/net (70e72391, recorded on a PSP): 0x80410180 with the buffer untouched before, during and after sceNetApctlInit (net/adhoc/apctlinit) and before an ad hoc group (net/adhoc/adhocctl, net/adhoc/pdp)",
        ],
        "limitation": "always 0x80410180, because no ad hoc group and no access point connection ever starts with no network; the address a PSP returns once one has started is not modelled; the answer before sceNetInit is UNMEASURED",
    },
    "h_NetAdhocctlGetParameter": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_net_core_without_network",
            "tests/native/hle_thread_selftest.c:test_adhoc_online_all_39_handlers_real_tcp",
            "PSPAutotests tests/net (70e72391, recorded on a PSP): before sceNetAdhocctlInit, GetState, AddHandler and Create return NOT_INITIALIZED 0x80410b08 (net/adhoc/adhocctl \"Before init\")",
        ],
        "limitation": "offline before sceNetAdhocctlInit it returns NOT_INITIALIZED (0x80410b08) matching the measured calls; when initialized locally or online (#1139), writes channel, product ID, group name, BSSID, and nickname from console/group state (with the online active state PPSSPP-derived, not PSP-measured; pre-init code and WLAN-off 0x80410b09 remain UNMEASURED)",
    },
    "h_MsgDialogAbort": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_msg_dialog_abort_sequence",
            "tests/native/hle_thread_selftest.c:test_msg_dialog_abort_without_update",
            "tests/native/hle_thread_selftest.c:test_msg_dialog_abort_rows",
            "PSPAutotests tests/utility/msgdialog/abort.expected (2ed7c9c5, recorded on a PSP): the return codes and status sequence before init, during init, while visible, after the next Update and through shutdown",
            "PSPAutotests tests/utility/dialog/abort.expected (5c8d925c, recorded on a PSP): with one Update per vblank, an Abort after 0, 2 or 5 Updates finishes at the dialog's 8th Update and one after 10 at the next; the dialog's own result word (+0x30) is 0 and buttonPressed keeps the game's value",
        ],
        "limitation": "return codes, the Update that finishes at one Update per vblank, the dialog's own result word and an untouched buttonPressed are pspautotests-recorded; the model counts Updates at any pace, which is unmeasured for other paces and differs for one Update every other vblank, where the test's author notes 6 Updates and not 8; the common result written (2, SCE_UTILITY_DIALOG_RESULT_ABORT in PPSSPP's PSPDialog.h) is this model's choice, not PSP-measured and queued for the next PSP matrix run: PPSSPP's message dialog writes no common result on an abort (3bc60270 and v2.0); a person's answer given before the Abort stays in buttonPressed, which is unmeasured",
    },
    "h_FontGetFontList": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_font_list_contract",
            "PSPAutotests tests/font/fontlist.expected (2ed7c9c5, the console's libfont on a PSP): one 0xA8-byte style per font, num 1 writes exactly one, num -1 and 0 write nothing, 0x80460002 for a NULL library and 0x80460003 for NULL styles",
        ],
        "limitation": "writes min(num, 18) styles in index order from the served registry values, of which the capture shows only the first; an index whose font is not served, a library that is not live and an unwritable array stop the run by name",
    },
    "h_PowerGetBatteryLifeTime": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_psp_measured_power_battery_20261024",
            "hardware measurement 2026-10-24, PSP-3000 6.61 (0 on AC; 376 minutes on battery)",
        ],
        "limitation": "reports the two measured samples for the modeled power source (external power by default); no discharge model",
    },
    "h_PowerCheckWlanCoexistenceClock": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_psp_measured_power_battery_20261024",
            "PPSSPP 7fab97c05f9568b17ac79c235b945f568eaf6384 scePower.cpp (model-dependent capability)",
            "docs.rs/pspsdk sys::power::scePowerCheckWlanCoexistenceClock and WlanCoexistenceClock",
        ],
        "limitation": "VSH uses the installed model (PSP-1000 or PSP-2000). Games keep the PSP-1000 limit.",
    },
    "h_PowerGetBatteryChargingStatus": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_psp_measured_power_battery_20261024",
            "hardware measurement 2026-10-24, PSP-3000 6.61 (0 on AC with a full battery and on battery)",
        ],
        "limitation": "reports the modeled charging state, measured 0 on AC with a full battery and on battery; the status of a charging battery is not measured",
    },
    "h_KernelDevkitVersion": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_kernel_devkit_version_measured",
            "src/rt/sdkver.h:SR_PSP_FIRMWARE_DEVKIT_VERSION",
            "hardware oracle 2026-10-15 PSP-SYSTEM-001 case model-profile (0x06060110)",
        ],
        "limitation": "returns the 6.61 devkit word for every firmware: only the measured firmware is modelled, and other firmware devkit words are not",
    },
    "h_CtrlPeekLatch": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_ctrl_peek_latch_keeps_the_latch",
            "hardware oracle 2026-10-15 PSP-HLE-CTRL-LATCH-001 cases latch-peek-initial and latch-peek-after-poll (no input gives make break press 0 and release 0xFFFFFFFF)",
        ],
        "limitation": "the transition and return words are the sceCtrlReadLatch model, source-tested; the non-clearing peek is the project's model and is not hardware measured, because PSP-HLE-CTRL-LATCH-001 cannot tell clearing from keeping (its release field stays saturated with no input)",
    },
    # These two handlers are reached by the source-owned display-smoke route.
    # Its fixed 8888 framebuffer flip and ordinary guest-thread vblank wait
    # establish that narrow production path, while the API edges below remain
    # explicitly outside the route's evidence (#341).
    "h_DisplaySetFrameBuf": {
        "status": "partial",
        "evidence": [
            "Makefile:display-smoke-run",
            "tests/fixtures/display_smoke/generate.py:verify",
            "tests/fixtures/display_smoke/generate.py:run",
        ],
        "limitation": "display-smoke covers only a sync=1 8888 flip with stride 512; other format, address, stride, and error-precedence cases remain outside this route (#341)",
    },
    "h_DisplayWaitVblankStart": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/display/waitcontext.expected (59f23c04, recorded on a PSP)",
            "tests/native/hle_thread_selftest.c:test_alarm_handler_runs_under_interrupt_context_rules",
            "Makefile:display-smoke-run",
            "tests/fixtures/display_smoke/generate.py:run",
            "tools/test_sched_invariants.py:test_the_two_display_nids_have_separate_handlers",
        ],
        "limitation": "An alarm gets 0x80020064 in both display phases. Interrupts or dispatch off give 0x800201a7. GE signal context is unmeasured.",
    },
    # sceGeListEnQueue is reached by the display-smoke route with one bounded,
    # unstalled list (PRIM, FINISH, END) that the host GE runs to completion at
    # enqueue. The flight recorder pins that single production path.
    "h_GeListEnQueue": {
        "status": "partial",
        "evidence": [
            "Makefile:display-smoke-run",
            "tests/fixtures/display_smoke/generate.py:flight_smoke",
            "tests/native/hle_thread_selftest.c:test_flight_recorder_ge_present_events",
            "tests/native/hle_thread_selftest.c:test_ge_queued_lists_run_in_order",
        ],
        "limitation": "display-smoke covers one unstalled synchronous list; a list enqueued behind an active one waits its turn and runs in enqueue order once the head completes, slots come from a FIFO of free slots and ids name slots (uofw src/kd/ge/ge.c; the queued peek 1 and the 64-list 0x80000022 refusal are unmeasured), and argument and priority validation and asynchronous execution timing remain outside this route (#341)",
    },
    "h_GeGetMtx": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-HPRM-002: hk-matrix-*)",
            "PSPAutotests tests/gpu/ge/get.expected (49ed32cd5890d3817d18d253fa7ea95b7faa8279, recorded on a PSP): the values of all 12 matrices "
            "after more data words than each holds, and 0x80000102 for types -1 and 12",
            "tests/native/hle_thread_selftest.c:test_ge_get_matrix",
        ],
        "limitation": "an output that cannot be written stops by name (the PSP crashes on a NULL one); what more than 16 "
                      "data words do to the read-back of the world, view and texture matrices is unmeasured, and so is "
                      "whether the projection the GE draws with wraps as its read-back does (here it drops the 17th word)",
    },
    "h_GeListEnQueueHead": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/gpu/ge/queue.expected at e614d1e0 (0x800001fe behind a list that is stalled)",
            "docs/HARDWARE_ORACLE.md (PSP-GE-SIGNAL-002: 0x800001fe inside a signal handler)",
            "tests/native/hle_thread_selftest.c:test_kernel_import_sweep_ge_head",
        ],
        "limitation": "idle-list execution follows the shared enqueue path; head ordering is refused while a list is stalled, and asynchronous queue behavior remains unmodeled",
    },
    "h_GeBreak": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_ge_break_continue",
        ],
        "limitation": "models synchronous display list pause (mode 0) and queue reset (mode 1); argument and parameter buffer inspection are K1/read checked only, asynchronous hardware command boundary timing remains unmodeled (#341); PSP-measured in the eligible PSP-GE-CONTROL-001 2026-10-15 re-run: the 0x80000020 no-active-list result, the invalid-mode result 0x80000107 (mode -1 only), the mode 0 queue id and the paused sync statuses (4, 2) for a list broken mid-draw, the mode 1 result 0 with one list stalled at its start, and the 0x80000100 sync result for a list the reset removed; a list enqueued with no stall address completes inside sceGeListEnQueue, so the runtime cannot reproduce the mid-draw break and returns 0x80000020 with sync peeks of 0 on that sequence; breaking a stalled list, a mode 1 reset of a paused list and modes above 1 are unmeasured and follow the same codes",
    },
    "h_GeContinue": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_ge_break_continue",
        ],
        "limitation": "resumes a paused display list using the synchronous GE runner; hardware timing and multi-queue priority ordering remain unmodeled (#341); the 0 result when no list is paused is PSP-measured (PSP-GE-CONTROL-001, eligible 2026-10-15 re-run)",
    },
    "h_GeListDeQueue": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_ge_break_continue",
            "tests/native/hle_thread_selftest.c:test_ge_sync_ids_match_psp",
            "tests/native/hle_thread_selftest.c:test_ge_queued_lists_run_in_order",
        ],
        "limitation": "a stalled list returns BUSY (0x80000021) and stays queued (PSP-GE-CONTROL-001), and so does a completed list until a sceGeDrawSync(0) frees it; an unknown id is 0x80000100 (PSP-GE-SYNC-001, measured); a queued list that has not started is removed and its waiters released, and a freed slot is 0x80000100, following uofw src/kd/ge/ge.c (unmeasured)",
    },
    # scePsmfPlayerGetVideoData / GetAudioData. Both drive the project-authored
    # PSMF producer and a host codec backend, and return 0 only for output a
    # decoder actually produced: the video getter validates the caller's stride
    # and pointer contract, warms up the documented three frames, converts the
    # picture into the guest display buffer only after preflighting every
    # destination row, and reports the picture's presentation time; the audio
    # getter stages one decoded ATRAC3+ frame as 2048 stereo s16 samples. A
    # compressed access unit is never presented as a decoded frame or PCM, and
    # a stream that runs dry reports NO_MORE_DATA. They remain partial because
    # the player above them is host HLE, the picture path needs a host backend to
    # exist at all (the null backend yields no pictures by design), and no
    # hardware-comparison tier has been measured for either getter. They serve only
    # a title that does not stage its own libpsmfplayer.prx (#286): a staged,
    # translated player module owns the scePsmfPlayer library and reaches the media
    # boundary through sceMpeg.
    "h_PsmfGetVideo": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/psmfplayer/getvideodata.expected and playmode.expected at e614d1e0 (0x80616001 for a player that has not started, 0x8061600c before the first picture, 0x80000103 without a buffer, and 51 of 100 calls that write a picture)",
            "tests/native/psmf_media_selftest.c:test_player_av_presentation_timing",
            "tests/native/psmf_media_selftest.c:test_paused_player_holds_its_picture",
        ],
        "limitation": "host HLE player; requires host codec backend; a movie without sound goes on by one picture for every two updates, as recorded, and a call after one update answers 0 and leaves the buffer alone (pspautotests playmode.expected: 51 of 100 calls wrote it, here 50); with sound, where a PSP is not recorded, one new picture for every call; a paused player gives its last picture again, as pspautotests video/psmfplayer getvideodata.expected and playmode.expected (49ed32cd, corroboration only) record, without the one further picture they show after the pause (#5639)",
    },
    "h_PsmfGetAudio": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/psmfplayer/getaudiodata.expected at e614d1e0 (0x80616001 for a player that has not started; the recorded movie gives 0x8061600c to every call)",
            "tests/native/psmf_media_selftest.c:test_player_av_presentation_timing",
            "tests/native/psmf_media_selftest.c:test_player_audio_frame_over_2_kib",
        ],
        "limitation": "host HLE player; requires host codec backend; stages 2048 stereo s16 frames; no hardware comparison tier measured (#341)",
    },
    # Firmware utility modules: IDs, names and load dependencies follow PPSSPP
    # Core/HLE/sceUtility.cpp moduleLoadInfo (3f40ddc8). Loading records module state only.
    "h_UtilityLoadModule": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_utility_av_module_state",
            "tests/native/hle_thread_selftest.c:test_utility_module_table",
        ],
        "limitation": "records utility module state only; the user-partition memory a real module occupies is not reserved; IDs and dependencies follow PPSSPP, not measured on this project's PSP",
    },
    "h_UtilityLoadAvModule": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/jpeg/init.expected (e37443a6, recorded on a PSP): sceUtilityLoadAvModule of AVCODEC answers 0",
            "tests/native/hle_thread_selftest.c:test_utility_av_module_state",
        ],
        "limitation": "module state only: the codes for a bad id, a load twice and ATRAC3+ before AVCODEC are not measured; no firmware module is loaded",
    },
    "h_UtilityUnloadAvModule": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/jpeg/init.expected (e37443a6, recorded on a PSP): sceUtilityUnloadAvModule of a loaded AVCODEC answers 0",
            "tests/native/hle_thread_selftest.c:test_utility_av_module_state",
        ],
        "limitation": "module state only: the codes for a bad id and for a module that is not loaded are not measured; no firmware module is unloaded",
    },
    "h_UtilityLoadUsbModule": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK psputility_usbmodules.h: sceUtilityLoadUsbModule)",
            "tests/native/hle_thread_selftest.c:test_utility_usb_module_state",
        ],
        "limitation": "no PSP measurement: module state only, no USB device is modeled; the bad-id and loaded-twice codes are the ones of the other utility loaders",
    },
    "h_UtilityUnloadUsbModule": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK psputility_usbmodules.h: sceUtilityUnloadUsbModule)",
            "tests/native/hle_thread_selftest.c:test_utility_usb_module_state",
        ],
        "limitation": "no PSP measurement: module state only, no USB device is modeled; the not-loaded code is the one of the other utility loaders",
    },
    "h_UtilityUnloadModule": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_utility_av_module_state",
            "tests/native/hle_thread_selftest.c:test_utility_module_table",
            "tests/native/hle_thread_selftest.c:test_http_without_network",
        ],
        "limitation": "records utility module state only; unloading COMMON or INET while Inet is active stops by name; other module dependencies are not checked on unload (PPSSPP does not either); not measured on this project's PSP; unloading the HTTP or SSL module ends that library, which is assumed, not measured, and logged",
    },
    "h_UtilityLoadNetModule": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_utility_av_module_state",
            "tests/native/hle_thread_selftest.c:test_utility_module_table",
        ],
        "limitation": "maps net-module numbers 1..7 onto utility IDs 0x100..0x106 and their shared state; the status codes for a bad number or a repeated call are the generic module ones, unmeasured on a PSP; makes no connection and does not enable socket operations",
    },
    "h_UtilityUnloadNetModule": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_utility_av_module_state",
            "tests/native/hle_thread_selftest.c:test_utility_module_table",
            "tests/native/hle_thread_selftest.c:test_http_without_network",
        ],
        "limitation": "maps net-module numbers 1..7 onto utility IDs 0x100..0x106; the status codes for a bad number or a module that is not loaded are the generic module ones, unmeasured on a PSP; unloading COMMON or INET while Inet is active stops by name; unloading the HTTP or SSL module ends that library, which is assumed, not measured, and logged",
    },
    # scePsmfPlayerGetPsmfInfo reports the opened PSMF's header as SetPsmfCB parsed it.
    # Checks, their order and the one-picture duration offset follow PPSSPP
    # Core/HLE/scePsmf.cpp (3f40ddc8); the 567567 lastFrameTs, version 1 and zero PCM
    # streams agree with pspautotests video/psmfplayer/getpsmfinfo.expected (2321faa0).
    "h_PsmfGetPsmfInfo": {
        "status": "partial",
        "evidence": [
            "tests/native/psmf_media_selftest.c:test_player_get_psmf_info",
            "tests/native/hle_thread_selftest.c:test_runtime_placed_modules",
        ],
        "limitation": "host HLE player; numPcmStreams is always 0 because the stream table has no LPCM class; the width/height outputs are written only when the loaded libpsmfplayer module's exported module_sdk_version is 0x03090510 (a firmware-loaded player records no build); lastFrameTs assumes the 3003-tick 29.97 fps picture step; the ILLEGAL_ADDR refusals follow PPSSPP (the PSP faults there); not measured on this project's PSP (#308)",
    },
    "h_PsmfSetTempBuf": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/psmfplayer/settempbuf.expected (e37443a6, recorded on a PSP): 0 in INIT for any pointer, 0x80616008 below 0x10000 bytes, 0x80616001 for a deleted player or a set movie",
            "tests/native/psmf_media_selftest.c:test_player_temp_buf_config_and_break_cells",
        ],
        "limitation": "every recorded cell is reproduced; the player never uses the buffer here",
    },
    "h_PsmfConfig": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/psmfplayer/configplayer.expected (e37443a6, recorded on a PSP): 0 in every live state, 0x80616006 for a key other than 0 and 1, 0x80616008 for a bad value",
            "tests/native/psmf_media_selftest.c:test_player_temp_buf_config_and_break_cells",
            "tests/native/psmf_media_selftest.c:test_player_config_and_break_while_playing",
        ],
        "limitation": "the recorded keys and values are reproduced; when a change during play takes effect is not measured",
    },
    "h_PsmfBreak": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/psmfplayer/break.expected (e37443a6, recorded on a PSP): 0 in every live state, which it keeps, and 0x80616001 for a deleted player",
            "tests/native/psmf_media_selftest.c:test_player_temp_buf_config_and_break_cells",
            "tests/native/psmf_media_selftest.c:test_player_config_and_break_while_playing",
        ],
        "limitation": "the recorded results are reproduced; what a waiting reader sees when the break comes is not measured",
    },
    "h_PsmfCreate": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/psmfplayer/create.expected (e37443a6, recorded on a PSP): 0x80616005 for a buffer under 0x285800 bytes, 0x80616008 for a priority outside 16 to 109, 0x80618005 for a second player while the first lives on",
            "probe case 261 (hle-psmf-player, #6094) on a PSP-3000, boot 406: 0x80618009 without sceMpegInit, after the size and the priority",
            "tests/native/psmf_media_selftest.c:test_player_recorded_refusals",
            "tests/native/psmf_media_selftest.c:test_player_temp_buf_config_and_break_cells",
            "tests/native/psmf_media_selftest.c:test_player_handle_word",
        ],
        "limitation": "the 0x80618005 leaves the caller's word alone, where one run that is not evidence by itself (boot 410) saw it cleared; a create refused for its size or priority over a living player ends that player here, which is not recorded; a title whose own sceMpeg module runs as guest code is not asked for sceMpegInit",
    },
    "h_PsmfStart": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/psmfplayer/start.expected (e37443a6, recorded on a PSP): play modes 0 to 3, 0x80616008 for any other and for 4 and 5 without entry points, 0x80616003 for a codec, 0x80616006 for a stream; a movie without sound takes every audio codec and stream",
            "tests/native/psmf_media_selftest.c:test_player_recorded_refusals",
        ],
        "limitation": "which of two wrong values is named is not recorded; the start times other than 0 of a movie with entry points are not compared",
    },
    "h_PsmfUpdate": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/psmfplayer/update.expected, basic.expected and playmode.expected (49ed32cd, recorded on a PSP): the last picture, the time of each round and 49 changes of the time in 100 updates",
            "probe case 261 (hle-psmf-player, #6094) on a PSP-3000, boot 410, not evidence by itself: 60 pictures in 123 rounds with one update each",
            "tests/native/psmf_media_selftest.c:test_silent_player_counts_updates",
        ],
        "limitation": "the count of updates drives a movie without sound in play mode 0; a movie with sound is not recorded and ends as before",
    },
    "h_PsmfDelete": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/psmfplayer/delete.expected (e37443a6, recorded on a PSP): 0 in every live state, 0x80616001 the second time",
            "tests/native/psmf_media_selftest.c:test_player_temp_buf_config_and_break_cells",
        ],
        "limitation": "the recorded results are reproduced for the states the test reaches; the caller's wait is the runtime's",
    },
    "h_PsmfStatus": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/psmfplayer/getcurrentstatus.expected (e37443a6, recorded on a PSP): 1 in INIT, 2 in STANDBY, 4 while playing, 0x200 when finished, 0x80616001 for a deleted player",
            "tests/native/psmf_media_selftest.c:test_player_temp_buf_config_and_break_cells",
            "tests/native/psmf_media_selftest.c:test_player_config_and_break_while_playing",
        ],
        "limitation": "the recorded states are reproduced; how long each lasts is not measured here",
    },
    "h_PsmfStop": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/psmfplayer/stop.expected (e37443a6, recorded on a PSP): 0 while playing or finished, then STANDBY; 0x80616001 in every other state",
            "tests/native/hle_thread_selftest.c:test_psmf_get_current_pts_after_stop_stops_by_name",
        ],
        "limitation": "the recorded states are the ones checked; the finished cell has no test, and the caller's wait is the runtime's",
    },
    "h_PsmfRelease": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/psmfplayer/releasepsmf.expected (e37443a6, recorded on a PSP): 0 from STANDBY on, then INIT; 0x80616001 in INIT and for a deleted player",
            "tests/native/hle_thread_selftest.c:test_psmf_get_current_pts_after_stop_stops_by_name",
            "tests/native/psmf_media_selftest.c:test_player_get_psmf_info",
        ],
        "limitation": "the recorded states are the ones checked; the refusals have no test through this NID",
    },
    "h_PsmfAudioOutSize": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/psmfplayer/getaudiooutsize.expected (e37443a6, recorded on a PSP): 8192 in every live state, 0x80616001 for a deleted player",
            "tests/native/hle_thread_selftest.c:test_runtime_placed_guest_owned_library",
        ],
        "limitation": "the recorded value and refusal are the ones returned; a movie with no sound is not recorded, and the cited test covers only which module owns the call",
    },
    "h_PsmfSetPsmf": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/psmfplayer/setpsmf.expected (e37443a6, recorded on a PSP): 0 and STANDBY; 0x80616001 when deleted or already set, 0x80616008 for a NULL name, 0x800200D2 for a file that is missing or no movie",
            "tests/native/hle_thread_selftest.c:test_psmf_set_psmf_and_change_play_mode",
        ],
        "limitation": "only a movie on the disc is opened; a file too short for a header, one that cannot be read and any file on another device than the disc get the code recorded for a missing file, which no recording covers",
    },
    "h_PsmfSetPsmfCB": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/psmfplayer/setpsmf.expected (e37443a6, recorded on a PSP): the CB block, the same results as scePsmfPlayerSetPsmf",
            "tests/native/psmf_media_selftest.c:test_player_handle_word",
            "tests/native/hle_thread_selftest.c:test_psmf_rejected_stream_names_the_boundary",
            "tests/native/psmf_media_selftest.c:test_player_recorded_refusals",
        ],
        "limitation": "only a movie on the disc is opened, and callbacks are not run during the open; a file too short for a header, one that cannot be read and any file on another device than the disc get the code recorded for a missing file, which no recording covers",
    },
    "h_PsmfChangePlayMode": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/psmfplayer/playmode.expected (e37443a6, recorded on a PSP): the mode and speed read back after a start in each mode",
            "PPSSPP 3f40ddc8 Core/HLE/scePsmf.cpp scePsmfPlayerChangePlayMode, the checks and their order; derived, not PSP-measured",
            "tests/native/hle_thread_selftest.c:test_psmf_set_psmf_and_change_play_mode",
        ],
        "limitation": "the refusals are PPSSPP-derived; pause silences the sound; slow and step hand out 32 and 3 pictures in 100 updates, the counts of the one recorded movie spread evenly and not a measured rule; forward and rewind keep the normal picture order",
    },
    "h_PsmfGetCurrentPts": {
        "status": "partial",
        "evidence": [
            "tests/native/psmf_media_selftest.c:test_player_av_presentation_timing",
            "PSPAutotests tests/video/psmfplayer/getcurrentpts.expected (f573fe8c, recorded on a PSP): Initial 0x80616001, Standby and Playing-before-a-picture 0x8061600c, then one 32-bit write of the last picture's pts",
        ],
        "limitation": "host HLE player; the pts is the displaypts of the last picture the video getter delivered, written as one 32-bit word; a NULL or unwritable output once a picture exists (the hardware run crashes) and a player that scePsmfPlayerStop returned to standby after playing are not measured and stop the run by name",
    },
    # The licensee key is recorded for sceNpDrmEdataSetupKey, which needs it set before it opens
    # a PSP-EDAT file (#5124); the data's own version key comes from the file.
    "h_NpDrmSetLicenseeKey": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_npdrm_licensee_key",
            "tests/native/hle_thread_selftest.c:test_npdrm_edata_setup",
        ],
        "limitation": "records the 16-byte key and returns 0; the 0x80550902 refusal of a null or unreadable key follows PPSSPP and is not hardware measured; sceNpDrmEdataSetupKey only checks that a key was set, as PPSSPP does, and does not decrypt with its bytes",
    },
    "h_NpDrmEdataSetupKey": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_npdrm_edata_setup",
            "tests/native/test_fuzz_parsers.c:test_fuzz_edata",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured (#5124): decrypts a PSP-EDAT data file in memory from the game's own disc member or a read-only Memory Stick file, with the version key taken from the PGD's MAC_70; a file without the PSP-EDAT magic returns 0 unchanged; an EDAT before sceNpDrmSetLicenseeKey returns 0x80550901; console-bound PGD without your PSP's Fuse ID, an EDAT that wraps no PGD, another source and every damaged header stop by name with 0x80510204",
    },
    "h_NpDrmEdataGetDataSize": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_npdrm_edata_setup",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured (#5124): sceIoIoctl 0x04100010, the decrypted size after sceNpDrmEdataSetupKey and the stored size of a plain file",
    },
    "h_NpDrmClearLicenseeKey": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_npdrm_licensee_key",
            "tests/native/hle_thread_selftest.c:test_npdrm_edata_setup",
        ],
        "limitation": "forgets the recorded key and returns 0; not hardware measured",
    },
    # sceMpegAvcDecodeDetail, and the ATRAC3+ access units a guest PSMF player decodes through
    # sceMpeg (#286): see src/rt/mpeg.c.
    "h_MpegAvcDecodeDetail": {
        "status": "partial",
        "evidence": [
            "tests/native/psmf_media_selftest.c:test_mpeg_avc_decode_detail",
        ],
        "limitation": "the 13 words MEASURED on a PSP-3000 (PSP-MPEG-001): word 0 is 0, words 2 and 3 the header's frame width and height, words 4-7 zero, word 8 the last decode's frame status; word 1 is written as the pictures decoded, which the PSP's is not (0 after 240 pictures), and words 9-12 as 0, one of which holds an unidentified pointer on the PSP (#302)",
    },
    "h_MpegGetAtracAu": {
        "status": "partial",
        "evidence": [
            "tests/native/psmf_media_selftest.c:test_mpeg_audio_units_add_up",
            "tests/native/psmf_media_selftest.c:test_mpeg_atrac_au_decode",
        ],
        "limitation": "The wait is PPSSPP-derived and unmeasured. One ATRAC3+ frame per call from an audio-only demux of the ring bytes the game fed; NO_DATA when none is demultiplexed; the AU clock is the media-engine model (first timestamp + 4180 per decoded block), not the stream's PES time; the ES buffer is a handle, as in PPSSPP, and is not written; not measured on this project's PSP",
    },
    "h_MpegCreate": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-MPEG-LIFECYCLE-001, case 260)",
            "tests/native/psmf_media_selftest.c:test_mpeg_lifecycle",
            "PSPAutotests tests/video/mpeg/basic.expected (e37443a6, recorded on a PSP): 0, and the handle's memory starts with LIBMPEG",
            "tests/native/psmf_media_selftest.c:test_mpeg_ringbuffer_available_needs_a_live_context",
            "tests/native/hle_thread_selftest.c:test_mpeg_create_refused_in_interrupt",
        ],
        "limitation": "Without Init, Create answers 0x80618009 and leaves the handle alone. The order against bad arguments and the errors for a bad ring, short buffer or ninth context are unmeasured. Only the first context fields are written.",
    },
    "h_MpegInit": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-MPEG-LIFECYCLE-001, case 260)",
            "tests/native/psmf_media_selftest.c:test_mpeg_lifecycle",
            "PSPAutotests tests/video/pmf/pmf.expected (e37443a6, recorded on a PSP): 0",
            "tests/native/psmf_media_selftest.c:test_mpeg_ringbuffer_available_needs_a_live_context",
        ],
        "limitation": "Init answers 0 once and 0x80618005 until Finish succeeds. Init without the AV module is unmeasured.",
    },
    "h_MpegFinish": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-MPEG-LIFECYCLE-001, case 260)",
            "tests/native/psmf_media_selftest.c:test_mpeg_lifecycle",
            "src/rt/mpeg.c:mpeg_finish",
            "PSPAutotests tests/video/mpeg/shared.c calls Finish without printing its result (59f23c04)",
            "tests/native/hle_thread_selftest.c:test_mpeg_create_refused_in_interrupt",
        ],
        "limitation": "Finish answers 0x80618009 before Init, after Finish or with a live handle. A live player counts as a handle by inference. Interrupt and suspended dispatch calls are unmeasured.",
    },
    "h_MpegQueryMemSize": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/mpeg/basic.expected (e37443a6, recorded on a PSP): 0x10000",
        ],
        "limitation": "the recorded size for mode 0 is returned whatever the mode; no test here enters it through its NID",
    },
    "h_MpegRegistStream": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/mpeg/basic.expected (e37443a6, recorded on a PSP): a nonzero stream handle for the video and for the ATRAC stream",
            "tests/native/psmf_media_selftest.c:test_mpeg_feed_end_without_stream_size",
        ],
        "limitation": "a handle is returned for each stream, numbered here from a counter where the PSP's are offsets into the context; unknown stream types and a ninth stream are not measured",
    },
    "h_MpegDelete": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/mpeg/ringbuffer/avail.expected (e37443a6, recorded on a PSP): a ring whose context was deleted answers 0x80618009",
            "tests/native/psmf_media_selftest.c:test_mpeg_ringbuffer_available_needs_a_live_context",
        ],
        "limitation": "a live context is torn down and answers 0; the result for an unknown handle, -1, is PPSSPP's",
    },
    "h_MpegQueryStreamOffset": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/mpeg/basic.expected (e37443a6, recorded on a PSP): 0 with the header's offset, 0x800",
            "tests/native/psmf_media_selftest.c:test_mpeg_feed_end_without_stream_size",
        ],
        "limitation": "the header's offset is reported; the refusals of a bad magic, version or offset follow PPSSPP",
    },
    "h_MpegQueryStreamSize": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/mpeg/basic.expected (e37443a6, recorded on a PSP): 0 with the header's stream size",
            "tests/native/psmf_media_selftest.c:test_mpeg_es_buffers_and_size_queries",
        ],
        "limitation": "the header's size is reported; the refusals are PPSSPP-derived. Unmapped non-null spans stop by name pending a PSP record",
    },
    "h_MpegMallocAvcEsBuf": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/mpeg/basic.expected (e37443a6, recorded on a PSP): the first call on a context returns 1",
            "tests/native/psmf_media_selftest.c:test_mpeg_es_buffers_and_size_queries",
        ],
        "limitation": "the first buffer is recorded; the second and the 0 for a third are PPSSPP-derived",
    },
    "h_MpegFreeAvcEsBuf": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/mpeg/decodeend.expected (e37443a6, recorded on a PSP): 0 for an allocated buffer",
            "tests/native/psmf_media_selftest.c:test_mpeg_es_buffers_and_size_queries",
        ],
        "limitation": "a freed buffer is handed out again; the results for index 0 and for others are PPSSPP-derived",
    },
    "h_MpegInitAu": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/mpeg/basic.expected (e37443a6, recorded on a PSP): 0 for a video buffer and for an ATRAC one",
            "tests/native/psmf_media_selftest.c:test_mpeg_es_buffers_and_size_queries",
        ],
        "limitation": "the results are recorded; the six words written to the access unit are PPSSPP-derived",
    },
    "h_MpegQueryAtracEsSize": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/mpeg/basic.expected (e37443a6, recorded on a PSP): 0 with 0x840 and 0x2000",
            "tests/native/psmf_media_selftest.c:test_mpeg_es_buffers_and_size_queries",
        ],
        "limitation": "the recorded sizes are reproduced; the refusal of an unusable output word is PPSSPP-derived",
    },
    "h_MpegAvcDecodeStop": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/mpeg/decodeend.expected (e37443a6, recorded on a PSP): 0, with status 1 for the held picture on the first call and 0 after",
            "tests/native/psmf_media_selftest.c:test_mpeg_es_buffers_and_size_queries",
            "tests/native/psmf_media_selftest.c:test_mpeg_avc_decode_picture_held_back",
        ],
        "limitation": "hands over one held picture with status 1 (PSP-MPEG-YCBCR-001, boot 416). With none ready the status is 0. A host decoder may still need more input. An unusable address answers PPSSPP's -1.",
    },
    "h_MpegRingbufferQueryMemSize": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/mpeg/ringbuffer/memsize.expected (e37443a6, recorded on a PSP): 2152 bytes a packet",
            "tests/native/psmf_media_selftest.c:test_mpeg_es_buffers_and_size_queries",
        ],
        "limitation": "the recorded sizes are reproduced up to the 32-bit limit; past it the PSP wraps and this handler answers 0xFFFFFFFF",
    },
    "h_MpegRingbufferQueryPackNum": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/mpeg/ringbuffer/packnum.expected (e37443a6, recorded on a PSP): the size divided by 2152",
            "tests/native/psmf_media_selftest.c:test_mpeg_es_buffers_and_size_queries",
        ],
        "limitation": "the recorded division is reproduced for every recorded size",
    },
    "h_MpegRingbufferConstruct": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/mpeg/ringbuffer/construct.expected (e37443a6, recorded on a PSP): counters at 0, the end 2048 bytes a packet past the start, 0x80610022 when the memory is too small",
            "tests/native/psmf_media_selftest.c:test_mpeg_ringbuffer_available_needs_a_live_context",
        ],
        "limitation": "a ring that fits its memory is laid out as recorded; packet counts whose size overflows are accepted by the PSP and refused here",
    },
    "h_MpegRingbufferAvailable": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/mpeg/ringbuffer/avail.expected (e37443a6, recorded on a PSP): the total less the packets held, and 0x80618009 once the context is deleted",
            "tests/native/psmf_media_selftest.c:test_mpeg_ringbuffer_available_needs_a_live_context",
        ],
        "limitation": "the recorded cells are reproduced; an unusable ring address is not measured",
    },
    "h_MpegRingbufferDestruct": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/mpeg/ringbuffer/destruct.expected (e37443a6, recorded on a PSP): 0 for a ring, a second call, an invalid ring and NULL, with the counters left as they were",
            "tests/native/hle_thread_selftest.c:test_td24d_hle_batch",
        ],
        "limitation": "a ring answers 0; its three counters are cleared here where the PSP recorded them unchanged, and NULL answers 0x80020003 where the PSP recorded 0",
    },
    "h_MpegRingbufferPut": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/mpeg/basic.expected (e37443a6, recorded on a PSP): the callback is asked for 24 packets and the call returns 24",
            "tests/native/psmf_media_selftest.c:test_mpeg_put_rereads_ring_after_callback",
            "tests/native/psmf_media_selftest.c:test_mpeg_put_refusals_are_named",
        ],
        "limitation": "the callback and the count taken are source-tested; the results for a malformed ring are not measured and are named",
    },
    "h_MpegGetAvcAu": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/mpeg/basic.expected (e37443a6, recorded on a PSP): 0 while units are left",
            "PSPAutotests tests/video/mpeg/decodeend.expected (e37443a6, recorded on a PSP): 0x80618001 at the end of the stream",
            "tests/native/psmf_media_selftest.c:test_mpeg_get_avc_au_refusals",
            "tests/native/psmf_media_selftest.c:test_mpeg_feed_end_without_stream_size",
            "tests/native/psmf_media_selftest.c:test_mpeg_picture_times",
            "tests/native/psmf_media_selftest.c:test_mpeg_avc_decode_picture_held_back",
        ],
        "limitation": "reports the picture's byte count and its own time, or -1 when absent (PSP-MPEG-YCBCR-001, boot 416). The demux uses picture boundaries even without a size table, which the PSP needed on boot 404. The wait and refusals follow PPSSPP.",
    },
    "h_MpegAvcDecodeMode": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/video/pmf/pmf.expected (e37443a6, recorded on a PSP): 0 for a valid mode",
            "tests/native/psmf_media_selftest.c:test_mpeg_ycbcr_measured_contract",
        ],
        "limitation": "pixel modes 0 to 3 are stored; the first word of the record is not used, and the refusals are not measured",
    },
    "h_MpegAtracDecode": {
        "status": "partial",
        "evidence": [
            "tests/native/psmf_media_selftest.c:test_mpeg_audio_units_add_up",
            "tests/native/psmf_media_selftest.c:test_mpeg_atrac_au_decode",
        ],
        "limitation": "The wait is PPSSPP-derived and unmeasured. Decodes the frame the last sceMpegGetAtracAu held with the project's ATRAC3+ bridge into 2048 stereo s16 samples (a mono stream duplicated); refuses with no held frame or an undecodable frame, with unmeasured error values; not measured on this project's PSP",
    },
    "h_MpegAvcQueryYCbCrSize": {
        "status": "partial",
        "evidence": [
            "tests/native/psmf_media_selftest.c:test_mpeg_ycbcr_measured_contract",
            "tests/native/psmf_media_selftest.c:test_mpeg_ycbcr_guest_decode",
            "tests/native/psmf_media_selftest.c:test_mpeg_ycbcr_modes_2_and_3",
        ],
        "limitation": "sizes and refusals measured for modes 0 to 4 and -1 (PSP-MPEG-001). Above width 480, mode 3 accepts only the measured 496x272, 512x272 and 720x480 (PSP-MPEG-YCBCR-001, boot 416).",
    },
    "h_MpegAvcInitYCbCr": {
        "status": "partial",
        "evidence": [
            "tests/native/psmf_media_selftest.c:test_mpeg_ycbcr_measured_contract",
            "tests/native/psmf_media_selftest.c:test_mpeg_ycbcr_guest_decode",
            "tests/native/psmf_media_selftest.c:test_mpeg_ycbcr_modes_2_and_3",
            "tests/native/psmf_media_selftest.c:test_mpeg_ycbcr_recorded_colours",
        ],
        "limitation": "writes the MEASURED mode-1 header (eight plane pointers into the buffer) and leaves the planes; mode 2 writes the 128-byte buffer MEASURED by probe case 262 (boot 416: 2 in words 4 to 11, 0 in the others listed) and mode 3 the black frame MEASURED there (Y 0x10, then 0x80); an odd number of 16-pixel strips is refused as not measured, and the query's mode-1 limits stand in for Init's own, applied to modes 2 and 3 too (only 480x272 was passed to Init there) (#302)",
    },
    "h_MpegAvcDecodeYCbCr": {
        "status": "partial",
        "evidence": [
            "tests/native/psmf_media_selftest.c:test_mpeg_ycbcr_measured_contract",
            "tests/native/psmf_media_selftest.c:test_mpeg_ycbcr_guest_decode",
            "tests/native/psmf_media_selftest.c:test_mpeg_ycbcr_mode2_decode",
        ],
        "limitation": "runs one access unit behind as MEASURED (PSP-MPEG-001: the first call returns 0 with init 0 and no picture, each later call the picture of the unit before it); a host decoder that holds pictures back for longer (Media Foundation gives a group when the next one begins, unless the stream shows that it reorders no picture) gives them late, one for each call and in order, none left out; writes the decoder's samples into the MEASURED mode-1 strip layout through the header's plane pointers and sets words 0 and 1, or, into a mode-2 buffer, only the MEASURED 128-byte header, with the picture kept by the runtime for sceMpegAvcCsc (one for each buffer; whether a PSP keeps more than the last one is unmeasured); a decode into a mode-3 buffer is refused (the PSP's first call returned 0 with no picture and its second never returned, PSP-MPEG-001 boots 145 and 152, so the picture layout stays unmeasured); a picture larger than its InitYCbCr allocation or than 480x272 is refused as not measured, and the strip length from the decoded height rests on one measured geometry (#302)",
    },
    "h_MpegAvcDecodeStopYCbCr": {
        "status": "partial",
        "evidence": [
            "tests/native/psmf_media_selftest.c:test_mpeg_ycbcr_measured_contract",
            "tests/native/psmf_media_selftest.c:test_mpeg_ycbcr_guest_decode",
            "tests/native/psmf_media_selftest.c:test_mpeg_ycbcr_restart_after_stop",
        ],
        "limitation": "takes the address of the buffer pointer and hands over the picture the decoder still holds with status 1, as MEASURED after the last access unit (PSP-MPEG-001); that held picture is the one the decoder runs behind by (sceMpegAvcDecodeYCbCr), the decoder is drained only once the whole stream was fed, and a stop in mid-stream is not measured, nor is a stop on a mode-3 buffer, which is refused (#302); after a stop the decoder holds no earlier unit's picture, and one a host decoder still owes is dropped as it comes (an unmeasured model, #279)",
    },
    "h_MpegAvcCopyYCbCr": {
        "status": "partial",
        "evidence": [
            "tests/native/psmf_media_selftest.c:test_mpeg_ycbcr_measured_contract",
            "tests/native/psmf_media_selftest.c:test_mpeg_ycbcr_guest_decode",
        ],
        "limitation": "copies the decoded share of every plane and words 0 and 1 through both headers; not measured on the PSP; overlapping planes, and a copy from or into a mode-2 buffer, are refused by name (#302)",
    },
    "h_MpegAvcCsc": {
        "status": "partial",
        "evidence": [
            "tests/native/psmf_media_selftest.c:test_mpeg_ycbcr_measured_contract",
            "tests/native/psmf_media_selftest.c:test_mpeg_ycbcr_guest_decode",
            "tests/native/psmf_media_selftest.c:test_mpeg_csc_swizzled_vram_mirrors",
            "tests/native/psmf_media_selftest.c:test_mpeg_csc_measured_range_and_16bit",
            "tests/native/psmf_media_selftest.c:test_mpeg_csc_recorded_16bit",
            "tests/native/psmf_media_selftest.c:test_mpeg_ycbcr_modes_2_and_3",
            "tests/native/psmf_media_selftest.c:test_mpeg_ycbcr_recorded_colours",
        ],
        "limitation": "converts the guest planes, read through the header's pointers, with the MEASURED PSP matrix and gives the MEASURED range refusals (including the y and h cells: y 1, 161, 200 and an odd h are invalid values); the destination is written from its first pixel with rows from the top of the picture (y never selects rows); the 16-bit modes use the MEASURED packing with alpha 0 and put the pixels where the PSP does (PSP-MPEG-CSC16-001, boot 503): plain rows for the picture's whole height, 32-pixel blocks 64 pixels apart for less, and shorter pieces for a range that starts inside a block (PSP-MPEG-REST-001, boot 486); a whole picture of another height than 272 gets plain rows too, which is not measured and is logged once; a mode-2 buffer converts to its decoded picture in 8888 (MEASURED by probe case 262, boot 416), is refused in 16-bit as not measured, and is refused when its header names a picture that was not decoded into it; that y must be a multiple of 16 is inferred from three refused values (#302)",
    },
    "h_MpegQueryPcmEsSize": {
        "status": "partial",
        "evidence": ["tests/native/psmf_media_selftest.c:test_mpeg_pcm_and_au_mode"],
        "limitation": "the public 320-byte LPCM ES/output sizes are retained, but no PCM stream is exposed by this runtime (#302)",
    },
    "h_MpegGetPcmAu": {
        "status": "controlled_unsupported",
        "evidence": ["tests/native/psmf_media_selftest.c:test_mpeg_pcm_and_au_mode"],
        "description": "PCM access-unit production is deliberately refused with NO_DATA; no PCM decoder or hardware-oracle queue contract is available (#302)",
    },
    "h_MpegQueryUserdataEsSize": {
        "status": "partial",
        "evidence": ["tests/native/psmf_media_selftest.c:test_mpeg_userdata_imports"],
        "limitation": "writes the 0xA0000 ES and output sizes PPSSPP c9e2afb6 uses and refuses a bad handle or pointer with -1; neither is measured on a PSP (#302)",
    },
    "h_MpegGetUserdataAu": {
        "status": "controlled_unsupported",
        "description": "userdata access-unit production is deliberately refused with NO_DATA after clearing the two result words, because the demuxer extracts no userdata and the first call says so (#302)",
    },
    "h_MpegChangeGetAuMode": {
        "status": "partial",
        "evidence": ["tests/native/psmf_media_selftest.c:test_mpeg_pcm_and_au_mode"],
        "limitation": "accepts DECODE and SKIP per stream. In SKIP the AVC and ATRAC getters report the clock without taking a unit. A recently unregistered stream accepts either mode without a change. The PSP queue and timing effects are unmeasured (#302).",
    },
    **{
        handler: {
            "status": "partial",
            "evidence": [
                "docs/HARDWARE_ORACLE.md (PSP-SAS-004: sas-at3-*)",
                "tests/native/hle_thread_selftest.c:test_sas_atrac3_322",
            ],
            "limitation": "Mono ATRAC3 on one voice. ATRAC3+ timing is inferred. Stereo playback and shared decoding are unmeasured (#322).",
        }
        for handler in ("h_SasSetVoiceATRAC3", "h_SasConcatenateATRAC3", "h_SasUnsetATRAC3")
    },
    "h_SasUnsupportedVoice": {
        "status": "controlled_unsupported",
        "description": "SAS waveform voice entry points without implemented codecs; returns PSP_SAS_ERROR_INVALID_STATE (0x80420016, pspsascore.h).",
    },
    "h_SasCore": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-SAS-003, PSP-SAS-005 and PSP-SAS-006)",
            "PSPAutotests tests/intr/delays/delays.expected (59f23c04)",
            "PSPAutotests tests/audio/sascore/vag.expected (59f23c04)",
            "tests/native/hle_thread_selftest.c:test_sas_core_context",
            "tests/native/hle_thread_selftest.c:test_sas_mix_psp_sas_003_pitch_cells",
            "tests/native/hle_thread_selftest.c:test_sas_voice_psp_sas_012_cells",
        ],
        "limitation": "One grain updates PCM, heights and end flags. An interrupt returns 0x80020064 and suspended dispatch or masked interrupts return 0x800201a7. Ordering against bad addresses and exact scheduling are unmeasured. VAG predictors above 4 use predictor 0 here, which differs for example at 7.",
    },
    "h_SasGetEndFlag": {
        "status": "partial",
        "evidence": [
            "sas-init in tests/fixtures/psp_oracle/README.md",
            "docs/HARDWARE_ORACLE.md (PSP-SAS-002 and PSP-SAS-006)",
            "PSPAutotests tests/audio/sascore/vag.expected (59f23c04)",
            "tests/native/hle_thread_selftest.c:test_sas_reinit_is_a_fresh_init",
        ],
        "limitation": "Reads the last mix snapshot. Voice 0 clears bit 0 while playing and sets it at the end or on reinit. Simultaneous cores are unverified. Interrupt and suspended dispatch calls are unmeasured.",
    },
    "h_SasGetAllEnvelopeHeights": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/sascore/getheight.expected (59f23c04, recorded on a PSP)",
            "tests/native/hle_thread_selftest.c:test_sas_key_on_refused_while_the_key_is_down",
        ],
        "limitation": "After four grains, words 0 and 31 read 0x1e0000 and zero. Word 32 stays untouched. Smaller cores and bad pointers are unmeasured.",
    },
    "h_SasSetVoicePCM": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-SAS-003)",
            "PSPAutotests tests/audio/sascore/pcm.expected (59f23c04, recorded on a PSP)",
            "tests/native/hle_thread_selftest.c:test_sas_voice_setter_limits",
        ],
        "limitation": "Bad sample counts take precedence over voice 32. A negative loop start disabling the loop is inferred. The PSP accepts a null source in pcm.expected. This runtime refuses it because playback there is unknown.",
    },
    "h_SasGetEnvelopeHeight": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-SAS-002 and PSP-SAS-005)",
            "PSPAutotests tests/audio/sascore/getheight.expected and keyon.expected (59f23c04)",
            "tests/native/hle_thread_selftest.c:test_sas_key_on_refused_while_the_key_is_down",
        ],
        "limitation": "Reads the last height without advancing. Voices -1 and 32 return 0x80420010. Indices above a reduced voice count and other envelope sequences are unverified. Interrupt and suspended dispatch calls are unmeasured.",
    },
    "h_SasSetKeyOn": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-SAS-005 and PSP-SAS-008)",
            "PSPAutotests tests/audio/sascore/keyon.expected (59f23c04)",
            "tests/native/hle_thread_selftest.c:test_sas_key_on_refused_while_the_key_is_down",
        ],
        "limitation": "After voice validation a paused or held key returns 0x80420016 without restarting. A sourceless voice takes one key-on. Setting PCM before its first grain is unmeasured. Interrupt and suspended dispatch calls are unmeasured.",
    },
    "h_SasSetPitch": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-SAS-003 and PSP-SAS-008)",
            "PSPAutotests tests/audio/sascore/pitch.expected (59f23c04)",
            "tests/native/hle_thread_selftest.c:test_sas_pitch_range_and_pitch_zero",
        ],
        "limitation": "Checks voice before pitch. Values outside 0 to 0x4000 return 0x80420012. Zero silences VAG without advancing it. PCM at zero is unmeasured. Interrupt and suspended dispatch calls are unmeasured.",
    },
    "h_SasSetSimpleADSR": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-SAS-002 and PSP-SAS-008)",
            "PSPAutotests tests/audio/sascore/setadsr.expected (59f23c04)",
            "tests/native/hle_thread_selftest.c:test_sas_simple_adsr_psp_sas_002_pairs",
        ],
        "limitation": "Checks voice before bit 13 of the second word, which returns 0x80420013 without changing the envelope. Nine pairs are tested. Other curves and changes during playback are not fully measured. Interrupt and suspended dispatch calls are unmeasured.",
    },
    "h_SasSetVoice": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-SAS-005 and PSP-SAS-006)",
            "PSPAutotests tests/audio/sascore/vag.expected (59f23c04)",
            "tests/native/hle_thread_selftest.c:test_sas_voice_setter_limits",
        ],
        "limitation": "Checks block size, voice and loop mode in that order. A playing VAG keeps its sound until the next accepted key-on. A null address, size larger than the arena or negative size gives an empty sound here. Only setup is recorded for those cases. Interrupt and suspended dispatch calls are unmeasured.",
    },
    # The SAS envelope setters that PSP-SAS-002 (sas-adsr) measures and this runtime reproduces (#2807).
    "h_SasSetADSRmode": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-SAS-002: sas-adsr-*)",
            "tests/native/hle_thread_selftest.c:test_sas_adsr_mode_psp_sas_002_table",
            "tests/native/hle_thread_selftest.c:test_sas_adsr_psp_sas_002_curve_runs",
        ],
        "limitation": "this status covers the measured cells only: PSP-SAS-002 is one acceptance-eligible launch on a PSP-3000 (system software 6.61, game context) of the probe built from 06a6c942c, 696 records all PASS, and it calls __sceSasSetADSRmode on voice 0 of one core before KeyOn, in its 32-row table after the baseline curves 0/1/1/1 (sas-adsr-m00-calls..sas-adsr-m31-calls and their heights) and in the expatk, expatk-g64, bound and bound-half runs; the selftest replays those calls and asserts the measured words: 0 for attack curves 0, 2 and 4, decay and release curves 1, 3 and 5 and sustain curves 0 to 5 under mask 0xf and under each single-phase mask, 0x80420013 for attack 1, 3 or 5, decay or release 0, 2 or 4, sustain 6 and all four at 5, the baseline's heights after every refusal, mask 1 returning 0 without checking the curves it leaves out, the top bit ignored (0, and the heights of the same curve without it), and a release-only mask leaving the heights before KeyOff alone; the exponent attack reads 0x00a76d9d at grain 0 of the expatk run, 224 steps after the key-on delay; no other absolute height is claimed; masks above 0xf, a bad core or voice index, other voices and calls while a voice sounds are unmeasured and not reviewed here (#2807), except mask -1, which means every phase (pspautotests tests/audio/sascore/setadsr, issue #5681)",
    },
    "h_SasSetADSR": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-SAS-002: sas-adsr-*)",
            "tests/native/hle_thread_selftest.c:test_sas_adsr_mode_psp_sas_002_table",
            "tests/native/hle_thread_selftest.c:test_sas_adsr_psp_sas_002_curve_runs",
        ],
        "limitation": "this status covers the measured cells only: in PSP-SAS-002 (one acceptance-eligible launch on a PSP-3000, system software 6.61, game context, of the probe built from 06a6c942c) __sceSasSetADSR with mask 0xf on voice 0 before KeyOn returns 0 for the table baseline (attack 0x00400000, decay 0x00100000, sustain 0x00004000, release 0x00040000) in all 32 rows of sas-adsr-m00-calls..sas-adsr-m31-calls, and for the rates of the expatk and expatk-g64 runs (0x00020000, 0x00100000, 0, 0x00040000) and of the bound and bound-half runs (0x00400000, 0x00100000, 0, 0x00100000); the selftest replays those calls and asserts those words, and in the bound runs the rates act as linear steps: the attack reaches the top within one grain and the decay holds 0x30000000 from grain 2 to grain 15; the refusals (a mask above 0xf, a negative rate) and other masks are unmeasured, and of the absolute heights after KeyOn only the one the record publishes is claimed (expatk, 0x00a76d9d, 224 steps after the key-on delay); they are not reviewed here (#2807)",
    },
    "h_SasSetSL": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-SAS-002: sas-adsr-*)",
            "tests/native/hle_thread_selftest.c:test_sas_adsr_mode_psp_sas_002_table",
            "tests/native/hle_thread_selftest.c:test_sas_adsr_psp_sas_002_curve_runs",
        ],
        "limitation": "this status covers the measured cells only: in PSP-SAS-002 (one acceptance-eligible launch on a PSP-3000, system software 6.61, game context, of the probe built from 06a6c942c) __sceSasSetSL on voice 0 before KeyOn returns 0 for the level 0x20000000 (all 32 rows of sas-adsr-m00-calls..sas-adsr-m31-calls and the expatk runs), 0x30000000 (bound) and 0x30080000 (bound-half); the selftest replays those calls and asserts those words, and that in both bound runs a linear decay of 0x00100000 per step from the top stops at 0x30000000, so a linear decay ends at the first step at or below the level and keeps that height (sas_envelope.h ended it only below the level and held 0x2ff00000 until #2807); an exponential decay ends at the level too, which rests on pair p4 alone; the DIRECT decay keeps PPSSPP's rule of ending only below the level, because no PSP row measures it at the level; other levels, the refusal of a negative level or one above 0x40000000, and the level's effect under the other decay curves are unmeasured and not reviewed here (#2807)",
    },
    # The SAS mix group's handlers that PSP-SAS-003 (sas-mix) measures and this runtime reproduces (#2807).
    "h_SasCoreWithMix": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-SAS-003: sas-mix-*)",
            "tests/native/hle_thread_selftest.c:test_sas_mix_psp_sas_003_withmix_cells",
        ],
        "limitation": "this status covers the measured cells only: PSP-SAS-003 is one acceptance-eligible launch on a PSP-3000 (system software 6.61, game context) of the probe built from 3872796c, 204 cells and the done record all PASS, and it calls __sceSasCoreWithMix once per cell on a core of grain 256 initialised fresh, over caller PCM (i - 256) * 97 in shorts 0..511; the selftest replays those calls and asserts the published words in the three windows the probe reads: with no voice keyed, (0x1000, 0x1000) returns 0 and leaves the buffer unchanged, (0x800, 0x800) returns 0 and halves it (0x9f00 becomes 0xcf80), and (0, -0x1000), (0x2000, 0x3000) and (0x7fffffff, 0x80000000) return 0x80420018 and leave it untouched (sas-mix-w-zero-neg-calls, sas-mix-w-over-calls, sas-mix-w-extreme-calls); with voice 0 keyed at 0x1000, (0, 0) returns 0 and leaves the voice alone (0x06fe) and (0x1000, 0x1000) adds it to the caller's PCM (0x9f61 + 0x06fe = 0xa65f); in raw output mode (1), (0x1000, 0x1000) returns 0x80000004 and leaves the buffer untouched (sas-mix-w-raw-unity-calls); the handler accepted every gain and mixed in raw mode until #2807; it now refuses a gain below 0 or above 0x1000 on either side, then raw mode, and reports the first refusal of each kind in a process by name; the record measures that rule only in part, since of its four bounds a cell isolates only the right side's lower one (sas-mix-w-zero-neg-calls), the over and extreme cells being out of range on both sides, and its one raw-mode cell uses good gains; the rest of the rule follows a capture of 2026-11-26 on the same console that is CAPTURED, not measured, and no manifest record (one boot, one run of a probe extension that is not in the public tree; docs/HARDWARE_ORACLE.md, PSP-SAS-003 extension capture 2026-11-26), which test_sas_core_with_mix_capture_20261126_cells and test_sas_core_with_mix_capture_20261126_voice_advance replay by argument: each bound alone is refused with 0x80420018 ((-1, 0x1000), (0x1000, -1), (0x1001, 0x1000), (0x1000, 0x1001) and six more pairs with one bad side), the gain check answers before the raw-mode check (in raw mode (0x2000, 0x3000) and (0, -0x1000) return 0x80420018, and (0x800, 0x800) and (0, 0) return 0x80000004), raw mode set through the SetOutputmode export is refused like raw mode set at init, a refused call of either kind leaves voices that are playing where they were while an accepted one advances them one grain, and each side's sample becomes the floor of the sample times the gain over 4096, odd samples included; unmeasured and not captured: the order of the gain and raw-mode checks against the core, address and dispatch checks, the XMB context and other consoles; they are not reviewed here (#2807)",
    },
    "h_SasSetVolume": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-SAS-003: sas-mix-*)",
            "tests/native/hle_thread_selftest.c:test_sas_mix_psp_sas_003_volume_cells",
        ],
        "limitation": "this status covers the measured cells only: in PSP-SAS-003 (one acceptance-eligible launch on a PSP-3000, system software 6.61, game context, of the probe built from 3872796c) __sceSasSetVolume sets voice 0 of a fresh core of grain 256, which plays a flat VAG held at the envelope's top, and the probe reads the grain after four warm-up grains; the selftest replays those calls and asserts the published words: with no volume set after the core's init every plane peaks at 0x06fe (output mode 0 and raw mode 1), 0 on all four sides is silent, 0x800 gives 0x037f, (0, 0, 0x1000, 0x1000) in raw mode leaves the dry planes 0 and the send planes at 0x06fe, -0x1000 on any side returns 0 and plays that side inverted, +0x1001 and -0x1001 on any side return 0x80420018 and keep the previous volume (0x800, so 0x037f on every plane), and a second init of the core after it restores 0x06fe; the handler already answered all of these, so #2807 changes no code here; the inverted value is 0xf901, the volume first and then the envelope; other volumes, the core and voice-index refusals, a call on a sounding voice, the XMB context and other consoles are unmeasured and not reviewed here (#2807)",
    },
    "h_AudioSetChannelDataLen": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/sceaudio/datalen.expected (e37443a6, recorded on a PSP): multiples of 64 from 64 to 65472 answer 0, other lengths 0x80260006, a bad channel 0x80260003 and an unreserved one 0x80260001",
            "PSPAutotests tests/audio/blocking/errors.expected (e37443a6, recorded on a PSP): an unreserved channel with a bad length answers 0x80260006",
            "tests/native/hle_thread_selftest.c:test_audio_regular_contract_safety",
        ],
        "limitation": "the recorded codes are reproduced, a bad length on an unreserved channel among them; the order of the other refusals is not measured",
    },
    "h_AudioChangeChannelConfig": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/blocking/errors.expected (e37443a6, recorded on a PSP): formats 0 and 0x10 answer 0, others 0x80260007, a bad channel 0x80260003 and an unreserved one 0x80260008",
            "tests/native/hle_thread_selftest.c:test_audio_regular_contract_safety",
        ],
        "limitation": "formats, the bad channel and an unreserved one follow the recording, one bad argument at a time; the order when several are wrong is not measured",
    },
    "h_AudioChangeChannelVolume": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/blocking/errors.expected (e37443a6, recorded on a PSP): volumes above 0xFFFF answer 0x8026000B, a negative one 0, a bad channel 0x80260003 and an unreserved channel 0",
            "tests/native/hle_thread_selftest.c:test_td24b_cheap_hle_batch",
        ],
        "limitation": "the recorded codes are reproduced; an output with a negative volume plays at the stored levels, a negative side here keeps its level, and the volume is checked before the channel: these three are PPSSPP-derived",
    },
    "h_AudioOutput2ChangeLength": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/blocking/errors.expected (e37443a6, recorded on a PSP): 17 to 4111 samples answer 0, others 0x80260006, an unreserved channel 0x80260008, and an unreserved one with a bad length 0x80260006",
            "PSPAutotests tests/audio/output2/changelength.expected (e37443a6, recorded on a PSP): the change while a block plays and the rest it leaves",
            "tests/native/hle_thread_selftest.c:test_audio_output2_change_length",
            "tests/native/hle_thread_selftest.c:test_audio_length_with_sound_queued",
        ],
        "limitation": "the recorded range, refusals and rest count after a length change agree. Counting two outstanding blocks at the new length is inferred",
    },
    "h_SasInit": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/sascore/sascore.expected (e37443a6, recorded on a PSP): a NULL or unaligned core 0x80420005, bad grains 0x80420001, voices 0x80420002, output modes 0x80420003, rates 0x80420004; a second init 0",
            "PSP-3000 run of sas-effect, 2026-12-29 (#6230): a later init takes the effect's type, volumes and wet switch away and switches the dry sound on",
            "tests/native/hle_thread_selftest.c:test_sas_init_codes_and_set_grain",
            "tests/native/hle_thread_selftest.c:test_sas_reinit_is_a_fresh_init",
            "tests/native/hle_thread_selftest.c:test_sas_reverb_over_an_init",
        ],
        "limitation": "One bad argument at a time. In-range grains divisible by 32 but not 64 return 0x80420001 pending measurement. Error order is unknown. A second core replaces the first here",
    },
    "h_SasSetNoise": {
        "status": "partial",
        "evidence": [
            "tools/psp_oracle/manifest.json:PSP-SAS-008",
            "tests/native/hle_thread_selftest.c:test_sas_noise_psp_sas_008",
            "tests/native/hle_thread_selftest.c:test_sas_noise_all_64_clocks",
            "PSPAutotests tests/audio/sascore/noise.expected (e37443a6, recorded on a PSP): -1 answers 0x80420011, 0 and up 0, voices -1 and 32 0x80420010",
            "tests/native/hle_thread_selftest.c:test_sas_state_contracts",
        ],
        "limitation": "PSP-SAS-008 checks statistics for ten clocks and sample runs for five. Change timing agrees at all 64 clocks (PSP-SAS-010). Two voices and a repeated key-on agree with PSP-SAS-012",
    },
    "h_SasSetKeyOff": {
        "status": "partial",
        "evidence": [
            "tools/psp_oracle/manifest.json:PSP-SAS-007",
            "tests/native/hle_thread_selftest.c:test_sas_off_psp_sas_007_cells",
            "PSPAutotests tests/audio/sascore/keyoff.expected (e37443a6, recorded on a PSP): 0 for a playing voice; 0x80420016 for a voice with no source, not keyed on or paused; voices -1 and 32 0x80420010",
            "tests/native/hle_thread_selftest.c:test_sas_pause_flags_and_paused_voice",
            "tests/native/hle_thread_selftest.c:test_sas_envelope_curve_paths_and_refusals",
        ],
        "limitation": "a playing voice goes to its release, and one with its key up or paused is refused with 0x80420016, as measured; a key-off between a key-on without a sound and the next grain answers 0, which is not measured",
    },
    "h_SasSetPause": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/sascore/pause.expected (e37443a6, recorded on a PSP): 1, 2, -1 and 0x80000000 pause, 0 resumes, twice changes nothing, and a paused voice keeps its height",
            "tests/native/hle_thread_selftest.c:test_sas_pause_flags_and_paused_voice",
        ],
        "limitation": "the recorded cells are reproduced for voice 0; masks of several voices are PPSSPP-derived",
    },
    "h_SasGetPauseFlag": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/sascore/pause.expected (e37443a6, recorded on a PSP): the paused voice's bit after each pause and resume",
            "tests/native/hle_thread_selftest.c:test_sas_pause_flags_and_paused_voice",
        ],
        "limitation": "the recorded cells are reproduced for voice 0; masks of several voices are PPSSPP-derived",
    },
    "h_SasGetOutputmode": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/sascore/outputmode.expected (e37443a6, recorded on a PSP): modes 0 and 1 read back",
            "tests/native/hle_thread_selftest.c:test_sas_reinit_is_a_fresh_init",
        ],
        "limitation": "reads the mode last set by an init or __sceSasSetOutputmode; a core that is not initialized is not measured",
    },
    "h_SasSetOutputmode": {
        "status": "partial",
        "evidence": [
            "tools/psp_oracle/manifest.json:PSP-SAS-008",
            "tests/native/hle_thread_selftest.c:test_sas_rest_args_psp_sas_008",
            "PSPAutotests tests/audio/sascore/outputmode.expected (e37443a6, recorded on a PSP): 0 and 1 answer 0, others 0x80420003; after an init with four channels both change what is written",
            "PSP-3000 run of sas-effect, 2026-12-29 (#6230): after an init in stereo mode 1 leaves the output in stereo",
            "tests/native/hle_thread_selftest.c:test_sas_reverb_first_active_request",
            "tests/native/hle_thread_selftest.c:test_sas_output_mode_after_a_four_channel_init",
        ],
        "limitation": "modes 0 and 1 are stored and any other is refused with 0x80420003, and what __sceSasCore writes after either init is as measured; a change while a voice plays is not measured",
    },
    "h_SasSetGrain": {
        "status": "partial",
        "evidence": [
            "PPSSPP caa91b54b53585811b0fd84405ea04aec72a952b Core/HLE/sceSas.cpp sceSasSetGrain, the bounds of the init; derived, not PSP-measured",
            "tests/native/hle_thread_selftest.c:test_sas_init_codes_and_set_grain",
        ],
        "limitation": "The size check follows the recorded Init cases. Both calls report 0x80420001 for in-range multiples of 32 between multiples of 64. SetGrain itself is unmeasured.",
    },
    "h_SasGetGrain": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK pspsascore.h: __sceSasGetGrain)",
            "tests/native/hle_thread_selftest.c:test_sas_init_codes_and_set_grain",
            "tests/native/hle_thread_selftest.c:test_sas_reinit_is_a_fresh_init",
        ],
        "limitation": "no PSP measurement: reads the grain last set by an init or __sceSasSetGrain",
    },
    "h_SasRevType": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/reverb/basic.expected (e37443a6, recorded on a PSP): -1 to 8 answer 0, others 0x80420020",
            "tests/native/hle_thread_selftest.c:test_sas_reverb_first_active_request",
            "tests/native/hle_thread_selftest.c:test_sas_reverb_cells",
            "tests/native/hle_thread_selftest.c:test_sas_reverb_edges",
        ],
        "limitation": "the recorded range is reproduced, and every recorded sample of the nine types is, in stereo output; four-channel output gives the sends as they are, as measured at effect volume 0, and above that it is not measured and is reported by name",
    },
    "h_SasRevParam": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/reverb/basic.expected (e37443a6, recorded on a PSP): delay and feedback 0 to 127 answer 0, others 0x80420022 and 0x80420021",
            "PSP-3000 run of sas-effect, 2026-12-29 (#6230): an echo of type 6 that sounds ends",
            "tests/native/hle_thread_selftest.c:test_sas_reverb_first_active_request",
            "tests/native/hle_thread_selftest.c:test_sas_reverb_cells",
            "tests/native/hle_thread_selftest.c:test_sas_reverb_edges",
        ],
        "limitation": "0 to 127 and the refusals follow the recordings, 128 among them (PSP-SAS-008); the delay and the feedback set the echo of types 6 and 7 as in sas-rev-set (boot 430), and a change ends it; what a call does to a sounding effect of the other types, which do not use the values, is not measured, and it goes on here",
    },
    "h_SasRevEVOL": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/reverb/volume.expected (e37443a6, recorded on a PSP): the wet volume's effect on the output",
            "PSP-3000 run of sas-effect, 2026-12-29 (#6230): one step of 31/32 of the way at the next grain, over its first 32 frames, however many calls there were",
            "tests/native/hle_thread_selftest.c:test_sas_reverb_first_active_request",
            "tests/native/hle_thread_selftest.c:test_sas_reverb_cells",
            "tests/native/hle_thread_selftest.c:test_sas_reverb_edges",
        ],
        "limitation": "volumes 0 to 0x1000 are stored and others answer 0x80420023, and a new volume is taken in the measured steps; whether a step without an effect type moves over 32 frames too is not measured, and it is taken at once here",
    },
    "h_SasRevVON": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/reverb/volume.expected (e37443a6, recorded on a PSP): the dry and wet switches' effect on the output",
            "PSP-3000 run of sas-effect, 2026-12-29 (#6230): the wet switch starts off and moves in the same steps as the volumes, on a scale of 32",
            "tests/native/hle_thread_selftest.c:test_sas_reverb_first_active_request",
            "tests/native/hle_thread_selftest.c:test_sas_reverb_cells",
            "tests/native/hle_thread_selftest.c:test_sas_reverb_edges",
        ],
        "limitation": "the dry switch mutes the dry sound and the wet one what goes into the effect, as measured; whether the wet switch moves over 32 frames as the volumes do is not measured, and it is taken at once here; in four-channel output neither is applied, which is measured only with both on",
    },
    # sceDmacMemcpy / sceDmacTryMemcpy. The measured contract is implemented and
    # regression-tested through production dispatch: the illegal-size and
    # illegal-address classes, whole-span validation with overflow-safe
    # arithmetic, failure atomicity (no byte written, no GPU dirty),
    # memmove-correct same-pointer and overlapping copies, and full-span copies
    # (the PSP-3000 size matrix copied fully valid spans completely through
    # 0x100000; there is no API-wide 0xC000 ceiling, see docs/ARCHITECTURE.md).
    # The measured cross-thread contract is modelled too: a Try during another
    # thread's pending transfer returns BUSY and a blocking call waits for it, as
    # long as the PSP's transfer took. The handlers remain partial because sizes,
    # clocks and alignments outside those measurements follow by extension, and
    # what a PSP does with a span past the end of memory is not measured.
    "h_DmacMemcpy": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/dmac/dmactest.expected at e614d1e0 (0x80000104 for no bytes, 0x80000103 for a NULL pointer)",
            "docs/HARDWARE_ORACLE.md (PSP-DMAC-001, PSP-DMAC-002 and PSP-DMAC-003)",
            "tests/native/hle_thread_selftest.c:test_dmac_semantics",
            "tests/native/hle_thread_selftest.c:test_dmac_active_transfer_across_threads",
            "tests/native/hle_thread_selftest.c:test_dmac_transfer_time_follows_the_bus_clock",
        ],
        "limitation": "the caller waits as long as a PSP's did for 0x200 to 0x100000 bytes in main RAM and VRAM (PSP-DMAC-002), scaled by the bus clock (PSP-DMAC-003); other sizes and clock pairs, and addresses that differ modulo 16 outside main RAM, follow by extension; a copy of up to 0x100 bytes that doesn't use the channel takes no time; a span that runs past the end of memory is refused whole, which is the runtime's own choice (#303, #341)",
    },
    "h_DmacTryMemcpy": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/dmac/dmactest.expected at e614d1e0 (0x80000104 for no bytes, 0x80000103 for a NULL pointer, 0x80000021 while another copy runs)",
            "docs/HARDWARE_ORACLE.md (PSP-DMAC-001 and PSP-DMAC-002)",
            "tests/native/hle_thread_selftest.c:test_dmac_semantics",
            "tests/native/hle_thread_selftest.c:test_dmac_active_transfer_across_threads",
            "tests/native/hle_thread_selftest.c:test_dmac_refused_try_copies_head_and_tail",
        ],
        "limitation": "the caller waits as long as a PSP's did for 0x200 to 0x100000 bytes in main RAM and VRAM (PSP-DMAC-002), scaled by the bus clock (PSP-DMAC-003); other sizes and clock pairs, and addresses that differ modulo 16 outside main RAM, follow by extension; a copy of up to 0x100 bytes that doesn't use the channel takes no time; a span that runs past the end of memory is refused whole, which is the runtime's own choice (#303, #341)",
    },
    # This returns no error while the virtual ISO-backed UMD model reports its
    # disc present (activated 0x32 or deactivated 0x12). Other drive-error states
    # remain outside the modeled contract.
    "h_UmdGetErrorStat": {
        "status": "compatibility",
        "evidence": ["tests/native/hle_thread_selftest.c:test_pinned_handlers_1814_1815_1816"],
        "limitation": "returns no error while the virtual ISO disc is present, activated or not; the deactivated drive's error stat and other drive-error states are unmodeled (#341)",
    },
    "h_UmdActivate": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_umd_unregister_callback",
            "PPSSPP sceUmd.cpp callback-status gate with the compiled SDK version",
        ],
        "limitation": "the callback argument follows PPSSPP with a disc inserted, the only drive modeled (0x22 when no compiled SDK version is set, 0x32 otherwise) and is host-selftested, not hardware measured; the activation result and argument checks are not hardware measured either",
    },
    "h_UmdDeactivate": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_psp_measured_umd_state_20261024",
            "hardware measurement 2026-10-24, PSP-3000 6.61 (drive state 0x32 at entry, 0x12 after sceUmdDeactivate)",
        ],
        "limitation": "moves the modeled drive to the measured deactivated state 0x12 and notifies the callback with that state, as PPSSPP does with a disc inserted, the only drive modeled; the callback argument, the return value (0) and argument checks are not hardware measured",
    },
    "h_UmdCancelWaitDriveStat": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_umd_cancel_wait_drive_stat",
            "PPSSPP sceUmd.cpp sceUmdCancelWaitDriveStat (c9e2afb6): every drive waiter resumes with SCE_KERNEL_ERROR_WAIT_CANCEL and the call returns 0",
        ],
        "limitation": "the results follow PPSSPP and are host-selftested, not hardware measured; a stronger waiter runs at once, as after sceKernelCancelSema, which PPSSPP does not do and no measurement settles (#341)",
    },
    "h_UmdUnRegisterUMDCallBack": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/umd/register.expected (an unmatched, zero or second unregister 0x80010016; a match returns the uid up to SDK version 0x3000000 and 0 above it)",
            "tests/native/hle_thread_selftest.c:test_wc_umd_unregister_callback",
            "tests/native/hle_thread_selftest.c:test_umd_unregister_callback",
        ],
        "limitation": "one callback slot; the file's last \"Zero\" row, uid 0 answering 0 after a register and unregister cycle, is not modelled (#341)",
    },
    "h_IoClose": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-IO-001: io-write)",
            "docs/HARDWARE_ORACLE.md (PSP-UMDIO-001: io-open-0000..0012)",
            "tests/native/hle_thread_selftest.c:test_umd_io_console_model",
            "tests/native/hle_thread_selftest.c:test_io_async_and_path_imports",
        ],
        "limitation": "the measured cells establish close result 0 for one freshly written host0 file and for the eleven successful fixed UMD/disc/msstor0p1 opens; PSP-HLE-STDIO-001 measures sceIoClose of the Stdout handle as refused with nothing closed in both launch contexts, 0x800200d1 from the XMB and 0x80020325 in the game context (one launch); the runtime answers the game context's 0x80020325 because it starts its programs as games, and the Stdin and Stderr handles answer that refusal as a modelled, unmeasured result; double close, directory descriptors, the descriptors 0, 1 and 2 named by number and error precedence are not hardware measured, and the refusal while an asynchronous request is pending (ASYNC_BUSY) is covered by the host selftest only (#341)",
    },
    "h_IoDclose": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-UMDIO-001: io-dopen-0004 and io-dopen-0005 close results)",
            "tests/native/hle_thread_selftest.c:test_umd_io_console_model",
        ],
        "limitation": "the measured cells establish close result 0 for the two successful disc0:/ and disc0:/PSP_GAME directory descriptors only; closing a file, stale or out-of-range descriptor, and listings that were read before the close remain host-selftested only (#341)",
    },
    # Common Memory Stick devctls have explicit outputs; unsupported devices or
    # command pairs remain visible per pair and are tracked under issue #341.
    "h_IoDevctl": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/mstick/mstick.expected at e614d1e0 (a callback for inserting and ejecting is registered and unregistered with 0 and runs once with the argument 1)",
            "tests/native/hle_thread_selftest.c:test_io_devctl_memory_stick",
            "tests/native/hle_thread_selftest.c:test_io_devctl_memstick_callback_notify",
            "tests/native/hle_thread_selftest.c:test_umd_io_console_model",
        ],
        "limitation": "Memory Stick insert/eject callbacks, including the mscmhc0: 0x02015804/0x02015805 forms, are notified once, with argument 1, when registered; no later insert or eject event exists, and the 32-entry bound, duplicate entries and 0x80010016 refusals follow PPSSPP's model, not a hardware measurement (#1378); the GETDEV capacity is a project-chosen view (65535 clusters of 32 KiB, one short of 2 GiB, minus the Memory Stick folder's files, with at least 1.5 GiB shown free while the card has it) of a 32 GiB card that is the write limit, not a measured one (#2161, #3745, #5615)",
    },
    "h_NetEtherNtostr": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_named_refusals",
        ],
        "limitation": "formats a readable six-byte MAC address into the bounded 18-byte lowercase text form without a network stack and returns its length, 0x11, which pspautotests net/primary/ether.expected records on a PSP (corroborative, not measured by this project); invalid pointer precedence and the complete text domain are not hardware measured",
    },
    "h_IoDopen": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_umd_io_console_model",
            "docs/HARDWARE_ORACLE.md (PSP-UMDIO-001: io-dopen-0000..0005)",
            "PSPAutotests tests/io/directory/directory.expected (recorded on a PSP): a missing folder, named relative to the current one, answers 0x80010002",
            "tests/native/hle_thread_selftest.c:test_ms0_unified_namespace",
        ],
        "limitation": "the measured cells establish results and close outcomes for six fixed UMD/disc path calls only, and the recording a missing Memory Stick folder; a missing folder on another device and a name that is a file answer an unmeasured error, and directory contents/order and general error precedence remain unmeasured (#341)",
    },
    "h_CreateThread": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/threads/create.expected (2ed7c9c5, recorded on a PSP): NULL name 0x80020001, a 64-character name cut to 31, attribute bits outside 0xf8f060ff 0x80020191, stack under 0x200 0x80020194, 0x01000001 rounded to 0x01000100, priority outside 8..0x77 0x80020193, NULL entry creates, 0xDEADBEEF entry 0x800200D3, two threads with one name",
            "PSPAutotests tests/threads/threads/stackfree.expected (e821a1ba, recorded on a PSP): a thread without stack fill reports zero free bytes",
            "tests/native/hle_thread_selftest.c:test_thread_stack_free_size_contract",
            "tests/native/hle_thread_selftest.c:test_create_thread_contract",
            "docs/HARDWARE_ORACLE.md (PSP-NULLCODE-001: CreateThread with a NULL entry returned a UID)",
            "docs/research/PSP_THREADING_SEMANTICS.md (FIRMWARE_CREATE_THREAD_ARG5_T0: attribute arrives in $t0)",
        ],
        "limitation": "the argument checks above match the recorded cells one argument at a time; which error wins when several arguments are wrong is not measured, kernel-mode creates (priority under 8) are not modelled, a create from the thread that suspended dispatch turns dispatch back on (pspautotests tests/threads/scheduling/dispatch, issue #5681), one inside an interrupt or GE handler, or from another thread, is not recorded and leaves it off, the entry check is only 'readable guest memory', the SceKernelThreadOptParam in $t1 is ignored, and the 'Create 1024' cell (a PSP fails the 29th 1 MiB stack with 0x80020190) is not reproduced because the stack arena's capacity differs (#341)",
    },
    "h_StartThread": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/threads/start.expected (2ed7c9c5, recorded on a PSP): ids (0 -> 0x80020197, unknown or deleted -> 0x80020198, twice or current -> 0x800201a4), a negative argument length or a block that is not memory -> 0x800200d3 with the thread left dormant, a NULL block starts with no argument, the copied block at stack + size - 0x100 - round16(len); docs/HARDWARE_ORACLE.md PSP-NULLCODE-001: entry sp 0x40 below a four-byte block",
            "tests/native/hle_thread_selftest.c:test_thread_stack_free_size_contract",
            "tests/native/hle_thread_selftest.c:test_start_thread_contract",
            "tests/native/hle_thread_selftest.c:test_start_thread_error_semantics",
            "docs/HARDWARE_ORACLE.md (PSP-NULLCODE-001: StartThread of a NULL-entry thread returned 0)",
        ],
        "limitation": "StartThread leaves the test word on a no-fill stack intact. The host test runs a higher priority thread immediately and leaves a lower priority one ready. Low and clear stacks and the full priority matrix are unverified. The runtime logs and drops oversized argument blocks. Only the four-byte record measures entry $sp at argv - 0x40. Scratchpad and kernel arguments, $sp without arguments and error order are unmeasured (#341).",
    },
    "h_DisplaySetMode": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/display/setmode.expected (1a9e6c31, recorded on a PSP): mode 0 at 480x272 returns 0, any other mode 0x80000107, mode 0 at another size 0x80000104, mode checked first",
            "tests/native/hle_thread_selftest.c:test_title_config_hle_bindings",
        ],
        "limitation": "only the argument results are modelled: the PSP blocks until a vblank ('Vblank after set: 1'), the runtime returns at once, and sceDisplayGetMode reports the fixed mode 0 at 480x272 (#341)",
    },
    "h_GeListUpdateStallAddr": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/gpu/ge/queue.expected (2ed7c9c5, recorded on a PSP): an id naming no list (0, or a dequeued list) returns 0x80000100, updating an enqueued list returns 0",
            "tests/native/hle_thread_selftest.c:test_ge_update_stall_unknown_id",
            "tests/native/hle_thread_selftest.c:test_ge_guest_sentinel",
        ],
        "limitation": "a list the runtime already ran to its END returns 0 as a deliberate no-op (a GU ring buffer issues one update per chunk), where the 'Completed' cell returns 0x80000020; the 'Same stackAddr' cells that depend on the compiled SDK version are not compared (#341)",
    },
    "h_IoGetstat": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/io/stat/stat.expected (1a9e6c31, recorded on a PSP): an ms0 file reports mode 0x21ff attr 0x0020 and its size, a directory mode 0x11ff attr 0x0010, bytes [0..63] are written and st_private is left untouched",
            "PSPAutotests tests/io/stat/stat.expected (1a9e6c31, recorded on a PSP): the ms0 volume root returns 0x80010016",
            "PSP-3000 6.61, probe case hle-io-names (#5619, #5622): an ms0 folder or file named with a slash at the end returns 0x80010016",
            "tests/native/hle_thread_selftest.c:test_ms0_unified_namespace",
            "tests/native/hle_thread_selftest.c:test_folder_calls_agree_between_places",
            "tests/native/hle_thread_selftest.c:test_ms0_open_results_and_stat",
        ],
        "limitation": "Memory Stick timestamps use the console time zone. Creation falls back to modification time where no birth time is available. Disc, archive and flash0 dates remain unmeasured.",
    },
    "h_IoDread": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/io/directory/directory.expected (2ed7c9c5, recorded on a PSP): a bad descriptor returns 0x80020323; tests/io/stat/stat.expected (1a9e6c31): the listing reports the same mode and attr as sceIoGetstat",
            "tests/native/hle_thread_selftest.c:test_fd_namespace",
            "tests/native/hle_thread_selftest.c:test_ms0_unified_namespace",
            "tests/native/hle_thread_selftest.c:test_ms0_open_results_and_stat",
        ],
        "limitation": "Memory Stick listings start with dot entries below the root. Short-name case, folder sizes and the order of other names remain unverified. Disc and flash0 listings keep their unmeasured 0x124 permission bits.",
    },
    "h_GetThreadIdSched": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/threads/start.expected (2ed7c9c5, recorded on a PSP): StartThread(sceKernelGetThreadId()) from the running thread is 0x800201a4, and no 'stack should start with thread ID' line appears, so the stack-base and k0 UID words equal the id",
            "tests/native/hle_thread_selftest.c:test_get_thread_id_names_calling_thread",
        ],
        "limitation": "the value is the runtime's UID for the calling thread, not the number a PSP would assign; the result with no guest thread current is not measured (#341)",
    },
    "h_IoLseek": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-IO-001: io-lseek and io-append)",
            "docs/HARDWARE_ORACLE.md (PSP-KERNEL-SEM-001: io-seek64, io-seek64-rdwr)",
            "docs/HARDWARE_ORACLE.md (PSP-IO-EOF-001: io-eof-seek-negative, io-eof-seek-negative-rdonly, io-eof-write-past, io-eof-read-past)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-SEEK-001: io-seek-flash-*)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-SEEK-002: io-edge-flash-*)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-OPEN-001: io-seek-*, io-flash-font-*)",
            "docs/HARDWARE_ORACLE.md (PSP-IO-EOF-002: umd-eof-raw-seek-past)",
            "tests/native/hle_thread_selftest.c:test_flash0_font_device",
            "tests/native/hle_thread_selftest.c:test_umd_block_device_sectors",
            "tests/native/hle_thread_selftest.c:test_io_memory_stick_cells_through_syscall",
        ],
        "limitation": "PSP-IO-001 measures 64-bit SEEK_SET 32, SEEK_CUR -16, SEEK_END 0 and the end position after a 32-byte append on one host0 file; PSP-IO-EOF-001 measures a Memory Stick seek before the start as EINVAL with the position unchanged (pspautotests revision f573fe8c9122a8ff5db4f030d74557bed644b4e0 records -1 there, kept for other devices), a seek and write past the end extending the file, and a read past the end returning 0; PSP-KERNEL-SEM-001 measures a Memory Stick position as 32 bits wide (0xFFFFFFFF accepted, beyond it EINVAL with the position unchanged); other devices keep IO_LSEEK_OUT_OF_RANGE there (#1380); PSP-HLE-IO-SEEK-001 measures a read-only flash0: file refusing SEEK_SET and SEEK_END destinations before the start or past the end with 0x80010016 and the position unchanged (high word 0xFFFFFFFF at -1 and size + 16, 0 at 0xFFFFFFFF and 0x100000000 from SEEK_SET), measured on ltn0.pgf; PSP-HLE-IO-SEEK-002 adds, on flash0:/font/ltn0.pgf, SEEK_CUR before the start and past the end, SEEK_SET past 0x100000000 and SEEK_END to 0xFFFFFFFF and 0x100000000, all 0x80010016 with the position unchanged and the high word 0 exactly when the destination is at or above 0x80000000; PSP-HLE-IO-OPEN-001 adds the same refusals and unchanged position on ltn8.pgf, jpn0.pgf and kr0.pgf (their high words were not recorded; applying the ltn0.pgf high word to them, and the whole rule to every other flash0: file, is inferred), the same results through the async calls on ltn0.pgf, and 0x80010016 with high word 0xFFFFFFFF for destinations at or past 0x100000000 on read-only ms0: and fatms0: descriptors; invalid whence and error precedence remain unmeasured (#341). UMD block-device seeks follow PSP-UMDRAW-001's captured but not acceptance-qualified cells (sector positions, SEEK_END at the last sector, 0x8001b003 for a negative or far-past-the-disc position; the negative refusal rests on them alone) and PSP-IO-EOF-002's measured edge: one and two sectors past the last sector, SEEK_END +1 and SEEK_SET 0x100000000 answer 0x8001b003 with the high word 0xFFFFFFFF and the position unchanged",
    },
    "h_IoRename": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/io/file/rename.expected (59f23c04)",
            "tests/native/hle_thread_selftest.c:test_fd_namespace",
        ],
        "limitation": "Missing sources return 0x80010002. Wildcards return 0x80010016 and ms0 to host0 returns 0x80020322. Files and folders take the last part of the new name in their own folder. An occupied name, including their own, returns 0x80010011 (PSP-HLE-IO-NAMES-001, #5620). Combined errors, interrupts and suspended dispatch are unmeasured.",
    },
    "h_IoMkdir": {
        "status": "complete",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_ms0_unified_namespace",
            "src/rt/hle_io.c:h_IoMkdir",
        ],
    },
    "h_IoOpen": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-IO-001: io-open-create, io-write, io-read-verify, io-append, io-errors)",
            "docs/HARDWARE_ORACLE.md (PSP-UMDIO-001: io-open-0000..0012)",
            "docs/HARDWARE_ORACLE.md (PSP-KERNEL-SEM-001: io-missing-parent, io-excl-new, io-excl-existing)",
            "docs/HARDWARE_ORACLE.md (PSP-IO-EOF-001: io-eof-missing)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-SEEK-001: io-seek-ms-*)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-SEEK-002: io-edge-ms-*)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-OPEN-001: io-open-*)",
            "tests/native/hle_thread_selftest.c:test_ms0_unified_namespace",
            "tests/native/hle_thread_selftest.c:test_io_memory_stick_cells_through_syscall",
        ],
        "limitation": "measured coverage is one host0 file's create/write/read/append/missing-file path, PSP-UMDIO-001's fixed open paths and flags, PSP-KERNEL-SEM-001's Memory Stick exclusive create and PSP-IO-EOF-001's missing-file opens; an open without PSP_O_CREAT never creates a file (write-only, read-write, read-only and write-only with PSP_O_TRUNC each answer 0x80010002), a create under a missing directory is 0x80010002, PSP_O_CREAT|PSP_O_EXCL on an existing file is EEXIST with the file unchanged, and PSP_O_RDONLY|PSP_O_CREAT on a missing Memory Stick file is 0x80010016 and creates nothing (#1380, measured on ms0: and fatms0:); PSP-HLE-IO-SEEK-002 measures on ms0: that PSP_O_RDONLY|PSP_O_CREAT opens an existing file read-only, that adding PSP_O_TRUNC on an existing file is 0x80010016 with the file not cut, and that adding PSP_O_EXCL on a missing name in an existing directory is 0x80010016 with nothing created; PSP-HLE-IO-OPEN-001 measures on ms0: and fatms0: that PSP_O_RDONLY|PSP_O_CREAT with PSP_O_APPEND or PSP_O_TRUNC is 0x80010016 on an existing and on a missing file, that PSP_O_EXCL there is 0x80010011 on an existing file and 0x80010002 under a missing parent directory, and that PSP_O_RDONLY|PSP_O_TRUNC, and on ms0: PSP_O_RDWR|PSP_O_TRUNC|PSP_O_APPEND, on an existing file is 0x80010016, each with nothing created or cut; a read-only create with PSP_O_APPEND or PSP_O_TRUNC under a missing parent directory, or with two of the three flags, is unmeasured and stops at IO_OPEN_READ_ONLY_CREATE, and other PSP_O_TRUNC opens without write access or with PSP_O_APPEND stop at IO_OPEN_TRUNC_UNMEASURED (0x80010086, nothing opened or changed); other flag combinations and general error precedence remain unmeasured (#341). UMD block-device reads and seeks are covered under sceIoRead and sceIoLseek",
    },
    "h_IoRead": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-IO-001: io-read-verify and io-errors)",
            "tests/native/hle_thread_selftest.c:test_ms0_unified_namespace",
            "tests/native/hle_thread_selftest.c:test_umd_block_device_sectors",
            "tests/native/hle_thread_selftest.c:test_umd_read_parks_its_thread_for_the_drives_time",
        ],
        "limitation": "PSP-IO-001 measures one 64-byte host0 read that returns 64 matching bytes, and that reading descriptor -1 returns a negative result (the exact code is not recorded in public evidence); pspautotests revision f573fe8c9122a8ff5db4f030d74557bed644b4e0 records a read past the end of a file returning 0 (#1380); short reads at end of file, zero-length file reads, partial-read position advance, unreadable buffers, write-only descriptors and standard-stream reads remain unmeasured (#341). UMD block-device reads follow PSP-UMDRAW-001's captured but not acceptance-qualified cells (counts and results in 2048-byte sectors, the position advancing by the count, 0x80010016 for a zero count); a read crossing the last sector stays at the raw-device boundary, and the runtime refuses a destination outside guest memory where the console overran the buffer. A read of a file of the disc parks its thread for a synthetic drive time, the low estimate of PPSSPP's sceIo.cpp (100 bytes per microsecond, at least 100 microseconds, no seek or spin-up time): no UMD read time is measured, nor whether two readers queue, nor a read made with dispatch or interrupts disabled or outside a guest thread, which returns at once (#1296, #2361)",
    },
    "h_IoRemove": {
        "status": "complete",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_ms0_unified_namespace",
            "src/rt/hle_io.c:h_IoRemove",
        ],
    },
    "h_IoWrite": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-IO-001: io-write and io-append)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-SEEK-001: io-seek-ms-*)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-SEEK-002: io-edge-ms-*)",
            "tests/native/hle_thread_selftest.c:test_ms0_unified_namespace",
            "tests/native/hle_thread_selftest.c:test_io_memory_stick_cells_through_syscall",
        ],
        "limitation": "PSP-IO-001 measures a 64-byte write that returns 64 on a created host0 file and a 32-byte write through an append-mode descriptor that returns 32; PSP-HLE-IO-SEEK-001 measures a write through a PSP_O_RDONLY Memory Stick descriptor as 0x80020323 with the file unchanged (#1380); PSP-HLE-IO-SEEK-002 measures sceIoWriteAsync on an idle PSP_O_RDONLY ms0: descriptor returning 0x80020323 at once with nothing queued; PSP-HLE-IO-OPEN-001 measures the same on fatms0:; with a request pending both calls answer the busy error first (unmeasured); read-only descriptors on other devices, short writes, zero-length writes, unreadable source buffers and raw devices remain unmeasured (#341); PSP-HLE-STDIO-001 measures a one-byte write through the Stdout and the Stderr handle returning 1 in both launch contexts, a larger standard-stream write and a write to descriptor 0, 1 or 2 named by number return the count unmeasured, and a write through the Stdin handle is unmeasured and stops at the named boundary IO_STD_HANDLE_OPERATION (0x80010086); a write that would carry the 32-bit position past its range fails closed with IO_WRITE_OUT_OF_RANGE (#1380); a Memory Stick write that would need more clusters than the card has free answers 0x8001001C with a named MEMSTICK_FULL line and writes nothing, a result that is unmeasured on a PSP (#3745)",
    },
    # Async IoFileMgr requests retain per-fd results and callbacks. Their
    # deterministic import-boundary service interval is synthetic timing, not
    # a PSP scheduler measurement; open also returns its descriptor at submit.
    "h_IoOpenAsync": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_fd_namespace",
            "tests/native/hle_thread_selftest.c:test_io_open_async_notifies_later_callback",
            "tests/native/hle_thread_selftest.c:test_ms0_open_results_and_stat",
        ],
        "limitation": "The host lookup runs at submission. Missing files, folders and exclusive-create collisions return their errors through the descriptor. Completion timing and callback order remain synthetic.",
    },
    "h_IoReadAsync": {
        "status": "partial",
        "evidence": ["tests/native/hle_thread_selftest.c:test_io_async_and_path_imports"],
        "limitation": "request completion uses a deterministic synthetic import-boundary scheduler; PSP timing and callback ordering remain unmeasured",
    },
    "h_IoWriteAsync": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-SEEK-002: io-edge-ms-*)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-OPEN-001: io-write-async-fat)",
            "tests/native/hle_thread_selftest.c:test_io_async_and_path_imports",
            "tests/native/hle_thread_selftest.c:test_io_memory_stick_cells_through_syscall",
        ],
        "limitation": "request completion uses a deterministic synthetic import-boundary scheduler; PSP timing and callback ordering remain unmeasured; PSP-HLE-IO-SEEK-002 measures an idle PSP_O_RDONLY ms0: descriptor refusing at once with 0x80020323 and queueing nothing; PSP-HLE-IO-OPEN-001 measures the same on fatms0:; with a request pending the busy error comes first (unmeasured, as sceIoWrite), and other devices queue the write and complete with sceIoWrite's answer; PSP-HLE-IO-OPEN-001 also measures 0x80020323 at once on PSPLink's host0:, which the runtime does not follow, because its host0: only names extracted disc files; the remaining devices are unmeasured",
    },
    "h_IoLseekAsync": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_io_async_and_path_imports",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-OPEN-001: io-flash-async-s64-*)",
            "tests/native/hle_thread_selftest.c:test_flash0_font_device",
        ],
        "limitation": "request completion uses a deterministic synthetic import-boundary scheduler; 64-bit seek timing and callback ordering are not hardware-measured; PSP-HLE-IO-OPEN-001 measures on flash0:/font/ltn0.pgf that an accepted request completes with sceIoLseek's own answer, high word included, inside the file, before its start and past its end; the same on other flash0: files is inferred",
    },
    "h_IoLseek32Async": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_io_async_and_path_imports",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-OPEN-001: io-flash-async-s32-*)",
            "tests/native/hle_thread_selftest.c:test_flash0_font_device",
        ],
        "limitation": "request completion uses a deterministic synthetic import-boundary scheduler; PSP timing and callback ordering remain unmeasured; PSP-HLE-IO-OPEN-001 measures on flash0:/font/ltn0.pgf that SEEK_SET inside the file, before its start and past its end completes with sceIoLseek32's own answer, sign-extended to 64 bits; the same on other flash0: files is inferred",
    },
    "h_IoIoctlAsync": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_io_async_and_path_imports",
            "tests/native/hle_thread_selftest.c:test_io_memory_stick_cells_through_syscall",
        ],
        "limitation": "request completion uses a deterministic synthetic import-boundary scheduler; PSP ioctl timing and callback ordering remain unmeasured; the Memory Stick file commands PSP-HLE-IO-SEEK-001 measured through sceIoIoctl (0x01010005, 0x01020003, 0x01020004, 0x01020006, 0x01020007, 0x01030008) are not measured asynchronously; the request reaches the same driver, so its completion follows sceIoIoctl's rule: each command sceIoIoctl refuses there completes with 0x80020325 and changes nothing",
    },
    "h_IoCloseAsync": {
        "status": "partial",
        "evidence": ["tests/native/hle_thread_selftest.c:test_fd_namespace"],
        "limitation": "request completion uses a deterministic synthetic import-boundary scheduler; close callback timing remains unmeasured; sceIoCloseAsync of a standard handle (sceKernelStdin, sceKernelStdout, sceKernelStderr) is unmeasured and stops at the named boundary IO_STD_HANDLE_OPERATION (0x80010086) with nothing queued or closed (#341)",
    },
    "h_IoWaitAsync": {
        "status": "partial",
        "evidence": ["tests/native/hle_thread_selftest.c:test_io_async_and_path_imports"],
        "limitation": "the host operation runs when the guest waits; PSP blocking, wake, and callback interleaving remain unmeasured",
    },
    "h_IoWaitAsyncCB": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/io/async/async.expected at e614d1e0 (0x8002032a with nothing to collect, 0x80020323 after a close, and a notified callback has run when the call returns)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-ASYNC-POOLS-001: as-waitcb)",
            "tests/native/hle_thread_selftest.c:test_io_async_collection",
            "tests/native/hle_thread_selftest.c:test_io_async_and_path_imports",
        ],
        "limitation": "a notified callback runs before the call returns, as recorded; how long a PSP waits, and whether a callback of another source runs during the wait, is not measured",
    },
    "h_IoPollAsync": {
        "status": "partial",
        "evidence": ["tests/native/hle_thread_selftest.c:test_io_async_and_path_imports"],
        "limitation": "the pending interval is a deterministic synthetic import-boundary policy, not PSP-measured timing",
    },
    "h_IoGetAsyncStat": {
        "status": "partial",
        "evidence": ["tests/native/hle_thread_selftest.c:test_io_async_and_path_imports"],
        "limitation": "the pending interval is a deterministic synthetic import-boundary policy, not PSP-measured timing",
    },
    "h_IoChangeAsyncPriority": {
        "status": "partial",
        "evidence": ["tests/native/hle_thread_selftest.c:test_io_async_and_path_imports"],
        "limitation": "priority selects queued host requests, but PSP priority ordering and its interaction with callbacks are not hardware-measured",
    },
    "h_IoSetAsyncCallback": {
        "status": "partial",
        "evidence": ["tests/native/hle_thread_selftest.c:test_io_async_and_path_imports"],
        "limitation": "completion queues the modeled thread callback; PSP callback argument and interleaving behavior remain unmeasured",
    },
    "h_IoRmdir": {
        "status": "partial",
        "evidence": ["tests/native/hle_thread_selftest.c:test_io_async_and_path_imports"],
        "limitation": "empty-directory removal and nonempty refusal are tested with synthetic roots; PSP error precedence beyond those cases remains unmeasured",
    },
    "h_IoChdir": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/io/cwd/cwd.expected (recorded on a PSP): on ms0, '.', '..' and repeated slashes are resolved, and a missing folder is an error",
            "tests/native/hle_thread_selftest.c:test_io_async_and_path_imports",
            "tests/native/hle_thread_selftest.c:test_folder_calls_agree_between_places",
        ],
        "limitation": "the modeled current directory is per-thread; the disc and the unpacked files take the Memory Stick's rule for '.' and '..', and PSP behavior for other devices, and for a path that climbs above its device, is not established",
    },
    "h_IoSync": {
        "status": "partial",
        "evidence": ["tests/native/hle_thread_selftest.c:test_io_async_and_path_imports"],
        "limitation": "Memory Stick handles are flushed and synced; other devices and nonzero unknown arguments fail closed with IO_SYNC_DEVICE or IO_SYNC_ARGUMENT",
    },
    "h_IoChstat": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_io_async_and_path_imports",
            "tests/native/hle_thread_selftest.c:test_ms0_open_results_and_stat",
        ],
        "limitation": "Supports mode, read-only and hidden attributes, creation and modification times. Last access stays unchanged. A size-only Memory Stick request succeeds without resizing the file. Mixed size masks are unmeasured and refused. Linux and Android need user extended attributes to store creation time and hidden status.",
    },
    "h_Memset": {
        "status": "complete",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_sysclib_memory_imports",
            "src/rt/hle_kernel_utils.c:h_Memset",
            "public C library contract (memset)",
        ],
        "description": "Fills a fully validated guest span and returns the guest destination.",
    },
    "h_KernelStdin": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-STDIO-001: stdio-handles)",
            "tests/native/hle_thread_selftest.c:test_std_handles_measured",
        ],
        "limitation": "this status covers the returned handle value only, 0x0093a513; PSP-HLE-STDIO-001 recorded this kernel UID on one PSP-3000 in both measured launch contexts, which agree on it (from the XMB on boots 135 and 222, in the game context on boot 200; ARK-5 5.1.0 and 5.2.0), every launch through PSPLink, whose tty the handle is; its value on a launch without PSPLink, on another console and on other system software is unmeasured; a read from Stdin is UNMEASURED and unclaimed (the probe runs none): sceIoRead and sceIoReadAsync through the handle still give the runtime's earlier standard-stream error 0x80010009, which is not a PSP result and is not reviewed here; no other call on the Stdin handle is measured either: sceIoClose answers the refusal modelled from the Stdout close and closes nothing, and sceIoWrite, sceIoWriteAsync and sceIoCloseAsync stop at the named boundary IO_STD_HANDLE_OPERATION (0x80010086) (#341)",
    },
    "h_KernelStdout": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-STDIO-001: stdio-handles, stdio-write-stdout, stdio-close-stdout)",
            "tests/native/hle_thread_selftest.c:test_std_handles_measured",
            "tests/native/hle_thread_selftest.c:test_std_handles_unmeasured_are_named",
        ],
        "limitation": "returns 0x00938a15; PSP-HLE-STDIO-001 recorded this kernel UID on one PSP-3000 in both measured launch contexts, which agree on it (from the XMB on boots 135 and 222, in the game context on boot 200; ARK-5 5.1.0 and 5.2.0), every launch through PSPLink, whose tty the handle is; its value on a launch without PSPLink, on another console and on other system software is unmeasured; measured in both contexts and reproduced through the handle: a one-byte sceIoWrite returns 1 and the import returns the same handle after the write and after the close; sceIoClose is refused and closes nothing in both contexts, with 0x800200d1 from the XMB and 0x80020325 in the game context (one launch); the runtime answers the game context's 0x80020325 because it starts its programs as games; unmeasured in either context: a write of more than one byte and sceIoWriteAsync (both return the count), sceIoRead, sceIoLseek, sceIoLseek32 and sceIoIoctl (the runtime's earlier standard-stream error 0x80010009, not a PSP result), and sceIoCloseAsync, which stops at the named boundary IO_STD_HANDLE_OPERATION (0x80010086) (#341)",
    },
    "h_GetGPI": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK psputils.h: sceKernelGetGPI)",
            "tests/native/hle_thread_selftest.c:test_td24d_hle_batch",
        ],
        "limitation": "no PSP measurement: a retail PSP has no input switches connected, so the value is 0",
    },
    "h_SetGPO": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK psputils.h: sceKernelSetGPO)",
            "tests/native/hle_thread_selftest.c:test_td24d_hle_batch",
        ],
        "limitation": "no PSP measurement: the value is stored and drives no output, as on a console with no debug LEDs",
    },
    "h_KernelStderr": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-STDIO-001: stdio-handles, stdio-write-stderr)",
            "tests/native/hle_thread_selftest.c:test_std_handles_measured",
            "tests/native/hle_thread_selftest.c:test_std_handles_unmeasured_are_named",
        ],
        "limitation": "returns 0x00936f17; PSP-HLE-STDIO-001 recorded this kernel UID on one PSP-3000 in both measured launch contexts, which agree on it (from the XMB on boots 135 and 222, in the game context on boot 200; ARK-5 5.1.0 and 5.2.0), every launch through PSPLink, whose tty the handle is; its value on a launch without PSPLink, on another console and on other system software is unmeasured; measured in both contexts and reproduced through the handle: a one-byte sceIoWrite returns 1 and the import returns the same handle afterwards; unmeasured in either context: sceIoClose, which answers the refusal modelled from the Stdout close (0x80020325) and closes nothing, a write of more than one byte and sceIoWriteAsync (both return the count), sceIoRead, sceIoLseek, sceIoLseek32 and sceIoIoctl (the runtime's earlier standard-stream error 0x80010009, not a PSP result), and sceIoCloseAsync, which stops at the named boundary IO_STD_HANDLE_OPERATION (0x80010086) (#341)",
    },
    "h_Strlen": {
        "status": "complete",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_sysclib_memory_imports",
            "src/rt/hle_kernel_utils.c:h_Strlen",
            "public C library contract (strlen)",
        ],
        "description": "Returns the byte length through a guest NUL terminator within readable memory.",
    },
    "h_KernelUtilsMt19937Init": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-HPRM-002: hk-random-*)",
            "PSPAutotests tests/hash/mt19937ctx.expected (49ed32cd5890d3817d18d253fa7ea95b7faa8279, recorded on a PSP): the 2500-byte context, "
            "its count and its already advanced words",
            "tests/native/hle_thread_selftest.c:test_utils_mt19937",
        ],
        "limitation": "the answer to a context that cannot be written is not measured",
    },
    "h_KernelUtilsMt19937UInt": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-HPRM-002: hk-random-*)",
            "PSPAutotests tests/hash/mt19937ctx.expected (49ed32cd5890d3817d18d253fa7ea95b7faa8279, recorded on a PSP): eight numbers for each "
            "of two seeds, two contexts interleaved and a copied one",
            "tests/native/hle_thread_selftest.c:test_utils_mt19937",
        ],
        "limitation": "which word a draw changes, the count after the 624th draw and a count of 624 or more are not "
                      "measured; a context that cannot be written stops by name",
    },
    "h_SysclibSnprintf": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_sysclib_snprintf",
            "uofw/uofw f7b0623168842f02cddbdbf9437ac0c2380c51c8 src/kd/sysmem/sysclib.c prnt/snprintf",
            "hrydgard/ppsspp cdf563b85c42c275ec2835a0883f48d63a9c9406 Core/HLE/sceKernelInterrupt.cpp sysclib_snprintf",
        ],
        "limitation": "positive-capacity truncation and the full count are reference-derived, not PSP-measured; handles bounded literal text and one-word integer, character and string fields with space padding and bounded string precision; zero capacity, unreadable arguments, and other format forms stop by name (#341)",
    },
    "h_ReferThreadStatus": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/threads/refer.expected at e614d1e0 (0x80020198 for a deleted and an invalid id, and a record of 104 bytes under \"Until 2.60\" and 108 under \"After 2.60\")",
            "tests/native/hle_thread_selftest.c:test_refer_thread_status",
            "tests/native/hle_thread_selftest.c:test_refer_thread_status_sleep_wait_id",
        ],
        "limitation": "run clocks use host scheduler time and preemption/release counters are modeled rather than PSP-measured (#311)",
    },
    # Mailboxes (issue #339). Measured contracts live in docs/HARDWARE_ORACLE.md:
    # unknown id 0x8002019B, timeout 0x800201A8 with
    # remaining 0, CancelReceiveMbx waiters 0x800201A9, empty poll 0x800201B2,
    # FIFO circular next links, attr 0x400 ascending msgPriority, waitType 5.
    # Each handler stays partial until its own named gaps are closed.
    "h_CreateMbx": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/mbx/create/create.expected at e614d1e0 (empty and long names, the attributes 0x1, 0x10, 0x100, 0x122, 0x400 and 0x422, and 1024 mailboxes in a row)",
            "docs/HARDWARE_ORACLE.md (PSP-KERNEL-001: mbx-delete-wait)",
            "tests/native/hle_thread_selftest.c:test_mbx_lifecycle_and_ordering",
            "tests/native/hle_thread_selftest.c:test_mbx_has_no_host_table_limits",
        ],
        "limitation": "a NULL name and the attributes 0x200, 0x300, 0x900 and 0x1200 make a mailbox here, where that recording refuses them with 0x80020001 and 0x80020191; the answer inside an interrupt handler is unmeasured (#339, #341)",
    },
    "h_DeleteMbx": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/mbx/delete/delete.expected at e614d1e0 (0x8002019b for id 0, an invalid and a deleted one, and 0x800201b5 for a thread that waits)",
            "docs/HARDWARE_ORACLE.md (PSP-KERNEL-001: mbx-delete-wait)",
            "tests/native/hle_thread_selftest.c:test_mbx_lifecycle_and_ordering",
        ],
        "limitation": "delete-while-waited is mailbox-measured on 2026-10-15 (PSP-3000, 6.61): the waiter returns WAIT_DELETE and its timeout word is rewritten to the remaining time; interrupt-context placement unmeasured (#339, #341)",
    },
    "h_SendMbx": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/mbx/send/send.expected at e614d1e0 (0x800201c9 for a packet that is waiting already, 0x8002019b for id 0, an invalid and a deleted one)",
            "tests/native/hle_thread_selftest.c:test_mbx_send_already_queued_packet",
            "tests/native/hle_thread_selftest.c:test_mbx_send_wakes_a_blocked_receiver",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: order-mbx-*, prio-mbx-100)",
            "tests/native/hle_thread_selftest.c:test_wait_order_by_kind",
        ],
        "limitation": "invalid-message-pointer error class unmeasured; interrupt-context placement unmeasured (#339, #341)",
    },
    "h_ReceiveMbx": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/intr/waits.expected (59f23c04): refusal for bad and empty mailboxes in an interrupt handler and with interrupts or dispatch disabled",
            "tests/native/hle_thread_selftest.c:test_restricted_pipe_mailbox_and_module_calls",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: order-mbx-*, words-mbx)",
            "tests/native/hle_thread_selftest.c:test_wait_order_by_kind",
            "tests/native/hle_thread_selftest.c:test_timeout_word_after_every_end",
        ],
        "limitation": "the PSP recorded deletion during a wait and the remaining timeout. Priority mailbox links and refusal with a queued packet need separate measurements (#339, #341)",
    },
    "h_ReceiveMbxCB": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/intr/waits.expected (59f23c04): refusal for bad and empty mailboxes in an interrupt handler and with interrupts or dispatch disabled",
            "tests/native/hle_thread_selftest.c:test_restricted_pipe_mailbox_and_module_calls",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: words-mbx, cb-mbx-*)",
            "tests/native/hle_thread_selftest.c:test_timeout_word_after_every_end",
            "tests/native/hle_thread_selftest.c:test_wait_while_callbacks_run",
        ],
        "limitation": "the order of several callbacks during a mailbox wait and refusal with a queued packet are unmeasured (#339, #341)",
    },
    "h_PollMbx": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/mbx/poll/poll.expected at e614d1e0 (0x800201b2 from an empty mailbox with the pointer's word left alone, and the packets in the order they were sent)",
            "tests/native/hle_thread_selftest.c:test_mbx_lifecycle_and_ordering",
            "tests/native/hle_thread_selftest.c:test_mbx_send_already_queued_packet",
        ],
        "limitation": "an empty mailbox without a message pointer gives the bad-pointer code here, where that recording gives 0x800201b2; what a bad pointer gives while a packet waits is unmeasured (#339, #341)",
    },
    "h_CancelReceiveMbx": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/mbx/cancel/cancel.expected at e614d1e0 (0 and a count of 0 while no thread waits, 0x800201a9 for a thread that does, 0x8002019b for id 0, an invalid and a deleted one)",
            "tests/native/hle_thread_selftest.c:test_mbx_lifecycle_and_ordering",
            "tests/native/hle_thread_selftest.c:test_b23_second_round",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: words-mbx, cb-mbx-cancel)",
            "tests/native/hle_thread_selftest.c:test_timeout_word_after_every_end",
            "tests/native/hle_thread_selftest.c:test_wait_while_callbacks_run",
        ],
        "limitation": "what a bad pointer for the number of waiting threads gives is unmeasured (#339, #341)",
    },
    "h_ReferMbxStatus": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-KERNEL-STATUS-001: mbx-size-zero, mbx-size-8, mbx-size-40, and mbx-size-full)",
        ],
        "limitation": "the cited cells establish bytes written and size-word behavior at four buffer sizes; full field values, unknown UID codes, invalid pointers, and error precedence are not established by that size row (#339, #341)",
    },
    # sceKernelReferSystemStatus: bytes written = min(size, 0x1c), return 0, and the size word reads back
    # 0x1c, all PSP-measured (PR #1003 head 3072bd7d, 2026-10-15).
    "h_ReferSystemStatus": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-KERNEL-STATUS-001: sys-status-size-0x1c, sys-status-size-0x20, sys-status-size-0x08 and sys-status-size-0x00)",
            "tests/native/hle_thread_selftest.c:test_refer_system_status",
        ],
        "limitation": "idle-clock, comes-out-of-idle and thread-switch counters: written as zero; hardware reports non-zero, time-dependent values (not cited). VFPU-switch counter: written as zero, not cited. Status word 1: written as zero; hardware read 0 in all three records, uncited. NULL pointer: runtime returns ILLEGAL_ADDR as a safety choice after PSP-3000 hung on ReferSystemStatus(NULL) (PSP-HLE-NULL-OUT-001); no game relies on the output. Other unwritable non-NULL pointers are unmeasured.",
    },
    # VTimer lifecycle and query surface (PSP-HLE-VTIMER-001, 2026-10-15, PR #1003 record). Measured:
    # Create returns a valid UID; Start returns 0, also on a restart, and 1 while running (per
    # docs/HARDWARE_ORACLE.md); Stop returns 1 while running and 0 when not started; Delete of a
    # running timer returns 0; Refer and Delete on the deleted UID return 0x800201BE. Refer fills
    # active, base (non-zero while running), current, and reads schedule, handler and common as 0.
    # PSP-HLE-VTIMER-002 and -003 (2026-10-15, build b5d6fc5b) add: Start, Stop and GetVTimerTime
    # on a deleted UID return 0x800201BE and that GetVTimerTime writes nothing; Delete of a stopped
    # timer returns 0; 64 creates in a row succeed; GetVTimerBase equals Refer's base while running
    # and both read 0 once stopped. The microsecond unit and base = system time at Start are
    # consistent with that run (deltas agree within about 8%), not measured exactly. Interrupt-driven
    # behaviour and handlers depend on issue #325.
    "h_CreateVTimer": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/vtimers/create.expected at e614d1e0 (every size of the options, an empty and a long name, two timers of one name, and 1024 timers in a row)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-VTIMER-001 and PSP-HLE-VTIMER-003)",
            "tests/native/hle_thread_selftest.c:test_vtimer_lifecycle",
            "tests/native/hle_thread_selftest.c:test_vtimer_measured_limits_and_base",
        ],
        "limitation": "the option struct is ignored, as on a PSP (pspautotests vtimers/create.expected at 2ed7c9c5, recorded on a PSP: every declared size creates the same timer), and an unreadable one stops the run by name; 64 creates in a row are measured (PSP-HLE-VTIMER-003), so the table holds 64, while the same PSP-recorded output shows 1024 creates succeed; a NULL name is accepted here, where that output shows 0x80020001; the no-slot code 0x80020190 is unmeasured; the microsecond unit is consistent with PSP-HLE-VTIMER-002, not a precise rate measurement (#325)",
    },
    "h_StartVTimer": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/vtimers/start.expected at e614d1e0 (0, 1 for a timer that runs already, 0x800201be for an invalid and a deleted id, 0x800201bf for id 0)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-VTIMER-001, PSP-HLE-VTIMER-002 and PSP-HLE-VTIMER-003)",
            "tests/native/hle_thread_selftest.c:test_vtimer_lifecycle",
            "tests/native/hle_thread_selftest.c:test_vtimer_measured_limits_and_base",
        ],
        "limitation": "id 0 gives 0x800201be here, where that recording gives 0x800201bf; the base, the system time at Start, and the microsecond unit are consistent with PSP-HLE-VTIMER-002, not measured exactly (#325)",
    },
    "h_StopVTimer": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/vtimers/stop.expected at e614d1e0 (0 for a timer that doesn't run, 0x800201be for an invalid and a deleted id, 0x800201bf for id 0)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-VTIMER-001, PSP-HLE-VTIMER-002 and PSP-HLE-VTIMER-003)",
            "tests/native/hle_thread_selftest.c:test_vtimer_lifecycle",
            "tests/native/hle_thread_selftest.c:test_vtimer_measured_limits_and_base",
        ],
        "limitation": "id 0 gives 0x800201be here, where that recording gives 0x800201bf; the microsecond unit of the held time is consistent with PSP-HLE-VTIMER-002, not a precise rate measurement (#325)",
    },
    "h_DeleteVTimer": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/vtimers/delete.expected at e614d1e0 (0 for a timer that runs or not, 0x800201be for id 0, an invalid and a deleted one, 0x80020064 inside its own handler)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-VTIMER-001, PSP-HLE-VTIMER-002 and PSP-HLE-VTIMER-003)",
            "tests/native/hle_thread_selftest.c:test_vtimer_lifecycle",
            "tests/native/hle_thread_selftest.c:test_vtimer_delete_inside_a_handler_is_refused",
        ],
        "limitation": "delete of a stopped timer returns 0 (PSP-HLE-VTIMER-002) and a second delete returns 0x800201BE (PSP-HLE-VTIMER-001, -003); inside an interrupt handler it returns 0x80020064, uid 0 too (pspautotests tests/threads/vtimers/interrupt, issue #5681); the same answer inside a GE finish or signal handler is inferred from the GE interrupt, not recorded (#325)",
    },
    "h_GetVTimerTime": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/vtimers/gettime.expected at e614d1e0 (0x800201be for id 0, an invalid and a deleted one, and the output stays as it was)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-VTIMER-001, PSP-HLE-VTIMER-002 and PSP-HLE-VTIMER-003)",
            "tests/native/hle_thread_selftest.c:test_vtimer_lifecycle",
            "tests/native/hle_thread_selftest.c:test_vtimer_measured_limits_and_base",
        ],
        "limitation": "deleted-UID code 0x800201BE with the output untouched measured (PSP-HLE-VTIMER-003); time = system time - base and the microsecond unit are consistent with PSP-HLE-VTIMER-002 (deltas within about 8%), not a precise rate measurement; NULL out-pointer returns ILLEGAL_ADDR as a runtime safety choice after PSP-3000 hung on ReferSystemStatus(NULL) (PSP-HLE-NULL-OUT-001), not as a measured VTimer result; no game relies on the output (#325)",
    },
    "h_GetVTimerTimeWide": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_vtimer_time_wide_and_setters",
            "PSPAutotests tests/threads/vtimers/gettime.expected (2ed7c9c5, recorded on a PSP): Objects (wide), Running (wide)",
        ],
        "limitation": "returns the elapsed time GetVTimerTime writes, as $v0/$v1, and -1 for uid 0, an invalid and a deleted uid (pspautotests-recorded); the microsecond unit carries GetVTimerTime's limits (PSP-HLE-VTIMER-002, not a precise rate measurement)",
    },
    "h_SetVTimerTimeWide": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_vtimer_time_wide_and_setters",
            "tests/native/hle_thread_selftest.c:test_vtimer_set_time_while_scheduled",
            "PSPAutotests tests/threads/vtimers/settime.expected (2ed7c9c5, recorded on a PSP): Objects (wide), Values (wide), While scheduled",
        ],
        "limitation": "makes the value the timer's time and returns the previous time (all 64 bits), -1 for uid 0, an invalid and a deleted uid, and a handler already due runs on the next scheduler pass, not inside the Set (pspautotests-recorded); a running timer counts on from the set value, consistent with the While scheduled cell but its exact microseconds are not measured",
    },
    "h_SetVTimerTime": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_vtimer_time_wide_and_setters",
            "PSPAutotests tests/threads/vtimers/settime.expected (2ed7c9c5, recorded on a PSP): Objects, Values",
        ],
        "limitation": "swaps the time through the SceKernelSysClock pointer and returns 0, 0x800201BE for uid 0, an invalid and a deleted uid with the clock untouched (pspautotests-recorded); a NULL or unwritable pointer (a crash on the PSP per the test's note) stops the run by name; running-timer timing as for SetVTimerTimeWide",
    },
    "h_GetVTimerBase": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/vtimers/getbase.expected at e614d1e0 (0x800201be for id 0, an invalid and a deleted one, and the output stays as it was)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-VTIMER-002)",
            "tests/native/hle_thread_selftest.c:test_vtimer_lifecycle",
            "tests/native/hle_thread_selftest.c:test_vtimer_measured_limits_and_base",
        ],
        "limitation": "returns the same base as ReferVTimerStatus, measured equal while running and 0 once stopped (PSP-HLE-VTIMER-002); the value, guest time at the most recent Start, is consistent with that run's system-clock reads, not measured exactly; NULL out-pointer returns ILLEGAL_ADDR as a runtime safety choice after PSP-3000 hung on ReferSystemStatus(NULL) (PSP-HLE-NULL-OUT-001), not as a measured VTimer result; no game relies on the NULL output (#325)",
    },
    "h_GetVTimerBaseWide": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_vtimer_time_wide_and_setters",
            "PSPAutotests tests/threads/vtimers/getbase.expected (49ed32cd, recorded on a PSP): the wide rows",
        ],
        "limitation": "GetVTimerBase's value in $v0/$v1, and -1 for an unknown timer (recorded to a millisecond)",
    },
    "h_ReferVTimerStatus": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/vtimers/refer.expected at e614d1e0 (a size of 0 writes nothing, a smaller one that many bytes, any other all 72, and the size word reads back as 72; 0x800201be for id 0, an invalid and a deleted one)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-VTIMER-001 and PSP-HLE-VTIMER-002)",
            "tests/native/hle_thread_selftest.c:test_vtimer_lifecycle",
            "tests/native/hle_thread_selftest.c:test_vtimer_measured_limits_and_base",
        ],
        "limitation": "return 0, the deleted-UID code, and the active, current, schedule, handler and common states are measured (PR #1003); base equals GetVTimerBase while running and reads 0 once stopped (PSP-HLE-VTIMER-002), and its value (guest time at Start) and the microsecond unit are consistent with that run, not measured exactly; NULL pointer returns ILLEGAL_ADDR as a runtime safety choice after PSP-3000 hung on ReferSystemStatus(NULL) (PSP-HLE-NULL-OUT-001), not a measured VTimer result (#325)",
    },
    # sceAudioSRC* (issue #339). Measured on PSP-3000 firmware 6.6.1, 2026-10-15
    # (PSP-HLE-AUDIO-SRC-001): the unreserved, reserve, second-reserve, release and
    # Output2-exclusion returns, the sample count returned by OutputBlocking, and the
    # accepted and refused reserve shapes listed in docs/HARDWARE_ORACLE.md.
    "h_AudioSRCChReserve": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-AUDIO-SRC-001)",
            "PSPAutotests tests/audio/output2/reserve.expected and frequency.expected at e614d1e0 (17 to 4111 samples with bit 31 ignored, 0x80268002 for a second reservation, 0x8026000a for 36000 Hz)",
            "tests/native/hle_thread_selftest.c:test_audio_src_matches_the_measured_contract",
            "tests/native/hle_thread_selftest.c:test_audio_src_plays_every_psp_rate",
        ],
        "limitation": "PSP-HLE-AUDIO-SRC-001 measured a busy slot (0x80268002, including Output2), counts 0 (0x80000104), 65 and 4096 (accepted), 48000 Hz and formats 1 (0x80000104) and 4 (0x80000003). PSPAutotests tests/audio/output2/{reserve,frequency}.expected (59f23c04) shows 17..4111 ignoring bit 31, nine rates, 0 as 44100 Hz, 0x8026000a for bad rates and 0x80000104 for invalid formats except 4. Error precedence is unmeasured (#5800)",
    },
    "h_AudioSRCChRelease": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-AUDIO-SRC-001)",
            "PSPAutotests tests/audio/output2/release.expected at e614d1e0 (0x80268002 while a block still plays, 0 after it and 0x80260008 then)",
            "tests/native/hle_thread_selftest.c:test_audio_src_matches_the_measured_contract",
            "tests/native/hle_thread_selftest.c:test_audio_src_release_refuses_while_queued",
        ],
        "limitation": "PSP-HLE-AUDIO-SRC-001 measured 0 after output and 0x80260008 without a reservation. It did not check the queue. With samples queued, release returns 0x80268002 and keeps the slot (PSPAutotests tests/audio/output2/release.expected, 49ed32cd, corroboration only, #5799). Refusing another API's reservation is unmeasured.",
    },
    "h_AudioSRCOutputBlocking": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-AUDIO-SRC-001)",
            "PSPAutotests tests/audio/sceaudio/output.expected at e614d1e0 (the sample count for the volumes 0 to 1048575 and 0x8026000b for any other; no data waits for the queued sound and returns 0)",
            "tests/native/hle_thread_selftest.c:test_audio_output2_and_src_accept_volumes_to_0xfffff",
            "tests/native/hle_thread_selftest.c:test_audio_src_null_output_waits_for_the_queue",
            "tests/native/hle_thread_selftest.c:test_audio_src_matches_the_measured_contract",
        ],
        "limitation": "PSP-HLE-AUDIO-SRC-001 measured 0x80260008 without a reservation and the sample count for a played block; what an unreadable buffer gives is unmeasured; rates other than 44100 Hz use a band-limited converter to the mixer (#339)",
    },
    # sceVaudio* (#286) plays through the SRC slot above.
    "h_VaudioChReserve": {
        "status": "partial",
        "limitation": "reserves the SRC slot with the SRC reserve's exclusion (0x80268002) and its rates (0 plays at 44100 Hz; others than the PSP's nine 0x8026000a); the sample counts 256, 576, 1024, 1152 and 2048 (others 0x80000104), stereo format 2 only (others 0x80000108) and the second-reserve word 0x80000021 follow the public reference and are unmeasured on a PSP",
        "evidence": ["tests/native/hle_thread_selftest.c:test_vaudio_plays_through_the_src_slot"],
    },
    "h_VaudioChRelease": {
        "status": "partial",
        "limitation": "waits for queued sound and returns 0, or 0x80260008 without a reservation (PSPAutotests tests/audio/blocking/vaudio.expected, 49ed32cd, corroboration only, #5799). Refusing an SRC reservation and further outputs or releases during the wait is unmeasured.",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_vaudio_plays_through_the_src_slot",
            "tests/native/hle_thread_selftest.c:test_vaudio_reserved_again_under_a_waiting_thread",
            "tests/native/hle_thread_selftest.c:test_vaudio_release_waits_for_the_queued_sound",
        ],
    },
    "h_VaudioOutputBlocking": {
        "status": "partial",
        "limitation": "the SRC blocking output for a Vaudio reservation: returns the reserved sample count, 0x80260008 with no Vaudio reservation, and 0x8026000b above volume 0xFFFFF, a project choice by analogy with the Output2 and SRC bound because this model plays Vaudio through the SRC output (the public reference checks no Vaudio volume); unmeasured on a PSP (#1986)",
        "evidence": ["tests/native/hle_thread_selftest.c:test_vaudio_plays_through_the_src_slot"],
    },
    # Route-A graduation batch 1 (#341, 2026-10-19). Each status is bounded to
    # the named accepted hardware cells; audio's unmeasured argument/error paths
    # remain partial instead of being promoted as universal firmware behavior.
    "h_AudioChRelease": {
        "status": "partial",
        "evidence": [
            "tools/psp_oracle/manifest.json:PSP-AUDIO-001",
            "tests/fixtures/psp_oracle/probe.c:run_audio_query",
            "PSP-AUDIO-001 cells: audio-ch-release, audio-ch-query-released",
        ],
        "limitation": "the cells release channel 0 after the two valid blocking-output calls and query it after release; a release clears the channel's length, format and volumes; the out-of-range (0x80260003) and not-reserved (0x80260008) refusals follow PPSSPP caa91b54b535 Core/HLE/sceAudio.cpp sceAudioChRelease and are unmeasured, as are other channel-state release results (#341)",
    },
    "h_AudioChReserve": {
        "status": "partial",
        "evidence": [
            "tools/psp_oracle/manifest.json:PSP-AUDIO-001",
            "tests/fixtures/psp_oracle/probe.c:run_audio_query",
            "PSP-AUDIO-001 cell: audio-ch-reserve",
        ],
        "limitation": "audio-ch-reserve measures a successful reservation of channel 0 for 1024 stereo samples; automatic channel selection, invalid size or format, duplicate reservation, and exhaustion/error precedence are unmeasured (#341)",
    },
    "h_AudioRestLen": {
        "status": "partial",
        "evidence": [
            "tools/psp_oracle/manifest.json:PSP-AUDIO-001",
            "tests/fixtures/psp_oracle/probe.c:run_audio_query",
            "PSP-AUDIO-001 cells: audio-ch-query-before, audio-ch-query-after, audio-ch-query-released",
            "tools/psp_oracle/manifest.json:PSP-HLE-AUDIO-REST-001",
            "tests/fixtures/psp_oracle/probe_hle_measure.c:hle_arest_size",
            "tools/psp_oracle/manifest.json:PSP-HLE-AUDIO-REST-002",
            "tests/fixtures/psp_oracle/probe_hle_measure.c:hle_ashort_measure",
        ],
        "limitation": "serves sceAudioGetChannelRestLength and sceAudioGetChannelRestLen; the PSP-AUDIO-001 cells query both on channel 0 before and after blocking output and just after release, and PSP-HLE-AUDIO-REST-001 finds them equal (F or F - 64) after each blocking output on stereo channels of 1024, 2048 and 4096 frames, which is evidence that the two calls give one answer; the runtime's blocking output returns with one block queued too, as PSP-HLE-AUDIO-REST-002 measures for 256 and 768 frames (#6095), F in the guest-time model, while a host device that takes blocks of its own size can leave less at that moment (#279); invalid-channel error behavior and other queue states are unmeasured for both calls (#341, #2361)",
    },
    "h_AudioOutput2Rest": {
        "status": "partial",
        "evidence": [
            "tools/psp_oracle/manifest.json:PSP-AUDIO-001",
            "tests/fixtures/psp_oracle/probe.c:run_audio_query",
            "PSP-AUDIO-001 cells: audio-out2-query-before, audio-out2-query-after",
        ],
        "limitation": "the 1024-sample Output2 queries agree. PSPAutotests tests/audio/output2/{rest,changelength}.expected and tests/audio/blocking/vaudio.expected (59f23c04) cover SRC and Vaudio queries, 0x80260008 without a reservation and one block at the new length. Counts for multiple blocks are inferred (#341)",
    },
    "h_AudioOutput2Blocking": {
        "status": "partial",
        "evidence": [
            "tools/psp_oracle/manifest.json:PSP-AUDIO-001",
            "tests/fixtures/psp_oracle/probe.c:run_audio_query",
            "PSP-AUDIO-001 cell: audio-out2-output-blocking",
        ],
        "limitation": "audio-out2-output-blocking measures one valid silent 1024-sample block at volume 0x8000 and makes no acoustic claim; volumes above 0xFFFFF are refused with 0x8026000b following PPSSPP caa91b54b535 Core/HLE/sceAudio.cpp, unmeasured; an unreadable buffer returns audio_output's 0x80000103 to the guest, a host contract that is unmeasured; the sample count it returns, and 0 for a NULL buffer, follow PSPAutotests tests/audio/sceaudio/output.expected (49ed32cd, corroboration only) (#5652); the not-reserved code is not covered (#341)",
    },
    "h_AudioOutput2Release": {
        "status": "partial",
        "evidence": [
            "tools/psp_oracle/manifest.json:PSP-AUDIO-001",
            "tests/fixtures/psp_oracle/probe.c:run_audio_query",
            "PSP-AUDIO-001 cell: audio-out2-release",
            "docs/HARDWARE_ORACLE.md",
        ],
        "limitation": "audio-out2-release measures success after the queue drains; the documented #311 cell measures 0x80268002 while samples remain queued and preserves the reservation; releasing when not reserved is not measured (#341)",
    },
    "h_AudioOutput2Reserve": {
        "status": "partial",
        "evidence": [
            "tools/psp_oracle/manifest.json:PSP-AUDIO-001",
            "tests/fixtures/psp_oracle/probe.c:run_audio_query",
            "PSP-AUDIO-001 cell: audio-out2-reserve",
        ],
        "limitation": "audio-out2-reserve measures a valid 1024-sample reservation. PSPAutotests tests/audio/output2/reserve.expected (59f23c04) records the duplicate refusal and 17..4111 samples ignoring bit 31. Error precedence is unmeasured (#341)",
    },
    "h_AudioOutputBlocking": {
        "status": "partial",
        "evidence": [
            "tools/psp_oracle/manifest.json:PSP-AUDIO-001",
            "tests/fixtures/psp_oracle/probe.c:run_audio_query",
            "PSP-AUDIO-001 cells: audio-ch-output-blocking-0, audio-ch-output-blocking-1",
        ],
        "limitation": "the cells exercise two maximum-volume outputs with a valid silent stereo buffer and record timing and rest-length values, not audible output; mono, other volumes, invalid buffers, and error precedence are unmeasured; a channel of 8 or more (0x80260003) and an unreserved channel (0x80260001) are refused following PPSSPP caa91b54b535, corroborated by PSPAutotests output.expected for channel -1 and unreserved channel 5 (#341); while another thread waits in an output on the channel the call returns 0x80260002 at once and plays nothing, as PSPAutotests tests/audio/blocking/contend.expected (49ed32cd, corroboration only) records (#5649)",
    },
    "h_AudioOutputPanned": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/blocking/errors.expected (59f23c04, recorded on a PSP)",
            "PSPAutotests tests/audio/sceaudio/output.expected (59f23c04, recorded on a PSP)",
            "tests/native/hle_thread_selftest.c:test_audio_regular_output_refuses_bad_volumes",
            "tests/native/hle_thread_selftest.c:test_audio_regular_output_refuses_bad_channels",
        ],
        "limitation": "The PPSSPP-derived volume check agrees with both records. Volume 0x10000 gives 0x8026000b and -1 is accepted. Mixer output and timing are unmeasured.",
    },
    "h_AudioOutput": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_audio_channel_volume_and_plain_output",
            "PSPAutotests tests/audio/sceaudio/output.expected "
            "(49ed32cd5890d3817d18d253fa7ea95b7faa8279, a third-party expectation file; corroboration "
            "only): the length for a first output and for NULL data, 0x80260002 for one straight after "
            "it, 0x8026000b for a volume of 65536 and up, and the length for a negative one",
        ],
        "limitation": "the non-blocking output with one volume; no PSP measurement of this API; a "
        "negative volume plays at the channel's own, PPSSPP-derived (caa91b54b535 "
        "`Core/HLE/__sceAudio.cpp` `__AudioEnqueue`) (#5652)",
    },
    "h_AudioOneshotOutput": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/audio/blocking/oneshot.expected (49ed32cd5890d3817d18d253fa7ea95b7faa8279, recorded on a PSP): the returned "
            "channel, no reservation, and the channel, sample count, format and volume codes",
            "tests/native/hle_thread_selftest.c:test_audio_oneshot_output",
        ],
        "limitation": "which code a call with two faults gets, an unreadable "
                      "buffer, whether a second buffer follows the first or replaces it, the automatic channel while some are "
                      "taken, and a count above 65536 are not measured: such a count is taken, and what does not fit the host "
                      "mixer's queue of 262144 frames is dropped with a log line",
    },
    # sceAudioOutputPannedBlocking (#341): no PSP record measures this API. The refusal codes
    # follow PPSSPP as a behaviour reference; PSPAutotests output.expected corroborates the
    # volume cells and the reserved-channel length it records for this NID, and nothing more.
    "h_AudioOutputPannedBlocking": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_audio_output_panned_blocking_unreserved_channel",
            "tests/native/hle_thread_selftest.c:test_audio_regular_output_refuses_bad_channels",
            "tests/native/hle_thread_selftest.c:test_audio_regular_output_refuses_bad_volumes",
            "PPSSPP caa91b54b53585811b0fd84405ea04aec72a952b Core/HLE/sceAudio.cpp "
            "sceAudioOutputPannedBlocking and `Core/HLE/__sceAudio.cpp` `__AudioEnqueue` (a behaviour "
            "reference; derived, not PSP-measured): the two volumes ORed and compared unsigned above "
            "0xFFFF give 0x8026000b first, a channel of 8 or more 0x80260003, a channel not reserved "
            "0x80260001",
            "PSPAutotests tests/audio/sceaudio/output.expected "
            "(ea71108f00933712c4662276261b39cd42249b1e, a third-party expectation file; corroboration "
            "only): for this API, equal left and right volumes on a reserved channel with NULL data "
            "give 0x8026000b for -256, -2, -1, -2147483648 and 65536 and up and the length for 0 to "
            "65535, and a reserved channel at 0x8000 returns its length (0x1040); the bad-channel "
            "(0x80260003, channel -1) and unreserved-channel (0x80260001, channel 5) cells are "
            "recorded for sceAudioOutputBlocking only",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured: a volume above 0xFFFF or a negative one "
        "(0x8026000b, checked first), a channel of 8 or more (0x80260003) and a channel 0 to 7 that "
        "is not reserved (0x80260001, nothing played, the caller not parked, the first refusal of "
        "a run reported by name) follow PPSSPP caa91b54b535; PSPAutotests output.expected (ea71108f) "
        "records this API's volume refusals and its length on a reserved channel, but records the "
        "bad-channel and unreserved-channel cells for sceAudioOutputBlocking only; there is no PSP "
        "measurement of this API (no docs/HARDWARE_ORACLE.md or tools/psp_oracle/manifest.json "
        "record); the blocking duration and wake timing, the mixer result, a busy channel, unequal "
        "left and right volumes and the volume-before-channel order stay unmeasured (#341)",
    },
    "h_GeEdramGetAddr": {
        "status": "complete",
        "evidence": [
            "tools/psp_oracle/manifest.json:PSP-HLE-GE-EDRAM-001",
            "tests/fixtures/psp_oracle/probe_hle_measure.c:hle_run",
            "src/rt/hle_ge.c:h_GeEdramGetAddr",
            "PSP-HLE-GE-EDRAM-001 cell: edram-addr = 0x04000000",
        ],
    },
    "h_GeEdramGetSize": {
        "status": "complete",
        "evidence": [
            "tools/psp_oracle/manifest.json:PSP-HLE-GE-EDRAM-001",
            "tests/fixtures/psp_oracle/probe_hle_measure.c:hle_run",
            "src/rt/hle_ge.c:h_GeEdramGetSize",
            "PSP-HLE-GE-EDRAM-001 cell: edram-size = 0x00200000",
        ],
    },
    # sceRtc family (issue #341). Contract sources: the public PSPSDK header
    # psprtc.h (declarations, 0-on-success/<0-on-error, pspRtcCheckValidErrors
    # component ranges) and the firmware-measured PSPAutotests tests/rtc corpus
    # (convert.expected, rtc.expected, arithmetic.expected).  PSPAutotests
    # records firmware CRASHING on several NULL arguments (rtc.c/convert.c
    # "Crash." comments), so the NULL edges have no firmware return code to
    # match; the runtime fails closed with SCE_KERNEL_ERROR_ILLEGAL_ADDR there
    # and the tests declare that as a product boundary, not an equivalence.
    "h_RtcRegisterCallback": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_callback_and_alarm",
            "#5334, hle-rtc-callback, boot 456 (menu, no alarm set)",
        ],
        "limitation": "boot 456 found a taken slot. One free slot in a game and release on callback deletion are inferred. No alarm delivery",
    },
    "h_RtcUnregisterCallback": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_callback_and_alarm",
            "#5334, hle-rtc-callback, boot 456 (menu, no alarm set)",
        ],
        "limitation": "compares the UID only. Successful removal without cancelling a notification is inferred. No alarm delivery",
    },
    "h_RtcIsAlarmed": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_callback_and_alarm",
            "#5334, hle-rtc-callback, boot 456 (menu, no alarm set)",
        ],
        "limitation": "only the no-alarm state is measured",
    },
    "h_RtcGetAlarmTick": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_callback_and_alarm",
            "#5334, hle-rtc-callback, boot 456 (menu, no alarm set)",
        ],
        "limitation": "only the zero tick with no alarm is measured. An invalid pointer follows the other tick writers",
    },
    "h_RtcSetAlarmTick": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_callback_and_alarm",
            "#5334, hle-rtc-callback, boot 456 (menu, no alarm set)",
        ],
        "limitation": "setting an alarm and delivery are unmeasured and stop by name",
    },
    "h_RtcGetCurrentTick": {
        "status": "complete",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_time_domains_are_coherent",
            "tests/native/hle_thread_selftest.c:test_rtc_pointer_validation_and_measured_conversions",
            "src/rt/hle_rtc.c:h_RtcGetCurrentTick",
            "public PSPSDK contract (psprtc.h: sceRtcGetCurrentTick, 0 on success, <0 on error)",
            "PSPAutotests tests/rtc/rtc.expected (tick advances across a 2 ms delay)",
        ],
    },
    "h_RtcGetCurrentClock": {
        "status": "complete",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_time_domains_are_coherent",
            "tests/native/hle_thread_selftest.c:test_rtc_pointer_validation_and_measured_conversions",
            "src/rt/hle_rtc.c:h_RtcGetCurrentClock",
            "public PSPSDK contract (psprtc.h: sceRtcGetCurrentClock, tz is minutes from UTC)",
            "PSPAutotests tests/rtc/rtc.expected (0/+13/+60/-60/-600000/INT_MAX/-INT_MAX all return 0; -60 is one hour before the UTC baseline)",
        ],
    },
    "h_RtcGetCurrentClockLocal": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_local_time_follows_the_system_profile",
            "src/rt/hle.c:psp_profile_local_offset_minutes",
        ],
        "limitation": "applies the time zone and daylight saving of the system profile, the registry keys sceUtilityGetSystemParamInt reports; on the first run the setting starts from the host's local time zone (SR_HOST_TIME_ZONE) and is retained, else the seed is the oracle console's measured setting, not a factory default; the 60-minute daylight-saving shift is the setting's meaning, not measured (#1382, #341)",
    },
    "h_RtcConvertUtcToLocal": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_local_time_follows_the_system_profile",
        ],
        "limitation": "applies the time zone and daylight saving of the system profile, the registry keys sceUtilityGetSystemParamInt reports; the 60-minute daylight-saving shift is the setting's meaning, not measured, and the checked-overflow failure class is not autotest-verified (#1382, #341)",
    },
    "h_RtcConvertLocalToUtc": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_local_time_follows_the_system_profile",
        ],
        "limitation": "applies the time zone and daylight saving of the system profile, the registry keys sceUtilityGetSystemParamInt reports; the 60-minute daylight-saving shift is the setting's meaning, not measured, and the checked-overflow failure class is not autotest-verified (#1382, #341)",
    },
    "h_RtcGetTick": {
        "status": "complete",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_conversion_errors_and_full_range",
            "tests/native/hle_thread_selftest.c:test_rtc_pointer_validation_and_measured_conversions",
            "src/rt/hle_rtc.c:h_RtcGetTick",
            "public PSPSDK contract (psprtc.h: sceRtcGetTick, pspRtcCheckValidErrors component ranges)",
            "PSPAutotests tests/rtc/convert.expected (year 0/10000 -> 0x800001fe with output untouched; year 10/9998/9999 exact ticks)",
            "docs/HARDWARE_ORACLE.md (PSP-RTC-ZERO-001: rtc-tick-zero)",
        ],
    },
    "h_RtcSetTick": {
        "status": "complete",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_conversion_errors_and_full_range",
            "tests/native/hle_thread_selftest.c:test_rtc_pointer_validation_and_measured_conversions",
            "src/rt/hle_rtc.c:h_RtcSetTick",
            "public PSPSDK contract (psprtc.h: sceRtcSetTick, 0 on success, <0 on error)",
            "PSPAutotests tests/rtc/convert.expected (checkSetTick: 835072 -> 0001-01-01, 62135596800000000 -> 1970-01-01)",
        ],
    },
    "h_RtcGetTime64_t": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_psp_measured_rtc_time64_20261024",
            "hardware measurement 2026-10-24, PSP-3000 6.61 (valid dates convert; year 1 and pre-1970 dates return 0x800001fe; month 13, day 32, Feb 30 and hour 24 return 0 and normalise; NULL output returns 0; NULL date faults inside the module)",
            "docs/HARDWARE_ORACLE.md (PSP-RTC-ZERO-001: rtc-time64-zero)",
        ],
        "limitation": "out-of-range fields normalise by calendar carry, whose exact seconds are this arithmetic rather than measured; the all-zero date returns 0 and writes 0x9a2ec10a00 (PSP-RTC-ZERO-001); any other date with a year, month or day of 0 is refused with 0x800001fe and a refusal leaves the output unwritten, both unmeasured; a NULL or unreadable date and an unwritable non-NULL output take the HLE guest-fault stop",
    },
    "h_RtcGetTime_t": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_time_t_add_years_resolution_autotest",
            "PSPAutotests tests/rtc/convert.expected (2ed7c9c5, recorded on a PSP): checkRtcGetTime_t, 2012-09-20 07:12:15.000500 -> 1348125135",
            "docs/HARDWARE_ORACLE.md (PSP-SAFE-SCALAR-001: rtc-time-1969, rtc-time-1601, rtc-time-2106-past, rtc-time-9999 and the seven one-field-out-of-range cells, rtc-time-month-0 to rtc-time-second-60)",
            "tests/native/hle_thread_selftest.c:test_psp_measured_safe_scalar_rtc_20261117",
            "docs/HARDWARE_ORACLE.md (PSP-RTC-ZERO-001: rtc-time-zero, rtc-time-zero-year, rtc-time-year-one, rtc-time-zero-hms)",
        ],
        "limitation": "converts in-range dates from 1970 whose seconds fit 32 bits, as one 32-bit word; PSP-SAFE-SCALAR-001 measured eleven dates: 1601-01-01 00:00:00 and 1969-12-31 23:59:59 return 0x800001fe and write 0; 2106-02-07 06:28:16 (the first second past 32 bits) and 9999-12-31 23:59:59 return 0x800001fe and write 0x7fffffff; the runtime applies each answer to the valid dates between its two measured ends, which is its rule and not a measurement (the seconds count is monotone in the date and both ends give one answer); seven dates with one field out of range (2024-00-10, 2024-13-01, 2024-01-00, 2024-01-32, 2024-02-30, 2024-01-01 24:00:00 and 2024-01-01 00:00:60, microsecond 0) return 0 and write the measured seconds, and are answered as those exact dates only; PSP-RTC-ZERO-001 measured four empty dates (0-0-0, 0-1-1 and 1-0-0 at midnight and 0-0-0 12:34:56), which return 0x800001fe and write 0x7fffffff and are answered as those exact dates only; every other date with a field out of range, a valid date before 1601 and a NULL or unmapped pointer are not measured and stop the run by name; where between 2038-01-19 03:14:08 and 2106-02-07 06:28:15 the PSP begins to refuse is not measured, and those dates still convert",
    },
    "h_RtcSetTime_t": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_date_conversions_autotest",
            "PSPAutotests tests/rtc/convert.expected (49ed32cd, recorded on a PSP): checkRtcSetTime_t",
        ],
        "limitation": "0 to 0x7fffffff seconds from 1970-01-01; a time from 0x80000000 up is not recorded as signed or unsigned and stops the run by name, as a NULL or unmapped date does",
    },
    "h_RtcSetTime64_t": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_date_conversions_autotest",
            "PSPAutotests tests/rtc/convert.expected (49ed32cd, recorded on a PSP): checkRtcSetTime_t, the 64-bit rows",
        ],
        "limitation": "64-bit seconds from 1970-01-01, modulo 2^64 ticks (recorded); a NULL or unmapped pointer is not measured and stops the run by name",
    },
    "h_RtcSetDosTime": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_date_conversions_autotest",
            "PSPAutotests tests/rtc/convert.expected (49ed32cd, recorded on a PSP): checkRtcSetDosTime",
        ],
        "limitation": "the MS-DOS fields as they stand, month 0, day 0 and hour 24 included (recorded); a NULL or unmapped pointer is not measured and stops the run by name",
    },
    "h_RtcGetDosTime": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_date_conversions_autotest",
            "PSPAutotests tests/rtc/convert.expected (49ed32cd, recorded on a PSP): checkRtcGetDosTime",
            "docs/HARDWARE_ORACLE.md (PSP-RTC-ZERO-001: rtc-dos-zero)",
        ],
        "limitation": "one date recorded, and -1 for years 1979 and 2108; the all-zero date returns -1 and writes 0 (PSP-RTC-ZERO-001); the word written with -1 for any other date is PPSSPP-derived, not PSP-measured, and logged once per run; a field wider than its bits and a NULL or unmapped pointer stop the run by name",
    },
    "h_RtcSetWin32FileTime": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_date_conversions_autotest",
            "PSPAutotests tests/rtc/convert.expected (49ed32cd, recorded on a PSP): checkRtcSetWin32FileTime",
        ],
        "limitation": "100 ns units from 1601-01-01, two rows recorded; a value with the top bit set and a NULL or unmapped date are not measured and stop the run by name",
    },
    "h_RtcCompareTick": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_date_conversions_autotest",
            "PSPAutotests tests/rtc/arithmetic.expected (49ed32cd, recorded on a PSP): checkRtcCompareTick",
        ],
        "limitation": "1, 0 or -1; unsigned order for a tick with the top bit set follows the public u64 type and is not recorded; a NULL or unmapped pointer is not measured and stops the run by name",
    },
    "h_RtcIsLeapYear": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_date_conversions_autotest",
            "PSPAutotests tests/rtc/lookup.expected (49ed32cd, recorded on a PSP): checkIsLeapYear",
            "docs/HARDWARE_ORACLE.md (PSP-SAFE-SCALAR-001: rtc-valid-feb-29-1900)",
        ],
        "limitation": "years 1 to 9999 by the Gregorian rule; twelve years recorded; any other year is not measured and stops the run by name",
    },
    "h_RtcGetDaysInMonth": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_date_conversions_autotest",
            "PSPAutotests tests/rtc/lookup.expected (49ed32cd, recorded on a PSP): checkDaysInMonth, April 2010",
        ],
        "limitation": "the calendar length psprtc.h documents, one row recorded; a year outside 1..9999 or a month outside 1..12 is not measured and stops the run by name",
    },
    "h_RtcTickAddMonths": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_date_conversions_autotest",
            "PSPAutotests tests/rtc/arithmetic.expected (49ed32cd, recorded on a PSP): checkRtcTickAddMonths",
        ],
        "limitation": "moves the calendar month and leaves dest unwritten for a result outside years 1..9999 (recorded); a day the result month does not have, a source past year 9999 and a NULL or unmapped pointer are not measured and stop the run by name",
    },
    "h_RtcFormatRFC2822": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_date_conversions_autotest",
            "PSPAutotests tests/rtc/convert.expected (49ed32cd, recorded on a PSP): checkRFC2822, offset 0",
        ],
        "limitation": "offset 0 is recorded; another offset and the invalid-pointer result are PPSSPP-derived, not PSP-measured, and logged once per run",
    },
    "h_RtcFormatRFC3339": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_date_conversions_autotest",
            "PSPAutotests tests/rtc/convert.expected (49ed32cd, recorded on a PSP): checkRFC3339, offset 0",
        ],
        "limitation": "offset 0 with a fraction below 0.01 s is recorded; another offset, the fixed .00 for a larger fraction and the invalid-pointer result are PPSSPP-derived, not PSP-measured, and logged once per run",
    },
    "h_RtcParseRFC3339": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_parse_rfc3339",
            "PSPSDK 7a228d4b src/rtc/psprtc.h, RFC 3339 section 5.6",
        ],
        "limitation": "public contract only, up to six fractional digits. Invalid dates, leap seconds and bad spans stop by name",
    },
    "h_RtcGetAccumulativeTime": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_epoch_is_fixed_in_a_deterministic_run",
            "hrydgard/ppsspp 5116eb341614 sceRtcGetAccumulativeTime",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, logged once per run. Both spellings return the current tick. Scheduling cost is unmeasured",
    },
    "h_RtcParseDateTime": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_parse_date_time_autotest",
            "PSPAutotests tests/rtc/convert.expected (49ed32cd, recorded on a PSP): fourteen texts",
        ],
        "limitation": "a fraction other than .00, an RFC 2822 zone other than +0000 and a first word that is no weekday are PPSSPP-derived, not PSP-measured (hrydgard/ppsspp 6711a8bba8c5, rtcParseRFC3339 and rtcParseRFC2822), and logged once per run; a zone is taken as it stands, +99:99 as well, which is inferred; a date that does not exist and a NULL pointer stop the run by name",
    },
    "h_RtcFormatRFC3339Local": {
        "status": "partial",
        "evidence": [
            "src/rt/hle_rtc.c:rtc_format",
        ],
        "limitation": "the RFC 3339 text with the system profile's offset; PPSSPP-derived, not PSP-measured, and logged once per run for an offset other than 0",
    },
    "h_RtcTickAddYears": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_time_t_add_years_resolution_autotest",
            "PSPAutotests tests/rtc/arithmetic.expected (2ed7c9c5, recorded on a PSP): checkRtcTickAddYears",
            "docs/HARDWARE_ORACLE.md (PSP-SAFE-SCALAR-001: rtc-addyears-y10000-plus-0, rtc-addyears-y10000-plus-1, rtc-addyears-y10000-minus-1, rtc-addyears-y10001-minus-2)",
            "tests/native/hle_thread_selftest.c:test_psp_measured_safe_scalar_rtc_20261117",
        ],
        "limitation": "moves the calendar year with the leap day clamped to February 28, and a result outside years 1..9999 returns 0 with dest unwritten (pspautotests-recorded); PSP-SAFE-SCALAR-001 measured two source ticks past year 9999, 10000-01-01 00:00:00 and 10001-01-01 00:00:00, which follow the same rule; the runtime applies it to the source ticks between those two (the rest of year 10000), which is its rule and not a measurement; a source tick past 10001-01-01 00:00:00 and NULL or unmapped pointers are not measured and stop the run by name",
    },
    "h_RtcTickAddMicroseconds": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_tick_add_day_of_week_check_valid_autotest",
            "PSPAutotests tests/rtc/arithmetic.expected (f573fe8c, recorded on a PSP): checkRtcTickAddMicroseconds",
        ],
        "limitation": "adds the 64-bit count modulo 2^64 and returns 0, a wrap past year 1 or 9999 included (pspautotests-recorded); a NULL or unmapped source or destination is not measured and stops the run by name",
    },
    "h_RtcTickAddSeconds": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_tick_add_day_of_week_check_valid_autotest",
            "PSPAutotests tests/rtc/arithmetic.expected (f573fe8c, recorded on a PSP): checkRtcTickAddSeconds",
        ],
        "limitation": "adds the 64-bit count times 1000000 modulo 2^64 and returns 0, a wrap past year 1 or 9999 included (pspautotests-recorded); a NULL or unmapped source or destination is not measured and stops the run by name",
    },
    "h_RtcTickAddDays": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_tick_add_day_of_week_check_valid_autotest",
            "PSPAutotests tests/rtc/arithmetic.expected (f573fe8c, recorded on a PSP): checkRtcTickAddDays",
        ],
        "limitation": "adds the sign-extended 32-bit day count times 86400000000 modulo 2^64 and returns 0, a wrap past year 1 or 9999 included (pspautotests-recorded); a NULL or unmapped source or destination is not measured and stops the run by name",
    },
    "h_RtcTickAddMinutes": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_tick_add_minutes_hours_weeks_autotest",
            "PSPAutotests tests/rtc/arithmetic.expected (f573fe8c, recorded on a PSP): checkRtcTickAddMinutes, the 8 fixed rows",
        ],
        "limitation": "adds the 64-bit count times 60000000 modulo 2^64 and returns 0, a wrap past year 1 or 9999 included (pspautotests-recorded, the fixed rows; the autotest's loop rows are not checked); a NULL or unmapped source or destination is not measured and stops the run by name",
    },
    "h_RtcTickAddHours": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_tick_add_minutes_hours_weeks_autotest",
            "PSPAutotests tests/rtc/arithmetic.expected (f573fe8c, recorded on a PSP): checkRtcTickAddHours, the 8 fixed rows",
        ],
        "limitation": "adds the sign-extended 32-bit hour count times 3600000000 modulo 2^64 and returns 0, a wrap past year 1 or 9999 included (pspautotests-recorded, the fixed rows; the autotest's loop rows are not checked); a NULL or unmapped source or destination is not measured and stops the run by name",
    },
    "h_RtcTickAddTicks": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_tick_add_ticks_autotest",
            "PSPAutotests tests/rtc/arithmetic.expected (49ed32cd, recorded on a PSP): checkRtcTickAddTicks",
        ],
        "limitation": "adds the 64-bit count modulo 2^64 and returns 0 (pspautotests-recorded, three rows); a NULL or unmapped source or destination is not measured and stops the run by name",
    },
    "h_RtcTickAddWeeks": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_tick_add_minutes_hours_weeks_autotest",
            "PSPAutotests tests/rtc/arithmetic.expected (f573fe8c, recorded on a PSP): checkRtcTickAddWeeks, the 8 fixed rows",
        ],
        "limitation": "adds the sign-extended 32-bit week count times 604800000000 modulo 2^64 and returns 0, a wrap past year 1 or 9999 included (pspautotests-recorded, the fixed rows; the autotest's loop rows are not checked); a NULL or unmapped source or destination is not measured and stops the run by name",
    },
    "h_RtcFormatRFC2822Local": {
        "status": "partial",
        "evidence": [
            "PPSSPP 7fab97c05f9568b17ac79c235b945f568eaf6384, the text and the -1 for an unusable address; derived, not PSP-measured",
            "tests/native/hle_thread_selftest.c:test_rtc_rfc2822_local",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured: one date and time zone are pinned; years past 9999 and negative time zones are not covered",
    },
    "h_RtcGetDayOfWeek": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_tick_add_day_of_week_check_valid_autotest",
            "PSPAutotests tests/rtc/lookup.expected (f573fe8c, recorded on a PSP): checkDayOfWeek",
            "docs/HARDWARE_ORACLE.md (PSP-SAFE-SCALAR-001: rtc-dow-month-0, rtc-dow-month-13, rtc-dow-month-13-again, rtc-dow-month-14, rtc-dow-month-24, rtc-dow-year-0, rtc-dow-year-10000, rtc-dow-day-1000001, rtc-dow-day-max)",
            "tests/native/hle_thread_selftest.c:test_psp_measured_safe_scalar_rtc_20261117",
        ],
        "limitation": "Sunday is 0; months 1..12 of years 1..9999 with the day carried linearly up to 1000000 (the pspautotests cells); a month of 0 or above 12, a year outside 1..9999 and a day above 1000000 answer only the fifteen measured triples (seven pspautotests, eight PSP-SAFE-SCALAR-001), which fit no single calendar rule, and any other such month, year or day stops the run by name",
    },
    "h_RtcCheckValid": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_tick_add_day_of_week_check_valid_autotest",
            "PSPAutotests tests/rtc/lookup.expected (f573fe8c, recorded on a PSP): checkRtcCheckValid and checkMaxYear",
            "docs/HARDWARE_ORACLE.md (PSP-SAFE-SCALAR-001: rtc-valid-day-0, rtc-valid-feb-29-2023, rtc-valid-feb-29-1900, rtc-valid-feb-30-2024, rtc-valid-feb-31-2024, rtc-valid-apr-31-2024, rtc-valid-day-0-hour-24)",
            "tests/native/hle_thread_selftest.c:test_psp_measured_safe_scalar_rtc_20261117",
            "docs/HARDWARE_ORACLE.md (PSP-RTC-ZERO-001: rtc-valid-zero)",
        ],
        "limitation": "returns 0 or the first failing field as -1 year, -2 month, -3 day, -4 hour, -5 minute, -6 second, -7 microsecond (measured); a day of 0 or past the month's length is -3, measured by PSP-SAFE-SCALAR-001 in January, February and April and applied to the other months from the same month table; a NULL or unmapped pointer is not measured and stops the run by name",
    },
    "h_UtilsMd5Digest": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_utils_hash_autotest",
            "PSPAutotests tests/hash/md5ctx.expected (49ed32cd, recorded on a PSP)",
            "public PSPSDK contract (psputils.h: sceKernelUtilsMd5Digest and the Block calls)",
        ],
        "limitation": "the digest is recorded, the return value 0 is not; an unreadable data span or an unwritable digest stops the run by name",
    },
    "h_UtilsMd5BlockInit": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_utils_hash_autotest",
            "PSPAutotests tests/hash/md5ctx.expected (49ed32cd, recorded on a PSP)",
            "public PSPSDK contract (psputils.h: sceKernelUtilsMd5Digest and the Block calls)",
        ],
        "limitation": "the 0 and the 32 bytes written are recorded; an unwritable context stops the run by name",
    },
    "h_UtilsMd5BlockUpdate": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_utils_hash_autotest",
            "PSPAutotests tests/hash/md5ctx.expected (49ed32cd, recorded on a PSP)",
            "public PSPSDK contract (psputils.h: sceKernelUtilsMd5Digest and the Block calls)",
        ],
        "limitation": "the context words are recorded and whole blocks pass through the context's buffer; the return value 0 is not recorded; a context BlockInit did not fill and unreadable data stop the run by name",
    },
    "h_UtilsMd5BlockResult": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_utils_hash_autotest",
            "PSPAutotests tests/hash/md5ctx.expected (49ed32cd, recorded on a PSP)",
            "public PSPSDK contract (psputils.h: sceKernelUtilsMd5Digest and the Block calls)",
        ],
        "limitation": "the digest is recorded; the return value 0 and what the PSP leaves in the context are not, and the context is not written; a bad context or digest pointer stops the run by name",
    },
    "h_UtilsSha1Digest": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_utils_hash_autotest",
            "PSPAutotests tests/hash/sha1ctx.expected (49ed32cd, recorded on a PSP)",
            "public PSPSDK contract (psputils.h: sceKernelUtilsSha1Digest and the Block calls)",
        ],
        "limitation": "the digest is recorded, the return value 0 is not; an unreadable data span or an unwritable digest stops the run by name",
    },
    "h_UtilsSha1BlockInit": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_utils_hash_autotest",
            "PSPAutotests tests/hash/sha1ctx.expected (49ed32cd, recorded on a PSP)",
            "public PSPSDK contract (psputils.h: sceKernelUtilsSha1Digest and the Block calls)",
        ],
        "limitation": "the 0 and the 32 bytes written are recorded; an unwritable context stops the run by name",
    },
    "h_UtilsSha1BlockUpdate": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_utils_hash_autotest",
            "PSPAutotests tests/hash/sha1ctx.expected (49ed32cd, recorded on a PSP)",
            "public PSPSDK contract (psputils.h: sceKernelUtilsSha1Digest and the Block calls)",
        ],
        "limitation": "the context words are recorded and whole blocks do not pass through the context's buffer; the return value 0 is not recorded; a context BlockInit did not fill and unreadable data stop the run by name",
    },
    "h_UtilsSha1BlockResult": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_utils_hash_autotest",
            "PSPAutotests tests/hash/sha1ctx.expected (49ed32cd, recorded on a PSP)",
            "public PSPSDK contract (psputils.h: sceKernelUtilsSha1Digest and the Block calls)",
        ],
        "limitation": "the digest is recorded; the return value 0 and what the PSP leaves in the context are not, and the context is not written; a bad context or digest pointer stops the run by name",
    },
    "h_DisplayIsVsync": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_display_clock_reads_are_observational",
            "PSPAutotests 59f23c04 tests/display/isstate.expected",
        ],
        "limitation": "sync starts at 632 us in the recorded window. Its end is approximated by the end of blank",
    },
    "h_DisplayAdjustAccumulatedHcount": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_display_clock_reads_are_observational",
            "PSPAutotests 59f23c04 tests/display/hcount.expected",
        ],
        "limitation": "31-bit wrap and negative arguments tested. Scan timing follows the scheduler",
    },
    "h_DisplaySetResumeMode": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_display_clock_reads_are_observational",
            "PSPAutotests 59f23c04 tests/display/pointers.expected, hrydgard/ppsspp 5116eb341614 sceDisplaySetResumeMode and sceDisplayGetResumeMode",
        ],
        "limitation": "initial value and kernel pointer error recorded. Mode changes are PPSSPP-derived, not PSP-measured, logged once per run",
    },
    "h_DisplayGetBrightness": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_display_clock_reads_are_observational",
            "PSPAutotests 59f23c04 tests/display/pointers.expected, hrydgard/ppsspp 5116eb341614 sceDisplayGetBrightness",
        ],
        "limitation": "the level 84 is PPSSPP-derived, not PSP-measured, logged once per run",
    },
    "h_DisplayGetResumeMode": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_display_clock_reads_are_observational",
            "PSPAutotests 59f23c04 tests/display/pointers.expected, hrydgard/ppsspp 5116eb341614 sceDisplaySetResumeMode and sceDisplayGetResumeMode",
        ],
        "limitation": "initial value and kernel pointer error recorded. Mode changes are PPSSPP-derived, not PSP-measured, logged once per run",
    },
    "h_DisplayIsForeground": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_imports_20261102_measured_contracts",
            "PSPAutotests tests/display/isstate.expected (1a9e6c31, recorded on a PSP): 0 with no framebuffer, 1 with one set, 1 after a latched request for address 0",
        ],
        "limitation": "reports whether the active scanout address is non-zero; the result before sceDisplaySetMode or any framebuffer is not measured and follows from the zero address",
    },
    "h_DisplaySetHoldMode": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-KERNEL-MISC-001: display-basic): mode 0 from a user thread returns 0",
            "tests/native/hle_thread_selftest.c:test_display_set_hold_mode",
        ],
        "limitation": "mode 0 from a thread returning 0 is PSP-measured; a nonzero mode returning 0 is PPSSPP-derived and the interrupt-context refusal (0x80020064) JPCSP-derived, neither PSP-measured; the recorded mode has no modeled effect on the picture (#2886)",
    },
    "h_GetModuleIdList": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_imports_20261102_measured_contracts",
            "PSPAutotests tests/modules/idlist/idlist.expected (774dfddc467ae0cbb7d3d8b22fc271f74135cd38, a third-party recording made on a PSP): byte size, whole entries, count is the total, the caller's module is listed; 0x800200D3 for a NULL count and for a count pointer or a buffer in the kernel segment (lines 14 to 16)",
            "uOFW src/kd/modulemgr/queryModule.c (f7b0623168842f02cddbdbf9437ac0c2380c51c8, MIT): both pointers pass the kernel's user-pointer check before anything is written",
        ],
        "limitation": "lists only the main module and the modules the runtime loaded (a PSP also lists firmware modules), main first and then in load order, an order that is not measured; the recorded 0x800200D3 covers a NULL pointer and one whose address, end or size has bit 31 set, of which the recording has 0x88000000; a count pointer or buffer that passes that check and is not guest memory has no recorded cell and stops the run by name",
    },
    "h_SelfStopUnloadModule": {
        "status": "partial",
        "evidence": [
            "Issue #5656, hle-module-self-live, PSP-3000 firmware 6.61, boot 454",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-SELFSTOP-001: self-stop-arg0, self-stop-arg1)",
            "PSPAutotests tests/modules/selfunload/selfunload.expected (the calling thread ends with the first argument, 0x1234 or 0x800200D2 for -1; module_stop returning 1 answers 0x80020136 and 2 answers 0x80020138, and the module stays)",
            "tests/native/hle_thread_selftest.c:test_self_stop_unload_measured_forms",
            "tests/native/hle_thread_selftest.c:test_runtime_placed_modules",
        ],
        "limitation": "(0, 0, NULL) and (1, 0, NULL) unload the module. module_stop gets a stack copy "
        "with zero for the word past RAM. A sleeping sibling stays asleep. A negative module_stop result, "
        "a call from the module_start thread, ready or running siblings and no stop entry remain unmeasured",
    },
    "h_LoadModule": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-MODULE-NOSTART-001: nostart-load-query, nostart-reload-loaded, nostart-reload-started, nostart-reload-after-unload)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-MODULE-CALLS-001: mc-load-missing, mc-load-no-device, mc-load-empty-path, mc-load-no-colon, mc-load-opt-partition-9, mc-load-opt-position-9)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-MODULE-CALLS-003: mc-load-opt-size-0, mc-load-opt-size-16)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-MODULE-RESULT-001: a second load of the same file gets a UID of its own)",
            "uOFW src/kd/modulemgr/loadModuleChecks_inline.h (_checkLMOptionConditions: the option's size counts from SDK 2.08 on)",
            "uOFW src/kd/modulemgr/loadModule.c (the interrupt context, the path pointer and the option are checked first; the path is opened in the caller's context, then the device is asked whether a module may load)",
            "tests/native/hle_thread_selftest.c:test_guest_module_load_binding",
            "uOFW src/kd/loadcore/module.c sceKernelAssignModule (f7b0623168842f02cddbdbf9437ac0c2380c51c8): attribute exactly 0x0002 refuses another load of the same internal name with 0x80020139",
            "tests/native/hle_thread_selftest.c:test_runtime_placed_second_instance",
            "tests/native/hle_thread_selftest.c:test_runtime_placed_library_holder",
            "tests/native/hle_thread_selftest.c:test_module_load_call_order",
        ],
        "limitation": "a file that opens and is declared or host-served answers a module UID; a path that opens nothing, an unknown device, partition 9 and position 9 are refused as measured; an undeclared module is served by the host or named, not executed, and its file is not read, so one that is empty, cut off or no module loads here where the PSP recorded 0x80020130 and 0x80020148; an option of another size than 20 is refused with SDK 6.06 and loads with no version, as measured, and is refused from 2.08 on by uOFW, which is not measured; the refusal of a second load by a single-load module (0x80020139, uOFW) and the refusal to load from the Memory Stick in a disc game are not measured",
    },
    "h_LoadModuleBufferUsbWlan": {
        "status": "partial",
        "evidence": [
            "PPSSPP 65181eea1deb7361beb3be6062ea98e8427f2786 Core/HLE/sceKernelModule.cpp sceKernelLoadModuleBufferUsbWlan, a module loaded from a guest buffer checked whole first, 0x800200D3 for one that is not guest memory, and the new module's UID",
            "JPCSP 00ac4d6daedd89c0492093ae83fb0d3d819af414 src/jpcsp/HLE/modules/ModuleMgrForUser.java sceKernelLoadModuleBufferUsbWlan, a load of the buffer's module too",
            "uOFW f7b0623168842f02cddbdbf9437ac0c2380c51c8 src/kd/modulemgr/loadModule.c and loadModuleChecks_inline.h (interrupt context, user spans and SDK option size, not PSP-measured)",
            "tests/native/hle_thread_selftest.c:test_runtime_placed_module_buffer",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured. Loads only a buffer that holds exactly the bytes of a module file the build translated; any other one, a module still encrypted as on the disc included, is refused by name with 0x80020002. PSPSDK's pspmodulemgr.h lets only Memory Stick and USB/WLAN programs call it, which is not checked.",
    },
    "h_StartModule": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-MODULE-NOSTART-001: nostart-start, nostart-start-twice)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-MODULE-CALLS-002: me-start-own, me-busy-stop, me-args-kernel)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-MODULE-CALLS-001: mc-start-again, mc-start-unloaded, mc-start-opt-stack-0x10, mc-start-opt-priority-5, mc-start-opt-priority-0x7f, mc-start-opt-partition-9)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-MODULE-CALLS-003: mc-start-opt-size-0, mc-start-opt-size-16)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-SELFSTOP-001: self-stop-arg0, self-stop-arg1)",
            "PSPAutotests tests/modules/startresult/startresult.expected (e37443a6, recorded on a PSP): module_start returning 0 answers the module id and writes status 0",
            "uOFW src/kd/modulemgr/modulemgr.c ModuleRegisterLibraries and src/kd/loadcore/loadcore.c doRegisterLibrary (f7b0623168842f02cddbdbf9437ac0c2380c51c8): a start registers the module's libraries, and a name a started module holds is refused with 0x8002013B, or passed over when it is weak",
            "tests/native/hle_thread_selftest.c:test_runtime_placed_library_holder",
            "tests/native/hle_thread_selftest.c:test_real_module_start_lifecycle",
            "tests/native/hle_thread_selftest.c:test_prx_stop_entry_boundaries",
        ],
        "limitation": "a start answers the module UID, a second one 0x80020001 and one of an unloaded module 0x8002012E; where module_start returns something other than 0 the module goes, as recorded; a start while another thread is inside the module's module_start or module_stop is refused with 0x80020143 or 0x8002013F, which is not measured; the refusal of a held library name (0x8002013B) is read from uOFW, not measured, and applies to two instances of one module only",
    },
    "h_StopModule_Trace": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-MODULE-NOSTART-001: nostart-stop-unload, nostart-stop-loaded, stoponly-stop-unload)",
            "PSPAutotests tests/modules/startresult/startresult.expected (e37443a6, recorded on a PSP): module_stop returning 0 answers 0 with status 0",
            "tests/native/hle_thread_selftest.c:test_real_module_start_lifecycle",
            "tests/native/hle_thread_selftest.c:test_prx_stop_entry_boundaries",
        ],
        "limitation": "a stop answers 0, writes the status only when module_stop ran, and answers 0x80020134 before a start; where module_stop returns 1, another value or a negative one it answers 0x80020136, that value or 0x800200D2 and the module stays started, as recorded; a stop while another thread is inside the module's module_start or module_stop is refused with 0x80020143 or 0x8002013F, which is not measured",
    },
    "h_UnloadModule_Trace": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-MODULE-NOSTART-001: nostart-unload-started, nostart-stop-unload, nostart-lib-unload-started, stoponly-unload-started, stoponly-stop-unload)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-MODULE-CALLS-002: me-busy-start, me-busy-stop, me-unload-own, me-live-thread)",
            "tests/native/hle_thread_selftest.c:test_module_unload_waits_for_a_running_entry",
            "tests/native/hle_thread_selftest.c:test_real_module_start_lifecycle",
            "tests/native/hle_thread_selftest.c:test_late_prx_unload_reload_lifecycle",
            "tests/native/hle_thread_selftest.c:test_player_library_unload_closes_its_players",
        ],
        "limitation": "As measured, a successful unload returns the module's UID. A started module stays loaded and returns 0x80020138. Unload waits for another thread's module_start or module_stop and leaves sleeping threads alone. Two cases are unmeasured. A ready thread blocks unload with a named error. Closing the last handle to the scePsmfPlayer image releases its player.",
    },
    "h_QueryModuleInfo": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/modules/queryinfo/queryinfo.expected (e37443a6, recorded on a PSP): sizes before and after an SDK version is set, the 0x40 and 0x60 records, 0x800200D3 for NULL before the id check and 0x8002012E for an invalid id",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-MODULE-NOSTART-001: nostart-load-query, stoponly-load-query)",
            "tests/native/hle_thread_selftest.c:test_query_module_info_answers_main_module_record",
        ],
        "limitation": "the recorded sizes, refusals and their order are reproduced for the main module and placed modules; a module the runtime did not place has no record and is refused by name; interrupt context is not measured",
    },
    "h_IoGetFdList": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_fd_namespace",
            "hrydgard/ppsspp 5116eb341614 sceIo.cpp, sceIoGetFdList, sceIoGetDevType and sceIoCancel",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, logged once per run. Open files only. Cancellation returns unsupported",
    },
    "h_IoGetDevType": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_fd_namespace",
            "hrydgard/ppsspp 5116eb341614 sceIo.cpp, sceIoGetFdList, sceIoGetDevType and sceIoCancel",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, logged once per run. Open files only. Cancellation returns unsupported",
    },
    "h_IoCancel": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_fd_namespace",
            "hrydgard/ppsspp 5116eb341614 sceIo.cpp, sceIoGetFdList, sceIoGetDevType and sceIoCancel",
        ],
        "limitation": "PPSSPP-derived, not PSP-measured, logged once per run. Open files only. Cancellation returns unsupported",
    },
    "h_GeGetStack": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_ge_signal_depth_origin_stall",
            "PSPAutotests 59f23c04 tests/gpu/ge/get.expected and uOFW c82c4ba3 sceGeGetStack",
        ],
        "limitation": "depth and index checks only. Reading the frame stops by name",
    },
    "h_GetModuleGPByAddress": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_query_module_info_answers_main_module_record",
            "PSPAutotests 59f23c04 tests/modules/selfunload/selfunload.expected",
        ],
        "limitation": "the recording checks that GP is written. The synthetic test checks the value from the main module record",
    },
    "h_GetModuleIdByAddress": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/modules/selfunload/selfunload.expected (e37443a6, recorded on a PSP): an address in a module's text answers that module, one past its end or 0 answers 0x8002012E, a kernel address 0x800200D3",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-SELFSTOP-001: self-stop-arg0, self-stop-arg1)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-MODULE-CALLS-001: mc-id-no-module, mc-id-by-address, mc-unload-loaded)",
            "tests/native/hle_thread_selftest.c:test_module_id_queries_resolve_owning_module",
        ],
        "limitation": "owned, unowned, unloaded and kernel addresses follow the recordings; the main program is found by its whole image, whose ends are not measured",
    },
    "h_GetModuleId": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/modules/selfunload/selfunload.expected (e37443a6, recorded on a PSP): a call from a child module's code answers the child",
            "tests/native/hle_thread_selftest.c:test_module_id_queries_resolve_owning_module",
        ],
        "limitation": "the caller is found by its return address, as the recording's child is; a call from code no module owns answers 0x8002012E, which is not measured",
    },
    "h_RegisterExitCallback": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/callbacks/exit.expected (e37443a6, recorded on a PSP): before SDK 3.95 every id answers 0; from 3.95 on, NULL, invalid and deleted ids answer 0x800200D2",
            "tests/native/hle_thread_selftest.c:test_quit_request_notifies_registered_exit_callback",
            "tests/native/hle_thread_selftest.c:test_imports_20261102_measured_contracts",
        ],
        "limitation": "both recorded SDK behaviors are implemented, and the player's quit runs the registered callback; when the HOME menu does so on a PSP is not measured here",
    },
    "h_StopUnloadSelfModule": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_runtime_placed_modules",
            "PSPAutotests 59f23c04 tests/modules/selfunload/selfunload.expected",
        ],
        "limitation": "tested for a loaded module with a stop entry. Other callers stop by name",
    },
    "h_StopUnloadSelfModuleWithStatus": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/modules/selfunload/selfunload.expected (e37443a6, recorded on a PSP): the caller's exit status is the status passed, the call does not return and the module is gone",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-MODULE-CALLS-002: me-self-stop, me-self-stop-args, me-self-stop-refused)",
            "tests/native/hle_thread_selftest.c:test_module_stop_join_failure_keeps_stop_single",
        ],
        "limitation": "hle-module-self-live (#5656) confirms that module_stop runs once, writes its result and leaves a sleeping sibling asleep. The caller ends with the supplied status. Ready or running siblings remain unmeasured",
    },
    "h_LoadExecForUser_362A956B": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_imports_20261102_measured_contracts",
            "PSPAutotests tests/threads/callbacks/exit.expected (1a9e6c31, recorded on a PSP, compiled SDK 3.95): checkpoints under LoadExecForUser_362A956B",
        ],
        "limitation": "reads the registered exit callback's argument block as {mode, params, common}: no live callback 0x800201a1, NULL argument 0x800200d3, mode 4 or above 0x800200d2, params size below 12 0x800201bc, else clears params->unk1 and sets params->unk2 to -1; an unusable params pointer stops the run by name; the check order when mode and size both fail, and other compiled SDK versions, are not measured",
    },
    "h_FontPixelToPointH": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_font_measured_contract",
            "PSPAutotests tests/font/resolution.expected (f573fe8c, recorded on a PSP): sceFontPixelToPointH conversions",
        ],
        "limitation": "pixels * 72 / hRes in float with errorCode 0; a NULL library writes INVALID_LIB and returns 0.0 (measured); a library already closed (the PSP still converts) and a NULL errorCode (the PSP crashes) are not modeled and stop the run by name",
    },
    "h_FontPixelToPointV": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_font_measured_contract",
            "PSPAutotests tests/font/resolution.expected (f573fe8c, recorded on a PSP): sceFontPixelToPointV conversions",
        ],
        "limitation": "pixels * 72 / vRes in float with errorCode 0; a NULL library writes INVALID_LIB and returns 0.0 (measured); a library already closed (the PSP still converts) and a NULL errorCode (the PSP crashes) are not modeled and stop the run by name",
    },
    "h_FontPointToPixelH": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_font_measured_contract",
            "PSPAutotests tests/font/resolution.expected (f573fe8c, recorded on a PSP): sceFontPointToPixelH conversions",
        ],
        "limitation": "points * hRes / 72 in float with errorCode 0; a NULL library writes INVALID_LIB and returns 0.0 (measured); a library already closed (the PSP still converts) and a NULL errorCode (the PSP crashes) are not modeled and stop the run by name",
    },
    "h_FontPointToPixelV": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_font_measured_contract",
            "PSPAutotests tests/font/resolution.expected (f573fe8c, recorded on a PSP): sceFontPointToPixelV conversions",
        ],
        "limitation": "points * vRes / 72 in float with errorCode 0; a NULL library writes INVALID_LIB and returns 0.0 (measured); a library already closed (the PSP still converts) and a NULL errorCode (the PSP crashes) are not modeled and stop the run by name",
    },
    "h_HtmlViewerInit": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_html_viewer_without_a_browser",
            "PSPAutotests tests/utility/dialog/htmlviewer.expected (49ed32cd, recorded on a PSP): the six sizes, INVALID_PARAM_SIZE for the others, 0x800200d9 without 3.5 MB of free memory, and not busy while a message dialog runs",
        ],
        "limitation": "the runtime has no web browser: a valid InitStart brings up a viewer that shows no page; success itself, INVALID_STATUS while one is up and 4.5 MB with option 0x400 are PPSSPP-derived, not PSP-measured (hrydgard/ppsspp 6711a8bba8c5, PSPHtmlViewerDialog), and logged once per run",
    },
    "h_HtmlViewerUpdate": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_html_viewer_without_a_browser",
            "PSPAutotests tests/utility/dialog/htmlviewer.expected (49ed32cd, recorded on a PSP): WRONG_TYPE when no HTML viewer was started",
        ],
        "limitation": "no page is shown and nothing connects: a person at the window is told so and closes the notice, which gives way to any dialog that starts, otherwise the viewer finishes at the second Update; result 0 for a closed browser and INVALID_STATUS are PPSSPP-derived, not PSP-measured (hrydgard/ppsspp 6711a8bba8c5, PSPHtmlViewerDialog)",
    },
    "h_HtmlViewerStatus": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_imports_20261102_measured_contracts",
            "tests/native/hle_thread_selftest.c:test_html_viewer_without_a_browser",
            "PSPAutotests tests/utility/dialog/status.expected and htmlviewer.expected (1a9e6c31, recorded on a PSP): html=WRONG_TYPE when no HTML viewer was started",
        ],
        "limitation": "the states after a valid InitStart follow the shared dialog model, one vblank a step; how long a PSP takes is not measured",
    },
    "h_HtmlViewerShutdown": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_html_viewer_without_a_browser",
            "PSPAutotests tests/utility/dialog/htmlviewer.expected (49ed32cd, recorded on a PSP): WRONG_TYPE when no HTML viewer was started",
        ],
        "limitation": "INVALID_STATUS outside FINISHED and the memory given back here are PPSSPP-derived, not PSP-measured (hrydgard/ppsspp 6711a8bba8c5, PSPHtmlViewerDialog)",
    },
    "h_ScreenshotInit": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_storage_dialog_parameter_sizes",
            "PSPAutotests 59f23c04 tests/utility/dialog/sizes.expected",
        ],
        "limitation": "only invalid sizes through 0x800 and the idle status. Starting a dialog stops by name",
    },
    "h_NpSigninInit": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_storage_dialog_parameter_sizes",
            "PSPAutotests 59f23c04 tests/utility/dialog/sizes.expected",
        ],
        "limitation": "only invalid sizes through 0x800 and the idle status. Starting a dialog stops by name",
    },
    "h_NpSigninStatus": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_storage_dialog_parameter_sizes",
            "PSPAutotests 59f23c04 tests/utility/dialog/sizes.expected",
        ],
        "limitation": "only invalid sizes through 0x800 and the idle status. Starting a dialog stops by name",
    },
    "h_ScreenshotStatus": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_imports_20261102_measured_contracts",
            "PSPAutotests tests/utility/dialog/status.expected (1a9e6c31, recorded on a PSP): shot=WRONG_TYPE when no screenshot dialog was started",
        ],
        "limitation": "always WRONG_TYPE because no screenshot dialog can start",
    },
    "h_RtcGetTickResolution": {
        "status": "complete",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_rtc_time_t_add_years_resolution_autotest",
            "uOFW src/kd/rtc/rtc.c (MIT): sceRtcGetTickResolution returns 1000000, marked as matching the firmware assembly",
            "PSPAutotests tests/rtc (2ed7c9c5): every RTC tick conversion uses one-microsecond ticks",
        ],
    },
    "h_RtcGetWin32FileTime": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/rtc/convert.expected at e614d1e0 (a date of 2005, 1 January 1601 as 0, and 0x800001fe for an empty date, the years 1 and 1600 and a NULL output)",
            "tests/native/hle_thread_selftest.c:test_rtc_conversion_errors_and_full_range",
        ],
        "limitation": "cold-first-call error reporting may differ from firmware (PSPAutotests convert.c notes errors report properly only after a prior error and that the rules are hard to determine); component bounds beyond the measured year/epoch/day-carry cases stay fail-closed rather than measured (#341)",
    },
    # sceReg virtual system registry (src/rt/hle.c, sceReg block): the /CONFIG tree measured on
    # PSP-3000 6.6.1 (2026-10-09, read-only enumeration) with a per-user overlay persisted by the
    # flush calls. sceUtilityGetSystemParamInt reads the registry's shared integer keys back.
    "h_RegOpenRegistry": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-REGISTRY-001: registry-open)",
            "PSPAutotests tests/misc/reg.expected at e614d1e0 (0 for a good and for a bad name)",
            "tests/native/hle_thread_selftest.c:test_sysreg_virtual_registry",
        ],
        "limitation": "opens the one virtual system registry in mode 1 or 2 with 512 project-bounded handles (the console served at least 257 at once, measured on PSP-3000 6.6.1, 2026-10-09, read-only enumeration); RegParam regtype and name are not checked; the first open loads the measured /CONFIG tree and the per-user overlay; write semantics and the errno-class codes are not hardware measured",
    },
    "h_RegCloseRegistry": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-CPU-EDGES-001: registry-close*)",
            "PSPAutotests tests/misc/reg.expected at e614d1e0 (0 for an open handle and 0x80082715 for a forged one)",
            "tests/native/hle_thread_selftest.c:test_sysreg_virtual_registry",
        ],
        "limitation": "frees a registry handle slot; a closed handle and the forged handle 0xFFFFFFFF answer 0x80082715 (PSP-CPU-EDGES-001, measured), not the 0x8008272E sceRegGetKeysNum gives",
    },
    "h_RegFlushRegistry": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_sysreg_persistence_round_trip",
            "tests/native/hle_thread_selftest.c:test_sysreg_flush_failure",
        ],
        "limitation": "persists the whole per-user overlay atomically when the registry changed (whether firmware persists less, or commits on close, is unmeasured); a failed write is EIO and the change stays in memory",
    },
    "h_RegOpenCategory": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-REGISTRY-001: registry-category-*)",
            "PSPAutotests tests/misc/reg.expected at e614d1e0 (0 for DATA/FONT and CONFIG/PREMO)",
            "tests/native/hle_thread_selftest.c:test_sysreg_virtual_registry",
            "tests/native/hle_thread_selftest.c:test_sysreg_write_model",
        ],
        "limitation": "opens a category of the measured tree with 512 project-bounded handles; an open of a missing category creates it in either mode, cutting new names to 26 bytes (measured on PSP-3000 6.6.1, 2026-10-09, read-only enumeration for mode 1); the recording's other answers are not modeled: 0x80082718 for a missing category under DATA in mode 2, 0x80082716 for no name and for /, 0x80082715 for a bad registry handle; the console's failure to reopen such a cut name is not modeled either; write semantics and the errno-class codes are not hardware measured",
    },
    "h_RegCloseCategory": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_sysreg_virtual_registry",
            "tests/native/hle_thread_selftest.c:test_sysreg_write_model",
        ],
        "limitation": "frees a category handle slot, including one made stale by sceRegRemoveCategory; closed handles get the bad-handle code 0x8008272E (measured on sceRegGetKeysNum, applied by analogy)",
    },
    "h_RegFlushCategory": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_sysreg_persistence_round_trip",
            "tests/native/hle_thread_selftest.c:test_sysreg_flush_failure",
        ],
        "limitation": "persists the whole per-user overlay, not only the flushed category (firmware scope unmeasured); a failed write is EIO and the change stays in memory",
    },
    "h_RegRemoveCategory": {
        "status": "partial",
        "evidence": ["tests/native/hle_thread_selftest.c:test_sysreg_write_model"],
        "limitation": "removes an empty category a game created through a mode-2 registry handle; measured default categories are refused (EPERM) and non-empty ones too (ENOTEMPTY); write semantics and the errno-class codes are not hardware measured",
    },
    "h_RegGetKeyInfo": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-REGISTRY-001: registry-key-*)",
            "PSPAutotests tests/misc/reg.expected at e614d1e0 (type and size of a text, a number and a folder)",
            "tests/native/hle_thread_selftest.c:test_sysreg_virtual_registry",
            "tests/native/hle_thread_selftest.c:test_sysreg_write_model",
        ],
        "limitation": "reports type, size and a key handle for the measured /CONFIG entries (names, types, sizes and DIR size 0 measured on PSP-3000 6.6.1, 2026-10-09, read-only enumeration), created keys and child categories; an unknown key returns the measured 0x8008271D; values other than six measured settings are neutral placeholders",
    },
    "h_RegGetKeyInfoByName": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/misc/reg.expected at e614d1e0 (type and size of CONFIG/PREMO's guide_page and ps3_mac)",
            "tests/native/hle_thread_selftest.c:test_sysreg_virtual_registry",
            "tests/native/hle_thread_selftest.c:test_sysreg_write_model",
        ],
        "limitation": "the same lookup as sceRegGetKeyInfo without a key handle; the not-found code is applied by analogy",
    },
    "h_RegGetKeyValue": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-REGISTRY-001: registry-key-*)",
            "PSPAutotests tests/misc/reg.expected at e614d1e0 (a number and a text of DATA/FONT)",
            "tests/native/hle_thread_selftest.c:test_sysreg_virtual_registry",
        ],
        "limitation": "copies a value key with bounds checks (a buffer smaller than the value is EINVAL, a DIR entry EFTYPE; both unmeasured); stale or foreign key handles get the bad-handle code by analogy; reading a neutral placeholder logs once",
    },
    "h_RegGetKeyValueByName": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/misc/reg.expected at e614d1e0 (CONFIG/PREMO's guide_page into 4 and into 8 bytes; a buffer of 1 byte stays as it was)",
            "tests/native/hle_thread_selftest.c:test_sysreg_virtual_registry",
            "tests/native/hle_thread_selftest.c:test_sysreg_write_model",
        ],
        "limitation": "the same copy as sceRegGetKeyValue, by name; error codes other than not-found are not hardware measured",
    },
    "h_RegSetKeyValue": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_sysreg_write_model",
            "tests/native/hle_thread_selftest.c:test_sysreg_persistence_round_trip",
        ],
        "limitation": "writes an existing key through a mode-2 category handle (mode 1 is EACCES): INT exactly 4 bytes, a STR takes the size of its new value (string sizes follow their values, measured on PSP-3000 6.6.1, 2026-10-09, read-only enumeration), BIN up to its fixed size with the rest zero-filled; persists on a flush; write semantics and the errno-class codes are not hardware measured",
    },
    "h_RegCreateKey": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_sysreg_write_model",
            "tests/native/hle_thread_selftest.c:test_sysreg_persistence_round_trip",
        ],
        "limitation": "creates an INT (4 bytes), STR or BIN key (up to a 4096-byte project bound) with zero-filled space through a mode-2 category handle; names over 26 bytes are cut to 26 (inferred from the measured category cut); DIR and unknown types are EINVAL, existing names EEXIST; write semantics and the errno-class codes are not hardware measured",
    },
    "h_RegGetCategoryNumAtRoot": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_sysreg_virtual_registry",
            "PSPAutotests 59f23c04 tests/misc/reg.expected",
        ],
        "limitation": "only the four recorded root categories, with list capacities four and five. Other capacities and unknown handles stop",
    },
    "h_RegGetCategoryListAtRoot": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_sysreg_virtual_registry",
            "PSPAutotests 59f23c04 tests/misc/reg.expected",
        ],
        "limitation": "only the four recorded root categories, with list capacities four and five. Other capacities and unknown handles stop",
    },
    "h_RegGetKeysNum": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-REGISTRY-001: registry-category-* and registry-errors)",
            "PSPAutotests tests/misc/reg.expected at e614d1e0 (3 for DATA/FONT)",
            "tests/native/hle_thread_selftest.c:test_sysreg_virtual_registry",
        ],
        "limitation": "counts a category's keys and child categories; a forged handle returns 0x8008272E and leaves the count untouched (measured on PSP-3000 6.6.1, 2026-10-09, read-only enumeration)",
    },
    "h_RegGetKeys": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-REGISTRY-001: registry-key-*)",
            "PSPAutotests tests/misc/reg.expected at e614d1e0 (the names of DATA/FONT in order)",
            "tests/native/hle_thread_selftest.c:test_sysreg_virtual_registry",
            "tests/native/hle_thread_selftest.c:test_sysreg_write_model",
        ],
        "limitation": "writes the first num entry names as NUL-padded 27-byte slots in the console's order for the measured tree (measured on PSP-3000 6.6.1, 2026-10-09, read-only enumeration) and creation order after it; truncation below the entry count is a project choice",
    },
    # Reviewed Route-A handlers: hardware evidence covers named cells, while
    # the remaining branches stay explicit instead of being promoted complete.
    "h_GeEdramSetAddrTranslation": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-GE-EDRAM-001: initial width, 512/1024/2048/4096 replacements, restore and final query)",
        ],
        "limitation": "replacement-width returns and restoration to boot width 1024 are measured; width 0 as an input, unsupported-width error 0x80000107 (a project choice), and applying the setting to actual GE address translation are not measured",
    },
    "h_TryLockLwMutex": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (Kernel-object semantics, PSP-B1-01 and PSP-B2-01 LwMutex cells)",
        ],
        "limitation": "normal acquisition, count-zero refusal, non-recursive self-contention, and another-owner contention are measured; negative counts, invalid-workarea error precedence, interrupt context, and several-waiter ordering are not measured",
    },
    "h_UnlockLwMutex": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (Kernel-object semantics, PSP-B1-01 and PSP-B2-01 LwMutex cells)",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: order-lwmutex-*, prio-lwmutex-100, cb-lwmutex-give)",
            "tests/native/hle_thread_selftest.c:test_wait_order_by_kind",
            "tests/native/hle_thread_selftest.c:test_wait_while_callbacks_run",
        ],
        "limitation": "owner release, direct hand-off to one waiter, and non-owner/underflow behavior are measured; invalid workareas and negative or excessive unlock counts are not measured",
    },
    "h_AllocateFpl": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (Kernel-object semantics, PSP-B1-01 and PSP-B2-01 FPL cells)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-KERNEL-STATUS-001 FPL create, exhaustion, status, free and delete cells)",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: order-fpl-*, words-fpl)",
            "tests/native/hle_thread_selftest.c:test_wait_order_by_kind",
            "tests/native/hle_thread_selftest.c:test_timeout_word_after_every_end",
        ],
        "limitation": "ordinary allocation, one finite timeout, one-waiter hand-off, delete wake, and measured block/status layout are covered; the order of several waiters and the time left are PSP-WAIT-ORDER-001's; invalid output pointers and negative timeout handling are not measured",
    },
    "h_AllocateFplCB": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/intr/waits.expected (e37443a6, recorded on a PSP): 0x800201A7 with interrupts or dispatch disabled and 0x80020064 in an interrupt handler, for a bad and a valid pool",
            "PSPAutotests tests/threads/callbacks/waittypes.expected (e37443a6, recorded on a PSP): fpl block: release, delete, cancel and timeout around a callback",
            "tests/native/hle_thread_selftest.c:test_allocate_fpl_context_precedence",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: words-fpl, cb-fpl-*)",
            "tests/native/hle_thread_selftest.c:test_timeout_word_after_every_end",
            "tests/native/hle_thread_selftest.c:test_wait_while_callbacks_run",
        ],
        "limitation": "how long a timeout lasts has no test through this NID, and a waiter's place after its callback is not measured",
    },
    "h_AllocateVpl": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (Kernel-object semantics, PSP-B1-01 and PSP-B2-01 VPL cells)",
            "PSPAutotests tests/threads/vpl/allocate.expected (0 bytes, -1 bytes and more than the pool 0x800201B7)",
            "tests/native/hle_thread_selftest.c:test_wb_tlspl_vpl_cells",
            "tests/native/hle_thread_selftest.c:test_vpl_blocking_waits",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: order-vpl-*, pass-vpl-*, words-vpl)",
            "tests/native/hle_thread_selftest.c:test_wait_order_by_kind",
            "tests/native/hle_thread_selftest.c:test_small_request_waits_behind_large",
            "tests/native/hle_thread_selftest.c:test_timeout_word_after_every_end",
        ],
        "limitation": "hle-async-pools (#2397) records a timeout for the last eight sizes through poolSize and ILLEGAL_CONTEXT in an alarm. Invalid output pointers remain unmeasured",
    },
    # Route-A batch 3: each citation was checked against the exact API path in
    # its hardware cell. These handlers remain partial where the cell does not
    # cover all branches or where the current implementation has a known gap.
    "h_CancelEventFlag": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-001: event-cancel-before-deadline-late-dispatch returns WAIT_CANCEL to the waiter)",
        ],
        "limitation": "the cited cell measures a blocked waiter's WAIT_CANCEL outcome after event cancellation; it does not establish the cancel call's return, pattern assignment, waiter-count output, unknown-ID behavior, pointer errors, or multiple-waiter ordering",
    },
    "h_CancelMsgPipe": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/msgpipe (cancel case: waiters released with WAIT_CANCEL, counts and remaining timeout written)",
            "tests/native/hle_thread_selftest.c:test_msgpipe_cancel_and_refer",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: words-recv*, words-send*, cb-recv*-cancel, cb-send*-cancel)",
            "tests/native/hle_thread_selftest.c:test_timeout_word_after_every_end",
            "tests/native/hle_thread_selftest.c:test_wait_while_callbacks_run",
        ],
        "limitation": "releases every active send and receive waiter with WAIT_CANCEL, writes both waiter counts and each timed waiter's remaining timeout and empties the buffer; a waiter that runs its callbacks is neither counted nor cancelled, as measured; error precedence is not hardware measured (#1381)",
    },
    "h_CancelSema": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-B2-01: CancelSema(-1) restores the create-time initial count)",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-001: sema-cancel-before-deadline-late-dispatch returns WAIT_CANCEL to the waiter)",
        ],
        "limitation": "the cited cells establish the -1 reset and a blocked waiter's WAIT_CANCEL outcome; other replacement counts, over-max refusal, optional waiter-count output, unknown IDs, pointer errors, and multiple-waiter ordering are not established by those citations",
    },
    "h_ClearEventFlag": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-B1-01: ClearEventFlag(mask) keeps only the bits in mask)",
        ],
        "limitation": "the measured mask behavior matches the normal-object path; an unknown UID, or a UID of another kernel-object kind, returns the measured unknown-event-flag code 0x8002019A; error precedence is not covered",
    },
    "h_CreateFpl": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-KERNEL-STATUS-001: fpl-create and valid pool status/allocation cells)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-KERNEL-STATUS-002: block size 0 is 0x800201B7, a 0x7FFFFFFF-byte block 0x80020190)",
        ],
        "limitation": "hle-async-pools (#2397) records zero blocks as illegal, four-byte minimum alignment and the kernel option address error. Option sizes 5 and 6 and error precedence are unmeasured",
    },
    "h_CreateLwMutex": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-B1-01 and PSP-B2-01: LwMutex creation workarea and one-waiter hand-off)",
        ],
        "limitation": "the cells cover recursive and non-recursive initialization, workarea fields, and one waiter hand-off; invalid workareas, unsupported attribute bits, negative counts, option data, and multi-waiter ordering are not established",
    },
    "h_CreateMutex": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-MUTEX-001: mutex-refer-unlocked creation and observed status fields)",
        ],
        "limitation": "the measured cell covers ordinary unlocked and initially-held mutex status; name and attribute validation, recursive edge cases, invalid arguments, and allocation exhaustion are not covered",
    },
    "h_CreateSema": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-B1-01: CreateSema accepts init greater than max and max zero, and rejects invalid attributes)",
            "docs/HARDWARE_ORACLE.md (PSP-B2-01: CancelSema restores the create-time initial count)",
        ],
        "limitation": "the cited cells cover the measured count and attribute rules plus initial-count retention; name-pointer behavior, object exhaustion, and invalid-argument precedence remain unmeasured",
    },
    "h_CreateVpl": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-B1-01 and PSP-B2-01: valid VPL creation, accounting, allocation, and deletion)",
        ],
        "limitation": "hle-async-pools (#2397) records zero size as illegal and rounding up to eight bytes. Partition and option handling remain unmeasured",
    },
    "h_CancelFpl": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_pool_cancel_autotest",
            "PSPAutotests tests/threads/fpl/cancel.expected (49ed32cd, recorded on a PSP)",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: words-fpl, cb-fpl-cancel)",
            "tests/native/hle_thread_selftest.c:test_timeout_word_after_every_end",
            "tests/native/hle_thread_selftest.c:test_wait_while_callbacks_run",
        ],
        "limitation": "a waiter that runs its callbacks is not cancelled, as measured; an unmapped count pointer stops the run by name",
    },
    "h_DeleteFpl": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-KERNEL-STATUS-001: valid fpl-delete and refer-after-delete cells)",
            "docs/HARDWARE_ORACLE.md (Kernel-object semantics, PSP-B2-01: deleting an FPL with a waiter)",
        ],
        "limitation": "valid deletion and the delete-wait outcome are covered; an invalid or already-deleted UID returns UNKNOWN_FPLID as pspautotests threads/fpl/delete.expected records, outside the cited cells, which use a valid pool, and multi-waiter teardown ordering is not measured",
    },
    "h_DeleteLwMutex": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-B1-01: deleting a held LwMutex updates the workarea fields)",
        ],
        "limitation": "the cited cells cover valid deletion and the measured workarea fields; forged workareas, invalid-address precedence, stale UIDs, and multiple-waiter deletion behavior are not fully covered",
    },
    # Route-A batch 4: the cited cells cover concrete lifecycle/allocation
    # paths. The worker-only cells do not establish main-thread teardown.
    "h_DeleteSema": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-B1-01 and PSP-B2-01: unknown semaphore ID and deleting a waited-on semaphore)",
        ],
        "limitation": "a valid delete with one waiter and the unknown-semaphore code are covered; no-waiter behavior, multiple-waiter ordering, and interrupt-context precedence are not established",
    },
    "h_DeleteThread": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-THREAD-EXIT-001: ED-D77, ED-D00, ED-DNEG, and ED-DERR post-exit delete/restart cells)",
        ],
        "limitation": "post-exit delete and restart outcomes are covered for four worker exit statuses; deleting a live or waiting thread, unknown IDs, and multi-joiner cleanup are not established",
    },
    "h_DeleteVpl": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-B1-01: valid VPL deletion while blocks are held)",
        ],
        "limitation": "valid deletion with allocated blocks is covered; deletion with blocked waiters, unknown IDs, arbitrary fragmentation, and invalid-free precedence are not established",
    },
    "h_ExitDeleteThread": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-THREAD-EXIT-001: ED-D77, ED-D00, ED-DNEG, and ED-DERR)",
        ],
        "limitation": "worker ExitDeleteThread status, joiner result, and post-exit UID/delete behavior are covered for four values; main/launcher teardown is not covered by these cells and PSP-TEARDOWN-001 remains captured-only",
    },
    "h_ExitThread": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-THREAD-EXIT-001: ED-X77, ED-X00, ED-XNEG, and ED-XERR)",
        ],
        "limitation": "worker ExitThread status and WaitThreadEnd/ReferThreadStatus outcomes are covered for four values; main/launcher teardown, callbacks during exit, and other thread roles are not established",
    },
    "h_FreeFpl": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-KERNEL-STATUS-001: fpl-free-a, fpl-free-b, and status after free)",
            "PSPAutotests tests/threads/fpl/free.expected (49ed32cd5890d3817d18d253fa7ea95b7faa8279, recorded on a PSP): an address that is no held block 0x800201B6, 0xDEADBEEF 0x800200D3, an unknown pool 0x8002019D",
            "tests/native/hle_thread_selftest.c:test_pool_free_of_a_bad_pointer",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: order-fpl-*, prio-fpl-100, cb-fpl-two)",
            "tests/native/hle_thread_selftest.c:test_wait_order_by_kind",
            "tests/native/hle_thread_selftest.c:test_wait_while_callbacks_run",
        ],
        "limitation": "valid block frees, resulting free counts and the recorded refusals are covered; that every address with bit 31 set answers as 0xDEADBEEF does is inferred; an address inside a block or in another pool (0x800201B6 here, as recorded for a VPL), and a kernel address together with an unknown pool are not established by the cited cells",
    },
    "h_CancelVpl": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_pool_cancel_autotest",
            "PSPAutotests tests/threads/vpl/cancel.expected (49ed32cd, recorded on a PSP)",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: words-vpl, cb-vpl-cancel)",
            "tests/native/hle_thread_selftest.c:test_timeout_word_after_every_end",
            "tests/native/hle_thread_selftest.c:test_wait_while_callbacks_run",
        ],
        "limitation": "a waiter that runs its callbacks is not cancelled, as measured; an unmapped count pointer stops the run by name",
    },
    "h_FreeVpl": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-B1-01: VPL pool accounting, allocation placement, and free sequence)",
            "PSPAutotests tests/threads/vpl/free.expected (49ed32cd5890d3817d18d253fa7ea95b7faa8279, recorded on a PSP): an address that is no held block of the pool 0x800201B6, 0xDEADBEEF 0x800200D3 even with an unknown pool, an unknown pool 0x8002019C",
            "tests/native/hle_thread_selftest.c:test_pool_free_of_a_bad_pointer",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: order-vpl-*, prio-vpl-100, pass-vpl-*)",
            "tests/native/hle_thread_selftest.c:test_wait_order_by_kind",
            "tests/native/hle_thread_selftest.c:test_small_request_waits_behind_large",
        ],
        "limitation": "hle-async-pools (#2397) confirms invalid frees and ILLEGAL_CONTEXT in an alarm. The kernel address rule is inferred from 0xDEADBEEF. Unaligned frees can crash the PSP",
    },
    "h_GetThreadmanIdType": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_threadman_id_type",
            "PSPAutotests tests/threads/threads/threadmanidtype.expected (49ed32cd, recorded on a PSP)",
            "public PSPSDK contract (pspthreadman.h: sceKernelGetThreadmanIdType returns a SceKernelIdListType)",
        ],
        "limitation": "a thread and the unknown ids are recorded; the numbers of the other classes are the PSPSDK's; thread event handlers do not exist in this runtime",
    },
    "h_ExtendThreadStack": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_extend_thread_stack_autotest",
            "PSPAutotests tests/threads/threads/extend.expected (49ed32cd, recorded on a PSP)",
        ],
        "limitation": "the return to the first stack and the first $sp are PPSSPP-derived, not PSP-measured (hrydgard/ppsspp 6711a8bba8c5, sceKernelExtendThreadStack), and logged once per run; a NULL function, a fifth nested call and a call from an interrupt handler or with no current thread stop the run by name",
    },
    "h_ReleaseWaitThread": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-B3-01: ReleaseWaitThread wakes a blocked target with WAIT_RELEASE)",
            "PSPAutotests tests/threads/threads/release.expected at e614d1e0 (a thread that exited and one never started answer 0x800201a6)",
            "tests/native/hle_thread_selftest.c:test_cancel_release_wake_results",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: words-*, cb-*-release)",
            "tests/native/hle_thread_selftest.c:test_timeout_word_after_every_end",
            "tests/native/hle_thread_selftest.c:test_wait_while_callbacks_run",
        ],
        "limitation": "the cited cells cover releasing one blocked target and the waiter's WAIT_RELEASE result, and NOT_WAIT for a dormant target; multiple-waiter ordering is not established; a DelayThread wait is released with WAIT_RELEASE, and a thread that runs a callback of its wait answers NOT_WAIT, as measured; a runtime-internally delayed target answers it as PPSSPP does (PPSSPP-derived, not PSP-measured); the thread an interrupt handler interrupted stops by name",
    },
    "h_TryAllocateFpl": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-KERNEL-STATUS-001: fpl-try-alloc-a, fpl-try-alloc-b, and fpl-try-alloc-exhausted)",
            "PSPAutotests tests/threads/fpl/tryallocate.expected (49ed32cd5890d3817d18d253fa7ea95b7faa8279, recorded on a PSP): a freed block is not the next one given out",
            "tests/native/hle_thread_selftest.c:test_pool_blocks_are_given_out_in_turn",
        ],
        "limitation": "hle-async-pools (#2397) confirms FIFO reuse and allocation in an alarm. Invalid output pointers and error precedence remain unmeasured",
    },
    "h_TryAllocateVpl": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-B1-01: 1024-byte VPL accounting and high-down allocation placement)",
            "PSPAutotests tests/threads/vpl/try.expected (0 bytes, -1 bytes and more than the pool 0x800201B7; a request no free block can hold 0x80020190)",
            "tests/native/hle_thread_selftest.c:test_wb_tlspl_vpl_cells",
            "tests/native/hle_thread_selftest.c:test_vpl_nonblocking_roundtrip",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-KERNEL-STATUS-002: a 0x1000-byte VPL gives 15 allocations of 0x100, the 16th 0x80020190)",
            "tests/native/hle_thread_selftest.c:test_kernel_pool_bounds_measured",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: pass-vpl-*)",
            "tests/native/hle_thread_selftest.c:test_small_request_waits_behind_large",
        ],
        "limitation": "hle-async-pools (#2397) records header placement, search from the last hole and NO_MEMORY for the last eight sizes through poolSize. Invalid output pointers remain unmeasured",
    },
    # Route-A batch 5: retain only the behaviors named by the existing cells.
    "h_LockMutex": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-MUTEX-001: mutex-timeout-quanta, mutex-priority-inheritance, and accepted interrupt-context cell)",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: order-mutex-*, prio-mutex-100, words-mutex)",
        ],
        "limitation": "measured cases cover finite timeout, priority inheritance, and the listed interrupt-context refusals; full attribute/recursion ranges, negative counts, and invalid timeout-pointer precedence are not measured",
    },
    "h_LockMutexCB": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-MUTEX-001: mutex-interrupt-context)",
            "tests/native/hle_thread_selftest.c:test_lock_mutex_cb_refused_in_vblank_subintr",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: words-mutex, cb-mutex-*)",
            "tests/native/hle_thread_selftest.c:test_timeout_word_after_every_end",
            "tests/native/hle_thread_selftest.c:test_wait_while_callbacks_run",
        ],
        "limitation": "this status covers two things. The wait of a thread: the order, the timeout word and a callback that runs meanwhile are PSP-WAIT-ORDER-001's. The context refusal: LockMutexCB with count 1 and no timeout on an unlocked mutex, called from a VBLANK sub-interrupt handler, returns 0x80020064 (ILLEGAL_CONTEXT) without blocking the handler; PSP-MUTEX-001 recorded that in 20 of 20 trials on one PSP-3000 (system software 6.61) in one acceptance-eligible launch of the probe built from ec5dd563, and the selftest runs the same six-call trial through the production sub-interrupt delivery; in the separate mutex-timeout-quanta case, the probe calls LockMutexCB on a held mutex with a 250 us timeout, discards the return code, and records the timeout word and elapsed time in slots 13 and 14. The public summary does not qualify timeout behavior for that call. Recursion and bad counts remain outside this review; the mutex state after the refusal is a runtime check, not a measured cell (#2807)",
    },
    "h_NotifyCallback": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (Kernel-object semantics: two callback notifications coalesce into one handler call with count 2)",
        ],
        "limitation": "the cited cell covers notification coalescing in one callback case; callback creation state, invalid UID behavior, dispatch context, and ordering with multiple callbacks are not established",
    },
    "h_PollEventFlag": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (Kernel-object semantics, PSP-B1-01: unmet poll output and zero-bit refusal)",
        ],
        "limitation": "the cited cells cover an unmet poll's outBits and the zero-bit refusal, and an unmet poll of a single-wait flag that has a waiter returns 0x800201B0 (pspautotests tests/threads/events/poll, issue #5681); other wait modes, invalid output pointers, and error precedence are not established",
    },
    "h_ReceiveMsgPipe": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (Kernel-object semantics, PSP-B3-01: blocked receiver is served directly by a sender)",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: order-recv*, prio-recv*, pass-recv*, words-recv*)",
        ],
        "limitation": "the cited cell covers a blocked receiver served by a sender; the order of several waiting receivers is PSP-WAIT-ORDER-001's and PSPAutotests tests/threads/msgpipe/receive.expected's; that a receive leaves bytes in the buffer to a receiver that waits is inferred; empty/short receive result sizes, invalid pointers, and timeout precedence are not established",
    },
    "h_ReceiveMsgPipeCB": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/intr/waits.expected (e37443a6, recorded on a PSP): a bad size answers 0x800200D3 before the context check, a valid pipe 0x800201A7 with interrupts or dispatch disabled",
            "PSPAutotests tests/threads/callbacks/waittypes.expected (e37443a6, recorded on a PSP): msgpipe receive block: release, delete, cancel and timeout around a callback",
            "tests/native/hle_thread_selftest.c:test_msgpipe_blocking",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: words-recv*, cb-recv*)",
            "tests/native/hle_thread_selftest.c:test_timeout_word_after_every_end",
            "tests/native/hle_thread_selftest.c:test_wait_while_callbacks_run",
        ],
        "limitation": "the test covers a negative size, immediate transfer, the zero-timeout 0x800201A8, the size and buffer refusals and the unchanged pipe after a refusal; a waiter's place after its callback is not measured",
    },
    "h_ReferEventFlagStatus": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-KERNEL-STATUS-001: event-size-zero, event-size-8, event-size-40, and event-size-full)",
        ],
        "limitation": "the cited cells establish bytes written and size-word behavior at four buffer sizes; full field values, unknown UID codes, invalid pointers, and error precedence are not established by that size row",
    },
    "h_ReferFplStatus": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-KERNEL-STATUS-001: valid FPL layout, short/zero-size writes, free counts, and refer-after-delete)",
        ],
        "limitation": "valid pool layout and the cited short/zero-size behavior are covered; tick fields, invalid pointers, unknown IDs beyond the after-delete refer, and error precedence are not established",
    },
    "h_ReferMsgPipeStatus": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK pspthreadman.h: SceKernelMppInfo, 56 bytes)",
            "PSPAutotests tests/threads/msgpipe (refer counts beside the cancel and delete cases)",
            "tests/native/hle_thread_selftest.c:test_msgpipe_cancel_and_refer",
        ],
        "limitation": "reports name, attr, buffer size, free size and the active send and receive waiter counts for a known pipe, honours a short or zero size word and checks the whole span before writing; the unknown-UID and NULL-pointer codes and error precedence are source-selftested, not hardware measured (#1381)",
    },
    "h_ReferMutexStatus": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-MUTEX-001: mutex-refer-unlocked status fields)",
        ],
        "limitation": "the cited cell covers an unlocked mutex and its measured status words; size variants, recursive ownership, invalid pointers, and unknown-UID fields are not established",
    },
    "h_SendMsgPipe": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (Kernel-object semantics, PSP-B3-01: no-room, oversize, and blocked-receiver message-pipe cells)",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: order-send*, prio-send*, pass-send*, words-send*)",
        ],
        "limitation": "the cited cells cover no-room refusal, oversize refusal, and a receiver served by a sender; the order of several waiting senders is PSP-WAIT-ORDER-001's and PSPAutotests tests/threads/msgpipe/send.expected's and data.expected's; result-size pointers, timeout behavior, and all mode/error-precedence combinations are not established",
    },
    "h_SendMsgPipeCB": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/intr/waits.expected (e37443a6, recorded on a PSP): a bad size answers 0x800200D3 before the context check, a valid pipe 0x800201A7 with interrupts or dispatch disabled",
            "PSPAutotests tests/threads/callbacks/waittypes.expected (e37443a6, recorded on a PSP): msgpipe send block: release, delete, cancel and timeout around a callback",
            "tests/native/hle_thread_selftest.c:test_msgpipe_blocking",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: words-send*, cb-send*)",
            "tests/native/hle_thread_selftest.c:test_timeout_word_after_every_end",
            "tests/native/hle_thread_selftest.c:test_wait_while_callbacks_run",
        ],
        "limitation": "the test covers a negative size, immediate transfer, a callback-aware block on a full pipe and its wake by a receiver; a waiter's place after its callback is not measured",
    },
    "h_SetEventFlag": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-001: event-signal-before-deadline-late-dispatch)",
            "docs/HARDWARE_ORACLE.md (Kernel-object semantics: selected event-flag pattern and wait-mode cells)",
        ],
        "limitation": "the cited cells cover setting bits that satisfy a waiter and selected wait modes; invalid UIDs, all-bit masks, result precedence, and multiple-waiter ordering are not established",
    },
    "h_SignalSema": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-B1-01: semaphore signal count boundaries)",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-001: sema-signal-before-deadline-late-dispatch)",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: order-sema-*, prio-sema-100, pass-sema-*, cb-sema-give, cb-sema-two)",
        ],
        "limitation": "the cited cells cover selected count boundaries and waking a waiter; the order of several waiters, and that a small request never passes a larger one, are PSP-WAIT-ORDER-001's; invalid output pointers and negative-count ranges outside the tested values are not established",
    },
    # Route-A batch 6: these remaining kernel wait/transfer rows have direct
    # cells, but their unmeasured argument and ordering branches stay partial.
    "h_SleepThread": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (Kernel-object semantics, PSP-B3-01: SleepThread and wakeup sequence)",
        ],
        "limitation": "the cited cell covers a helper sleeping and resuming after a wakeup; no-current-thread, disabled-dispatch precedence, callbacks during sleep, and other wake races are not established",
    },
    "h_SleepThreadCB": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/intr/waits.expected (e37443a6, recorded on a PSP): 0x800201A7 with interrupts or dispatch disabled",
            "PSPAutotests tests/threads/callbacks/releasewait.expected (e37443a6, recorded on a PSP): a thread asleep here with no callback returns 0x800201AA when released, and 0 when the release comes while its callback waits",
            "tests/native/hle_thread_selftest.c:test_can_not_wait_semantics",
        ],
        "limitation": "the test pins the context refusal and that it consumes no wakeup; callback delivery during the sleep and the release cells have no test through this NID; a sleep with a stored wakeup in a refusing context is not measured",
    },
    "h_CancelWakeupThread": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/callbacks/afterwait.expected (e37443a6, recorded on a PSP): one stored wakeup: the call with thread 0 returns 1",
            "tests/native/hle_thread_selftest.c:test_cancel_wakeup_and_run_status_unknown_thread",
        ],
        "limitation": "the recording covers thread 0 with one stored wakeup only; the unknown-thread code and clearing another thread's wakeups are source-tested, not measured",
    },
    "h_GetThreadPriority": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/scheduling/mutexhandoff.expected (e37443a6, recorded on a PSP): the calling thread's priority read before and during a mutex hand-off",
            "tests/native/hle_thread_selftest.c:test_get_thread_current_priority",
        ],
        "limitation": "returns the scheduler's current priority of the calling thread, as sceKernelChangeThreadPriority last set it (PPSSPP-derived); a call from interrupt context is not measured",
    },
    "h_ReferThreadRunStatus": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK pspthreadman.h: sceKernelReferThreadRunStatus, SceKernelThreadRunStatus)",
            "tests/native/hle_thread_selftest.c:test_cancel_wakeup_and_run_status_unknown_thread",
            "tests/native/hle_thread_selftest.c:test_refer_run_and_callback_status_check_their_span",
        ],
        "limitation": "no PSP measurement: the unknown-thread code, its place before the output check and the refused spans are PPSSPP-derived and source-tested; the size word is not read, the full 0x2c-byte record is always written, and the run clocks and preemption counters are modeled",
    },
    "h_TryLockMutex": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-MUTEX-001: accepted mutex-interrupt-context TryLockMutex result)",
        ],
        "limitation": "the accepted interrupt-context cell confirms ILLEGAL_CONTEXT for TryLockMutex; ordinary acquisition, recursive count boundaries, and owner-contention results are not covered by that cell",
    },
    "h_TryReceiveMsgPipe": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (Kernel-object semantics, PSP-B3-01: message-pipe buffered and empty receive cells)",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: pass-recv*)",
        ],
        "limitation": "the cited message-pipe cells cover selected buffered and empty receives; result-size pointer handling, partial-mode edge cases, invalid pointers, and error precedence are not fully summarized by the public oracle row; that an all-or-nothing poll the waiting threads cannot serve whole moves no byte on a pipe without a buffer is inferred, as is the refusal beside a waiting receiver while the buffer holds bytes",
    },
    "h_TrySendMsgPipe": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (Kernel-object semantics, PSP-B3-01: message-pipe no-room and oversize cells)",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: pass-send*)",
        ],
        "limitation": "the cited cells cover no-room refusal, oversize refusal, and a partial-mode send; result-size pointer handling, invalid pointers, and all mode/error-precedence combinations are not established; that an all-or-nothing poll the waiting threads cannot serve whole moves no byte on a pipe without a buffer is inferred, as is the refusal of the partial mode beside a waiting sender",
    },
    "h_UnlockMutex": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-MUTEX-001: mutex-priority-inheritance owner release and accepted interrupt-context cell)",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: order-mutex-*, prio-mutex-100, cb-mutex-give, cb-mutex-two)",
        ],
        "limitation": "the cited cases cover owner release in the priority-inheritance control and interrupt-context refusal; invalid UIDs and bad counts are not established",
    },
    "h_WaitEventFlag": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-001: event signal/cancel before deadline and late dispatch)",
            "docs/HARDWARE_ORACLE.md (Kernel-object semantics, PSP-B1-01: event flag poll/wait modes and outputs)",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: order-flag-200, words-flag)",
        ],
        "limitation": "the cited cells cover the named signal/cancel outcomes and selected wait modes; a timeout of 0 that expires leaves outBits alone (pspautotests tests/threads/events/wait, issue #5681); an unknown UID, or a UID of another kernel-object kind, returns 0x8002019A; other mode and pointer precedence is not established",
    },
    "h_WaitEventFlagCB": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/callbacks/waittypes.expected (e37443a6, recorded on a PSP): event flag block: release, delete (0x800201B5), cancel (0x800201A9) and timeout (0x800201A8, 0 left) around a callback",
            "PSPAutotests tests/intr/waits.expected (e37443a6, recorded on a PSP): with interrupts or dispatch disabled an invalid mode answers 0x80020195, and a bad, an unmatched and an already set flag 0x800201A7; in an interrupt handler an invalid mode, a bad and an unmatched flag answer 0x80020064",
            "tests/native/hle_thread_selftest.c:test_can_not_wait_semantics",
            "tests/native/hle_thread_selftest.c:test_evf_cb_immediate",
            "tests/native/hle_thread_selftest.c:test_evf_typed_uids_and_delete",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: words-flag, cb-flag-*)",
            "tests/native/hle_thread_selftest.c:test_timeout_word_after_every_end",
            "tests/native/hle_thread_selftest.c:test_wait_while_callbacks_run",
        ],
        "limitation": "an already set flag in an interrupt handler answers 0x80020064 as a bad one does, inferred and not recorded; timeout durations are not pinned",
    },
    "h_WaitSema": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-KINDS-001: cost-222-*, cost-333-*) 10 and 500 us",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-001: semaphore signal/cancel before deadline and late dispatch)",
            "docs/HARDWARE_ORACLE.md (Kernel-object semantics, PSP-B1-01: semaphore count and wait results)",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: order-sema-*, pass-sema-*, words-sema)",
        ],
        "limitation": "SR_WAIT_TIMING=1 extends signal eligibility to the fitted timeout (unmeasured); the order of arrivals is PSP-WAIT-ORDER-001's and PSPAutotests tests/threads/semaphores/fifo.expected's; invalid timeout pointers, negative counts and all error-precedence cases are not established",
    },
    "h_WaitSemaCB": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/intr/waits.expected (e37443a6, recorded on a PSP): 0x800201A7 with interrupts or dispatch disabled and 0x80020064 in an interrupt handler, for a bad semaphore, a bad count and a valid wait",
            "PSPAutotests tests/threads/callbacks/waittypes.expected (e37443a6, recorded on a PSP): sema block: release, delete (0x800201B5), cancel (0x800201A9) and timeout (0x800201A8, 0 left) around a callback",
            "tests/native/hle_thread_selftest.c:test_can_not_wait_semantics",
            "tests/native/hle_thread_selftest.c:test_wait_sema_count_validation",
            "tests/native/hle_thread_selftest.c:test_sema_timed_wait_writes_time_left",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: words-sema, cb-sema-*)",
            "tests/native/hle_thread_selftest.c:test_timeout_word_after_every_end",
            "tests/native/hle_thread_selftest.c:test_wait_while_callbacks_run",
        ],
        "limitation": "the tests pin the context refusals, one callback before a block, a delete from and after the callback, and a signalled wake; timeout durations are not pinned, and a waiter's place after its callback is not measured",
    },
    "h_WakeupThread": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (Kernel-object semantics, PSP-B3-01: wakeups accumulate while the target is not sleeping)",
        ],
        "limitation": "the cited cells cover wakeup-count accumulation and a sleeping target; specific invalid-target errors, repeated wakeup order, and interactions with termination are not all established",
    },
    # Route-A batch 7: the measured system-clock delta supports a partial status,
    # while the probe's offset intervals do not establish a precise clock rate.
    "h_GetSystemTimeWide": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-VTIMER-002: system-clock reads around the bounded delay)",
        ],
        "limitation": "the two system-clock reads advanced 220,608 around a bounded 20 ms delay, but host0 logging offset the intervals and the VTimer/system-clock deltas agree only within about 8%; this is consistent with the microsecond unit but does not establish a precise rate or absolute system-time values",
    },
    "h_DelaySysClockThread": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/intr/waits.expected (e37443a6, recorded on a PSP): 0x800201A7 with interrupts or dispatch disabled",
            "public ABI (PSPSDK pspthreadman.h: sceKernelDelaySysClockThread, a SceKernelSysClock pointer)",
            "tests/native/hle_thread_selftest.c:test_can_not_wait_semantics",
            "tests/native/hle_thread_selftest.c:test_issue339_sysclock_delay_dispatch",
        ],
        "limitation": "uses the 64-bit delay or the opt-in PSP-WAIT-KINDS-001 fit. The context refusal is recorded and the NULL pointer's 0x800200D3 is source-tested",
    },
    "h_DelaySysClockThreadCB": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/intr/waits.expected (e37443a6, recorded on a PSP): 0x800201A7 with interrupts or dispatch disabled",
            "public ABI (PSPSDK pspthreadman.h: sceKernelDelaySysClockThreadCB, a SceKernelSysClock pointer)",
            "tests/native/hle_thread_selftest.c:test_can_not_wait_semantics",
            "tests/native/hle_thread_selftest.c:test_issue339_callback_wait_dispatch",
        ],
        "limitation": "runs pending callbacks within the requested delay or the opt-in PSP-WAIT-KINDS-001 fit. The context refusal is recorded and callback order is source-tested",
    },
    "h_KernelPrintf": {
        "status": "partial",
        "evidence": [
            "probe case hle-user-misc, row misc-printf (one PSP-3000, 2026-12-26, boot 436; its record comes with the PSP probes of #6094): 0 for a plain text, for one with a number and a string, and for an empty one",
            "tests/native/hle_thread_selftest.c:test_guest_log_framing",
        ],
        "limitation": "the text goes to the host log; an unreadable format returns 0x80000103. Its PSP result and a debug console are unmeasured",
    },
    "h_LibcClock": {
        "status": "partial",
        "evidence": [
            "probe case hle-user-misc, row misc-time (one PSP-3000, 2026-12-26, boot 436; its record comes with the PSP probes of #6094): over a 20 ms delay it advances with the system time, 1 microsecond apart, from another zero",
            "PSPAutotests tests/misc/libc.expected (e37443a6, recorded on a PSP): sceKernelLibcClock: OK (the value advances)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-THREAD-TIME-001: tt-libc-clock, tt-libc-time)",
            "tests/native/hle_thread_selftest.c:test_time_domains_are_coherent",
            "tests/native/hle_thread_selftest.c:test_delay_advances_unified_timeline",
        ],
        "limitation": "the low word of the RTC tick, as measured; the recording in libc.expected shows only that the value advances",
    },
    "h_LibcTime": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/misc/libc.expected (e37443a6, recorded on a PSP): sceKernelLibcTime: a NULL pointer returns the time and writes nothing, a valid one returns and writes it, an invalid one returns 0",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-LIBC-PTR-001: libcptr-time)",
            "tests/native/hle_thread_selftest.c:test_time_domains_are_coherent",
            "tests/native/hle_thread_selftest.c:test_libc_clocks_refuse_kernel_addresses",
        ],
        "limitation": "NULL, plain, uncached and kernel addresses follow the recordings; an address in the lower half that is no memory answers 0 here, which is not measured",
    },
    "h_LibcGettimeofday": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK psputils.h: sceKernelLibcGettimeofday)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-THREAD-TIME-001: tt-libc-time, tt-libc-second)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-LIBC-PTR-001: libcptr-day, libcptr-zone)",
            "tests/native/hle_thread_selftest.c:test_time_domains_are_coherent",
            "tests/native/hle_thread_selftest.c:test_libc_clocks_refuse_kernel_addresses",
            "tests/native/hle_thread_selftest.c:test_bulk_clock_reads_are_side_effect_free",
        ],
        "limitation": "the seconds since midnight UTC and a timezone record of 0, 0, as measured on a console five hours behind UTC; both runs were on one day, and at the next midnight the seconds count on here, which is not measured; plain, uncached and kernel addresses of both records follow a PSP; a console with daylight saving time set and the refusal of an unwritable span in the lower half are not measured",
    },
    # Interrupt-enable predicate: returns 1 when the CPU interrupt state is enabled. The selftest
    # reads it before and after SuspendIntr/ResumeIntr in the production scheduler path.
    "h_CpuIsIntrEnable": {
        "status": "complete",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_interrupt_nid_semantics",
        ],
    },
    # System time: writes the 64-bit microsecond clock to the caller's SceKernelSysClock and returns 0.
    # The illegal-address code is the runtime's own; no PSP measurement names it.
    "h_GetSystemTime": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_time_domains_are_coherent",
            "tests/native/hle_thread_selftest.c:test_delay_advances_unified_timeline",
        ],
        "limitation": "writes the 64-bit modeled microsecond clock and returns 0; the illegal-address result is the runtime's own code (RTC_ILLEGAL_ADDR), not a PSP measurement, and the clock origin is not compared with hardware",
    },
    # System time, low word: returns the low 32 bits of the modeled microsecond clock.
    "h_GetSystemTimeLow": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_time_domains_are_coherent",
            "tests/native/hle_thread_selftest.c:test_bulk_clock_reads_are_side_effect_free",
            "tests/native/hle_thread_selftest.c:test_delay_advances_unified_timeline",
        ],
        "limitation": "returns the low 32 bits of the modeled microsecond clock, which wraps; the clock origin and wrap timing are not compared with hardware",
    },
    # Guest memcpy: copies n bytes and returns dst. Overlapping spans use memmove semantics; the PSP's
    # overlap behaviour is unmeasured, and bad spans are refused through the runtime's out-of-range path.
    "h_Memcpy": {
        "status": "partial",
        "evidence": ["tests/native/hle_thread_selftest.c:test_bulk_guest_span_atomicity"],
        "limitation": "copies with memmove semantics for overlapping spans, which the PSP's memcpy does not promise and whose overlap behaviour is unmeasured; bad guest spans are refused through the runtime's out-of-range path, not a PSP error code",
    },
    # ---- #341 Route-A batch 11: measured getters, GE sync, UMD state, thread waits ----
    # Each entry cites PSP cells whose values docs/HARDWARE_ORACLE.md (or the oracle
    # manifest's measurement note) publishes, plus the production-NID selftest that pins
    # the runtime to them. Nothing here is complete: each names what the cells do not cover.
    "h_GetSystemParamInt": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-SYSPARAM-001: int-id-2..int-id-9, int-unknown-0, int-unknown-10, int-unknown-64)",
            "tests/native/hle_thread_selftest.c:test_sysreg_virtual_registry",
        ],
        "limitation": "ids 2 to 10 return 0 and write a value and ids 0 and 64 return 0x80110103 with the output untouched, as measured; the seeded values are the oracle console's configured settings (WLAN_POWERSAVE is an unmeasured project default), not factory defaults; an invalid output pointer is not measured",
    },
    "h_GetSystemParamString": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-SYSPARAM-001: string-id-1-len-0x80, string-id-1-len-0x04)",
            "tests/native/hle_thread_selftest.c:test_sysparam_nickname_string",
            "tests/native/hle_thread_selftest.c:test_sysparam_nickname_from_launcher",
        ],
        "limitation": "The measured nickname read (id 1) writes only the string and NUL. A short buffer gets 0x80110102 and no write. Other ids, a null buffer and len <= 0 return 0x80110103 (unmeasured). The registry defaults to SR_NICKNAME if supplied, otherwise empty for VSH or \"Player\" for games. The player limits names to 32 bytes, as PPSSPP does. The PSP field holds 128 bytes including the NUL. The System Settings limit is unmeasured.",
    },
    "h_CtrlReadLatch": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-CTRL-LATCH-001: latch-read-initial, latch-read-after-poll, latch-read-clears-peek-keeps)",
            "tests/native/hle_thread_selftest.c:test_ctrl_read_latch",
        ],
        "limitation": "with no input the measured make, break and press words are 0 and release is 0xFFFFFFFF, which the runtime matches; whether a read clears the latch is not established by the cells (the release word stays saturated), so the clearing contract and the returned cycle count are the project's model, and the null-pointer code is source-selftested only",
    },
    "h_HprmIsRemoteExist": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-HPRM-001: hprm-remote-first, hprm-remote-second)",
            "tests/native/hle_thread_selftest.c:test_td24b_cheap_hle_batch",
        ],
        "limitation": "reports the modeled accessory state, 0 by default as measured twice on the oracle console; the accessory state during that run was not recorded, so the value with a remote attached is not measured",
    },
    "h_HprmIsHeadphoneExist": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-HPRM-001: hprm-headphone-first, hprm-headphone-second)",
            "tests/native/hle_thread_selftest.c:test_td24b_cheap_hle_batch",
        ],
        "limitation": "reports the modeled accessory state, 0 by default as measured twice on the oracle console; the accessory state during that run was not recorded, so the conditions under which firmware reports 1 are not measured",
    },
    "h_HprmIsMicrophoneExist": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-HPRM-001: hprm-microphone-first, hprm-microphone-second)",
            "tests/native/hle_thread_selftest.c:test_td24b_cheap_hle_batch",
        ],
        "limitation": "reports the modeled state, 1 by default as measured twice on the PSP-3000 oracle console; other models (without a built-in microphone) are not measured",
    },
    "h_HprmPeekCurrentKey": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-HPRM-002: hk-key-*)",
            "tests/native/hle_thread_selftest.c:test_hprm_current_key",
        ],
        "limitation": "measured with no remote plugged in, the only state the runtime has; the answer to an output that cannot be written is not measured",
    },
    "h_HprmLatch": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-HPRM-002: hk-peek-latch-*, hk-read-latch-*)",
            "tests/native/hle_thread_selftest.c:test_hprm_latches",
        ],
        "limitation": "measured with no remote plugged in, the only state the runtime has; the answer to an output that cannot be written is not measured",
    },
    "h_PowerGetPllClockFrequencyInt": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-POWER-001: pll-clock-int)",
            "tests/native/hle_thread_selftest.c:test_td24b_cheap_hle_batch",
        ],
        "limitation": "the power-on 222 MHz is measured; after a Set call the getter reports the retained request verbatim, which is the project's model (the oracle makes no Set call)",
    },
    "h_PowerGetCpuClockFrequencyInt": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-POWER-001: cpu-clock-int, cpu-clock-alias, cpu-clock-int-repeat)",
            "docs/HARDWARE_ORACLE.md (PSP-SYSTEM-001: model-profile)",
            "tests/native/hle_thread_selftest.c:test_power_identity_getters_measured",
            "tests/native/hle_thread_selftest.c:test_td24b_cheap_hle_batch",
        ],
        "limitation": "the power-on 222 MHz is measured for both registered NIDs; after a Set call the getter reports the retained request verbatim, which is the project's model (the oracle makes no Set call)",
    },
    "h_PowerGetBusClockFrequencyInt": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-POWER-001: bus-clock-int, bus-clock-alias)",
            "tests/native/hle_thread_selftest.c:test_power_identity_getters_measured",
            "tests/native/hle_thread_selftest.c:test_td24b_cheap_hle_batch",
        ],
        "limitation": "the power-on 111 MHz is measured for both registered NIDs; after a Set call the getter reports the retained request verbatim, which is the project's model (the oracle makes no Set call)",
    },
    "h_GeListSync": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-GE-CONTROL-001: ge-list-sync-paused, ge-list-sync-cancelled, ge-list-dequeue-stalled)",
            "docs/HARDWARE_ORACLE.md (PSP-GE-SYNC-001: ge-list-sync-unknown-poll, ge-sync-invalid-mode, ge-list-sync-cancelled-wait, ge-list-sync-stale-wait, ge-list-sync-after-draw-wait)",
            "tests/native/hle_thread_selftest.c:test_ge_break_continue",
            "tests/native/hle_thread_selftest.c:test_ge_blocking_sync_waits_for_stalled_list",
            "tests/native/hle_thread_selftest.c:test_ge_sync_ids_match_psp",
            "pspautotests tests/gpu/ge/intrsuspend and tests/intr/waits.expected",
            "tests/native/hle_thread_selftest.c:test_ge_sync_in_handlers",
            "tests/native/hle_thread_selftest.c:test_ge_wait_refused_with_dispatch_or_interrupts_suspended",
        ],
        "limitation": "the syncType 1 peeks (paused 4, stalled 3, 0x80000100 for an unknown id, a reset-removed list or a list after a sceGeDrawSync(0)), the 0x80000107 for other sync types and the syncType 0 results (0 at once for a completed list, no return for a list a reset removed) are measured (PSP-GE-CONTROL-001, PSP-GE-SYNC-001); the queued peek 1 follows uofw unmeasured; a completed list's peek before any sceGeDrawSync(0) read 0 in one PSP launch and often 0x80000100 in others, and the runtime keeps 0 until a sceGeDrawSync(0). Command-boundary timing is not measured. "
                      "The wait returns 0x80020064 in a finish callback or VBLANK handler and 0x800201A7 on a thread with dispatch or interrupts suspended.",
    },
    "h_GeGetCmd": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/gpu/ge/get.expected (e37443a6, recorded on a PSP): the values set by a list read back; an index below 0 or above 255 answers 0x80000102",
            "tests/native/hle_thread_selftest.c:test_ge_guest_sentinel",
        ],
        "limitation": "commands run by a list read back as whole words, and an index outside 0..255 is refused, as recorded; a command no list has run yet reads as its command byte with data 0, and that and readings while a list runs are not measured",
    },
    "h_GeDrawSync": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-GE-CONTROL-001: ge-draw-sync-paused, ge-draw-sync-cancelled, ge-list-dequeue-stalled)",
            "docs/HARDWARE_ORACLE.md (PSP-GE-SYNC-001: ge-sync-invalid-mode, ge-list-sync-after-draw-wait, ge-draw-sync-after-reset-wait)",
            "tests/native/hle_thread_selftest.c:test_ge_break_continue",
            "tests/native/hle_thread_selftest.c:test_ge_blocking_sync_waits_for_stalled_list",
            "tests/native/hle_thread_selftest.c:test_ge_sync_ids_match_psp",
            "pspautotests tests/gpu/ge/intrsuspend and tests/intr/waits.expected",
            "tests/native/hle_thread_selftest.c:test_ge_sync_in_handlers",
            "tests/native/hle_thread_selftest.c:test_ge_wait_refused_with_dispatch_or_interrupts_suspended",
        ],
        "limitation": "the mode 1 peeks (paused 2, stalled 3, 0 after a reset) and the 0x80000107 for modes 2 and -1 are measured (PSP-GE-CONTROL-001, PSP-GE-SYNC-001); the mode 0 wait frees completed lists' slots, so their peeks read 0x80000100 afterwards (measured); after a reset of a stalled list the PSP's mode 0 returned in some launches and did not return in others, and the runtime returns. "
                      "The wait returns 0x80020064 in a finish callback or VBLANK handler and 0x800201A7 on a thread with dispatch or interrupts suspended.",
    },
    "h_DcacheRangeMaintenance": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-CACHE-001: cache-alias-init, cache-writeback-contrast, cache-inval-contrast)",
            "tests/native/hle_thread_selftest.c:test_dcache_maintenance_notifies_renderer",
        ],
        "limitation": "guest RAM is one coherent array, so the post-maintenance words the cells check are met, but the pre-maintenance contrast words (an uncached read before writeback, a stale cached read before invalidate) are not reproduced; a title that reads stale data through the cached alias is outside this model",
    },
    "h_DelayThread": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-KINDS-001: cost-222-*, cost-333-*) 10 and 500 us",
            "docs/HARDWARE_ORACLE.md (PSP-KERNEL-002: delay-thread-zero)",
            "tests/native/hle_thread_selftest.c:test_delay_zero_probe_semantics",
        ],
        "limitation": "a zero delay returning 0 without yielding to an equal-priority ready thread or dispatching a pending callback is measured; nonzero delays use the requested duration or an opt-in fit (SR_WAIT_TIMING=1, #6101), with wake order unmeasured (#325)",
    },
    "h_DelayThreadCB": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-KERNEL-002: delay-threadcb-zero)",
            "tests/native/hle_thread_selftest.c:test_delay_zero_probe_semantics",
            "tests/native/hle_thread_selftest.c:test_delay_threadcb_zero_bounds_a_self_renotifying_callback",
        ],
        "limitation": "a zero delay returning 0 without yielding and dispatching the pending callback exactly once is measured. Nonzero delays have an opt-in PSP-WAIT-KINDS-001 fit and callbacks while blocked remain unmeasured (#325)",
    },
    "h_ExitGame": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-SMOKE-001: module_start, sceKernelExitGame)",
            "uOFW c82c4ba3 include/loadexec_user.h (sceKernelExitGameWithStatus takes no arguments)",
            "tests/native/hle_thread_selftest.c:test_exit_game_ignores_argument_registers",
        ],
        "limitation": "the call ends the guest process and ignores the argument registers (the PSPSDK signature takes none); the smoke cell shows only that a module reaching it exits, and exit callbacks and the return to the system menu are not modeled",
    },
    "h_WaitThreadEnd": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-THREAD-EXIT-001: ED-R77, ED-R00, ED-RNEG, ED-RERR, ED-X77, ED-X00, ED-XNEG, ED-XERR, ED-D77, ED-D00, ED-DNEG, ED-DERR)",
            "tests/native/hle_thread_selftest.c:test_wait_thread_end_invalid_targets",
            "tests/native/hle_thread_selftest.c:test_wait_thread_end_already_ended",
            "tests/native/hle_thread_selftest.c:test_wait_thread_end_blocking_and_resume",
        ],
        "limitation": "the exit cells join a worker that exits at once with a NULL timeout. Timed joins have an opt-in PSP-WAIT-KINDS-001 fit. Multiple joiners and the remaining-time write are source-selftested only",
    },
    "h_WaitThreadEndCB": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/intr/waits.expected (e37443a6, recorded on a PSP): a bad thread answers 0x80020197 in every context, a running and a never started one 0x800201A7 with interrupts or dispatch disabled and 0x80020064 in an interrupt handler",
            "PSPAutotests tests/threads/scheduling/waittimeouts.expected (e37443a6, recorded on a PSP): WaitThreadEndCB timeouts answer 0x800201A8",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-THREAD-TIME-001: tt-cb-one, tt-cb-two, tt-cb-pending, tt-cb-pending-ended, tt-cb-pending-bad-uid, tt-cb-returns-1, tt-cb-target-ends-inside, tt-cb-timeout-inside, tt-cb-timeout-after, tt-cb-timeout-0, tt-wait-suspend, tt-dispatch-off, tt-interrupts-off)",
            "tests/native/hle_thread_selftest.c:test_psp_measured_wait_thread_end",
            "tests/native/hle_thread_selftest.c:test_can_not_wait_semantics",
            "tests/native/hle_thread_selftest.c:test_wait_thread_end_cb_execution",
        ],
        "limitation": "callbacks, timeouts, a suspended waiter and the refusals are pinned to one run; an ended thread in an interrupt handler is refused by inference, and from which SDK version on the wait type has the bit 0x100 is not measured",
    },
    "h_UmdCheckMedium": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-UMDIO-001: umd-state-before, umd-state-after)",
            "tests/native/hle_thread_selftest.c:test_psp_measured_umd_state_20261024",
        ],
        "limitation": "always reports a medium present (1), as measured with a disc inserted; the runtime serves one ISO, so the no-disc result and disc removal are not modeled",
    },
    "h_UmdDriveStat": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-UMDIO-001: umd-state-before, umd-state-after)",
            "tests/native/hle_thread_selftest.c:test_psp_measured_umd_state_20261024",
        ],
        "limitation": "reports the modeled drive state: 0x32 with the disc inserted, as measured before and after the PSP-UMDIO-001 opens, and 0x12 after sceUmdDeactivate (a 2026-10-24 measurement recorded in the handler source); no-disc and transitional states are not modeled",
    },
    # ---- #341 Route-A batch 12: PSPAutotests 2ed7c9c5 expectations (recorded on a PSP) ----
    "h_CreateEventFlag": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/events/create/create.expected at 2ed7c9c5 (NULL name 0x80020001, attr 0x100/0x122/0x300/0x900/0x1200 refused with 0x80020191, long names cut to 31 bytes, 1024 flags created in a row)",
            "tests/native/hle_thread_selftest.c:test_evf_create_and_refer",
            "tests/native/hle_thread_selftest.c:test_sync_objects_past_the_old_table",
        ],
        "limitation": "the name, attribute, pattern and 1024-flag cells match; the shared semaphore/event-flag/LwMutex table grows with no fixed cap, and the code 0x80020000 it returns when the host cannot allocate more (and names on stderr) is not measured (the PSP's own limit is not measured); the option struct is ignored",
    },
    "h_DeleteEventFlag": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/events/delete/delete.expected at 2ed7c9c5 (NULL, invalid and deleted ids 0x8002019A; a blocked waiter leaves with 0x800201B5)",
            "tests/native/hle_thread_selftest.c:test_evf_typed_uids_and_delete",
        ],
        "limitation": "unknown-id and waiter-release cells match; the outBits written to a waiter at deletion follow the measured Cancel rule, and a nonzero pattern at deletion is not measured",
    },
    "h_DeleteMsgPipe": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/msgpipe/delete.expected at 2ed7c9c5 (NULL, invalid and deleted ids 0x8002019E; blocked receivers and senders leave with 0x800201B5)",
            "tests/native/hle_thread_selftest.c:test_msgpipe_delete_unknown_ids",
            "tests/native/hle_thread_selftest.c:test_msgpipe_callback_and_delete",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: words-recv*, words-send*, cb-recv*-delete, cb-send*-delete)",
            "tests/native/hle_thread_selftest.c:test_timeout_word_after_every_end",
            "tests/native/hle_thread_selftest.c:test_wait_while_callbacks_run",
        ],
        "limitation": "the release of blocked receivers and senders and their time left are PSP-WAIT-ORDER-001's; interrupt-context precedence is not established",
    },
    "h_GetBlockHeadAddr": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/sysmem/partition.expected at 2ed7c9c5 (Get deleted, NULL and invalid all 00000000)",
            "tests/native/hle_thread_selftest.c:test_partition_unknown_block_codes",
            "tests/native/hle_thread_selftest.c:test_td28_partition_free_reuse",
        ],
        "limitation": "returns a live block's base and 0 for a freed, zero or unknown UID, as recorded; block placement itself follows the runtime allocator, whose Low, High, LowAligned and HighAligned placement in the user partition follows the PSP-3000 measurements PSP-KERNEL-PARTITION-001, -002 and -003 (fragmented free memory included); LowAligned's 256-byte minimum and where an alignment of 0x1000000 places a block are inferred, not measured (sceKernelAllocPartitionMemory stays unreviewed)",
    },
    "h_FreePartitionMemory": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/sysmem/partition.expected at 2ed7c9c5 (Free deleted, NULL and invalid all 0x800200CB)",
            "tests/native/hle_thread_selftest.c:test_partition_unknown_block_codes",
            "tests/native/hle_thread_selftest.c:test_td28_partition_free_reuse",
        ],
        "limitation": "a live block is freed once and coalesced, and a freed, zero or unknown UID returns 0x800200CB as recorded; freeing during a reschedule and the kernel's per-block header accounting are not modeled",
    },
    "h_TotalMemSize": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_partition_spans_the_whole_user_partition",
            "uOFW c82c4ba3 src/kd/sysmem/partition.c, sceKernelTotalMemSize",
        ],
        "limitation": "reports partition 2 for the runtime layout, including allocated space",
    },
    "h_TotalFreeMemSize": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/sysmem/freesize.expected (49ed32cd5890d3817d18d253fa7ea95b7faa8279, recorded on a PSP): eight 0x8000-byte Low blocks lower the total by exactly 262144, a freed one raises it by its size, and freeing them all restores it",
            "docs/HARDWARE_ORACLE.md (PSP-SAFE-SCALAR-001: tls-brackets, tls-create-normal, tls-create-high, tls-cleanup: two 0x100 blocks cost 0x200, a pool of four 0x100-byte blocks 0x400, and the total ends where it began)",
            "tests/native/hle_thread_selftest.c:test_free_sizes_follow_live_blocks",
            "tests/native/hle_thread_selftest.c:test_memory_blocks_past_256_live",
        ],
        "limitation": "the changes a block or a pool makes are reproduced; the absolute value at boot is not measured, free ranges inside the thread stack arena are not counted, and in a partition based below the runtime stacks neither are High blocks (#2640, #341)",
    },
    "h_MaxFreeMemSize": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-MODULE-START-001: after the module_start thread's 0x40000-byte stack is freed, sceKernelMaxFreeMemSize does not change, because the stack of the thread module_start created sits directly below the freed range)",
            "tests/native/hle_thread_selftest.c:test_largest_free_size_is_given",
            "tests/native/hle_thread_selftest.c:test_low_block_takes_a_gap_above_a_live_high_block",
            "tests/native/hle_thread_selftest.c:test_random_blocks_and_largest_free_size",
            "tests/native/hle_thread_selftest.c:test_gaps_keep_to_the_partition",
            "tests/native/hle_thread_selftest.c:test_partition_ends_at_lowest_live_stack",
            "tests/native/hle_thread_selftest.c:test_max_free_unchanged_after_top_stack_deleted",
            "tests/native/hle_thread_selftest.c:test_partition_spans_the_whole_user_partition",
            "PSPAutotests tests/sysmem/freesize.expected (49ed32cd5890d3817d18d253fa7ea95b7faa8279, recorded on a PSP): live Low blocks lower the value by exactly their size, a smaller freed block leaves it alone, and a block of the value allocates while one 0x100 larger does not",
            "tests/native/hle_thread_selftest.c:test_free_sizes_follow_live_blocks",
        ],
        "limitation": "the result is the largest of the span below the lowest live High block or thread stack, the biggest freed block and the biggest gap above that High block or stack, in whole 256-byte slots; the recorded changes are reproduced, and the absolute value at boot is not measured (#341)",
    },
    "h_GeSetCallback": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-NULLCODE-001: sceGeSetCallback with a {NULL, NULL} struct returned ID 1 and queued no handler)",
            "uOFW src/kd/ge/ge.c (f7b0623168842f02cddbdbf9437ac0c2380c51c8, MIT): with all 16 IDs set, sceGeSetCallback returns 0x80000022 and registers nothing",
            "tests/native/hle_thread_selftest.c:test_ge_guest_sentinel",
            "tests/native/hle_thread_selftest.c:test_ge_set_callback_full_table_refuses",
            "tests/native/hle_thread_selftest.c:test_ge_subintr",
        ],
        "limitation": "registration with null handlers returning an ID is captured on the PSP-3000 (the P1/P2 envelope is CAPTURED, not acceptance-eligible); the PSP returned 1 for the first registration it saw while this runtime hands out the lowest free ID from 0, the table size (16 here) is not measured, a full table returns 0x80000022 following uOFW and recorded by no PSP cell, and a struct that is not readable returns the illegal-address code unmeasured (#341)",
    },
    "h_GeUnsetCallback": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-NULLCODE-001: sceGeUnsetCallback of the ID that sceGeSetCallback returned gave 0)",
            "uOFW src/kd/ge/ge.c (f7b0623168842f02cddbdbf9437ac0c2380c51c8, MIT): an ID below 0 or at 16 or above is refused with 0x80000100 before the table is touched",
            "tests/native/hle_thread_selftest.c:test_ge_guest_sentinel",
            "tests/native/hle_thread_selftest.c:test_ge_unset_callback_refuses_out_of_range_ids",
            "tests/native/hle_thread_selftest.c:test_ge_subintr",
        ],
        "limitation": "unsetting a registered ID returning 0 is captured on the PSP-3000 (CAPTURED, not acceptance-eligible); an ID outside the 16-entry table is refused with 0x80000100 and an unregistered ID inside it returns 0, both following uOFW and recorded by no PSP cell (#341)",
    },
    "h_LockLwMutex": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (Kernel-object semantics, PSP-B1-01 and PSP-B2-01 LwMutex cells: an owner's unlock hands ownership directly to the waiter; a self-held non-recursive timed Lock fails immediately with 0x800201CF)",
            "PSPAutotests tests/intr/waits.expected (e37443a6, recorded on a PSP): 0x800201A7 with interrupts or dispatch disabled and 0x80020064 in an interrupt handler, for a bad count and a free mutex",
            "tests/native/hle_thread_selftest.c:test_lwmutex_hardware_codes",
            "tests/native/hle_thread_selftest.c:test_b23_second_round",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: order-lwmutex-*, words-lwmutex)",
            "tests/native/hle_thread_selftest.c:test_wait_order_by_kind",
            "tests/native/hle_thread_selftest.c:test_timeout_word_after_every_end",
        ],
        "limitation": "uncontended and recursive acquisition, blocking until the owner's hand-off, the self-held non-recursive refusal and the timeout code follow the recorded cells; invalid workareas, a count of 0 or below, and an unwritable timeout pointer are not measured (#341)",
    },
    "h_LockLwMutexCB": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/lwmutex/callbacks.expected (e37443a6, recorded on a PSP): a pending callback runs before the lock blocks; the lock then answers 0 after a release, 0x800201B5 after a delete and 0x800201A8 with 0 left after a timeout",
            "PSPAutotests tests/threads/scheduling/waittimeouts.expected (e37443a6, recorded on a PSP): LockLwMutexCB timeouts of 0 to 1000 us answer 0x800201A8",
            "PSPAutotests tests/intr/waits.expected (e37443a6, recorded on a PSP): as sceKernelLockLwMutex",
            "tests/native/hle_thread_selftest.c:test_lock_lwmutex_cb_runs_callbacks",
            "tests/native/hle_thread_selftest.c:test_lock_lwmutex_cb_overflow_after_callback",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: words-lwmutex, cb-lwmutex-*)",
            "tests/native/hle_thread_selftest.c:test_timeout_word_after_every_end",
            "tests/native/hle_thread_selftest.c:test_wait_while_callbacks_run",
        ],
        "limitation": "the tests pin the callback before the block, the hand-off after an unlock and the recursion refusal after a callback took a level; the recorded uncontended lock leaves a pending callback pending, and that cell and the timeout durations have no test here; both NIDs share this handler and only sceKernelLockLwMutexCB is recorded",
    },
    "h_CpuSuspendIntr": {
        "status": "partial",
        "evidence": [
            "docs/ARCHITECTURE.md#clocks (PSP-DISPLAY-001 display-mask-vcount and sceKernelCpuSuspendIntr: VCOUNT and VBLANK delivery stop while masked, system time and the display controller keep running)",
            "PSPAutotests tests/intr/suspended.expected (the saved-state token: 1 from an enabled CPU, 0 when already suspended)",
            "tests/native/hle_thread_selftest.c:test_interrupt_nid_semantics",
            "tests/native/hle_thread_selftest.c:test_vcount_freezes_while_cpu_interrupts_are_masked",
        ],
        "limitation": "the returned token (1 enabled, 0 nested) and the masked-window VCOUNT/VBLANK freeze are measured; nesting beyond two levels, a suspend taken from an interrupt or callback context, and any thread switch while masked are not measured (#341)",
    },
    "h_CpuResumeIntr": {
        "status": "partial",
        "evidence": [
            "docs/ARCHITECTURE.md#clocks (PSP-DISPLAY-001 display-mask-vcount: a mask crossing no source period credits +0 VCOUNT on resume, one or more credit +1)",
            "tests/native/hle_thread_selftest.c:test_interrupt_nid_semantics",
            "tests/native/hle_thread_selftest.c:test_vcount_credits_one_deferred_period_on_resume",
        ],
        "limitation": "the one coalesced VBLANK delivery and the +0/+1 VCOUNT credit on resume are measured; a token other than 0 or 1 is treated as keeping interrupts suspended, which no PSP cell records, and resume from an interrupt handler is not measured (#341)",
    },
    "h_CpuResumeIntrWithSync": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_interrupt_nid_semantics",
        ],
        "limitation": "an alias of sceKernelCpuResumeIntr with no PSP measurement of its own; the memory synchronisation the name implies is not modelled and the Resume limitations apply (#341)",
    },
    "h_CpuIsIntrSuspended": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/intr/suspended.expected (0 -> 1, 1 -> 0, 2 -> 0, 0xDEADBEEF -> 0, identical with interrupts enabled and suspended)",
            "tests/native/hle_thread_selftest.c:test_is_cpu_intr_suspended_is_token_predicate",
        ],
        "limitation": "a pure predicate that returns 1 only for token 0; the four measured tokens match and every other token value is inferred from them (#341)",
    },
    "h_DisplayGetAccumulatedHcount": {
        "status": "partial",
        "evidence": [
            "docs/ARCHITECTURE.md#clocks (PSP-DISPLAY-001 sceDisplayGetAccumulatedHcount: +69 scanlines over 4 ms and +857 over 50 ms through every interrupt mask, 286 lines per period)",
            "tests/native/hle_thread_selftest.c:test_display_clock_reads_are_observational",
        ],
        "limitation": "the counter advances at the measured 286 lines per display period through a CPU interrupt mask; its absolute value after boot and its wrap width are not measured, and the runtime derives the phase from the 60000/1001 model rather than the device's measured 16,682,850 ns period (#341)",
    },
    "h_DisplayGetVcount": {
        "status": "partial",
        "evidence": [
            "docs/ARCHITECTURE.md#clocks (PSP-DISPLAY-001 display-mask-vcount: VCOUNT stops under CpuSuspendIntr and credits +0 or +1 on resume)",
            "tests/native/hle_thread_selftest.c:test_vcount_freezes_while_cpu_interrupts_are_masked",
            "tests/native/hle_thread_selftest.c:test_vcount_credits_one_deferred_period_on_resume",
            "tests/native/hle_thread_selftest.c:test_vcount_tracks_elapsed_source_periods",
        ],
        "limitation": "the masked-window freeze and the resume credit are measured; the value is the count last updated at a service point, so a VBLANK edge already passed but not yet delivered can be missing, which a live register read would not show (#341)",
    },
    "h_DisplayGetCurrentHcount": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/display/hcount.expected (e37443a6, recorded on a PSP): 286 lines a frame on average, a lowest reading of 1 and at most 14 inside the vblank",
            "tests/native/hle_thread_selftest.c:test_display_clock_reads_are_observational",
            "tests/native/hle_thread_selftest.c:test_display_queries_do_not_progress_display",
        ],
        "limitation": "counts 0 to 285 from the scheduler's 286-line frame where the recording's lowest reading is 1; PSP-DISPLAY-004 lists the call but publishes no line value, so the line at a given moment is not measured by this project",
    },
    "h_SetVTimerHandler": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/vtimers/sethandler.expected at 2ed7c9c5 (store of schedule, handler and common; uid 0 0x800201BF; unknown uid 0x800201BE)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-TIMER-ORDER-001: timer-order-vtimer-handler, timer-order-vtimer-event)",
            "tests/native/hle_thread_selftest.c:test_vtimer_handler_registration_and_errors",
            "tests/native/hle_thread_selftest.c:test_vtimer_handler_runs_at_its_schedule_and_reschedules",
        ],
        "limitation": "registration, the error codes, the handler arguments and the reschedule rule follow the recorded cells; a NULL time pointer is not measured (the PSP crashes) and stops the run by name, as does a Set from inside the timer's own handler (#341)",
    },
    "h_SetVTimerHandlerWide": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/vtimers/sethandler.expected at 2ed7c9c5 (the Wide form takes the time as a 64-bit value and behaves like SetVTimerHandler)",
            "tests/native/hle_thread_selftest.c:test_vtimer_handler_registration_and_errors",
            "tests/native/hle_thread_selftest.c:test_vtimer_handler_runs_at_its_schedule_and_reschedules",
        ],
        "limitation": "the 64-bit argument placement (a2/a3, handler and common from the stack) follows the public signature and the shared registration cells; the Wide form has no hardware cell of its own, and a Set from inside the timer's own handler stops the run by name (#341)",
    },
    "h_CancelVTimerHandler": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/vtimers/cancelhandler.expected at 2ed7c9c5 (clears the handler, keeps schedule and common, repeatable; from inside the timer's own handler 0x800201BF for that timer and 0x800201BE for uid 0)",
            "tests/native/hle_thread_selftest.c:test_vtimer_handler_registration_and_errors",
            "tests/native/hle_thread_selftest.c:test_vtimer_handler_catches_up_and_refuses_cancel_inside",
        ],
        "limitation": "the recorded cells match; error precedence for a cancel from inside a handler on another timer beyond the recorded uid cases is not measured (#341)",
    },
    "h_AllocPartitionMemory": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/sysmem/partition.expected at 2ed7c9c5 (partitions 1, 3 and 4 0x800200D6, other numbers 0x800200D2, type past 4 0x800200D8)",
            "docs/HARDWARE_ORACLE.md (PSP-KERNEL-SEM-001: vmem-alloc-free and vmem-alloc-held, a partition-5 Low block at 0x08400000 and a partition-2 Addr block there 0x800200D9)",
            "tests/native/hle_thread_selftest.c:test_partition_unknown_block_codes",
            "tests/native/hle_thread_selftest.c:test_td23_guest_pointer_validation",
            "tests/native/hle_thread_selftest.c:test_td28_partition_free_reuse",
            "tests/native/hle_thread_selftest.c:test_memory_blocks_past_256_live",
        ],
        "limitation": "partition and type refusals, the volatile-partition cells and the unplaceable-Addr code match the recorded cells; where a PSP places a partition-6 block is unmeasured, partitions 2 and 6 accept a NULL name that the PSP refuses (existing callers rely on it), and blocks are placed from a bump heap rather than the kernel's allocator (#341); past the runtime's 4096 live blocks a request stops by name, the PSP's own limit not being measured (#4614)",
    },
    "h_CtrlReadBuffer": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-KERNEL-SEM-001: ctrl-empty-read, ctrl-short-read, ctrl-short-read-next consumption; a read right after a read waits for the next sample)",
            "PSPAutotests tests/ctrl/sampling and tests/ctrl/vblank at f573fe8c (a read right after a read answers 1)",
            "tests/native/hle_thread_selftest.c:test_ctrl_read_buffer_contract",
            "tests/native/hle_thread_selftest.c:test_ctrl_sampling_contract",
        ],
        "limitation": "consumption of every unread sample, the newest-sample window and the one-sample wait match the recorded cells; samples are latched once per VBLANK whatever the sampling cycle, and digital mode does not centre the stick in the delivered data (#1390, #341)",
    },
    "h_CtrlPeekBufferPositive": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-KERNEL-SEM-001: ctrl-peek-count, a peek of 64, 3 and 1 right after a read returns 64, 3 and 1)",
            "PSPAutotests tests/ctrl/sampling and tests/ctrl/vblank at f573fe8c (a peek never blocks, also inside a VBLANK handler)",
            "tests/native/hle_thread_selftest.c:test_ctrl_read_buffer_contract",
            "tests/native/hle_thread_selftest.c:test_ctrl_sampling_contract",
        ],
        "limitation": "the peek counts and non-consumption match the recorded cells; sample timestamps beyond the recorded counts and the stick bytes in digital mode are not measured (#1390, #341)",
    },
    "h_CtrlReadBufferNegative": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_ctrl_read_buffer_contract",
        ],
        "limitation": "the positive read contract with the button word inverted, from the public pspctrl.h description; no hardware cell measures the negative variants, and the positive-read limitations apply (#341)",
    },
    "h_CtrlPeekBufferNegative": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_ctrl_read_buffer_contract",
        ],
        "limitation": "the positive peek contract with the button word inverted, from the public pspctrl.h description; no hardware cell measures the negative variants, and the positive-peek limitations apply (#341)",
    },
    # sceVideocodec and sceMpegbase: the Media Engine video boundary under a disc mpeg.prx (#286).
    "h_VideocodecOpen": {
        "status": "partial",
        "evidence": [
            "tests/native/videocodec_selftest.c:test_context_words",
            "tests/native/videocodec_selftest.c:test_reopen_after_release",
            "tests/native/hle_thread_selftest.c:test_codec_setup_words",
        ],
        "limitation": "words synthetic, from a W-LLE-1 read that agrees with the PSP-VCODEC-001 capture (zeroed context): type 0 writes +0 = 0x05100601, +8 = 1 and +24 = 0x8344 and returns 0; type 1 writes +0, +8 = 0x80000000 and +24 = 0x264C and returns 0x80628001, and retains the setup context. Type 1 decode, version, SEI and reopen are unmeasured. Other types are refused. A type 0 context the runtime already holds opens again and returns 0 (#2885): JPCSP-derived, not PSP-measured (jpcsp/jpcsp 00ac4d6daedd89c0492093ae83fb0d3d819af414, sceVideocodec.sceVideocodecOpen), logged once per run; the host decoder and picture state go while the ME memory and band buffers stay, a project rule no PSP cell measures",
    },
    "h_VideocodecInit": {
        "status": "partial",
        "evidence": [
            "tests/native/videocodec_selftest.c:test_context_words",
        ],
        "limitation": "PSP-VCODEC-001 boot 414 (captured only) clears +8 and writes +12 from +20, adding eight for type 1. No type 1 picture was decoded",
    },
    "h_VideocodecGetEDRAM": {
        "status": "partial",
        "evidence": [
            "tests/native/videocodec_selftest.c:test_context_words",
        ],
        "limitation": "writes +92 = the raw ME address and +20 = it aligned to 64 bytes, the rule synthetic, from a W-LLE-1 read that agrees with the PSP-VCODEC-001 capture (type 0); allocates ((+24) + 63) | 0x3F bytes of a host 2 MiB ME RAM model, low-first, first 0x10000 reserved, so the addresses themselves differ from the PSP's",
    },
    "h_VideocodecReleaseEDRAM": {
        "status": "partial",
        "evidence": [
            "tests/native/videocodec_selftest.c:test_teardown",
        ],
        "limitation": "clears +20 and +92 and leaves +12, the rule synthetic, from a W-LLE-1 read that agrees with the PSP-VCODEC-001 capture (type 0), and frees the host ME RAM allocation",
    },
    "h_VideocodecSetMemory": {
        "status": "partial",
        "evidence": [
            "tests/native/videocodec_selftest.c:test_context_words",
        ],
        "limitation": "accepts the call and writes nothing; no context word changed in that read either (synthetic, from a W-LLE-1 read that agrees with the PSP-VCODEC-001 capture; type 0, zeroed +64..+76); the meaning of words +64..+76 is not modelled",
    },
    "h_VideocodecStop": {
        "status": "partial",
        "evidence": [
            "tests/native/videocodec_selftest.c:test_teardown",
        ],
        "limitation": "before decode, boot 414 captured 0x806201FE for type 0 and 0 for type 1. After decode, dropping the host decoder is synthetic (JPCSP). Draining pictures is unmeasured",
    },
    "h_VideocodecDelete": {
        "status": "partial",
        "evidence": [
            "tests/native/videocodec_selftest.c:test_teardown",
        ],
        "limitation": "synthetic context words from JPCSP pending W-LLE-1; frees the decoder and ME memory and closes the context; returns at once (JPCSP notes about 40 ms on a PSP)",
    },
    "h_VideocodecDecode": {
        "status": "partial",
        "evidence": [
            "tests/native/videocodec_selftest.c:test_decode",
        ],
        "limitation": "synthetic context words from JPCSP pending W-LLE-1; type 0 (AVC) only; synchronous host H.264 decode; reads the access unit and writes the ME info blocks through JPCSP's ME memory view (ME RAM, else guest memory); writes the picture into its ME band buffers in JPCSP's band layout; buffer2, YUV struct, ME info blocks, buffer3 and SEI words are JPCSP's; a decoded size that is not whole macroblocks (a cropped 480 x 270, for example) is refused; fails closed without an H.264 backend",
    },
    "h_MpegBaseCscInit": {
        "status": "partial",
        "evidence": [
            "tests/native/videocodec_selftest.c:test_csc",
        ],
        "limitation": "synthetic context words from JPCSP pending W-LLE-1; records the default row width only; the coefficient table the PSP writes is not reproduced (conversion is the measured sr_h264_psp_rgb)",
    },
    "h_MpegBaseCscAvc": {
        "status": "partial",
        "evidence": [
            "tests/native/videocodec_selftest.c:test_csc",
        ],
        "limitation": "synthetic context words from JPCSP pending W-LLE-1; reads the eight bands through JPCSP's ME memory view (ME RAM, else guest memory) in JPCSP's band layout and converts the struct's whole picture, up to 720 x 576; band addresses are converted as given, so a zeroed struct converts ME RAM from offset 0 (the ME memory view) and returns 0, and a picture never decoded is no longer refused; 16-bit pixel modes and alpha follow sceMpegAvcCsc and are not measured",
    },
    "h_MpegBasePESpacketCopy": {
        "status": "partial",
        "evidence": [
            "tests/native/videocodec_selftest.c:test_packet_copy",
        ],
        "limitation": "synthetic context words from JPCSP pending W-LLE-1; checks the whole packet list (sources, destinations, lengths, cycles) before copying; destinations go through JPCSP's ME memory view (ME RAM, else guest memory); refusal codes other than the zero-length one are project-chosen",
    },
    "h_Mpegbase_0530BE4E": {
        "status": "partial",
        "evidence": [
            "tests/native/videocodec_selftest.c:test_csc",
        ],
        "limitation": "synthetic context words from JPCSP pending W-LLE-1; mode mapping 0=8888, 1=5650, 2=5551, 3=4444 from JPCSP; unknown modes return -1",
    },
    "h_VideocodecGetVersion": {
        "status": "partial",
        "evidence": [
            "tests/native/videocodec_selftest.c:test_version_sei",
        ],
        "limitation": "synthetic context word from JPCSP pending W-LLE-1 (JPCSP cites its own JpcspTrace record); writes context +4 = 0x78 and returns 0; codec type 0 only",
    },
    "h_VideocodecGetSEI": {
        "status": "partial",
        "evidence": [
            "tests/native/videocodec_selftest.c:test_version_sei",
        ],
        "limitation": "synthetic word from JPCSP pending W-LLE-1; clears word +28 of the SEI block named by context +80 and nothing else; a context without a writable SEI block is refused",
    },
    "h_MpegBaseCscAvcRange": {
        "status": "partial",
        "evidence": [
            "tests/native/videocodec_selftest.c:test_copy_range",
        ],
        "limitation": "synthetic layout from JPCSP pending W-LLE-1; the range words are 16-pixel units and the rectangle's top-left lands at the destination, as JPCSP writes it; otherwise the CscAvc limitations apply",
    },
    "h_MpegBaseYCrCbCopy": {
        "status": "partial",
        "evidence": [
            "tests/native/videocodec_selftest.c:test_copy_range",
        ],
        "limitation": "synthetic band split from JPCSP pending W-LLE-1; flags bit 0 copies bands 0, 1, 4 and 5 and bit 1 bands 2, 3, 6 and 7 from the source buffers (ME memory view) into the guest buffers, byte for byte; other bits are refused; the byte counts are the decoder's band sizes, not JPCSP's handler counts (16-pixel units; buffer 5 given band 1's count and buffer 6 band 4's); every span is checked before the first byte moves",
    },
    # sceAudiocodec: the Media Engine audio half under a disc mpeg.prx (#286), in hle_videocodec.c.
    "h_AudiocodecCheckNeedMem": {
        "status": "partial",
        "evidence": [
            "tests/native/videocodec_selftest.c:test_audiocodec",
            "tests/native/hle_thread_selftest.c:test_codec_setup_words",
        ],
        "limitation": "PSP-VCODEC-001 boot 414 (captured only) gives +16 = 0x3de0 for 0x1001 and 0x3b68 for 0x1002. Later calls for both are refused. For 0x1000 the three recorded halfwords at +40 are 0x5C28, 0x5C5C and 0. Other values and codecs are refused",
    },
    "h_AudiocodecGetEDRAM": {
        "status": "partial",
        "evidence": [
            "tests/native/videocodec_selftest.c:test_audiocodec",
        ],
        "limitation": "codec 0x1000 only; allocates ((+16) + 0x3F) | 0x3F bytes of the host ME RAM model, owned by the work area, as uofw sizes it; a work area whose +104 still names its allocation is refused with 0x807F0003 (uofw allocates again and orphans the first; the refusal is synthetic pending W-LLE-1); one whose +104 no longer names it (recycled without a release) gets a new allocation and the stale one is freed; the addresses are not PSP-measured",
    },
    "h_AudiocodecReleaseEDRAM": {
        "status": "partial",
        "evidence": [
            "tests/native/videocodec_selftest.c:test_audiocodec",
        ],
        "limitation": "frees only the host ME RAM allocation the work area owns: a +104 naming any other allocation (another work area's, a video context's) is refused with 0x807F0004 and nothing is freed; clears +104 and +12 and drops the host decoder as JPCSP does",
    },
    "h_AudiocodecInit": {
        "status": "partial",
        "evidence": [
            "tests/native/videocodec_selftest.c:test_audiocodec",
        ],
        "limitation": "codec 0x1000 only; as in uofw, any work area may name the EDRAM at +12 (a disc mpeg.prx initialises a work area other than the one it allocated with); refuses a +12 that is not an EDRAM sceAudiocodecGetEDRAM published, or a +16 larger than it (project-chosen code 0x807F00FF, synthetic pending W-LLE-1)",
    },
    "h_AudiocodecDecode": {
        "status": "partial",
        "evidence": [
            "tests/native/videocodec_selftest.c:test_audiocodec",
        ],
        "limitation": "codec 0x1000 only, PSMF frames with the 0x0FD0 header only; mono or stereo input into one stereo 16-bit block of 2048 samples (JPCSP's sceAudiocodecInit output; a mono frame is duplicated); uofw's +56/+72 size rule is written at +36 and does not choose the layout; synchronous decode; the +28 and +36 words and the refusal code are synthetic pending W-LLE-1",
    },
    # #341 graduations (2026-11-06): handlers that already reproduce every pspautotests cell the
    # runtime can replay. Cells are from the pinned pspautotests clone at 70e7239 unless an entry
    # names f573fe8c.
    "h_RegisterSubIntr": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/intr/registersub.expected at f573fe8c (the code for every line and every VBLANK sub-interrupt -2 to 69; a NULL handler answers 0 and registers nothing; a held number answers FOUND_HANDLER and keeps the first handler)",
            "docs/HARDWARE_ORACLE.md (PSP-KERNEL-SEM-001: VBLANK sub-interrupt handlers run in number order with their own (no, arg), #1287)",
            "tests/native/hle_thread_selftest.c:test_vblank_subintr_measured_codes",
            "PPSSPP 22ceb12c0afa96a801a48feb4f9f69bcbb986d19 Core/HLE/sceGe.cpp GeIntrHandler::run and sceGeSetCallback, sceKernelInterrupt.cpp sceKernelRegisterSubIntrHandler",
            "tests/native/hle_thread_selftest.c:test_ge_subintr",
        ],
        "limitation": "On GE line 25 only registration and release of slot 0 are recorded. Slots 0 to 15 share SIGNAL and FINISH handlers in pairs. Direct delivery is PPSSPP-derived, not PSP-measured. Slots 16 to 31 and changes during interrupt service or pending GE work stop by name. Order against other interrupts needs a PSP (#2807).",
    },
    "h_ReleaseSubIntr": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/intr/releasesub.expected and enablesub.expected at f573fe8c (the code for every line and VBLANK sub-interrupt -2 to 69; NOTFOUND_HANDLER for a number never registered, released or NULL-registered; Release clears the enable state)",
            "PSPAutotests tests/intr/releaseself.expected at 774dfddc467ae0cbb7d3d8b22fc271f74135cd38 (a handler that releases itself or a later number inside the interrupt: 0, and the released one does not run again, in that VBLANK either)",
            "tests/native/hle_thread_selftest.c:test_vblank_subintr_measured_codes",
            "tests/native/hle_thread_selftest.c:test_vblank_subintr_changed_inside_the_interrupt",
            "PPSSPP 22ceb12c0afa96a801a48feb4f9f69bcbb986d19 Core/HLE/sceGe.cpp sceGeUnsetCallback and sceKernelInterrupt.cpp sceKernelReleaseSubIntrHandler",
            "tests/native/hle_thread_selftest.c:test_ge_subintr",
        ],
        "limitation": "On GE line 25 release clears one handler and keeps the callback ID. The same limits as registration apply (#2807).",
    },
    "h_EnableSubIntr": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/intr/enablesub.expected at f573fe8c (0 for a registered number, a second time and a number with no handler; Enable before Register delivers once the handler is registered; an invalid line or sub-interrupt answers ILLEGAL_INTRCODE)",
            "PSPAutotests tests/intr/disablepending.expected at 774dfddc467ae0cbb7d3d8b22fc271f74135cd38 (a handler that enables a later number inside the interrupt: 0, and that one runs in the same VBLANK)",
            "tests/native/hle_thread_selftest.c:test_vblank_subintr_measured_codes",
            "tests/native/hle_thread_selftest.c:test_vblank_subintr_changed_inside_the_interrupt",
        ],
        "limitation": "VBLANK (line 30) sub-interrupts follow the recorded cells; lines other than 30 that the cells do not record stop the run by name (#341)",
    },
    "h_DisableSubIntr": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/intr/enablesub.expected at f573fe8c (Disable answers as Enable does; a disabled handler is not delivered)",
            "PSPAutotests tests/intr/disablepending.expected at 774dfddc467ae0cbb7d3d8b22fc271f74135cd38 (a handler that disables a later number inside the interrupt: 0, and that one does not run in the same VBLANK)",
            "tests/native/hle_thread_selftest.c:test_vblank_subintr_measured_codes",
            "tests/native/hle_thread_selftest.c:test_vblank_subintr_changed_inside_the_interrupt",
            "tests/native/hle_thread_selftest.c:test_td24b_cheap_hle_batch",
        ],
        "limitation": "as sceKernelEnableSubIntr",
    },
    "h_CheckCallback": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/callbacks/check.expected (0 with none pending; 1 with one or two pending, run in slot order; 0 from a thread whose callbacks are not pending)",
            "tests/native/hle_thread_selftest.c:test_callback_check_pump_services_pending_in_slot_order",
        ],
        "limitation": "the result and the slot-order dispatch follow the recorded cells; a check inside one of the thread's own callbacks returns 0x80020064 and runs nothing (pspautotests tests/threads/callbacks/nested, issue #5681); callback-aware waits inside a callback and a check from interrupt context are not reviewed here (#341)",
    },
    "h_ReferLwMutexStatus": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/lwmutex/refer.expected (size 64, name, attr, uid, workarea, count and lock thread; input size 0 is left alone, any other size reads back 0x40; 0x800201CA after delete)",
            "tests/native/hle_thread_selftest.c:test_td24d_hle_batch",
        ],
        "limitation": "the recorded fields, sizes and deleted-workarea code are reproduced; a NULL or unmapped workarea or info pointer is not measured (#341)",
    },
    "h_ReferLwMutexStatusByID": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/lwmutex/refer.expected (the sceKernelReferLwMutexStatusByID block: the same fields and sizes as by workarea)",
            "tests/native/hle_thread_selftest.c:test_td24d_hle_batch",
        ],
        "limitation": "as sceKernelReferLwMutexStatus; an unmapped info pointer is not measured (#341)",
    },
    "h_ChangeThreadPriority": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/threads/change.expected (unknown and deleted ids 0x80020198; created and finished threads 0x800201a2; priorities outside 0x08-0x77 0x80020193 with the priority unchanged; priority 0 takes the caller's)",
            "tests/native/hle_thread_selftest.c:test_change_thread_priority_contract",
        ],
        "limitation": "user-mode priorities and the recorded thread states are reproduced; kernel-mode priorities and the ready-queue position a non-current target takes are not measured (#341)",
    },
    "h_ChangeCurrentThreadAttr": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/threads/change.expected (the sceKernelChangeCurrentThreadAttr blocks)",
            "tests/native/hle_thread_selftest.c:test_change_current_thread_attr",
        ],
        "limitation": "the accepted and refused attribute bits follow the recorded cells; a call from interrupt context is not measured (#341)",
    },
    "h_TerminateThread": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/threads/terminate.expected (unknown and deleted ids 0x80020198; 0 and the current thread 0x80020197; created and finished threads 0x800201a2; ready, suspended and waiting threads 0; a thread waiting for the end wakes with 0x800201ac)",
            "tests/native/hle_thread_selftest.c:test_issue339_terminate_waiting_thread",
        ],
        "limitation": "the recorded thread states and the waiter's wake code are reproduced; terminating a thread that holds a mutex or is blocked inside an HLE I/O wait is not measured (#341); from an interrupt handler the call answers ILLEGAL_CONTEXT for a compiled SDK version of 3.08 or later and, for an earlier one, stops a thread the handler did not interrupt (PPSSPP-derived, not PSP-measured); the interrupted thread itself stops by name",
    },
    "h_TerminateDeleteThread": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/threads/terminate.expected (sceKernelTerminateDeleteThread: created, ready, finished, suspended and waiting threads 0; 0 and the current thread 0x80020197; the id answers 0x80020198 afterwards)",
            "tests/native/hle_thread_selftest.c:test_issue339_terminate_waiting_thread",
        ],
        "limitation": "as sceKernelTerminateThread, except that from an interrupt handler a thread the handler did not interrupt is stopped and deleted whatever the SDK version (PPSSPP-derived, not PSP-measured), and the call stops by name with SDK 3.08 or later and dispatch disabled; the release of the thread's stack partition is not observed by any cell (#341)",
    },
    "h_GetThreadStackFreeSize": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/threads/stackfree.expected (0xea0 free on an unused 0x1000 stack and after 1 KiB of 0xFF, 0xaa0 after 1 KiB of zeros, 0 without the stack-fill attribute; unknown ids 0x80020198)",
            "tests/native/hle_thread_selftest.c:test_thread_stack_free_size_contract",
        ],
        "limitation": "the recorded free sizes are reproduced; the low-stack attribute is not modelled (#341)",
    },
    "h_SuspendDispatchThread": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/scheduling/dispatch.expected (Suspend answers 1; with interrupts suspended 0x80020066)",
            "tests/native/hle_thread_selftest.c:test_dispatch_suspend_resume_nid_semantics",
        ],
        "limitation": "the token and the interrupts-suspended refusal follow the recorded cells; the token a nested Suspend returns is not measured (#341)",
    },
    "h_ResumeDispatchThread": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/scheduling/dispatch.expected (Resume with the token answers 0; with interrupts suspended 0x80020066)",
            "tests/native/hle_thread_selftest.c:test_dispatch_suspend_resume_nid_semantics",
        ],
        "limitation": "Resume with the token 1 is measured; other token values are not (#341)",
    },
    "h_PowerGetBatteryLifePercent": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_psp_measured_power_battery_20261024",
            "hardware measurement 2026-10-24, PSP-3000 6.61 (96 on AC with a full battery; 93 on battery)",
        ],
        "limitation": "reports the two measured samples for the modelled power source (external power by default); no discharge model (#341)",
    },
    "h_PowerIsBatteryExist": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_psp_measured_power_battery_20261024",
            "hardware measurement 2026-10-24, PSP-3000 6.61 (1 on AC and on battery); PSPAutotests tests/power/power.expected (1)",
        ],
        "limitation": "always 1: a PSP running without a battery is not measured (#341)",
    },
    "h_PowerIsPowerOnline": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_psp_measured_power_battery_20261024",
            "hardware measurement 2026-10-24, PSP-3000 6.61 (1 on AC, 0 on battery); PSPAutotests tests/power/power.expected (1)",
        ],
        "limitation": "reports the modelled power source; a change of source during a run is not modelled (#341)",
    },
    "h_PowerIsLowBattery": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_psp_measured_power_battery_20261024",
            "hardware measurement 2026-10-24, PSP-3000 6.61 (0 on AC and on battery); PSPAutotests tests/power/power.expected (0)",
        ],
        "limitation": "0 in both measured states; the answer for a low battery is not measured (#341)",
    },
    "h_PowerIsBatteryCharging": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_psp_measured_power_battery_20261024",
            "hardware measurement 2026-10-24, PSP-3000 6.61 (0 on AC with a full battery and on battery)",
        ],
        "limitation": "0 in both measured states; the answer while the battery charges is not measured (#341)",
    },
    "h_PowerUnregisterCallback": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/power/power.expected (an owned slot 0; a second time and a slot never registered 0x80000025; slots -4 and 32 0x80000102; slot 31 0x80000023)",
            "hardware measurement 2026-10-22, PSP-3000 6.61, PR #1153 (slot 16 0x80000023; slots -1, -2 and 1000 0x80000102)",
            "tests/native/hle_thread_selftest.c:test_power_unregister_callback_slots",
        ],
        "limitation": "the recorded slots are reproduced; slots 17 to 30 are not measured (#341)",
    },
    "h_PowerLock": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/power/power.expected (Lock(0) 0; Lock(1) 0x80000107)",
            "tests/native/hle_thread_selftest.c:test_td24d_hle_batch",
        ],
        "limitation": "the result codes are reproduced; the lock count has no PSP-visible effect here because suspend is not modelled (#341)",
    },
    "h_PowerUnlock": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/power/power.expected (Unlock(0) 0, and 0 again)",
            "tests/native/hle_thread_selftest.c:test_td24d_hle_batch",
        ],
        "limitation": "Unlock(0) is measured; the 0x80000107 answer for another type is not (#341)",
    },
    "h_PowerTick": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/power/power.expected (Tick(-1) 0)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-HPRM-002: hk-power-tick)",
            "tests/native/hle_thread_selftest.c:test_td24d_hle_batch",
        ],
        "limitation": "serves sceKernelPowerTick and scePowerTick; type -1 is measured on the first, types 0, 1, 2 and 6 on "
                      "the second; the idle timer a tick resets is not modelled (#341)",
    },
    "h_DisplayGetFrameBuf": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/display/setframebuf.expected (address, width and format read back after each immediate and latched sceDisplaySetFrameBuf)",
            "tests/native/hle_thread_selftest.c:test_display_framebuf_latch",
        ],
        "limitation": "the read-back the cells record is reproduced; unwritable output pointers are not measured (#341)",
    },
    "h_DisplayIsVblank": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/display/isstate.expected (1 just after a VBLANK starts, 0 after it ends)",
            "tests/native/hle_thread_selftest.c:test_display_clock_reads_are_observational",
            "tests/native/sched_selftest.c:test_display_isvblank_uses_live_edge_time",
        ],
        "limitation": "the VBLANK window is modelled from the measured period; the wake latency after an edge (vblankphase.expected) is not (#341)",
    },
    "h_DisplayWaitVblank": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/display/vblankmulti.expected (the Vblank block: the first wait 0; a wait inside the same VBLANK answers 1 without blocking)",
            "PSPAutotests tests/display/waitcontext.expected (59f23c04): mid-frame and inside VBLANK from an alarm and with interrupts or dispatch disabled",
            "tests/native/hle_thread_selftest.c:test_issue339_callback_wait_dispatch",
        ],
        "limitation": "a GE signal handler outside VBLANK still stops by name because that case is unmeasured (#341)",
    },
    "h_DisplayWaitVblankCB": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/display/vblankmulti.expected (the VblankCB block, as the Vblank block)",
            "PSPAutotests tests/display/waitcontext.expected (59f23c04): mid-frame and inside VBLANK from an alarm and with interrupts or dispatch disabled",
            "tests/native/hle_thread_selftest.c:test_issue339_callback_wait_dispatch",
        ],
        "limitation": "as sceDisplayWaitVblank (#341)",
    },
    "h_UmdGetDiscInfo": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/umd/api/api.expected (NULL, size 0, size 12 and a kernel pointer 0x80010016)",
            "hardware measurement 2026-10-24, PSP-3000 6.61 (size 8 answers 0 and type 0x10 with a game disc)",
            "tests/native/hle_thread_selftest.c:test_umd_replace_permission_and_disc_info",
            "tests/native/hle_thread_selftest.c:test_psp_measured_umd_state_20261024",
        ],
        "limitation": "only the game-disc type 0x10 is reported; video and audio discs are not modelled (#341)",
    },
    "h_UmdReplaceProhibit": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK pspumd.h: sceUmdReplaceProhibit)",
            "tests/native/hle_thread_selftest.c:test_umd_replace_permission_and_disc_info",
        ],
        "limitation": "no PSP measurement: returns 0 and stores the setting; nothing in the runtime opens the tray, so the stored value refuses no disc change",
    },
    "h_UmdReplacePermit": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK pspumd.h: sceUmdReplacePermit)",
            "tests/native/hle_thread_selftest.c:test_umd_replace_permission_and_disc_info",
        ],
        "limitation": "no PSP measurement: returns 0 and stores the setting; nothing in the runtime opens the tray, so no disc change follows",
    },
    "h_UmdRegisterUMDCallBack": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/umd/register.expected and tests/umd/api/api.expected (invalid and zero ids, semaphore, event-flag and thread ids 0x80010016; a callback 0, and 0 again)",
            "tests/native/hle_thread_selftest.c:test_umd_unregister_callback",
        ],
        "limitation": "one callback slot; the notification argument it later receives follows PPSSPP's model, not a measurement (#341)",
    },
    "h_IoLseek32": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/io/file/file.expected (sceIoLseek32(fd, -10, SEEK_END) 26 on a 36-byte file)",
            "docs/HARDWARE_ORACLE.md (PSP-IO-EOF-001 and PSP-IO-EOF-002: a Memory Stick seek before the start answers 0x80010016 and a disc0: seek outside the file 0x80010005, position unchanged)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-SEEK-001: io-seek-flash-*)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-SEEK-002: io-edge-flash-*)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-OPEN-001: io-seek-*, io-flash-font-*)",
            "tests/native/hle_thread_selftest.c:test_fd_namespace",
            "tests/native/hle_thread_selftest.c:test_flash0_font_device",
        ],
        "limitation": "the Memory Stick, disc0: and flash0: (SEEK_SET and SEEK_END, PSP-HLE-IO-SEEK-001, on ltn0.pgf) rules are measured, and PSP-HLE-IO-SEEK-002 adds flash0:/font/ltn0.pgf SEEK_CUR before the start and past the end (0x80010016, position unchanged); PSP-HLE-IO-OPEN-001 adds sceIoLseek32Async with the same answers and three other flash0: fonts (through sceIoLseek); other flash0: files take the same rule, which is inferred, and a seek before the start on other devices is not measured (#341)",
    },
    # #341 fixes (2026-11-06): handlers changed to match their pspautotests cells, with a
    # production-dispatch test that fails on the old code.
    "h_CancelMutex": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/mutex/cancel.expected (a negative count releases the mutex to count 0 with no owner; a count above 1 on a non-recursive mutex answers 0x800201BD)",
            "tests/native/hle_thread_selftest.c:test_psp_mutex",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: words-mutex, cb-mutex-cancel)",
            "tests/native/hle_thread_selftest.c:test_timeout_word_after_every_end",
            "tests/native/hle_thread_selftest.c:test_wait_while_callbacks_run",
        ],
        "limitation": "the recorded counts and the waiters' wake code are reproduced, and a waiter that runs its callbacks is not cancelled, as measured; the order of the count and the recursion refusals is not measured (#341)",
    },
    "h_DeleteMutex": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/mutex/delete.expected (e37443a6, recorded on a PSP): NULL, invalid and deleted ids 0x800201C3; a blocked waiter leaves with 0x800201B5, and a higher-priority one runs before the delete returns",
            "tests/native/hle_thread_selftest.c:test_mutex_departure_schedules_released_waiter",
        ],
        "limitation": "the recorded id refusals, the waiter's wake code and the switch to a higher-priority waiter are reproduced; PSP-MUTEX-001 calls it only as teardown and publishes no result; several waiters, interrupt context and a delete from a callback are not measured",
    },
    "h_PollSema": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/semaphores/poll.expected (a count of 0 or below answers 0x800201BD before the id is looked up, a NULL id included)",
            "tests/native/hle_thread_selftest.c:test_sema_hardware_codes",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: pass-sema-*)",
            "tests/native/hle_thread_selftest.c:test_small_request_waits_behind_large",
        ],
        "limitation": "the recorded codes and their order are reproduced; that a thread weaker than the waiters of a 0x100 semaphore is refused is inferred; a poll from interrupt context is not measured (#341)",
    },
    "h_TryLockLwMutex600": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/lwmutex/try600.expected (counts 0, -1 and 2 on a non-recursive mutex 0x800201BD; self-held 0x800201CF; recursive overflow 0x800201CD; held by another thread 0x800201CB; a deleted workarea 0x800201CA)",
            "tests/native/hle_thread_selftest.c:test_trylock600_cells",
        ],
        "limitation": "the recorded codes and lock state are reproduced; the file's \"(fake)\" cells, a workarea whose uid word is 0, are not modelled and answer 0x800201CB (#341)",
    },
    "h_CreateMsgPipe": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/msgpipe/create.expected (partitions 2 and 6 accepted, 1, 3 and 4 0x800200D1, others 0x800200D2; attributes outside 0x51FF 0x80020191; sizes 0xFFFFFFFF and 0x04000000 0x80020190, 1 MiB accepted; a NULL name 0x80020190)",
            "tests/native/hle_thread_selftest.c:test_msgpipe_create_cells",
        ],
        "limitation": "each recorded argument is reproduced on its own; the order when several are wrong, partition 5, and sizes between 1 MiB and 64 MiB (refused here) are not measured (#341)",
    },
    "h_GetThreadExitStatus": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/threads/exitstatus.expected (uid 0 0x80020198, not the current thread)",
            "tests/native/hle_thread_selftest.c:test_thread_exit_status_zero_uid",
        ],
        "limitation": "uid 0 and the recorded thread states are reproduced; the status of a thread ended by an exception is not measured (#341)",
    },
    "h_GetThreadmanIdList": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/threads/threadmanidlist.expected (a negative size 0x800200D3 with the count unwritten; types 1 to 14 listed, 15 and above illegal)",
            "tests/native/hle_thread_selftest.c:test_threadman_id_list_cells",
            "docs/HARDWARE_ORACLE.md (PSP-SAFE-SCALAR-001: tmid-9-list and tmid-10-list, an empty list returns 0 with a count of 0 and no slot written)",
            "tests/native/hle_thread_selftest.c:test_threadman_id_list",
        ],
        "limitation": "the recorded sizes and types are reproduced; the thread event handler class (type 9) answers only the measured call shape, a 16-slot buffer and a count pointer, with the measured empty list, whose precondition (no handler registered) holds for every guest because this runtime has no call that registers one; type 9 with any other buffer size, or a NULL or unmapped buffer or count pointer, is not measured and stops the run by name; the list order for objects created in another order than uid order is not measured (#341)",
    },
    "h_VolatileMemUnlock": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/power/volatile/unlock.expected (mode 0 answers 0, every other mode 0x80000107 with the lock still held, through the sceKernel and the scePower NIDs)",
            "tests/native/hle_thread_selftest.c:test_wc_volatile_unlock_mode",
            "tests/native/hle_thread_selftest.c:test_volatile_mem_unlock_states",
        ],
        "limitation": "the recorded modes are reproduced; the order of the mode check and the not-locked 0x800201AE answer is not measured (#341)",
    },
    "h_VolatileMemLock": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/power/volatile/lock.expected (mode 0 answers 0 and writes 0x08400000 and 0x00400000; other modes 0x80000107 with nothing written; a NULL output pointer is skipped)",
            "tests/native/hle_thread_selftest.c:test_volatile_mem_lock_blocks_and_hands_off",
            "tests/native/hle_thread_selftest.c:test_volatile_mem_lock_departures_and_type",
        ],
        "limitation": "the recorded modes, outputs and waits are reproduced; partition-5 use while the lock is held is not modelled (#341)",
    },
    "h_VolatileMemTryLock": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/power/volatile/trylock.expected (as lock.expected, and 0x802B0200 while locked)",
            "tests/native/hle_thread_selftest.c:test_volatile_mem_lock_departures_and_type",
        ],
        "limitation": "as sceKernelVolatileMemLock (#341)",
    },
    "h_CtrlSetIdleCancelThreshold": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/ctrl/idle/idle.expected (each value -1 to 128 accepted; either value outside that range 0x800001FE with nothing stored)",
            "tests/native/hle_thread_selftest.c:test_wc_ctrl_idle_cancel_threshold",
        ],
        "limitation": "the stored values and refusals are reproduced; the idle-cancel effect itself is not modelled because no idle timer runs (#341)",
    },
    "h_CtrlGetIdleCancelThreshold": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/ctrl/idle/idle.expected (reads back -1, -1 at start and each stored pair; NULL pointers are skipped; an unusable non-NULL pointer 0x80000023 before any write)",
            "tests/native/hle_thread_selftest.c:test_wc_ctrl_idle_cancel_threshold",
        ],
        "limitation": "the recorded read-backs are reproduced (#341)",
    },
    "h_UmdWaitDriveStat": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/umd/api/api.expected (a stat with no valid bit 0x80010016, checked first; dispatch or interrupts disabled 0x800201A7; an already satisfied wait 0; a cancel 0x800201A9)",
            "PSPAutotests tests/intr/waits.expected (e37443a6, recorded on a PSP): a valid stat 0x80020064 in an interrupt handler, for all three waits",
            "PSPAutotests tests/umd/wait/wait.expected and tests/umd/callbacks/umd.expected (a wait ends when any of its states is true; 0xFF returns 0 on the deactivated drive; recorded through sceUmdWaitDriveStatCB)",
            "tests/native/hle_thread_selftest.c:test_wc_umd_wait_drive_stat",
            "tests/native/hle_thread_selftest.c:test_wc_umd_wait_any_state",
        ],
        "limitation": "the recorded codes and waits are reproduced; the drive states a disc swap passes through are not modelled (#341)",
    },
    "h_UmdWaitDriveStatWithTimer": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/umd/api/api.expected (as sceUmdWaitDriveStat; a timeout of 0 waits until cancelled; timeouts of 5 to 200 us end after about 250 us with 0x800201A8)",
            "PSPAutotests tests/umd/wait/wait.expected and tests/umd/callbacks/umd.expected (a wait ends when any of its states is true; 0xFF returns 0 on the deactivated drive; recorded through sceUmdWaitDriveStatCB)",
            "tests/native/hle_thread_selftest.c:test_wc_umd_wait_drive_stat",
            "tests/native/hle_thread_selftest.c:test_wc_umd_wait_any_state",
        ],
        "limitation": "as sceUmdWaitDriveStat; the timeout rounding follows the recorded buckets, not a measured rule (#341)",
    },
    "h_UmdWaitDriveStatCB": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/umd/api/api.expected (as sceUmdWaitDriveStatWithTimer, with callbacks serviced; a cancel during a callback 0x800201A9)",
            "PSPAutotests tests/umd/wait/wait.expected and tests/umd/callbacks/umd.expected (a wait ends when any of its states is true; 0xFF returns 0 on the deactivated drive; recorded through sceUmdWaitDriveStatCB)",
            "tests/native/hle_thread_selftest.c:test_wc_umd_wait_drive_stat",
            "tests/native/hle_thread_selftest.c:test_wc_umd_wait_any_state",
        ],
        "limitation": "as sceUmdWaitDriveStatWithTimer; a cancel from inside the callback answering 0x800201A8 is not modelled (#341)",
    },
    "h_CreateCallback": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/callbacks/create.expected",
            "tests/native/hle_thread_selftest.c:test_callback_object_cells",
        ],
        "limitation": "the recorded results are reproduced; the 31-character name truncation and the notify argument read back through sceKernelReferCallbackStatus are not asserted (#341)",
    },
    "h_DeleteCallback": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/callbacks/delete.expected",
            "tests/native/hle_thread_selftest.c:test_callback_object_cells",
        ],
        "limitation": "the recorded results are reproduced; deleting a callback while it runs is not measured (#341)",
    },
    "h_CancelCallback": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/callbacks/cancel.expected",
            "tests/native/hle_thread_selftest.c:test_callback_object_cells",
        ],
        "limitation": "the recorded results are reproduced (#341)",
    },
    "h_ReferCallbackStatus": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/callbacks/refer.expected (e37443a6, recorded on a PSP): every nonzero size word writes the 56-byte record and answers 0, a size of 0 writes nothing and answers 0, and NULL, invalid and deleted ids answer 0x800201A1",
            "tests/native/hle_thread_selftest.c:test_refer_run_and_callback_status_check_their_span",
        ],
        "limitation": "the recorded sizes, fields and id refusals are reproduced; a NULL info pointer answers 0 and an unmapped one ILLEGAL_ADDR, neither of which is measured",
    },
    "h_GetCallbackCount": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/callbacks/count.expected",
            "tests/native/hle_thread_selftest.c:test_callback_object_cells",
        ],
        "limitation": "the recorded counts are reproduced (#341)",
    },
    "h_PowerRegisterCallback": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/power/power.expected (slots 0 to 2 0; an invalid callback 0x80000100; slots -4 and 32 0x80000102; slot 31 0x80000023)",
            "tests/native/hle_thread_selftest.c:test_wc_power_register_callback_errors",
        ],
        "limitation": "the recorded slots and the first notification are reproduced; slots other than the recorded ones are not measured (#341)",
    },
    "h_DisplayGetMode": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/display/setmode.expected (the mode, width and height set read back)",
            "tests/native/hle_thread_selftest.c:test_wc_display_getmode_and_start_cb",
        ],
        "limitation": "the read-back is reproduced; unwritable output pointers are not measured (#341)",
    },
    "h_DisplayWaitVblankStartCB": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/display/waitcontext.expected (59f23c04, recorded on a PSP)",
            "tests/native/hle_thread_selftest.c:test_alarm_handler_runs_under_interrupt_context_rules",
            "tests/native/hle_thread_selftest.c:test_issue339_callback_wait_dispatch",
            "PSPAutotests tests/display/vblankmulti.expected (the StartCB block: 0 after the next VBLANK start)",
            "tests/native/hle_thread_selftest.c:test_wc_display_getmode_and_start_cb",
        ],
        "limitation": "A pending callback runs before blocking. One delivered edge wakes the waiter with 0. An alarm gets 0x80020064 in either phase. Guest VCOUNT is unverified.",
    },
    "h_CreateTlspl": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/tls/create.expected (a NULL name 0x80020190; partitions 2 and 6 accepted, 1, 3 and 4 0x800200D1, others 0x800200D2; a block size or count of 0 or -1 0x800201B7; power-of-two alignments; the 17th pool 0x800201D1)",
            "tests/native/hle_thread_selftest.c:test_wb_tlspl_vpl_cells",
            "PSPAutotests tests/threads/tls/create.expected line 29 (774dfddc467ae0cbb7d3d8b22fc271f74135cd38, a third-party recording made on a PSP): attribute 0x4000 creates a pool that reports the attribute and takes 1024 bytes from the partition's free total, returned by the delete",
            "tests/native/hle_thread_selftest.c:test_tlspl_highmem_pool",
            "docs/HARDWARE_ORACLE.md (PSP-SAFE-SCALAR-001: tls-create-normal, tls-place-normal, tls-addr-normal, tls-create-high, tls-place-high, tls-addr-high, tls-create-high-2, tls-addr-high-2: in partition 2 a pool of four 0x100-byte blocks with NULL options lies at the low end of the free memory without attribute 0x4000 and at the high end with it, a second such pool below the first)",
            "tests/native/hle_thread_selftest.c:test_psp_measured_safe_scalar_tls_20261117",
        ],
        "limitation": "the recorded arguments are reproduced; where an attribute 0x4000 pool lies is PSP-measured for one pool shape only (PSP-SAFE-SCALAR-001: partition 2, attribute exactly 0x4000, four 0x100-byte blocks, NULL options): the top of the partition; for every other attribute 0x4000 pool (another block size or count, an options block, another attribute bit beside 0x4000, partition 6) the top of the partition is PPSSPP-derived, not PSP-measured (hrydgard/ppsspp 65181eea1deb7361beb3be6062ea98e8427f2786, Core/HLE/sceKernelMemory.cpp sceKernelCreateTlspl; jpcsp/jpcsp 00ac4d6daedd89c0492093ae83fb0d3d819af414 SceKernelTls agrees) and is logged once per run; in a partition based below the runtime stacks the measured free-size words are not reproduced: the free sizes there do not count such a pool, which lies above the bump region they measure (#2640); partitions 5 and 11 and above and alignments above 0x10000 keep a refusal the cells do not record (#341)",
    },
    "h_DeleteTlspl": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/tls/delete.expected (NULL, invalid and deleted ids 0x800201D0; a pool with a block another thread holds 0x800201D2; with only the caller's own block held 0, and the waiting threads get NULL)",
            "tests/native/hle_thread_selftest.c:test_wb_tlspl_vpl_cells",
            "tests/native/hle_thread_selftest.c:test_tlspl_full_pool_waits",
        ],
        "limitation": "the recorded results are reproduced; a delete from outside a thread is not measured (#341)",
    },
    "h_FreeTlspl": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/tls/free.expected (a free answers 0 and a second free 0; NULL, invalid and deleted ids 0x800201D0; a waiting thread receives the freed block)",
            "tests/native/hle_thread_selftest.c:test_wb_tlspl_vpl_cells",
            "PSPAutotests tests/threads/tls/priority.expected (49ed32cd5890d3817d18d253fa7ea95b7faa8279, recorded on a PSP): waiting threads receive the freed block in arrival order, or by priority with attribute 0x100, and the status right after the free counts it as held",
            "tests/native/hle_thread_selftest.c:test_tlspl_full_pool_waits",
        ],
        "limitation": "the recorded results are reproduced; the block is cleared on free (#341)",
    },
    "h_ReferTlsplStatus": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/tls/refer.expected (a 60-byte record with index at +40; input size 0 is left alone, any other size reads back 0x3c; unknown ids 0x800201D0)",
            "tests/native/hle_thread_selftest.c:test_wb_tlspl_vpl_cells",
        ],
        "limitation": "the recorded fields and sizes are reproduced; index is the pool's slot number, which matches the cells only while pools are created in slot order (#341)",
    },
    "h_ReferVplStatus": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/vpl/refer.expected (the name at +4; input size 0 is left alone)",
            "docs/HARDWARE_ORACLE.md (PSP-B1-01: a 1024-byte VPL reports 992 bytes; each block costs roundup(size, 8) + 8)",
            "tests/native/hle_thread_selftest.c:test_wb_tlspl_vpl_cells",
            "tests/native/hle_thread_selftest.c:test_kernel_pool_bounds_measured",
        ],
        "limitation": "hle-async-pools (#2397) records poolSize as the size rounded up to eight minus 0x20, or 0xFFFFFFE8 for tiny pools. Their freeSize is unmeasured",
    },
    "h_AllocateVplCB": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/threads/vpl/allocate.expected (0 bytes, -1 bytes and more than the pool 0x800201B7)",
            "tests/native/hle_thread_selftest.c:test_wb_tlspl_vpl_cells",
            "tests/native/hle_thread_selftest.c:test_vpl_blocking_waits",
            "docs/HARDWARE_ORACLE.md (PSP-WAIT-ORDER-001: words-vpl, cb-vpl-*)",
            "tests/native/hle_thread_selftest.c:test_timeout_word_after_every_end",
            "tests/native/hle_thread_selftest.c:test_wait_while_callbacks_run",
        ],
        "limitation": "as sceKernelAllocateVpl, with callbacks serviced while waiting; a waiter's place after its callback is not measured (#341)",
    },
    # ---- #2807: single imports a MEASURED oracle record publishes a result for ----
    "h_AllocateTlspl": {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_tlspl_lifecycle_and_thread_isolation",
            "PSPAutotests 59f23c04 tests/threads/tls/allocate.expected and timeout.expected",
        ],
        "limitation": "uses the GetTlsAddr pool and wait queue. Exact timeout timing and interrupt context are unverified",
    },
    "h_GetTlsAddr": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-SAFE-SCALAR-001: tls-addr-normal, tls-status-normal, tls-addr-high, tls-status-high, tls-addr-high-2, tls-thread)",
            "tests/native/hle_thread_selftest.c:test_psp_measured_safe_scalar_tls_20261117",
        ],
        "limitation": "this status covers the PSP-SAFE-SCALAR-001 TLS cells only: for a pool of four 0x100-byte blocks in partition 2 with NULL options, created without attribute 0x4000 and (twice) with it, a thread's first call returns a 0x100-aligned block and its second call the same address; the main thread's block lies 0x100 above the low bracket's head in the pool without the attribute, 0x400 below the high bracket's head in the first pool with it, and 0x800 below that head (0x400 below the first pool's block) in the second; a second thread's block is 0x100 above the main thread's in the pool without the attribute and in the first pool with it; and after the main thread's calls the status of each of the first two pools reads 3 of 4 blocks free; PSP-SAFE-SCALAR-001 recorded that on one PSP-3000 (system software 6.61, operator-declared) in one acceptance-eligible launch in the XMB context (boot 221, the probe built from 86279e852, 2026-11-17), and the selftest replays the same calls through sr_syscall in both partition layouts; the record stores distances and low bytes, never an address, and it does not measure the block's contents (the runtime zero-fills a block it hands out), an unknown or deleted pool, a call when every block is held (the runtime waits for one, as PSPAutotests tests/threads/tls/priority.expected and free.expected record; tests/native/hle_thread_selftest.c:test_tlspl_full_pool_waits), a later block of the same thread (the runtime goes round the pool, as tls/get.expected records), another pool shape or partition, a third thread, or a call from interrupt context; those are not reviewed here (#2807)",
    },
    "h_WlanOn": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-KERNEL-SEM-001: wlan-state)",
            "tests/native/hle_thread_selftest.c:test_wlan_state_with_the_switch_on",
        ],
        "limitation": "this status covers the PSP-KERNEL-SEM-001 wlan-state cell only: sceWlanGetSwitchState (0xd7763699) and then sceWlanDevIsPowerOn (0x93440b11), the two NIDs this handler serves, each called with no argument, return 1 with the console's WLAN switch on; PSP-KERNEL-SEM-001 recorded that on one PSP-3000 (system software 6.61, ARK-5.1.0) in one acceptance-eligible launch in the game context (boot 84, the probe built from 0c3cf0da, 2026-10-31), and the selftest makes the same two calls in that order through sr_syscall with the default console profile, whose switch is on; the answer with the switch off, which the runtime takes for both calls from the console profile's wlan_switch setting, a switch moved during a run, the power state while a WLAN or network library is running, and the XMB context are not measured by the record and not reviewed here (#2807)",
    },
    "h_DcacheWritebackAll": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-CACHE-001: cache-wball)",
            "tests/native/hle_thread_selftest.c:test_dcache_writeback_all_cached_store_reaches_the_uncached_alias",
        ],
        "limitation": "this status covers the PSP-CACHE-001 cache-wball cell only: after 0xDEADBEEF is stored through the cached address of the second word of a 64-byte-aligned buffer, sceKernelDcacheWritebackAll() returns to its caller and the same word read through the uncached alias (the address with 0x40000000 set) is 0xDEADBEEF; PSP-CACHE-001 recorded that on one PSP-3000 (system software 6.61, ARK-5.1.0) in the 2026-10-10 campaign launch of f6ccfb33 and again in the acceptance-eligible 2026-10-15 requalification launch of f2d6c91a, and the selftest makes the same store, call and read through sr_syscall; the probe discards the call's return value, so the 0 the runtime returns is not measured; guest RAM is one coherent array here, so the alias reads the stored word whatever this call does, and the only handler behaviour the selftest can check is that the call comes back without a named stop; the renderer notice the handler sends, lines other than the probe's, and data the cache would have held stale are not measured and not reviewed here (#2807)",
    },
    "h_DcacheWritebackInvalidateAll": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/misc/dcache.expected (e37443a6, recorded on a PSP): sceKernelDcacheWritebackInvalidateAll returns 0",
            "tests/native/hle_thread_selftest.c:test_dcache_maintenance_notifies_renderer",
        ],
        "limitation": "the return value is recorded; guest memory is one coherent array, so no line is written back or dropped, and the test pins the renderer notice, a project behavior",
    },
    "h_DcacheWritebackInvalidateRange": {
        "status": "partial",
        "evidence": [
            "PSPAutotests tests/misc/dcache.expected (e37443a6, recorded on a PSP): 0 for NULL, a valid range and a size of 0x7FFFFFFF; 0x80000104 for a size with the top bit set",
            "tests/native/hle_thread_selftest.c:test_dcache_maintenance_notifies_renderer",
        ],
        "limitation": "a valid range returns 0 as recorded; a size with the top bit set answers 0 here where the PSP recorded 0x80000104; guest memory is one coherent array, so no line is written back or dropped",
    },
    "h_IoIoctl": {
        "status": "partial",
        "evidence": [
            "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-SEEK-001: io-seek-ms-*, io-seek-umd-*)",
            "docs/HARDWARE_ORACLE.md (PSP-HLE-IO-OPEN-001: io-ioctl-ms-*)",
            "tests/native/hle_thread_selftest.c:test_io_memory_stick_cells_through_syscall",
            "tests/native/hle_thread_selftest.c:test_io_ioctl_disc0_seek_range_and_position",
        ],
        "limitation": "this status covers the sceIoIoctl cells of PSP-HLE-IO-SEEK-001 and PSP-HLE-IO-OPEN-001 only: on a probe-owned 16-byte Memory Stick file opened read-write, the seek 0x01010005 (a 16-byte record: the offset, a reserved word of 0, SEEK_SET; no output) to -1, 8, 16 and 32 from a position of 0, and the queries 0x01020004, 0x01020003, 0x01020006 and 0x01020007 (no input, an 8-byte output) from a position of 8 and 0x01030008 (no input, a 4-byte output) from a position of 0, each return 0x80020325 and change neither the position, the output nor the file; on disc0:/UMD_DATA.BIN opened read-only, from a position of 8, the same seek to -1 and to the size + 1 returns 0x80010005 and to the size returns 0, and the position query 0x01020004 with an 8-byte output returns 0 and writes only the low out word; PSP-HLE-IO-SEEK-001 recorded that on one PSP-3000 (system software 6.6.0 as reported by pspver) in one acceptance-eligible launch in the XMB context (boot 156, the probe built from 59520eb0, 2026-11-08), and the selftest makes the same calls through sr_syscall (test_io_memory_stick_cells_through_syscall for the Memory Stick file, a synthetic 2048-byte disc file for disc0:); the record publishes neither the low out word's value nor the position after a disc0: seek, so the selftest's positions are runtime checks; the selftest also runs Memory Stick offsets and buffer sizes the probe did not, which the runtime refuses the same way, unmeasured; PSP-HLE-IO-OPEN-001 measures on a read-only ms0: file that 0x01010005 with SEEK_CUR, SEEK_END, a nonzero reserved word and a short or missing input, 0x01020004 with a short output or an input, 0x01020007 with a short output, 0x01030008 with an input, and 0x01020001, 0x01020002, 0x01d20001, 0x01f30003 and 0x01f100a6 in one form each return 0x80020325 with the position and output unchanged; refusing every other form of these commands the same way, an unreadable pointer included, is inferred; it also measures 0x80020325 for the PGD commands 0x04100001, 0x04100002 and 0x04100010 on a file that is not a PGD, opened without the protected-file flag, where the runtime still gives its PPSSPP-derived PGD answers, because no cell measures a file opened with that flag; every other command (the DRM commands among them, PPSSPP-derived), other devices and files are not measured and not reviewed here; sceIoIoctlAsync is a separate handler (#2807)",
    },
    "h_IoAssign": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK pspiofilemgr.h: sceIoAssign)",
            "tests/native/hle_thread_selftest.c:test_io_assign_through_syscall",
        ],
        "limitation": "no PSP measurement: only the Memory Stick's fatms0: name is mounted, read and write; names assigned from boot, malformed names and kernel pointers are refused with the kernel's codes, and any other mount is refused by name with 0x80010086",
    },
    "h_IoUnassign": {
        "status": "partial",
        "evidence": [
            "public ABI (PSPSDK pspiofilemgr.h: sceIoUnassign)",
            "tests/native/hle_thread_selftest.c:test_io_assign_through_syscall",
        ],
        "limitation": "no PSP measurement: removes a name the game assigned, whose paths then answer 0x80020321; a device assigned from boot is refused by name with 0x80010086",
    },
}

# Savedata, the message dialog, netconf, gamedata install and game sharing with no utility dialog
# started (#2807): the measured no-InitStart sequence of PSP-HLE-UTILITY-NONE-001 (GetStatus,
# Update(1), GetStatus, ShutdownStart, GetStatus, ShutdownStart, GetStatus), one selftest cell per
# kind that makes the same seven calls through sr_syscall. Each handler is reviewed for its own
# calls in it only. Each handler here is registered under its one NID only.
_UTILITY_NONE_KINDS = (
    # (kind, PSP-HLE-UTILITY-NONE-001 cell, selftest cell, GetStatus, Update, ShutdownStart handlers)
    ("savedata", "utility-none-savedata", "test_savedata_calls_with_no_dialog_started",
     "h_DlgGetStatus", "h_SavedataUpdate", "h_DlgShutdown"),
    ("message dialog", "utility-none-msgdialog", "test_msg_dialog_calls_with_no_dialog_started",
     "h_MsgDialogStatus", "h_MsgDialogUpdate", "h_MsgDialogShutdown"),
    ("netconf", "utility-none-netconf", "test_netconf_calls_with_no_dialog_started",
     "h_NetDialogStatus", "h_NetDialogUpdate", "h_NetDialogShutdown"),
    ("gamedata install", "utility-none-gamedata", "test_gamedata_install_calls_with_no_dialog_started",
     "h_GamedataDialogStatus", "h_GamedataDialogUpdate", "h_GamedataDialogShutdown"),
    ("game sharing", "utility-none-sharing", "test_game_sharing_calls_with_no_dialog_started",
     "h_SharingDialogStatus", "h_SharingDialogUpdate", "h_SharingDialogShutdown"),
)
_UTILITY_NONE_CALLS = (
    ("GetStatus", "its four calls in the sequence (the first call, and the calls after Update(1), "
     "after the first ShutdownStart and after the second) each return 0x80110005 (WRONG_TYPE)"),
    ("Update", "its one call in the sequence, Update(1) after the first GetStatus, returns 0x80110005 "
     "(WRONG_TYPE); an Update with any other argument is not in the record"),
    ("ShutdownStart", "its two calls in the sequence (after the second GetStatus, and again after the "
     "third) each return 0x80110005 (WRONG_TYPE)"),
)
for _kind, _oracle_cell, _selftest_cell, *_kind_handlers in _UTILITY_NONE_KINDS:
    for _handler, (_call, _measured) in zip(_kind_handlers, _UTILITY_NONE_CALLS, strict=True):
        HANDLER_METADATA[_handler] = {
            "status": "partial",
            "evidence": [
                f"docs/HARDWARE_ORACLE.md (PSP-HLE-UTILITY-NONE-001: {_oracle_cell})",
                f"tests/native/hle_thread_selftest.c:{_selftest_cell}",
            ],
            "limitation": (
                f"this {_kind} {_call} covers one measured sequence only: with no InitStart of any "
                f"utility dialog in the process, GetStatus, Update(1), GetStatus, ShutdownStart, "
                f"GetStatus, ShutdownStart and GetStatus are called in that order and {_measured}; "
                f"PSP-HLE-UTILITY-NONE-001 recorded that on one PSP-3000 (system software 6.61) in "
                f"one launch from the XMB context (boot 115), and the selftest reaches the state by a "
                f"synthetic reset, not a fresh process; the record measures nothing after an "
                f"InitStart, so every result the handler returns then (in the INIT, RUNNING, "
                f"FINISHED and SHUTDOWN states and at NONE after use) and their timing are unmeasured "
                f"by it and not reviewed here; it does not measure the game context either, in which "
                f"the runtime starts its programs, or the answer once another dialog kind holds the "
                f"slot, so both are unmeasured for this handler; the sequence's other calls belong to "
                f"separate handlers, reviewed on the same cell for their own calls only (#2807)"
            ),
        }

# The gamedata install's first Update while RUNNING declines the install (#3387): nothing is copied
# from PSP_GAME/INSDIR and nothing is created on the Memory Stick, and the dialog finishes with the
# common result 1 (CANCEL) instead of the result 0 it once gave after copying nothing.
HANDLER_METADATA["h_GamedataDialogUpdate"]["limitation"] += (
    "; after an InitStart, the first Update while RUNNING declines the install (#3387): nothing is "
    "copied from PSP_GAME/INSDIR and no folder or PARAM.SFO is created, the decline is named on "
    "stderr (GAMEDATA_INSTALL_UNMEASURED), a person at the window is told in a notice, and the "
    "dialog finishes with the common result 1 (CANCEL); result 1 for a gamedata install that "
    "stopped without installing is PPSSPP-derived, not PSP-measured (derived-translated from "
    "hrydgard/ppsspp 22ceb12c0afa96a801a48feb4f9f69bcbb986d19, "
    "Core/Dialog/PSPGamedataInstallDialog.cpp PSPGamedataInstallDialog::Abort), and the status "
    "sequence to it (RUNNING, then FINISHED at the next Update) is the runtime's shared dialog "
    "model, UNMEASURED for this dialog (selftest: "
    "test_gamedata_install_declines_and_run_goes_on, test_gamedata_install_notice_in_window)"
)

# Opt-in online ad hoc handlers (#1139): PPSSPP-derived, not PSP-measured; fail closed with
# 0x80010086 unless SR_ADHOC_ENABLED=1.
_ADHOC_ONLINE_HANDLERS = (
    "h_NetAdhocctlJoin",
    "h_NetAdhocctlGetAddrByName",
    "h_NetAdhocctlGetNameByAddr",
    "h_NetAdhocInit",
    "h_NetAdhocTerm",
    "h_NetAdhocPdpCreate",
    "h_NetAdhocPdpDelete",
    "h_NetAdhocPdpSend",
    "h_NetAdhocPdpRecv",
    "h_NetAdhocGetPdpStat",
    "h_NetAdhocPtpOpen",
    "h_NetAdhocPtpConnect",
    "h_NetAdhocPtpListen",
    "h_NetAdhocPtpAccept",
    "h_NetAdhocPtpSend",
    "h_NetAdhocPtpRecv",
    "h_NetAdhocPtpFlush",
    "h_NetAdhocPtpClose",
    "h_NetAdhocGetPtpStat",
    "h_NetAdhocPollSocket",
    "h_NetAdhocSetSocketAlert",
    "h_NetAdhocGetSocketAlert",
    "h_NetAdhocMatchingInit",
    "h_NetAdhocMatchingTerm",
    "h_NetAdhocMatchingCreate",
    "h_NetAdhocMatchingDelete",
    "h_NetAdhocMatchingStart",
    "h_NetAdhocMatchingStart2",
    "h_NetAdhocMatchingStop",
    "h_NetAdhocMatchingSelectTarget",
    "h_NetAdhocMatchingCancelTarget",
    "h_NetAdhocMatchingCancelTargetWithOpt",
    "h_NetAdhocMatchingSetHelloOpt",
    "h_NetAdhocMatchingGetHelloOpt",
    "h_NetAdhocMatchingGetMembers",
    "h_NetAdhocMatchingSendData",
    "h_NetAdhocMatchingAbortSendData",
    "h_NetAdhocMatchingGetPoolMaxAlloc",
    "h_NetAdhocMatchingGetPoolStat",
)
for _adhoc_handler in _ADHOC_ONLINE_HANDLERS:
    HANDLER_METADATA[_adhoc_handler] = {
        "status": "partial",
        "evidence": [
            "tests/native/hle_thread_selftest.c:test_adhoc_offline_refusal_stays_closed",
            "tests/native/hle_thread_selftest.c:test_adhoc_online_all_39_handlers_real_tcp",
        ],
        "limitation": (
            "PPSSPP-derived, not PSP-measured (derived-translated from PPSSPP rev "
            "3bc60270eae3069f13dfbfdb7292a7e1375de6f6); stays fail-closed (0x80010086) "
            "unless SR_ADHOC_ENABLED=1 (#1139)"
        ),
    }

# The public NID corpus covers more games than the private route in #4323.
OFFLINE_STOPS = {
    prefix + suffix: reason
    for prefix, suffixes, reason in (
        ("sceNetInet", "Accept Listen", "No guest listener or pending connection queue."),
        ("sceNetInet", "Shutdown CloseWithRST", "No half-close or peer reset state."),
        ("sceNetInet", "SocketAbort", "No blocked socket wait to interrupt."),
        ("sceNetInet", "Getpeername Getsockname", "No peer or full local address record."),
        ("sceNetInet", "Getsockopt Setsockopt", "Socket options and their effects are not modelled."),
        ("sceNetInet", "GetTcpcbstat GetUdpcbstat", "No guest protocol control block list."),
        ("sceNetInet", "Poll", "Socket readiness and timed waits are not modelled."),
        ("sceNetInet", "Sendto Recvfrom", "No datagram delivery or source address queue."),
        ("sceNetInet", "Sendmsg Recvmsg", "No message queues or scatter and gather support."),
        ("sceNetApctl", "ScanUser ScanSSID2", "No scan events or nearby access point data."),
        ("sceNetApctl", "GetBSSDescEntryUser GetBSSDescEntry2 GetBSSDescIDListUser GetBSSDescIDList2",
         "No access point scan results."),
        ("sceNetApctl", "AddInternalHandler DelInternalHandler", "No recorded internal callback rules."),
        ("sceNetApctl", "_6F5D2981 _A7BB73DF _lib2_4C19731F _lib2_69745F0A _lib2_C20A144C",
         "No confirmed call signature."),
        ("sceHttp", "AbortRequest GetNetworkErrno", "No recorded result after a failed host lookup."),
        ("sceHttp", "AddCookie GetProxy SetProxy", "No cookie store or proxy settings."),
        ("sceHttp", "SetAuthInfoCB SetAuthInfoCallback SetMallocFunction SetRedirectCallback",
         "No measured callback contract."),
        ("sceHttps", "EnableOption GetSslError SetSslCallback", "No recorded offline TLS result."),
        ("sceSsl", "GetUsedMemoryCurrent GetUsedMemoryMax", "SSL heap use is unknown."),
        ("sceSsl", "GetIssuerName GetKeyUsage GetNameEntryCount GetNameEntryInfo GetNotAfter GetNotBefore "
         "GetSerialNumber GetSubjectName", "No guest certificate data."),
        ("sceNet", "GetDropRate SetDropRate", "No packet loss settings."),
        ("sceNet", "Memcmp Memmove Rand Sprintf Strcasecmp Strchr Strcmp Strcpy Strlen Strncmp Strncpy Strtoul",
         "No verified PSP library contract for this helper."),
        ("sceNetUpnp", "GetNatInfo Init Start Stop Term", "No offline router discovery record."),
        ("sceNetplayDialog", "GetStatus InitStart ShutdownStart Update", "No recorded offline dialog sequence."),
    )
    for suffix in suffixes.split()
}

# handler name -> status mapping. Preserved for direct consumers and gate checks.
HANDLER_STATUS: dict[str, str] = {h: meta["status"] for h, meta in HANDLER_METADATA.items()}

# handler name -> evidence list (for complete handlers)
HANDLER_EVIDENCE = {
    h: meta.get("evidence", [])
    for h, meta in HANDLER_METADATA.items()
    if isinstance(meta, dict) and "evidence" in meta
}

# handler name -> limitation string (for partial/compatibility handlers)
HANDLER_LIMITATIONS = {
    h: meta.get("limitation", "")
    for h, meta in HANDLER_METADATA.items()
    if isinstance(meta, dict) and "limitation" in meta
}

#: Partial or compatibility handlers whose status predates the rule that every such
#: status cites evidence (#341). None is left: every one names its sources (#2807).
#: `validate_meta` refuses a partial or compatibility handler with no `evidence` that is
#: not named here, and an entry here that has evidence or left those statuses.
PARTIAL_WITHOUT_EVIDENCE: frozenset[str] = frozenset()

# Alias-consistency rules: every static registration whose *registered name*
# starts with `name_prefix` must route to `required_handler`. This is how the
# gate rejects a firmware-variant NID that silently bypasses shared retained
# state (the sceKernelSetCompiledSdkVersion603_605 regression recorded on
# issue #71).
ALIAS_RULES = (
    {
        "name_prefix": "sceKernelSetCompiledSdkVersion",
        "required_handler": "h_SetCompiledSdkVersion",
        "why": "every SetCompiledSdkVersion firmware variant must update g_sdk_version",
        "issue": "https://github.com/Jstar269/nakagawa-recomp/issues/71",
    },
)

# Canonical names for NIDs with a history of being registered under a wrong
# or generic label. Source: current PPSSPP NID tables (public), mirrored by the
# tracked tools/nid_corpus.json and its generated src/rt/nid_names.h. A
# registration whose name disagrees with this map is a `mislabeled_nid`
# finding, so the fixed label cannot silently regress.
#
# tools/hle_manifest.py also cross-checks EVERY registration against
# src/rt/nid_names.h (the exhaustive NID->name integrity pass, issues
# #75/#78/#83/#86). Every entry below repeats its nid_names.h name on purpose:
# these are regression pins for the NIDs that were once mislabeled, kept
# independent of the generated table. A rename in tools/nid_corpus.json must
# change the matching pin here in the same commit, or the two checks disagree.
KNOWN_NID_NAMES = {
    0x1B4217BC: "sceKernelSetCompiledSdkVersion603_605",
    # --- sceSasCore routing integrity ---
    0x9EC3676A: "__sceSasSetADSRmode",
    0x33D4AB37: "__sceSasRevType",
    # --- issue #78 (sceReg routing) ---
    0x0CAE832B: "sceRegCloseCategory",
    0x1D8A762E: "sceRegOpenCategory",
    0x28A8E98A: "sceRegGetKeyValue",
    0x92E41280: "sceRegOpenRegistry",
    0xD4475AA8: "sceRegGetKeyInfo",
    0xFA8A5739: "sceRegCloseRegistry",
    # --- issue #83 (sceDisplay VBLANK routing) ---
    0x36CDFADE: "sceDisplayWaitVblank",
    # --- issue #86 (scePower routing) ---
    0x2085D15D: "scePowerGetBatteryLifePercent",
    0x0AFD0D8B: "scePowerIsBatteryExist",
    0x87440F5E: "scePowerIsPowerOnline",
    0xFDB5BFE9: "scePowerGetCpuClockFrequencyInt",
    0x478FE6F5: "scePowerGetBusClockFrequency",
}

# NIDs whose PSP ABI returns a single-precision float through $f0 (the MIPS
# float-return convention) while $v0 carries the integer status.  Routing one
# of these to a generic integer-return stub (h_ok family) reports success in
# $v0 but leaves $f0 stale/poisoned for the guest.  The gate rejects any
# registration whose handler is not proven to write the float return.
# Provenance: the #80 display-clock campaign recorded
# sceDisplayGetFramePerSec (0xDBA6C4C4) returning the measured 59.9400599f
# through $f0; the runtime implements it under the unified display clock.
FLOAT_RETURN_NIDS = {
    0xDBA6C4C4: {
        "name": "sceDisplayGetFramePerSec",
        "issue": "https://github.com/Jstar269/nakagawa-recomp/issues/80",
    },
    # scePower Float getters: the default clock values are measured on the PSP-3000 6.61 oracle
    # 2026-10-15 (PSP-HLE-POWER-001); the float-return shaping is tracked by #86.
    0xEA382A27: {
        "name": "scePowerGetPllClockFrequencyFloat",
        "issue": "https://github.com/Jstar269/nakagawa-recomp/issues/86",
    },
    0xB1A52C83: {
        "name": "scePowerGetCpuClockFrequencyFloat",
        "issue": "https://github.com/Jstar269/nakagawa-recomp/issues/86",
    },
    0x9BADB3EB: {
        "name": "scePowerGetBusClockFrequencyFloat",
        "issue": "https://github.com/Jstar269/nakagawa-recomp/issues/86",
    },
}

# Handlers proven to write the float return into $f0 before returning.  A
# float-return NID must route to one of these; anything else (including the
# generic integer-return h_ok) is a float_return_handler_mismatch finding.
FLOAT_RETURN_HANDLERS = {
    "h_DisplayGetFramePerSec",
    "h_PowerGetPllClockFrequencyFloat",
    "h_PowerGetCpuClockFrequencyFloat",
    "h_PowerGetBusClockFrequencyFloat",
}

# Acknowledged findings. The gate requires the live finding set to equal this
# waiver set exactly: a new finding fails CI, and a waiver whose finding no
# longer reproduces is stale and also fails CI (so fixes must retire their
# waiver in the same change). Never add a waiver without an issue link.
#
# Currently empty: the 0x1b4217bc alias_mismatch/mislabeled_nid waivers were
# retired when the 603_605 SDK-version variant was rerouted to
# h_SetCompiledSdkVersion under its canonical name (issue #71).
class FindingWaiver(TypedDict):
    nid: int
    finding: str
    handler: str
    issue: str


WAIVERS: tuple[FindingWaiver, ...] = ()

# Issue #2807 acceptance: a dedicated handler that stays `unreviewed` says here what its review
# still needs. tools/test_hle_manifest.py fails when an unreviewed handler has no line. Drop a
# handler's line in the change that gives it a status.
UNREVIEWED_REASONS: dict[str, str] = {
    "h_AtracEndEntry": "counts the call and answers 0; what the PSP frees, and its result while an id is in use, need a PSP measurement",
    "h_CacheInvalidateAllOther": "serves sceKernelIcacheInvalidateAll and sceKernelIcacheClearAll; the result of each needs a PSP measurement",
    "h_CacheInvalidateRangeOther": "the results for a NULL, misaligned or oversized range need a PSP measurement",
    "h_CreateNotifyCallback": "the NID does not derive from this name, so the real function must be identified first",
    "h_DeleteNotifyCallback": "the NID does not derive from this name, so the real function must be identified first",
    "h_KernelStdioPrintf": "answers the length of the text; the return value needs a PSP measurement",
    "h_LoadExec": "the refusals and what the next program receives need a PSP measurement",
    "h_LoadModuleByID": "the descriptor load has a synthetic NID test in test_runtime_placed_modules but still needs a PSP recording",
    "h_ModuleLogPrint": "one game's own log call, not a PSP function; #5787 checked it against that game, and its status as a stand-in for one title is still to be decided",
    "h_MpegAvcDecode": "the first call gives no picture and Stop the last one: after a YCbCr stop (PSP-MPEG-YCBCR-001, boot 416) and in a fresh movie (pspautotests c7536502 mpeg/decodeend). The same after a reopen, a DecodeStop or a flush is not measured. A host decoder may take longer. Other waits and errors need PSP checks.",
    "h_MpegAvcDecodeFlush": "only its 0 is recorded; what the decoder drops needs a PSP measurement",
    "h_MpegFlushAllStream": "only its 0 is recorded (PSPAutotests tests/video/pmf_simple/pmf_simple.expected); what happens to the ring and the open unit needs a PSP measurement",
    "h_MpegFlushStream": "answers 0 and flushes nothing; what the PSP drops needs a PSP measurement",
    "h_MpegUnRegistStream": "no recording prints its result, and an unknown handle needs a PSP measurement",
}

# Issue #341 acceptance: no handler the public profile-zero guest imports stays
# silently `unreviewed`. These are the NIDs the guest built from
# tests/fixtures/profile_zero/main.c imports today that still route to a dedicated
# `unreviewed` handler. The list only shrinks:
#   - tools/hle_manifest.py rejects an entry whose NID is no longer registered,
#     whose name disagrees with the registration, that does not name #341, or
#     whose handler is no longer `unreviewed` (graduating a handler retires its
#     entries in the same change);
#   - `tools/hle_manifest.py --imports <guest> --check-profile-zero-imports`, run
#     by the hosted guest_fixtures job on the digest-checked build, fails
#     on an imported unreviewed NID that is missing here and on an entry the
#     guest no longer imports.
# Never add an entry to make that gate pass: review the handler instead.
PROFILE_ZERO_ISSUE = "https://github.com/Jstar269/nakagawa-recomp/issues/341"
PROFILE_ZERO_UNREVIEWED_IMPORTS: dict[int, dict[str, str]] = {}

# Runtime subsystem that owns each registration (issue #307). The split of
# src/rt/hle.c into subsystem modules needs one obvious owner per registered
# NID before any handler moves; this map states it. A subsystem is an
# ownership grouping for the runtime source, never a support claim and not a
# claim about which PSP library exports the NID.
#
# Resolution (tools/hle_manifest.py subsystem_for): strip the registered
# name's leading underscores, then the LONGEST key below that prefixes it
# decides, so `sceAudiocodec` beats `sceAudio` and `sceKernelPower` claims
# the power NIDs before any kernel entry. The manifest fails closed: a
# registration no key matches, a key no registration resolves through, and a
# value outside SUBSYSTEMS are all errors. Keys are unique by construction;
# tools/test_hle_manifest.py also rejects a key written twice, which a Python
# dict literal would otherwise collapse silently to its last value.
#
# Kernel names lead with a verb (sceKernelCreateSema, sceKernelWaitSema), so
# no short prefix separates threads from semaphores; those keys are the
# verb-and-object stems, and each also covers its CB, Wide, Low and firmware
# variants (sceKernelLockLwMutexCB, sceKernelTryLockLwMutex_600).
SUBSYSTEMS = frozenset({
    "audio",
    "audio_codec",
    "cache_dma",
    "display",
    "font",
    "ge",
    "input",
    "io",
    "kernel_interrupt",
    "kernel_memory",
    "kernel_module",
    "kernel_sync",
    "kernel_thread",
    "kernel_time",
    "kernel_utils",
    "mpeg",
    "network",
    "npdrm",
    "power",
    "rtc",
    "system",
    "umd",
    "utility",
    "videocodec",
})

SUBSYSTEM_BY_PREFIX = {
    # --- audio output and the SAS mixer ---
    "sceAudio": "audio",
    "sceSas": "audio",
    "sceVaudio": "audio",
    # --- compressed-audio decoders ---
    "sceAtrac": "audio_codec",
    "sceMp3": "audio_codec",
    # --- CPU caches and DMA copies ---
    "sceDmac": "cache_dma",
    "sceKernelDcache": "cache_dma",
    "sceKernelIcache": "cache_dma",
    # --- display, graphics engine, input ---
    "sceDisplay": "display",
    "sceGe": "ge",
    "sceCtrl": "input",
    "sceHprm": "input",
    # --- fonts ---
    "sceFont": "font",
    # --- file I/O ---
    "sceIo": "io",
    # --- video and stream demux ---
    "sceJpeg": "mpeg",
    "sceMpeg": "mpeg",
    "scePsmf": "mpeg",
    "sceMp4": "mpeg",
    # --- the Media Engine video boundary under a disc mpeg.prx (#286) ---
    "sceMpegBase": "videocodec",
    "sceMpegbase": "videocodec",
    "sceVideocodec": "videocodec",
    # sceAudiocodec is the Media Engine's audio codec, served beside the video one (#286).
    "sceAudiocodec": "videocodec",
    # --- network (fail-closed stubs) ---
    "sceHttp": "network",
    "sceNet": "network",
    "sceSsl": "network",
    "sceWlan": "network",
    # --- NP DRM keys ---
    "sceNpDrm": "npdrm",
    # --- power, UMD, clock ---
    "sceKernelPower": "power",
    "scePower": "power",
    "sceUmd": "umd",
    "sceRtc": "rtc",
    # --- system registry and console identity ---
    "sceOpenPSID": "system",
    "sceReg": "system",
    # --- utility dialogs and impose ---
    "sceImpose": "utility",
    "sceUtility": "utility",
    # --- kernel: interrupts ---
    "sceKernelCpuResumeIntr": "kernel_interrupt",
    "sceKernelCpuSuspendIntr": "kernel_interrupt",
    "sceKernelDisableSubIntr": "kernel_interrupt",
    "sceKernelEnableSubIntr": "kernel_interrupt",
    "sceKernelIsCpuIntrEnable": "kernel_interrupt",
    "sceKernelIsCpuIntrSuspended": "kernel_interrupt",
    "sceKernelRegisterSubIntrHandler": "kernel_interrupt",
    "sceKernelReleaseSubIntrHandler": "kernel_interrupt",
    # --- kernel: memory partitions, pools, TLS, SDK version ---
    "sceKernelAllocMemoryBlock": "kernel_memory",
    "sceKernelAllocPartitionMemory": "kernel_memory",
    "sceKernelAllocateTlspl": "kernel_memory",
    "sceKernelAllocateFpl": "kernel_memory",
    "sceKernelAllocateVpl": "kernel_memory",
    "sceKernelCancelFpl": "kernel_memory",
    "sceKernelCancelVpl": "kernel_memory",
    "sceKernelCreateFpl": "kernel_memory",
    "sceKernelCreateTlspl": "kernel_memory",
    "sceKernelCreateVpl": "kernel_memory",
    "sceKernelDeleteFpl": "kernel_memory",
    "sceKernelDeleteTlspl": "kernel_memory",
    "sceKernelDeleteVpl": "kernel_memory",
    "sceKernelDevkitVersion": "kernel_memory",
    "sceKernelFreeFpl": "kernel_memory",
    "sceKernelFreeMemoryBlock": "kernel_memory",
    "sceKernelFreePartitionMemory": "kernel_memory",
    "sceKernelFreeTlspl": "kernel_memory",
    "sceKernelFreeVpl": "kernel_memory",
    "sceKernelGetBlockHeadAddr": "kernel_memory",
    "sceKernelGetMemoryBlockAddr": "kernel_memory",
    "sceKernelGetTlsAddr": "kernel_memory",
    "sceKernelMaxFreeMemSize": "kernel_memory",
    "sceKernelGetCompiledSdkVersion": "kernel_memory",
    "sceKernelReferFplStatus": "kernel_memory",
    "sceKernelReferTlsplStatus": "kernel_memory",
    "sceKernelReferVplStatus": "kernel_memory",
    "sceKernelSetCompiledSdkVersion": "kernel_memory",
    "sceKernelSetCompilerVersion": "kernel_memory",
    "sceKernelTotalMemSize": "kernel_memory",
    "sceKernelTotalFreeMemSize": "kernel_memory",
    "sceKernelTryAllocateFpl": "kernel_memory",
    "sceKernelTryAllocateVpl": "kernel_memory",
    "sceKernelVolatileMem": "kernel_memory",
    # --- kernel: module loading and process exit ---
    "sceKernelExitGame": "kernel_module",
    "sceKernelExitGameWithStatus": "kernel_module",
    "LoadExecForUser_362A956B": "kernel_module",
    "sceKernelGetModuleGPByAddress": "kernel_module",
    "sceKernelGetModuleId": "kernel_module",
    "sceKernelLoadExec": "kernel_module",
    "sceKernelLoadModule": "kernel_module",
    "sceKernelQueryModuleInfo": "kernel_module",
    "sceKernelRegisterExitCallback": "kernel_module",
    "sceKernelSelfStopUnloadModule": "kernel_module",
    "sceKernelStartModule": "kernel_module",
    "sceKernelStopModule": "kernel_module",
    "sceKernelStopUnloadSelfModule": "kernel_module",
    "sceKernelUnloadModule": "kernel_module",
    # --- kernel: semaphores, event flags, mutexes, message boxes and pipes ---
    "sceKernelCancelEventFlag": "kernel_sync",
    "sceKernelCancelMsgPipe": "kernel_sync",
    "sceKernelCancelMutex": "kernel_sync",
    "sceKernelCancelReceiveMbx": "kernel_sync",
    "sceKernelCancelSema": "kernel_sync",
    "sceKernelClearEventFlag": "kernel_sync",
    "sceKernelCreateEventFlag": "kernel_sync",
    "sceKernelCreateLwMutex": "kernel_sync",
    "sceKernelCreateMbx": "kernel_sync",
    "sceKernelCreateMsgPipe": "kernel_sync",
    "sceKernelCreateMutex": "kernel_sync",
    "sceKernelCreateSema": "kernel_sync",
    "sceKernelDeleteEventFlag": "kernel_sync",
    "sceKernelDeleteLwMutex": "kernel_sync",
    "sceKernelDeleteMbx": "kernel_sync",
    "sceKernelDeleteMsgPipe": "kernel_sync",
    "sceKernelDeleteMutex": "kernel_sync",
    "sceKernelDeleteSema": "kernel_sync",
    "sceKernelLockLwMutex": "kernel_sync",
    "sceKernelLockMutex": "kernel_sync",
    "sceKernelPollEventFlag": "kernel_sync",
    "sceKernelPollMbx": "kernel_sync",
    "sceKernelPollSema": "kernel_sync",
    "sceKernelReceiveMbx": "kernel_sync",
    "sceKernelReceiveMsgPipe": "kernel_sync",
    "sceKernelReferEventFlagStatus": "kernel_sync",
    "sceKernelReferLwMutexStatus": "kernel_sync",
    "sceKernelReferMbxStatus": "kernel_sync",
    "sceKernelReferMsgPipeStatus": "kernel_sync",
    "sceKernelReferMutexStatus": "kernel_sync",
    "sceKernelReferSemaStatus": "kernel_sync",
    "sceKernelSendMbx": "kernel_sync",
    "sceKernelSendMsgPipe": "kernel_sync",
    "sceKernelSetEventFlag": "kernel_sync",
    "sceKernelSignalSema": "kernel_sync",
    "sceKernelTryLockLwMutex": "kernel_sync",
    "sceKernelTryLockMutex": "kernel_sync",
    "sceKernelTryReceiveMsgPipe": "kernel_sync",
    "sceKernelTrySendMsgPipe": "kernel_sync",
    "sceKernelUnlockLwMutex": "kernel_sync",
    "sceKernelUnlockMutex": "kernel_sync",
    "sceKernelWaitEventFlag": "kernel_sync",
    "sceKernelWaitSema": "kernel_sync",
    # --- kernel: threads, callbacks, delays, dispatch, profilers ---
    "sceKernelCancelCallback": "kernel_thread",
    "sceKernelCancelWakeupThread": "kernel_thread",
    "sceKernelChangeCurrentThreadAttr": "kernel_thread",
    "sceKernelChangeThreadPriority": "kernel_thread",
    "sceKernelCheckCallback": "kernel_thread",
    "sceKernelCreateCallback": "kernel_thread",
    "sceKernelCreateNotifyCallback": "kernel_thread",
    "sceKernelCreateThread": "kernel_thread",
    "sceKernelDelaySysClockThread": "kernel_thread",
    "sceKernelDelayThread": "kernel_thread",
    "sceKernelDeleteCallback": "kernel_thread",
    "sceKernelDeleteNotifyCallback": "kernel_thread",
    "sceKernelDeleteThread": "kernel_thread",
    "sceKernelExitDeleteThread": "kernel_thread",
    "sceKernelExitThread": "kernel_thread",
    "sceKernelExtendThreadStack": "kernel_thread",
    "sceKernelGetCallbackCount": "kernel_thread",
    "sceKernelGetThreadCurrentPriority": "kernel_thread",
    "sceKernelGetThreadExitStatus": "kernel_thread",
    "sceKernelGetThreadId": "kernel_thread",
    "sceKernelGetThreadStackFreeSize": "kernel_thread",
    "sceKernelCheckThreadStack": "kernel_thread",
    "sceKernelGetThreadmanIdList": "kernel_thread",
    "sceKernelGetThreadmanIdType": "kernel_thread",
    "sceKernelNotifyCallback": "kernel_thread",
    "sceKernelReferCallbackStatus": "kernel_thread",
    "sceKernelReferGlobalProfiler": "kernel_thread",
    "sceKernelReferSystemStatus": "kernel_thread",
    "sceKernelReferThreadProfiler": "kernel_thread",
    "sceKernelReferThreadRunStatus": "kernel_thread",
    "sceKernelReferThreadStatus": "kernel_thread",
    "sceKernelReleaseWaitThread": "kernel_thread",
    "sceKernelResumeDispatchThread": "kernel_thread",
    "sceKernelResumeThread": "kernel_thread",
    "sceKernelRotateThreadReadyQueue": "kernel_thread",
    "sceKernelSleepThread": "kernel_thread",
    "sceKernelStartThread": "kernel_thread",
    "sceKernelSuspendDispatchThread": "kernel_thread",
    "sceKernelSuspendThread": "kernel_thread",
    "sceKernelTerminateDeleteThread": "kernel_thread",
    "sceKernelTerminateThread": "kernel_thread",
    "sceKernelWaitThreadEnd": "kernel_thread",
    "sceKernelWakeupThread": "kernel_thread",
    # --- kernel: system time, alarms, virtual timers, libc clock ---
    "sceKernelCancelAlarm": "kernel_time",
    "sceKernelCancelVTimerHandler": "kernel_time",
    "sceKernelCreateVTimer": "kernel_time",
    "sceKernelDeleteVTimer": "kernel_time",
    "sceKernelGetSystemTime": "kernel_time",
    "sceKernelGetVTimerBase": "kernel_time",
    "sceKernelGetVTimerTime": "kernel_time",
    "sceKernelLibcClock": "kernel_time",
    "sceKernelLibcGettimeofday": "kernel_time",
    "sceKernelLibcTime": "kernel_time",
    "sceKernelReferVTimerStatus": "kernel_time",
    "sceKernelSetAlarm": "kernel_time",
    "sceKernelSetSysClockAlarm": "kernel_time",
    "sceKernelReferAlarmStatus": "kernel_time",
    "sceKernelSetVTimerHandler": "kernel_time",
    "sceKernelSetVTimerTime": "kernel_time",
    "sceKernelStartVTimer": "kernel_time",
    "sceKernelStopVTimer": "kernel_time",
    "sceKernelSysClock2USec": "kernel_time",
    "sceKernelUSec2SysClock": "kernel_time",
    # --- kernel: stdio, debug output, GPIO, libc memory/string helpers ---
    "memset": "kernel_utils",
    "moduleLogPrint": "kernel_utils",
    "printf": "kernel_utils",
    "snprintf": "kernel_utils",
    "sceKernelGetGPI": "kernel_utils",
    "sceKernelMemcpy": "kernel_utils",
    "sceKernelMemset": "kernel_utils",
    "sceKernelPrintf": "kernel_utils",
    "sceKernelUtilsMt19937": "kernel_utils",
    "sceKernelSetGPO": "kernel_utils",
    "sceKernelUtilsMd5": "kernel_utils",
    "sceKernelUtilsSha1": "kernel_utils",
    "sceKernelStderr": "kernel_utils",
    "sceKernelStdin": "kernel_utils",
    "sceKernelStdout": "kernel_utils",
    "strlen": "kernel_utils",
}
