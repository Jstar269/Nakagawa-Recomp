# Behaviour specification — cooperative PSP thread scheduler

Status: spec — no code in this document. Written under the campaign protocol
(`../INDEPENDENCE_CAMPAIGN.md` §5) as a **spec-session** output: the derived
implementation (`src/rt/sched.c`, sal063 lineage, ledger record `scheduler`)
was readable while writing, and nothing from it is reproduced here beyond the
interface spellings §2 fixes as `SEAM:` identifiers.

**Re-scope.** The clean-room scheduler rewrite this spec was written for
is no longer planned: [#340](https://github.com/Jstar269/nakagawa-recomp/issues/340) was closed as not planned, and working inherited code is no longer
rewritten only to make it original (`../INDEPENDENCE_CAMPAIGN.md`). The spec stays as a behaviour
reference; the derived `src/rt/sched.c` is the shipped scheduler. The rank below is the campaign's
original order.

Rank: first (campaign §6, item 1). The scheduler is the permanent host
boundary every LLE domain crosses, it owns the strongest source-owned tests
in the tree, and LLE PR 6 needs its fatal-signal consumption defined before
that PR lands.

## 0. Scope, workspace, and reading rule

**In scope.** Guest-visible thread semantics: lifecycle, priority selection,
blocking waits and their timeouts, wake banking, join/exit-status capture,
interrupt and dispatch suspension, the monotonic guest timeline and its
display observations, callback waiting and dispatch discipline, role-UID
capture, and the exact seam identifiers in §2 that unchanged callers
(`src/rt/hle.c`, `src/rt/driver.c`, `src/rt/recomp.c`, `src/rt/guest_interp.c`,
generated-code yield points) invoke.

**Out of scope (carry-over symbols).** The same translation unit today also
provides boot diagnostics, guest-PC profiler hooks, and a field-writer
intercept consumed through yield points. The implementation re-provides those
symbols with behaviour per their header comments in `src/rt/recomp.h`,
unchanged and unextended; they receive no new specification here and must not
gain PSP-semantic behaviour. Host context mechanism (`src/rt/sr_coro.h`,
fibres on Windows / ucontext where supported) is an unchanged given header:
the implementation uses it, never re-specifies it.

**Reading rule.** Every numbered behaviour cites `[Cn]` from the citation
catalog (§9) or is marked `project decision` with its rationale. A fact with
neither is a defect in this spec — file it before implementing.

**Workspace allow-list** (campaign §5.2: export exactly these, no `.git`,
record the inventory with SHA-256):

- this spec;
- ABI headers the implementation must satisfy: `src/rt/recomp.h`,
  `src/rt/sr_coro.h`, `tests/native/sr_coro_selftest.c` (usage example only),
  `src/rt/intr_conformance.h` (conformance contract, read-only);
- landing LLE headers for seam positions only (read-only, may move before
  admission — re-check at build time): `src/rt/cpu_lle.h`,
  `src/rt/domain_mode.h` on `main` (landed with #219 and #223);
- black-box tests (§8);
- minimum build files to compile the above.

**Deletion list.** No derived file is in the allow-list. If the export
contains `src/rt/sched.c`, `src/rt/hle.c`, `src/rt/driver.c`,
`src/rt/recomp.c`, `src/ref/*`, or any file under `build/`, `logs/`,
`oracle/`, `place_game_here/`, delete it and record the deletion before
starting. The pre-replacement `sched.c` and any upstream text must never
enter the clean directory — the admission similarity check runs outside it.

## 1. Component role

The scheduler multiplexes PSP threads onto host execution contexts. Guest
code is straight-line translated C that cannot suspend mid-call-stack, so
each guest thread runs on its own host context and the single shared
`CpuState` register file follows whichever thread is running [C1], [C2].
Preemption is cooperative at yield points the code generator emits at
function entries and loop back-edges; when the scheduler is inactive those
yield points are inert no-ops that change nothing observable [C1].

The scheduler never invents PSP semantics: unknown operations fail closed
and missing behaviour stays visible [C3], [C4].

## 2. Normative interface (`SEAM:` identifiers)

Spellings are fixed because the callers listed in §0 are unchanged by this
rewrite. These identifiers are project seam names defined by this spec, not
upstream expression; the admission similarity check exempts exactly this
table plus ABI names from §3. `SEAM:` marks each fixed spelling.

Thread lifecycle: `SEAM: sched_init` (bind the shared CpuState before any
guest execution), `SEAM: sched_run` (run from the entry thread with entry
address, argument length, argument pointer), `SEAM: sched_create_thread`
(entry address, priority, stack size → UID, or zero on exhaustion),
`SEAM: sched_start_thread` (UID, argument length, argument pointer →
launch the dormant thread), `SEAM: sched_exit_current` (non-delete exit;
signed-negative status values normalise to an illegal-argument indication
— project decision pinned by black-box tests [C5]),
`SEAM: sched_exit_current_unchecked` (raw status for non-ThreadMan
teardown paths), `SEAM: sched_exit_current_delete` (exit and remove the
thread object), `SEAM: sched_set_priority` (change priority),
`SEAM: sched_terminate_thread`, `SEAM: sched_delete_thread`,
`SEAM: sched_is_dormant`, `SEAM: sched_current_uid` (zero when no thread
is current — PSP ABI fact [C6]), `SEAM: sched_current_priority`.

Blocking and time: `SEAM: sched_delay_current` (block the running thread
for a microsecond count — a delay always parks, even for zero; the
`sceKernelDelayThread`/`sceKernelDelayThreadCB` handlers return before
delaying for zero, per PSP-3001 6.6.1 measurements, and take their own
delay through `sched_delay_thread_current`, §10),
`SEAM: sched_block_on` (block until the matching wake),
`SEAM: sched_block_on_timeout` (block until wake or microsecond timeout;
returns true on timeout), `SEAM: sched_wake` (ready every thread blocked
on the object), `SEAM: sched_wake_one_object_waiter` (ready one named
thread), `SEAM: sched_preempt` (yield now if a higher-priority thread is
ready), `SEAM: sched_vtime_us`, `SEAM: sched_vtime_deadline_after`
(saturating addition — project decision, overflow must never wrap a
deadline into the past), `SEAM: sched_vtime_refresh`,
`SEAM: sr_hle_advance_time` (the single guest-time charge entry),
`SEAM: sched_wait_vblank_start` (always blocks to the next vblank start
edge), `SEAM: sched_wait_vblank` (returns true without blocking when
already inside the vblank interval, else blocks and returns false).

Sleep/wakeup banking: `SEAM: sched_thread_sleep`,
`SEAM: sched_thread_sleep_cb` (callback-receiving sleep variant),
`SEAM: sched_thread_wakeup` (banks the wake when the target is not
asleep), `SEAM: sched_thread_cancel_wakeup` (UID zero means current
thread), `SEAM: sched_current_has_pending_wakeup`.

Join: `SEAM: sched_set_current_join_target`,
`SEAM: sched_clear_current_join_target`,
`SEAM: sched_take_current_join_result` (consuming take),
`SEAM: sched_current_join_result_pending` (non-consuming peek),
`SEAM: sched_thread_exit_status`.

Interrupts and dispatch: `SEAM: sched_suspend_interrupts` (returns the
previous enable state), `SEAM: sched_resume_interrupts` (restores a prior
state), `SEAM: sched_interrupts_enabled`,
`SEAM: sched_suspend_dispatch`, `SEAM: sched_resume_dispatch`,
`SEAM: sched_dispatch_enabled`, `SEAM: sched_current_suspended_dispatch`
(dispatch is off and the running thread turned it off),
`SEAM: sched_wait_permitted` (state-only
query: interrupts enabled AND dispatch enabled; carries no blocking policy
itself — each handler asks at its own point [C1]),
`SEAM: sched_raise_interrupt` (latch a source; delivery happens at a
scheduler boundary, never inline), `SEAM: sched_pending_interrupts`,
`SEAM: sched_is_intr_context`, interrupt source constants
`SEAM: SCHED_INTR_VBLANK` (value 1, coalescing display source) and
`SEAM: SCHED_INTR_GE` (value 2, reserved until its handler lands).

Display observations: `SEAM: sched_display_current_hcount`,
`SEAM: sched_display_accumulated_hcount`,
`SEAM: sched_display_is_vblank`,
`SEAM: sr_display_advance_vcount` (period accounting, separate from
vblank servicing), `SEAM: sr_vblank_quantum_due`.

Callbacks: `SEAM: sched_set_current_cb_wait`,
`SEAM: sched_wake_callbacks`, and the per-thread mark that a
callback body is running, `SEAM: sched_current_callback_enter`,
`SEAM: sched_current_callback_leave` and `SEAM: sched_current_in_callback`
(a thread restarted from its entry is inside none); argument packing and single-callback
dispatch follow the static-inline helpers in `src/rt/recomp.h`, which are
given (unchanged) headers, not specified here.

Roles and status: `SEAM: SR_ROLE_UID_NONE` (value all-bits-one; the only
representation of "no role" — project decision [C5]),
`SEAM: sched_root_uid`, `SEAM: sched_worker_uid`,
`SEAM: sched_launcher_uid`, `SEAM: sched_role_uid_captured`,
`SEAM: sched_uid_is_root`, `SEAM: sched_uid_is_worker`,
`SEAM: sched_uid_is_launcher`, `SEAM: sched_current_is_worker`,
`SEAM: sched_current_is_launcher`, `SEAM: sched_thread_run_status` filling
the `SEAM: SrThreadRunStatus` record whose fields mirror the PSP thread
status structure [C6], `SEAM: CTRL_WAIT_OBJ` (project-coined wait-object
constant, value `0xC471D000`, for controller blocking reads).

Yield and switch globals: `SEAM: sr_sched_on`, `SEAM: sr_timeslice`,
`SEAM: sr_yield`, `SEAM: SR_YIELD` macro behaviour per its header comment
(timeslice decrement, program-counter handoff before switching) [C1].

Teardown seam: `SEAM: sr_hle_release_thread_resources` (release HLE-side
resources when a thread object goes away; ordering pinned by [C5]).

Consumed symbols that carry no `SEAM:` marker above are mapped in §10. The
coverage test `SpecSeamCoverageTests` in `tools/test_sched_invariants.py` checks
every outside consumer against the two mappings together.

## 3. Behaviour

### 3.1 Lifecycle and states

A thread is dormant after creation until started; only ready threads are
eligible; exactly one thread is running; blocked/sleeping threads are
excluded from selection until their wake condition fires; exited threads
stay queryable for exit status until deleted [C6], [C5]. Creating outside
table or stack-arena capacity fails with a zero UID, never a partial
thread [C5]. Entry-function return is thread exit (the guest has no other
way out of its root call) [C5]. Terminate removes eligibility without
deleting the object; delete removes the object; double-delete and
terminate-after-delete fail closed [C3], [C5]. A new thread's k0 points at
the top 0x100 bytes of its own stack, and that block is zero except the
thread UID at +0xc0, the stack base at +0xc8 and all-ones words at +0xf8 and
+0xfc, also when the stack reuses memory an earlier thread wrote (measured:
docs/HARDWARE_ORACLE.md PSP-THREAD-K0-001). The scheduler keeps no libc state
of its own for a thread.

### 3.2 Priority selection and preemption

Strict priority wins; ready threads of equal priority run first in, first
out: a thread that becomes ready goes behind them, one that a stronger
thread interrupted goes on first (PSP-recorded, pspautotests
`tests/threads/scheduling/readyqueue.expected` and
`vblankwake.expected`, #5644); a sleeping, blocked, or dormant thread never wins over a ready one; a running thread that
becomes non-runnable loses the CPU at the next boundary [C5], [C7]. An
expired timed wait promotes its thread into strict-priority contention
rather than granting the CPU directly [C5]. Retail firmware's allocator
mutations assume interrupt suspension also suppresses preemption on the
single CPU [C1]. The timeslice sets how often the scheduler checks for events.
The runtime does not rotate equals on a timer. A thread that spins waiting
for a peer of equal priority can therefore hang. A stronger ready thread
runs at the next eligible check [C1], [C5].
When dispatch is suspended, each explicit rotation moves the current head
to the back, including a runner whose place a handler already reserved.
Two rotations take M A B to A B M and then B M A. These deferred orders
are project policy tested with synthetic threads. The PSP records above
cover the ordinary queue orders.

### 3.3 UIDs

UIDs are allocator outcomes, never configuration: internally consistent,
unique among live objects, never reused while queryable state survives,
and never zero for a real thread (zero is PSP's "current thread" value)
[C6]. The starting value and stride are a project decision (not
guest-visible: handlers and traces must treat UIDs as opaque — the
established internal-consistency rule [C8]); the role accessors in §2 fail
closed on uncaptured roles and never treat UID zero as a captured role
[C5].

### 3.4 Monotonic guest time

One authoritative microsecond timeline. Reading any time API never advances
it; it advances only at scheduler/emulation progression boundaries via the
single charge entry; updates are forward-only so host clock corrections can
never move guest time backward [C1]. Delay deadlines, timeout deadlines,
and remaining-time computations all derive from this timeline through the
shared refresh/deadline/block plumbing — no wait object duplicates time
arithmetic [C1]. Calendar (RTC) reads map the same timeline through a
one-time epoch offset sampled at first RTC use; thereafter they are pure
guest-time arithmetic [C1]. The local-time offset is the console's time
zone setting, owned outside the scheduler and never the host's (#1382).
In turbo mode time is fully
deterministic at scheduler boundaries and never host-dependent [C1].
With no runnable thread, a virtual clock (turbo or deterministic) advances to the earliest
finite wait, timed source or VBLANK. Only running work is charged a slice. Each intervening
VBLANK is serviced before the next pick when interrupts permit, including an edge at the
deadline. The display source owns the fractional carry. A paced run samples host time and
may wake late. These are project scheduling choices (#1296, #6101).
A step can reach a deadline that readies nobody, such as a timer whose handler wakes no thread. The
scheduler then goes round again, as on the paced clock, while a wake-up is still ahead (project
decision, #4083: it used to end the run there).
When every waiting thread has an untimed wait and only an enabled guest VBLANK handler could still
ready one, the run goes on for up to 64 guest VBLANKs on which a handler ran and no thread became
ready, then ends by name as without a handler (project decision, #5926).
The count starts when nothing else is ahead: an alarm or a timer that wakes nobody may still have told
the VBLANK handler to do so, however far away it was. It starts again whenever a thread runs, also one
that a virtual clock's jump over its delay made ready (both project decision, #5926; no PSP measurement).
So a stuck game whose VBLANK handler sets an alarm at least once every 64 VBLANKs goes on without the name
`GUEST_DEADLOCK`, as with a timer that repeats and as a PSP, which has no such limit, would wait for ever;
and the limit can be up to two VBLANKs short, as one pass can deliver a VBLANK before the alarm in it
(both project decision, #5926; no PSP measurement).
A thread that is ready but suspended counts as waiting in both rules: a timer's or a VBLANK's handler
may still resume it, and an alarm for it runs when it is due, not at the next VBLANK
(project decision, #4083, #5926; no PSP measurement of a resume from a handler).

### 3.5 Sleep/wakeup banking and join

Wake-before-sleep is not lost: a wakeup against a non-sleeping thread banks
exactly one count, a subsequent sleep consumes it instead of blocking, and
cancel clears the bank (UID zero addresses the current thread) [C6], [C5].
Exiting records the status for joiners; the take operation consumes once;
the peek operation never consumes [C5]. Waking an unrelated sleeping thread
as a side effect of an exit path is forbidden — exits wake only their
joiners [C5].

### 3.6 Interrupts, dispatch suspension, wait permission

Suspend returns prior state; resume restores exactly that state (nestable
by construction) [C6], [C5]. While masked, the display source keeps running
but the interrupt-gated counter stops (see §3.7); elapsed periods collapse
into one coalesced pending indication rather than replaying [C9]. Clearing
the mask is itself a timeline boundary: periods already due before the
clear are consumed first, so a period that elapsed while enabled is never
misclassified as masked [C1]. Raising a source latches it; servicing
happens at scheduler boundaries in interrupt context; handler execution
preserves the interrupted frame and restores it afterwards [C10], [C5].
Suspending thread dispatch (the `sceKernelSuspendDispatchThread` pair) is
independent of interrupt masking; blocking handlers consult the combined
state-only query at their own point after their own validation, and a
universal pre-handler gate is explicitly ruled out [C1]. Blocking where
waits are not permitted returns PSP's cannot-wait error, never a silent
park and never fabricated success [C6], [C3].
The GE completion source (a finish callback that waited for interrupts to be
resumed; with `SR_GE_TIMING=1`, issue #1296, a drawing list's completion
time; and with `SR_GE_THREAD=1`, issue #4276, a list the GE thread has ended) is serviced the same way: after any owed display episode and before alarms, in interrupt
context, and only while interrupts are enabled; while a thread waits, its
deadline is an idle wake source. One resume differs: when a masked window owes
its own display episode and none was owed before it, the alarms and VTimers due
at the resume run first, by due time and one call each, then the display
episode, then the GE completion. A PSP runs an alarm before that display episode
(`PSP-HLE-INTR-002`, `docs/HARDWARE_ORACLE.md`); where the GE completion goes is
an unmeasured choice. A drawing list's time comes from the GE time
model in `src/rt/ge.c`, measured on a PSP-3000 (issue #1296,
`CASE=ge-timing`). Project decision.

### 3.7 Vblank waits and display observations

Wait-for-vblank-start always blocks to the next start edge, even inside the
interval; wait-for-vblank returns immediately (true) inside the interval and
blocks (returning false) outside it [C6], [C5]. The display source and the
delivered counter are different quantities: the HCOUNT source runs at the
rational 60000/1001 Hz model regardless of masking, while the guest-visible
VCOUNT advances only when the scheduler latches elapsed source periods —
plus zero when a mask crossed no period, plus exactly one when it crossed
one or more (hardware-measured; never N) [C9]. Servicing (framebuffer,
interrupt, callback side effects) runs at most once per latched event and
never re-increments the counter [C1]. Vblank-only waits are not deadlocks
and unwakeable vblank states are reported, not hung [C5]. Enabled-but-starved
multi-period servicing stays corroborative-only until measured [C9].

The Lite presenter may reuse an exact comparison of an unchanged software
scanout, or an accepted snapshot, during the same VBLANK service batch.
Guest handlers, VBLANK host hooks, auto-load processing, pending GE finish
callbacks, and active cheat applications invalidate the observation before
they can write guest memory. The scheduler clears it when the batch ends.
Each delivered VBLANK still services its interrupts, callbacks, and display.
Changes between delivered episodes can still produce distinct pictures. This
is a host optimization and applies only to Lite and the HLE test fixture.

### 3.8 Callbacks

Callback functions take (notify count, notify argument, registered common
argument) in the first three argument registers — PSP ABI fact [C6]. Each
armed callback runs as a nested call on the owning thread's live register
file touching only what a real branch-and-link sets; the full pre-call
snapshot is restored on return; callee-saved state and the guest stack are
the callback's own prologue/epilogue responsibility per the MIPS calling
convention [C11]. A callback returning nonzero is automatically deleted
[C6], [C5]. A callback notified while its thread waits runs before that wait
returns, also when the wait is completed before the thread runs again.
A sleeping callback-wait consumes a wake banked during dispatch;
dispatch reports the total serviced count; notifying a non-waiting thread
is a no-op [C5]. The existing header comment cites an emulator
implementation for the argument order — this spec replaces that citation
with [C6] plus the black-box packing test in §8; the implementation must
never cite the emulator.

### 3.9 Roles and title configuration

Role UIDs capture whichever UID the allocator gave the thread that took the
role; unconfigured entries are inert and historical launcher/worker UIDs are
ordinary threads when unconfigured [C5]. The title-configuration binding
surface itself is unchanged project-owned interface (not derived code) and
is out of scope except that role capture keeps working through it [C5].

### 3.10 LLE seam (PR 6 forward reference)

The implementation exposes the consumption point for the import seam's
fatal signal and for exception/interrupt delivery metadata as defined by
the landing LLE headers (`cpu_lle.h` flow kinds, `domain_mode.h` lock and
mode table) [C12]. It implements the scheduler side only — table locking
order, fatal-signal propagation to thread teardown, delivery at scheduler
boundaries — and invents no LLE policy: the LLE lane owns the producers.
If those headers moved since this spec, the implementation follows the
landed versions and records the exact base in the provenance record.

### 3.11 Failure policy

Invalid UIDs, double teardown, waits in non-waitable context, unmapped
interrupt sources, and vblank waits with no display owner all fail closed
with the PSP error or handler-level rejection the black-box tests assert —
never success, never a hang, never a latch that hides the gap [C3], [C4], [C5].

## 4. Non-requirements (explicitly not specified)

Host context mechanism and stack layout; timeslice quantum counts;
diagnostic/log categories and formats (minimal presence-only logging is
acceptable); profiler and boot-probe internals beyond §0 carry-over;
performance characteristics; any behaviour of excluded HLE (audio, ISO,
PGF, PGD) beyond failing through the existing seams; title-specific
threading quirks — a title profile describes titles, never behaviour
[C13].

## 5. Independence constraints

- Upstream text in the authoring context: the spec session read the derived
  `sched.c` and its history; the implementation session must not (allow-list
  §0). Record both facts in the provenance entry.
- The `sched_*`/`sr_*`/`SCHED_*`/`CTRL_WAIT_OBJ`/`SrThreadRunStatus`
  spellings in §2 are spec-defined seam identifiers. All other names,
  decompositions, helper shapes, and constant orderings must be the
  implementer's own; identical helper decomposition or control-flow shape
  with renamed identifiers fails review regardless of the similarity score.
- Sony API names (thread, error, callback, status identifiers) are ABI
  facts [C6]; PSP error values and GE/interrupt encodings likewise. Citing
  them is required, and the similarity check's identifier exemption covers
  only §2 plus these ABI names.
- The old implementation may serve as a black-box oracle only: same inputs
  in, compare guest-visible outputs, localise divergences without reading
  its code; resolve every divergence from this spec and [C1]–[C13], with
  hardware envelopes [C9] outranking both implementations.

## 6. Similarity admission for this item

Run the proposed similarity check of campaign §5.1 at admission, candidate
= new `src/rt/sched.c` (+ touched declaration lines in `src/rt/recomp.h`,
if any), reference = pre-replacement `sched.c` at the recorded base:
normalised token-trigram overlap below 0.15 after exempting §2/ABI
identifiers and includes; no identical 6-line run outside cited-ABI tables;
constant orderings above 8 entries justified or reordered. Calibrate the
thresholds on this item before they bind later items (campaign open
question 7). Attach the report to the provenance record either way.

## 7. Provenance record fields (fill at admission)

Classification proposed: `project-authored-independent`. Behaviour sources:
this spec + [C1]–[C13] by section. Upstream consulted by spec session: yes
(derived `sched.c`, recorded here); by implementation session: no (workspace
inventory attached). Evidence tiers claimed: S for PSPSDK/MIPS-convention
contracts, H for hardware-envelope-backed cells (§3.7 mask rule and any Loop
C cells available at admission), project-decision for §3.2-quantum/§3.3
allocation/§3.5-ordering details pinned by [C5]. Commit that replaced the
old code: (fill). Maintainer attestation: (maintainer signs; agents do not).

## 8. Black-box test plan (what the implementation session receives)

Existing (all source-owned, game-input-free; all must pass unmodified):

1. `sched-selftest` build target running `tests/native/sched_selftest.c`
   (about 130 test functions: selection fairness, lifecycle, timeouts, exit-status
   normalisation, callbacks, clocks, vblank edges, interrupt frames).
2. `python tools/test_sched_invariants.py` (scheduled-behaviour invariants).
3. `hle-thread-selftest` build target + `python tools/test_callback_correctness.py`
   (production HLE handlers through registered NIDs against the new scheduler).
4. `production-smoke` and `production-smoke-gap` make targets (real driver,
   scheduler startup, AOT-gap interpreter crossing).
5. `cosim-selftest` (AOT/interpreter agreement across CALL/TAIL cells) and,
   once landed, the PR 6/PR 8 LLE-mode assertions that touch §3.10.
6. `python tools/test_intr_waits_matrix.py` (intr-conformance totals).

To author at implementation time (from sources, not from the old code):

1. A timeout-remaining arithmetic test derived from §3.4 (deadline
   construction + refresh-only advancement), citing [C1].
2. Any Loop C kernel cells measured by admission time (banked-wakeup
   races, callback ordering, pending-state visibility), citing envelope
   IDs; unmeasured cells stay project-decision with the test asserting the
   specified behaviour, never the hardware's.

Negative tests (must fail closed, never hang the harness): double delete,
terminate-after-delete, wait where waits are not permitted, join-take
twice, vblank wait with display disabled, callback notify on a non-waiting
thread, suspend/resume state restoration depth. Timeouts bound every
blocking test; a test that needs a wall-clock wait uses the turbo
(deterministic) mode.

## 9. Citation catalog

- [C1] `docs/ARCHITECTURE.md` — scheduler/coroutine model, clock ownership
  (reads never advance; single charge entry; RTC epoch; turbo
  determinism), display-timeline model (source latch vs serviced episode,
  suspend/resume consumption rule), yield-point contract.
- [C2] `src/rt/sr_coro.h` — host coroutine primitive interface (given,
  unchanged).
- [C3] `AGENTS.md` §6 — fail-closed evidence rules (no fake success, no
  hidden gaps, no latch hacks).
- [C4] `docs/ARCHITECTURE.md` HLE-boundary section — unknown operations
  stay visible; missing behaviour fails rather than fabricating.
- [C5] `tests/native/sched_selftest.c` + `tools/test_sched_invariants.py` —
  source-owned behavioural expectations (selection, lifecycle, banking,
  join, callbacks, clocks, vblank edges, interrupt frames, exit-status
  normalisation, role inertness). Tests are behaviour definitions here,
  not just checks.
- [C6] PSPSDK public headers (pspdev/pspsdk,
  `https://github.com/pspdev/pspsdk`): kernel thread/error/callback/status
  declarations — exact header paths and the pin to be confirmed by the
  implementation session against `tools/pspsdk_sync.py` and the lockfile;
  Sony NIDs, error codes, `SceKernelCallbackFunction` signature, UID-zero
  current-thread convention, and the thread-status record layout are ABI
  facts from this source.
- [C7] `docs/research/PSP_THREADING_SEMANTICS.md` — frozen thread-lifecycle
  research and bounded evidence classes (CT/ST oracle itself NOT_RUN;
  reused lifecycle facts as marked).
- [C8] `src/rt/hle.c` header comment — internal-consistency rule for UIDs
  and allocation addresses (project-established; functional equivalence is
  checked by call sequence, not by identifier values).
- [C9] `docs/HARDWARE_ORACLE.md` measured index + `docs/ARCHITECTURE.md`
  display section — masked-window +0/+1 rule (12/12 per delay,
  HARDWARE_MEASURED), HCOUNT source independence, device period
  calibration; enabled-starved multi-period behaviour stays
  CORROBORATIVE_ONLY.
- [C10] `src/rt/intr_conformance.h` — interrupt registration/enable/latch/
  resume/delivery contract the implementation must satisfy.
- [C11] MIPS calling convention (MIPS32 Architecture for Programmers,
  Volume II — cf. the precedent citation of revision 2.62 in
  `src/rt/fp_convert.h`): argument registers, return register, link
  register, callee-saved discipline for nested guest calls.
- [C12] LLE Phase 1 headers (`cpu_lle.h`, `domain_mode.h`, on `main` since
  #219 and #223): flow kinds, COP0-adjacent transfer
  metadata positions, domain table lock and HLE-default rule — seam
  positions only.
- [C13] `docs/TITLE_PROFILE_ARCHITECTURE.md` — title profiles describe,
  never implement; no title identity in generic code.

## 10. Consumed-symbol map

Every scheduler symbol with external linkage that a source file or tool outside
`src/rt/sched.c` consumes must be mapped, either by a `SEAM:` marker in §2 or by a
row below. `SpecSeamCoverageTests` in `tools/test_sched_invariants.py` enforces this
and also fails on a row that names an undeclared symbol, a missing section, or a
duplicate. The rows add no seam names and change no caller; each states what the
consumed entry point must do. Each row cites [Cn] or is a project decision with its
rationale, per the reading rule in §0.

| Symbol | Section | Contract |
| --- | --- | --- |
| `sched_delay_current_dispatching` | §2 | Blocks the running thread as `sched_delay_current` does, except that its deadline is not honoured in the scheduling decision its own block causes: that decision dispatches another ready thread, of any priority, first. From the next decision on, the wait ends at its deadline as `sched_delay_current`'s does; with no other thread ready the next decision resumes it. Project decision (Ace Mode's `load=fast` skip, `docs/ENHANCEMENT_CONTRACT.md` 11.3.10, which promises that ready threads of any priority run while a skipped wait blocks): a 1 µs deadline can already be over when the scheduler next samples its clock, and the waiter would then win that decision again at its own priority. `sceKernelDelayThread` keeps `sched_delay_current`'s block, which it takes through `sched_delay_thread_current`. |
| `sched_delay_thread_current` | §2 | The delay of `sceKernelDelayThread`, `sceKernelDelayThreadCB`, `sceKernelDelaySysClockThread` and `sceKernelDelaySysClockThreadCB` themselves. Blocks the running thread exactly as `sched_delay_current` does (same deadline on the guest timeline, §3.4, same promotion when it expires, §3.2) and marks the wait as the guest's own delay for as long as it lasts; that mark is what lets `sched_release_thread_delay` end it. A wake result still pending from an earlier wait is dropped at entry, so only a release of this delay is answered. Returns 1 and writes the release's result when a release ended the delay; returns 0 when the delay ended any other way (its deadline, or the callback wake of a callback-receiving delay) and, without blocking, when no thread is running. A delay the runtime takes inside another call (a GE, audio or codec wait) keeps `sched_delay_current` and is never marked. Project decision: the mark separates the one delay whose release a guest can observe from the runtime's internal waits, which no guest call may cut short; the `hle-thread-selftest` target (§8) asserts both through the registered handlers. |
| `sched_partition_alloc_high` | §3.2 | Carves a High block of the user partition (sceKernelAllocMemoryBlock placement 1) from the same descending arena as thread stacks: the highest address in a free range below `ceiling` that holds `size`, honouring the partition's refusal. Returns 1 with the low address in `base_out`, or 0 when no range fits or `size` is 0. Project decision: on a PSP High blocks and thread stacks share the top of the user partition (uOFW sysmem, pspautotests sysmem/memblock.expected), so one arena serves both. |
| `sched_partition_alloc_high_aligned` | §3.2 | `sched_partition_alloc_high` with the block's low address rounded down to `align`, a power of two (1 for none): in the highest free range below `ceiling`, (its top - `size`) rounded down, the HighAligned (type 4) rule a PSP-3000 measured (PSP-KERNEL-PARTITION-001, `docs/HARDWARE_ORACLE.md`). A range whose rounded-down address falls below its own base is passed over for the next lower one, so a block never starts over memory in use. Returns 0 for an `align` of 0 or one that is not a power of two. Project decision, inferred and not measured: which range a PSP takes when free memory is fragmented (the measurement had one free range). |
| `sched_partition_release_high` | §3.2 | Returns a High block to the shared descending arena, merging it with its free neighbours as a released stack is. Project decision, as for `sched_partition_alloc_high`. |
| `sched_dump_threads` | §0 | Diagnostic dump of the thread table, carried over under §0. It reads scheduler state and guest memory for logging and changes no guest-visible state. Project decision: a carry-over diagnostic with no PSP semantics. |
| `sched_for_each_thread_cpu` | §0 | Visits every live (not deleted) guest thread in table order with its UID, state, priority, wait object and registers: the running thread's live `CpuState`, the others' saved one. The replay checkpoints digest them (`src/rt/replay_checkpoint.c`, #2147). It reads scheduler state and changes no scheduler or guest-visible state. Project decision: a diagnostic with no PSP semantics. |
| `sr_import_nid` | §0 | NID of the import the running guest thread is inside, valid while `sr_import_active` is nonzero. `sr_syscall` sets it around its handler and restores the outer value on return; the scheduler keeps it per thread across switches and records it at each block for the flight recorder's thread snapshot. It changes no guest-visible state. Project decision: a diagnostic with no PSP semantics (public issue #320). |
| `sr_import_active` | §0 | Nonzero while the running guest thread is inside an import, under the same rules as `sr_import_nid`. A block outside any import records no import NID. It changes no guest-visible state. Project decision: a diagnostic with no PSP semantics (public issue #320). |
| `sr_service_call` | §0 | The recorded service call the running guest thread is inside: its number, caller and NID, or number 0 outside one and while the flight recorder's service class is off. `sr_syscall` sets it and restores the outer value under the same rules as `sr_import_nid`, and the scheduler keeps it per thread across switches. Each block and resume of the thread inside such a call is a record of it, and so is the thread's end there, which ends the call and those around it. It changes no guest-visible state. Project decision: a diagnostic with no PSP semantics (public issue #5330). |
| `s_cpu` | §1 | Shared `CpuState` pointer that the running thread's register file follows. Within the scheduler it is written only by `sched_init`, and it is NULL before that call [C1]. |
| `sr_thread_k0` | §3.1 | Returns the running thread's initial k0 value, or zero when no thread is current, the same rule as `sched_current_uid` [C6]. Generated code calls it only as the fallback for an out-of-window `$k0` (`tools/codegen.py`). |
| `sched_create_thread_ex` | §3.1 | Extended create that also takes an attribute word and a name. Failure follows `sched_create_thread`: a zero UID and no partial thread on exhaustion [C5]. The attribute word and name are PSP ABI inputs [C6]; this spec defines no further meaning for them. |
| `sched_mark_code_pointer_entry` | §3.1 | Marks a created thread's entry as a guest code pointer (`sceKernelCreateThread`), not a loader-known entry. A marked thread whose entry is 0 stops the run by name (`null-code-pointer`) when it is first scheduled, before any guest code runs; an unmarked entry of 0 is a zero-based image's offset-0 function and runs. An unknown UID is ignored. Project decision (#1375): on a PSP no module loads at address 0, so a guest-held entry of 0 is NULL and faults at its first fetch (unmeasured), while the loader's own entries are static. |
| `sched_create_service_thread` | §3.1 | Creates and starts a thread whose body is a host function, for a firmware library that runs a thread of its own (`sceNetAdhocctl`, #1139). The kernel's user-thread checks apply first: a priority outside 8..0x77 answers ILLEGAL_PRIORITY and a stack under 0x200 bytes ILLEGAL_STACK_SIZE, creating nothing [C6]. Otherwise it is an ordinary thread (TCB, arena stack, name, the creator's `$gp`, listed by `sched_visit_threadman_ids`) whose body runs on its own `CpuState` and may call guest code; when the body returns the thread exits and is deleted, as a module-start thread is. Returns the UID or the kernel error [C5]. Project decision: a host body lets a library's thread run the game's handlers in thread context without guest code of its own. |
| `sched_service_wait` | §3.4 | On a service thread only: waits as a delay until guest time reaches the deadline, or untimed when there is none, so the thread lists as delayed. A kick ends the wait early, and a kick that came while the thread was not waiting makes this wait return at once [C5]. On any other thread it does nothing. Project decision, as for `sched_create_service_thread`. |
| `sched_service_kick` | §3.4 | Ends a service thread's `sched_service_wait` now (its deadline becomes the current guest time), or, when the thread is not in that wait, makes its next one return at once. A guest delay inside a handler the thread is running is not cut short; a dormant or unknown thread is ignored [C5]. Project decision, as for `sched_create_service_thread`. |
| `sched_guest_stack_floor` | §3.1 | Lowest guest address held by any live thread-stack reservation, or the stack-arena ceiling when none is live. A diagnostic and test view of `sched_guest_stack_floor_above(0)` [C5]. |
| `sched_set_stack_range_refusal` | §3.1 | Installs the HLE user partition's check that refuses a new thread stack over memory the partition has handed out; with none installed (standalone scheduler fixtures) every range is accepted [C5]. |
| `sched_guest_stack_floor_above` | §3.1 | Lowest live thread-stack reservation at or above an address, or the arena ceiling. The HLE user partition's contiguous free space above its bump pointer ends there, so memory reported free never contains a live stack, and a create whose stack would overlap the partition's handed-out bump region fails like stack exhaustion [C5]. Project decision: on a PSP, thread stacks come from the same user partition, so the arena is that partition, `[0x08800000, 0x0a000000)`; each stack is carved from the top of the highest free block that holds it (measured: PSP-THREAD-K0-001), and the module-start thread `sched_run` creates is deleted when module_start returns (measured: PSP-MODULE-START-001); the runtime's VBLANK stack and nested host->guest frames lie below it in kernel RAM. |
| `sched_set_partition_hole_allocator` | §3.1 | Installs the HLE user partition's source of free blocks below its bump pointer, and the matching release. When no range above the bump pointer holds a new thread stack, the stack is carved from the top of the highest such block that holds it, and the block goes back to the partition when the thread is deleted. Where that placement would overlap a live stack or High block, or the block cannot be split, the request fails rather than going lower. With none installed (standalone scheduler fixtures) every stack is an arena range and such a create fails as stack exhaustion does. Project decision: the PSP's highest-free-block rule, measured on a block freed at the partition's top (PSP-THREAD-K0-001), applied to blocks the guest freed below the bump pointer, which is inferred, not measured. |
| `sched_guest_stack_overlaps` | §3.1 | 1 when a live thread-stack reservation, an arena range or a partition block, overlaps `[base, end)`, else 0; a range that only adjoins one is 0. The HLE user partition asks it before it carves a High request from a freed block, so the request is refused rather than placed over a live stack. It changes no state. Project decision: a read-only view of the reservations with no PSP semantics of its own. |
| `sched_set_arena_release_hook` | §3.1 | Installs the HLE user partition's callback for a thread-stack arena range whose owner gave it back: a deleted thread's stack or a freed High block, called after the range rejoins the arena's free ranges. The partition returns to its free list the part of that range that lies at or above its heap base and below its bump pointer and that no partition block or free entry already holds, each piece starting 256-byte aligned, so a sliver under 256 bytes stays out. A range a create took and then refused never had an owner and is not reported. With none installed (standalone scheduler fixtures) nothing is told. Project decision: keeps the partition's free list and the arena consistent when a stack the partition skipped over is freed; no PSP measurement. |
| `sched_set_vblank_host` | §3.7 | Installs one host function called after each delivered VBLANK's `sr_vblank_tick`, on the runtime thread, before the pause script is checked; guest execution does not resume until it returns. `src/rt/gui.c` installs it only when the player opened a guest-memory channel for RetroAchievements (#1316), whose function lets the player read guest memory for that frame and waits for its answer. With none installed nothing is called, and VBLANK delivery is unchanged. Project decision: the achievements are evaluated once per guest frame on the game's own clock, as rcheevos requires; no PSP measurement. |
| `sched_vblank_more_owed` | §3.7 | Asked inside `sr_vblank_tick`: whether another VBLANK of the same catch-up follows before any guest thread runs. The pad sample keeps an unread tap through all of them ([#5637](https://github.com/Jstar269/nakagawa-recomp/issues/5637)). It changes no guest-visible state. Project decision. |
| `sched_scanout_batch_clean` | §3.7 | Reports whether the current service batch holds an exact, still valid observation of the unchanged software scanout. Project decision. |
| `sched_scanout_mark_clean` | §3.7 | Records an exact comparison or accepted software scanout snapshot for remaining episodes of this batch. Leaves reuse disabled when no episode remains. Project decision. |
| `sched_scanout_invalidate` | §3.7 | Clears a batch observation before code can write guest memory, or before the scheduler leaves the batch. Project decision. |
| `sched_stack_arena_free_at` | §3.1 | Whether the thread-stack arena holds `addr` free: 1 with `*end_out` the end of the free range that holds it, 0 when a live thread stack or High block holds it, with `*end_out` the start of the next free range above it (the arena ceiling when none). Below the arena floor it answers 1 up to the floor, at or above the ceiling 1 to `UINT32_MAX`. The HLE user partition asks it before it returns a gap its bump pointer skipped to its free list, so the pieces exclude live stacks and High blocks. Apart from setting up the arena on first use, it changes no state. Project decision: a read-only view of the arena with no PSP semantics of its own. |
| `sched_thread_info` | §3.1 | Fills `SrThreadInfo` for a UID and returns zero. Returns nonzero when the UID cannot be queried, which the thread handler reports as UNKNOWN_THID [C6]. |
| `sched_current_thread_stack_range` | §3.1 | The calling thread's own stack reservation, base and size, for `sceKernelCheckThreadStack` [C6]. Returns zero, and writes nothing, with no current thread or a thread without a stack reservation [C5]. |
| `sched_thread_stack_free_size` | §3.1 | `sceKernelGetThreadStackFreeSize`. UID zero selects the calling thread [C6]. Returns UNKNOWN_THID for an unknown or deleted UID. Otherwise returns the number of consecutive 0xFF bytes in that thread's own stack, counted upward from 0x10 bytes above its low end, or zero for a thread created with the PSPSDK no-fill-stack attribute [C6]. Creation fills a new stack with 0xFF unless that attribute is set. Project decision, following the public PSPAutotests `threads/threads/stackfree` capture, as summarized by public issue #1388; the fill happens at creation only. |
| `sched_extend_stack` | §3.1 | `sceKernelExtendThreadStack`. Makes a new guest stack the calling thread's own, taken from the user partition, rounded to 0x100 bytes and filled as at creation; the thread's k0 block stays in its first stack. Returns one with the first stack pointer, 16 bytes under the top, zero when no free memory holds it, and minus one past four extensions of one thread. Recorded by the public PSPAutotests test `threads/threads/extend`, except the stack pointer (PPSSPP-derived) and the depth (project decision, not PSP-measured). |
| `sched_end_stack_extension` | §3.1 | The function given to `sceKernelExtendThreadStack` returned: its stack goes back to the partition and the one under it is the calling thread's again. Deleting a thread gives back every stack it holds, and one that ended on an extension starts again on its first stack. Project decision, PPSSPP-derived and not PSP-measured. |
| `sched_visit_threadman_ids` | §3.1 | `sceKernelGetThreadmanIdList` for the classes the scheduler owns: threads, the SleepThread, DelayThread, SuspendThread and DormantThread lists, and alarms, by their PSPSDK `SceKernelIdListType` values [C6]. Visits the UID of every live object of the class, read-only, and returns nonzero; returns zero and visits nothing for any other class. A deleted thread is in no list, and the state lists use the status and wait type `sched_thread_run_status` reports [C5]. Project decision: table order, because the PSP's list order is unmeasured. |
| `sched_suspend_thread` | §3.1 | `sceKernelSuspendThread`. Returns the PSP status: UNKNOWN_THID for an unknown UID, ILLEGAL_THID for UID zero or the calling thread, DORMANT for a dormant thread, and SUSPEND for a second suspend. A suspended thread is never selected until resumed (§3.2) [C5], [C6]. |
| `sched_resume_thread` | §3.1 | `sceKernelResumeThread`. Returns the PSP status: UNKNOWN_THID for an unknown UID, ILLEGAL_THID for UID zero or the calling thread, and NOT_SUSPEND for a thread that is not suspended, a dormant one included [C5], [C6]. A resumed thread is selectable again under §3.2. |
| `sched_change_current_thread_attr` | §3.1 | `sceKernelChangeCurrentThreadAttr`. Applies `clear_mask` and `set_mask` to the running thread's attribute word and returns the PSP status code; the bit meanings are PSP ABI facts [C6]. |
| `sched_transfer_begin` | §3.2 | Starts the calling thread's transfer on `obj`, the DMA HLE's channel, lasting `duration_us` guest microseconds. Returns 1, or 0 when `obj` is zero, no thread is current, or another thread holds the channel or is queued ahead (a thread holding the channel reserved by a hand-off may begin). At the deadline, checked at every scheduling decision and a wake source while the window is open, the owner is woken and the channel passes to the oldest queued live waiter, which holds it reserved. Project decision following the PSP measurement (public issue #303, PSP-DMAC-002): a second thread's Try returns BUSY and its blocking call waits until the first call's transfer time has passed in guest time, not at a scheduling decision. |
| `sched_transfer_pending` | §3.2 | Read-only query: returns 1 while the channel on `obj` is held, by an open window or a reservation, and writes the holder's UID when `owner_uid` is not NULL; otherwise returns 0. A reservation counts, so a Try between a hand-off and the new holder's transfer is refused too. Project decision following the measured busy channel (public issue #303). |
| `sched_transfer_granted` | §3.2 | Read-only query: returns 1 when the channel on `obj` is reserved for the current thread (handed to it, its transfer not yet begun); otherwise 0. Project decision: the device HLE uses it to end its wait loop and to let a reserved caller begin (public issue #303). |
| `sched_transfer_enqueue` | §3.2 | The current thread joins the channel's queue on `obj` and returns 1 (also when already queued); an idle channel is reserved for it at once. Returns 0 when `obj` is zero, no thread is current, another object holds the channel, or the queue is full. Project decision following the PSP measurement (public issue #303, PSP-DMAC-002): callers queued behind a pending transfer are served in arrival order, whatever their priority. |
| `sched_preempt_timer_start` | §3.2 | Starts the preemption timer for a paced run; the driver calls it once after `sched_init`, and turbo runs and the selftests never start it. While a guest thread runs, the timer ends its slice when the earliest timed wait of a stronger waiting thread runs out, so that thread wins at the running thread's next yield point under the strict-priority rule. Equal and weaker waiters never end a slice. When the host thread cannot be created, the scheduler reports it once and keeps the slice count as the only boundary. The calling thread (the scheduler's) and the timer's thread each ask the host for high priority, so a busy host does not wake them late; a refusal leaves normal priority and is reported once, with the host's reason. Project decision: the timer stands in for the interrupt that preempts the running thread on an expired wait [C5]; the host thread writes only the slice counter (public issue #1296). |
| `sched_host_thread_end` | §3.2 | The end of a run, on the scheduler's thread: the driver calls it once its last `sched_run` has returned, and a controlled stop (`sr_run_end`) calls it before the process ends. On Windows the thread leaves the Multimedia Class Scheduler Service task that `sched_preempt_timer_start` joined; elsewhere, and in a run that joined none, it does nothing. A refusal by the host is reported once. It changes no guest-visible state. Project decision (public issue #4275). |
| `sched_preempt_timer_stop` | §3.2 | Ends the preemption timer's host thread and waits for it, also while a deadline is far away; without a timer thread, and on a second call, it does nothing. The driver's teardown calls it before the window goes away, and `sched_preempt_timer_start` registers it with `atexit` for every other `exit()`. No `SDL_Quit` may run before it. A start after a stop brings no timer back. Project decision: the timer is the host's stand-in for an interrupt, so no PSP call ends it. The 3DS player's immediate exit, which runs no exit handler, calls it too: there the program gives its memory back before the process ends. |
| `sched_host_work_usable` | §3.2 | Read-only query: 1 when a host call may be handed to the host worker, which is a paced run with a guest thread running on its own coroutine that may wait (interrupts and dispatch enabled) and a worker thread that started. 0 under the turbo and deterministic clocks, where guest time must not depend on the host, so the caller makes its call itself. Project decision following the measured stalls of a host read on the scheduler's thread (public issue #2361). |
| `sched_host_work_submit` | §3.2 | Queues `run(ctx)` for the host worker, one native thread that runs items in arrival order, and returns the item, or NULL when the worker cannot start or memory is short (the caller then makes its call itself). `run` executes off the scheduler's thread and must not touch guest state. The submitter then waits in the scheduler by its own timed waits and asks `sched_host_work_done` each time one ends. Project decision (public issue #2361). |
| `sched_host_work_done` | §3.2 | Read-only query: 1 once the item's `run` has returned (and for a NULL item), else 0. Project decision (public issue #2361). |
| `sched_host_work_finish` | §3.2 | The submitter's release of a done item: frees the item, leaves `ctx` with the submitter, and returns the host nanoseconds `run` took. Project decision (public issue #2361). |
| `sched_host_work_abandon` | §3.2 | The submitter gives up the item. If supplied, `drop(ctx)` runs once, after both abandonment and completion or cancellation. Whichever happens last releases the item. Project decision (public issues #2361 and #6079). |
| `sched_host_work_stop` | §3.2 | At teardown, wait for the current call and join the worker. Cancel queued calls without running them or reporting them done. Their submitters may still abandon them. A stopped worker accepts no more calls. With no worker, a stop does nothing. The driver, the exit handler and the 3DS immediate exit all use this stop before the program gives back its memory. Project decision (public issue #6079). |
| `sched_preempt_point` | §3.2 | The same deadline during a long call into the runtime, which has no yield points. The timer also sets `sr_preempt_due`; the call polls it between units of work and, where the thread that runs cannot reach the call's own state, calls this (for a SAVE, its savedata state; the save directory stays reachable through ordinary `ms0:` file access, as it is on a PSP while its utility thread writes). A stronger thread whose wait has run out then runs inside the call under the strict-priority rule. With interrupts or dispatch disabled, or no thread running, it only clears the flag. Project decision following the measured sound-thread lateness (public issue #1296). Callers: the GE list run, between commands, and a savedata SAVE, between its durable steps. A parked SAVE keeps its root lock and directory: another savedata call is refused until it ends, a stop waits for it for up to 5 s of guest time, past which the run stops with the save left to its journal, and ending the saving thread releases them, leaves the save to the journal and finishes the savedata dialog with the save's access error, so a later Update reports FINISHED. |
| `sr_preempt_due` | §3.2 | Set by the preemption timer with `sr_timeslice`, for a long call into the runtime to poll between units of work. Project decision following the measured sound-thread lateness (public issue #1296). `ge_run_list_until` stops at a command boundary when it is set; `sched_preempt_point` and `sr_yield` clear it. |
| `sched_rotate_thread_ready_queue` | §3.2 | `sceKernelRotateThreadReadyQueue`. Rotates the ready queue at the given priority, where zero selects the caller's priority. Rotation reorders only threads of equal priority; strict priority still decides between levels [C5]. |
| `sched_alarm_set` | §3.4 | `sceKernelSetAlarm`. The delay is relative to the guest timeline (§3.4). Returns an alarm UID, or an error at or above 0x80000000 when no alarm slot can be allocated [C5]; 4286 alarms fit at once, the smaller of the two counts PSP-ALARM-001 recorded. The handler runs at the deadline in interrupt context with the common word in `$a0`; a nonzero return re-arms the same alarm that many microseconds later, and zero ends it [C5], [C6]. |
| `sched_alarm_cancel` | §3.4 | `sceKernelCancelAlarm`. Returns zero when the alarm is cancelled. Returns SCHED_ERROR_UNKNOWN_ALMID for an unknown UID, for a one-shot alarm that has already run, and for an alarm that ended through its handler's return value [C5]. |
| `sched_alarm_info` | §3.4 | `sceKernelReferAlarmStatus`. Gives an alarm's five status words: the size 20, the scheduled time (low word first), the handler and its common word (pspautotests `tests/threads/alarm/refer/refer.expected`). While the alarm's own handler runs, the time is the one this call was due at. That is a project decision: no PSP recording covers it. Returns zero, or SCHED_ERROR_UNKNOWN_ALMID for an unknown UID and for an alarm that has ended. |
| `sched_count_waiters` | §3.5 | Returns the number of threads currently blocked on `obj`, or zero when there are none. It is read-only [C5]. |
| `sched_wake_with_result` | §3.5 | Readies every thread blocked on `obj`, as `sched_wake` does, and attaches `result` to each wake for the take operations `sched_take_wake_result` and `sched_wait_take_result` [C5]. |
| `sched_take_wake_result` | §3.5 | Consuming take of the result that a wake attached to the calling thread. Returns 1 and writes the code when one is pending, otherwise 0 [C5]. |
| `sched_wake_one_object_waiter_with_result` | §3.5 | Readies the named thread only when it is blocked on an object, attaching `result` as `sched_wake_with_result` does. Returns nonzero when it readied the thread and zero otherwise [C5]. |
| `sched_wake_waiter_of_object_with_result` | §3.5 | As `sched_wake_one_object_waiter_with_result`, but only when the named thread is blocked on `obj` itself. A thread queued on a pool can be blocked on another object inside its callback; that wait is left alone and the call returns zero. The `hle-thread-selftest` target (§8) asserts both cases through `sceKernelCancelFpl`. Project decision, not PSP-measured. |
| `sched_release_thread_delay` | §3.5 | `sceKernelReleaseWaitThread` on a thread that is in its own delay, the case `sched_wake_one_object_waiter_with_result` does not reach because a delay waits on no object. When the named thread is live, is waiting in a delay, and took that delay through `sched_delay_thread_current`, the delay ends now: `result` is attached for the delayed call to return, and the thread becomes ready and contends by priority (§3.2). The entry point does not switch threads itself; its caller yields. Returns 1. For an unknown or deleted thread, a thread in any other state, or a delay the runtime took inside another call, it returns 0 and changes nothing. Project decision under the limited second tier of `AGENTS.md` §7, PPSSPP-derived, not PSP-measured: hrydgard/ppsspp 3bc60270eae3069f13dfbfdb7292a7e1375de6f6, `Core/HLE/sceKernelThread.cpp`, where `sceKernelReleaseWaitThread` resumes a `WAITTYPE_DELAY` wait with the release-wait error; a PSP measurement of the same call supersedes it. The `hle-thread-selftest` target (§8) asserts the release, the result the delayed call returns, and that a runtime-internal delay is left alone. |
| `sched_set_current_wait_kind` | §3.5 | Latches the PSP wait-type value reported for the calling thread before it blocks. It neither blocks nor wakes anything [C6]. |
| `sched_wait_begin` | §3.5 | Opens a wait invocation on `object`. A timed wait passes an absolute deadline built with `sched_vtime_deadline_after` (§3.4); an untimed wait passes zero and selects no timeout through the `timed` argument of `sched_wait_block`. The detach hook is the object's policy and must not preempt during owner teardown (`recomp.h`). Returns the handle, or zero when none can be allocated [C1], [C5]. |
| `sched_wait_block` | §3.5 | Parks the calling thread on the handle until it is notified or, when `timed` is set, until `remaining` guest microseconds have passed. `remaining` is the caller's difference between the deadline and the current guest time (§3.4). Returns nonzero when the wait ended by timeout [C5]. When a callback notification ended the park and the wait was completed before the thread ran again, the pending callbacks run before it returns (§3.8). |
| `sched_wait_callback` | §3.8 | Sets the callback-parked state of a wait invocation when `active` is nonzero and clears it when zero. Only the innermost block attaches to the thread; callback-parked parents stay live [C5]. |
| `sched_wait_state` | §3.5 | Reports the handle's `SrWaitState` and owning UID. Returns nonzero for a live handle and zero for a stale or foreign one; a stale handle is refused and never applied to another waiter [C3]. |
| `sched_wait_notify` | §3.5 | Records a notification on a live handle. A notification does not grant the object. Returns nonzero when a notification was recorded [C5]. |
| `sched_wait_complete` | §3.5 | Completes exactly the given invocation, including callback parents, with `result`. A stale handle is refused and affects no other waiter [C3]. |
| `sched_wait_begin_join` | §3.5 | Opens a join wait on thread `target` with a guest-time deadline (zero when the guest set no timeout) and optional callback participation. Returns the handle, or zero when none can be allocated. The exit status is delivered through `sched_wait_take_result` [C5]. |
| `sched_wait_take_result` | §3.5 | Consuming take of a completed invocation's result. Returns nonzero and writes `result` when one is present [C5]. |
| `sched_wait_time_left` | §3.5 | What was left of a timed invocation, in guest microseconds, when its last block ended: by a callback, by the object or by the timeout. Before any block, what is left now. Zero for a stale handle or a passed deadline. `PSP-HLE-THREAD-TIME-001` in `docs/HARDWARE_ORACLE.md` holds the measurement [C5]. |
| `sched_thread_waits_cb_join` | §3.5 | Returns nonzero while the thread is blocked in a join opened with callback participation, and zero for every other thread and state [C5]. |
| `sched_wait_finish` | §3.5 | Closes the invocation and returns its notification count. A nonzero return means the caller should run `sched_preempt`; the caller owns that preemption point (`recomp.h`) [C1]. |
| `sched_wait_cancel_object` | §3.5 | Completes the waiters on `object` with `result`, as the object deletion and cancel paths require [C5]. |
| `sched_wait_vblank_cb` | §3.7 | Callback-aware display wait. A nonzero `wait_start` selects WaitVblankStart semantics, which always block to the next start edge. Zero selects WaitVblank semantics, which return at once inside the interval [C6]. |
| `sched_wait_vblank_periods` | §3.7 | The multi-period display wait. The count of periods starts at the VCOUNT where the thread's last display wait ended, whichever wait that was, and at least one start edge is waited for; a thread with no earlier display wait returns at the next edge (pspautotests `tests/display/multiphase.expected`, whose cells [C5] runs). A nonzero `callbacks` waits callback-aware. Returns -1 without a current thread. |
| `sched_display_is_vsync` | §3.7 | `sceDisplayIsVsync`. Returns 1 from 632 microseconds after the start of a vertical blank to the end of that blank, else 0. It samples time as `sched_display_is_vblank` does. The start is the recorded one (pspautotests `tests/display/isstate.expected`). The end is not measured: project decision, the end of the blank stands in for it. |
| `sr_cpu_for_callbacks` | §3.8 | Returns the `CpuState` that callback dispatch runs on, the shared register file bound by `sched_init` (§1). Returns NULL before that binding [C1]. |
| `sr_guest_ram_end` | §3.10 | Exported constant equal to `SR_GUEST_RAM_END` in `recomp.h`. `tools/mem_debug.py` reads it by name for the end of the RAM an attached build gives its game. Project decision: a build has one of three RAM sizes, and the header fixes which, not the scheduler. |
| `sr_cpustate_abi_version` | §3.10 | Exported constant equal to `SR_CPUSTATE_ABI_VERSION` in `recomp.h`. `tools/mem_debug.py` reads it by name to identify the `CpuState` layout of an attached build. The value is fixed by the header, not chosen by the scheduler [C12]. |
| `sched_vbl_paced` | §4 | Host pacing query: returns true when vblank pacing is active, in which case the presenter's frame-pacing step returns early (`src/rt/gui.c`). This is host performance behaviour outside the PSP contract (§4). The `SR_NOVBPACE` value rule is pinned by `NovbpaceSemanticsTests`. Project decision. |
| `sched_pause_request` | §3.4 | Latches a player pause for the next legal scheduler boundary; a request latched by a VBLANK the idle scheduler delivers is entered before the thread that edge woke resumes. The host stall freezes guest time and shifts the host-clock anchors on resume. While the host says that the game must go on (`game_goes_on`, in a room of Online play or Local play), a player's request or a lost controller opens the menu over the running game instead and latches nothing. Project decision, as summarized by public issues #1171 and #5853. |
| `sched_pause_active` | §3.4 | Read-only query for the scheduler-context player pause state. It does not advance or otherwise change guest state. Project decision, as summarized by public issue #1171. |
| `sched_pause_pending` | §3.4 | Read-only query for a requested or active player pause. The controller sample at its scheduler rendezvous is withheld so the first post-resume VCOUNT owns that guest-time input sample. Project decision, as summarized by public issue #1171. |
| `sched_pause_count` | §3.4 | Read-only count of player pauses that have ended, a window hold (`sched_host_pump_leave`) counted as one. Late pad sampling (docs/ENHANCEMENT_CONTRACT.md section 11.3.9) compares it across a hold, so input from after a pause that opened and closed during the hold never enters a sample stamped before it. It changes no guest-visible state. Project decision. |
| `sched_host_now_ns` | §3.4 | Reads the host monotonic clock in nanoseconds. The paced clock that guest time follows runs at this clock's rate, ahead of it by the extra paced time each fast-forward span so far gained ((speed - 1) times the span's length), and at the fast-forward speed during one; an Enhanced or Ace run whose pace follows the screen (enhancement contract section 10.15.2) runs it up to 0.7 % faster or slower. Host-side only: late pad sampling plans and measures its hold on it, and the input poll stamps its latency measure with it. It changes no guest-visible state. Project decision. |
| `sched_vblank_period_ns` | §3.7 | The VBLANK period on the host clock, 1001/60 ms (59.94 Hz), or the screen's while the pace follows it (enhancement contract section 10.15.2). The present cap uses it. Late pad sampling caps a hold, and refuses a deadline, against one period. It changes no guest-visible state. Project decision. |
| `sched_vblank_deadline_ns` | §3.7 | The host time of the next VBLANK while VBLANKs are paced to the host clock: the paced time left until the source deadline (`s_clock_epoch_ns` plus the next VBLANK's guest time), converted at the current fast-forward speed and added to the host time now, so it is exact after and during fast forward; capped at one period after the host time of the last VBLANK latch. 0 under the deterministic or turbo clock, before the first latch, or on a saturated source. Read-only. Project decision: the planning input of late pad sampling (docs/ENHANCEMENT_CONTRACT.md section 11.3.9). |
| `sched_pause_source` | §3.4 | Read-only query for the source of the requested or active player pause (the player, a lost controller, or a test script), so the presenter can open on the controller dialog. It does not advance or otherwise change guest state. Project decision, as summarized by public issue #1159. |
| `sched_pause_total_ns` | §3.4 | Read-only total of completed host pause intervals in nanoseconds, window holds included, and so is a sleep of the PC under the paced clock: ten seconds or more of host time since the last guest clock read that no pause, hold or away period explains ([#5658](https://github.com/Jstar269/nakagawa-recomp/issues/5658)). It is diagnostic and has no guest-visible effect. Project decision, as summarized by public issue #1171. |
| `sched_host_pump_enter` | §3.4 | Opens a host event pump: the presenter brackets every call that pumps the window's events (an input poll, a wait, a window sync) with it and `sched_host_pump_leave`, and the scheduler brackets its own periodic pump. Pumps nest; the outermost one reads the host and paced clocks at its entry. It changes no guest-visible state. Project decision (public issue #4335). |
| `sched_host_pump_held` | §3.4 | Called from inside a pump when the window system reports that it holds the pumping thread (moving or resizing the window): marks the outermost pump held, once, and stops the audio device through `sr_sched_pause_host` when the host supplies both `audio_hold` and `audio_release`. Outside a pump it does nothing. It runs no guest code and changes no guest-visible state. Project decision (public issue #4335). |
| `sched_host_pump_leave` | §3.4 | Closes a pump. When the outermost pump returns, a device the hold stopped is restarted (a failed restart is tried once more at the next pump and reported each time), and a held pump outside a player pause is taken out of the guest timeline from the pump's entry to its return as a pause is: guest time, display counts, waits and timers stand where they stood, nothing is owed for the interval, and it counts as one ended pause. As a pause does, it resets the speed readout's window, and a fast-forward end inside the hold records its previous-speed cutoff at the guest time the hold began, so the first normal-speed VBLANK after it counts at the normal speed. A pump with no hold report stays guest time, except ten seconds or more on the paced clock, which count as a sleep of the PC (`sched_pause_total_ns`). A leave without an enter is reported and measures nothing. Project decision (public issue #4335): the guest's threads are fibers of the pumping thread, so none ran during the hold. |
| `sr_sched_pause_host` | §3.4 | Host callback table for audio set-aside, the presenter seam, and the audio stop and restart around a window hold (`audio_hold`, `audio_release`), the pictures shown and sound rate for screen pacing (`take_shown`, `audio_rate`), the menu over a running game (`game_goes_on`, `menu_open`, `menu_frame`), and whether an online session is open (`online_session`). NULL is valid in tests and headless runs; this table cannot execute guest code. Project decision, as summarized by public issues #1171, #4335, #5853 and #5865. |
| `sched_thread_set_gp` | §3.1 | Sets the thread's initial `$gp`, which the scheduler installs before the guest entry runs and again when a dormant thread starts. Used for runtime-placed module entry points. Project decision; the register value comes from the loaded image. |
| `sched_module_range_busy` | §3.1 | Reports whether a READY or RUNNING thread (except `ignored_uid`) has a continuation PC, its return address or the return address of a live call further out inside `[start, end)`. This includes calls the interpreter makes inline. WAIT threads do not keep a module image alive: PSP-3000 issue #1106 measured that module-owned waiters may remain blocked after unload. Project decision: refusing an executing continuation is a named synthetic safety rule, not measured PSP error behavior. |
| `sched_set_thread_exit_hook` | §3.1 | Installs the scheduler-owned callback invoked after a thread object is removed. It is used to finish deferred self-stop/unload cleanup after the caller can no longer execute in its module image. Project decision; the callback does not run guest code. |
| `sched_set_wait_expired_hook` | §3.2 | Installs the HLE step called with the object's uid when a timed object wait expires, before any thread runs. A semaphore or message pipe then serves the threads queued behind the expired one (#5642, #5647). It readies threads and never switches or runs guest code. NULL: not called. Project decision. |
| `sched_set_watchdog_describers` | §3.1 | Installs the HLE callbacks the watchdog's thread dump uses to name what a stalled thread waits on: a describer for the kernel object behind an object wait (returns 0 when no object has the uid) and a NID namer. NULL leaves the dump with the scheduler's own fields. Diagnostics only; neither callback changes scheduling or runs guest code. Project decision. |
| `sched_note_import_return` | §3.1 | Records, on the current thread, the import that just returned, its return value, and how many times in a row it returned that value, for the same dump. Diagnostics only; no scheduling decision reads it. Project decision. |
| `sched_set_ge_timing_hooks` | §3.6 | Installs the HLE GE completion source: a next-deadline query and a service step the scheduler calls from interrupt service once the deadline is reached. NULL hooks leave the scheduler unchanged. The service step runs the waiting finish callbacks first. The deadline query reports a finish callback that waits for interrupts to be resumed as due at once, and a drawing list's completion time only with `SR_GE_TIMING=1`; otherwise it reports nothing. Project decision (issue #1296); the deadline comes from the GE time model in `src/rt/ge.c`, measured on a PSP-3000 with `CASE=ge-timing`. |
| `sched_set_ge_waiting_hook` | §3.6 | Installs the HLE step that runs every GE finish callback waiting for an interrupt to be taken: one that a VBLANK episode's handlers raised, and one a thread raised with interrupts suspended. The scheduler calls it in interrupt context when each owed VBLANK episode returns, before the next one and only while interrupts are enabled, so a backlog of episodes cannot pile completions up behind one another. NULL: not called. Project decision. Measured on a PSP-3000 with `CASE=display-ge-mask`: a finish callback raised under the interrupt mask runs at the resume, not during the mask. Unmeasured: the order of a waiting completion against the other interrupts owed at the same resume (here it runs after the first owed VBLANK episode, or with none owed as a GE interrupt ahead of any due alarm or VTimer; at the resume of a masked window that owes its own VBLANK, the due alarms and VTimers run before that VBLANK and so before the completion), and whether a PSP takes one raised in a VBLANK handler before the next VBLANK edge it still owes. |
| `sched_interrupt_handler_enter` | §3.6 | Makes the caller's next guest call an interrupt episode, for a handler a PSP runs in an interrupt but this runtime calls from a thread's own import (a GE signal handler): no thread is current and no other interrupt is serviced until `sched_interrupt_handler_leave`. Returns the state to restore. Project decision for the seam; that a thread switch waits for the interrupt's return is read from uofw f7b06231 `src/kd/interruptman/start.S` (reference only, UNMEASURED). |
| `sched_interrupt_handler_leave` | §3.6 | Restores what `sched_interrupt_handler_enter` returned. It makes no switch: the caller calls `sched_preempt` once its own state allows one. Project decision. |
| `sched_servicing_interrupts` | §3.6 | 1 while an interrupt episode is running, else 0. The HLE GE route asks it before it runs a finish callback: one raised inside an episode waits for the episode's return, except, when nothing is already waiting, the GE interrupt's own completion and one raised inside a finish callback that is already running, which joins that run. It changes no state. Project decision: a read-only view of the scheduler's interrupt service. That nothing else is taken until a PSP handler returns is measured for a VBLANK against an alarm, either way round, and for two alarms (`PSP-HLE-INTR-002`, `hold-*`); for a GE interrupt it is inferred from the PSP's interrupt model and unmeasured. |
| `sched_set_vtimer_hooks` | §3.6 | Installs the HLE VTimer handler source: a next-deadline query (the earliest guest time at which a running VTimer with a handler reaches its schedule), a list of the timers whose handler is due now (uid and deadline, at most `SR_SCHED_VTIMER_DUE_MAX`), and a service step that runs one due handler once, that of the given uid or for uid 0 the most overdue one, in interrupt context, at the alarms' priority. Between the two the earlier deadline goes first, as measured on a PSP-3000 (`PSP-HLE-INTR-002`); equal deadlines, alarm first here, are unmeasured. The list lets the resume of a masked window that owes a VBLANK give each due timer one call before it. While a thread waits, the deadline is an idle wake source like an alarm's. NULL hooks leave the scheduler unchanged. Project decision (issue #308) for the delivery seam; handler semantics: pspautotests `tests/threads/vtimers` expectations recorded on a PSP (2ed7c9c5). |
| `sched_guest_thread_running` | §3.1 | Returns nonzero while a guest thread is current, and zero when scheduler control is outside a guest thread. Used to refuse LoadExec when no caller continuation can be retired. Project decision. |
| `sched_request_guest_reset` | §3.1 | Latches a request for the scheduler to stop the current guest dispatch at its next boundary after the requesting thread exits. The driver consumes it before replacing guest state. Project decision; LoadExec reset behavior is documented in `ARCHITECTURE.md`. |
| `sched_reset_for_loadexec` | §3.1 | Runs only after `sched_run` returns to the host scheduler coroutine. Releases each old TCB's resources, wait handles, AOT return state and host fiber before clearing scheduler-owned guest threads. It refuses calls made while a guest coroutine is current. Project decision; `sched_init` remains process-start-only. |
| `sched_set_root_arguments` | §3.1 | Keeps a host copy of the program's start arguments until `sched_run` has created the first thread. `sched_run` then writes the block into that thread's own stack, at the address `sched_start_thread` gives any thread's block, starts the thread with it in place of the caller's length and pointer, and lets the copy go, on a run that creates no thread too. A later call replaces a block that still waits. Returns 1 when the block is kept and 0 for an empty one or without host memory; a block the first stack cannot hold ends `sched_run` by name with `SCHED_RUN_NO_ENTRY_THREAD`. Project decision: the arguments take no guest memory of their own, so the first stack is where it is without them, also in a game whose image leaves only that stack's room (#6278). |
| `sched_set_module_start_thread` | §3.1 | Sets the priority, stack size (0 selects the 256 KiB default), attribute, name and `$gp` of the module-start thread `sched_run` creates next, as the module manager creates it from the main module's record and its `module_start_thread_parameter` [C6]. Project decision: the HLE module record supplies the values; a reset restores the defaults [C5]. |
| `sched_set_guest_process_gp` | §3.1 | Seeds the replacement program's initial `$gp` in both the scheduler default and bound `CpuState` before its root thread is created. Project decision; the value is supplied by the loaded project module. |
| `sched_set_savestate_host_paced` | §3.1 | Nonzero makes each delivered VBLANK on the deterministic clock wait until the host has spent a PSP display period on every VBLANK the count advanced by, so live play in save-state mode runs at PSP speed (`src/rt/replay_checkpoint.c` sets it once a save-state run is live, #2146). A host wait only: guest time, VBLANK delivery and every guest-visible value are unchanged. Project decision. |
| `sched_clock_deterministic` | §3.1 | Returns nonzero when the scheduler guest clock is the deterministic clock (`SR_DETERMINISTIC_CLOCK`, #2037), under which guest time advances by a fixed slice per scheduler boundary and never reads the host clock. The RTC uses it to start at a fixed date. Project decision. |
| `sched_watchdog_summary` | §4 | Diagnostic snapshot for the runtime's `BOOT_EVENT phase=stalled` lines (no new frame and dark picture), which the native player reads (public issues #1289 and #2875). Fills an `SrSchedWatchdogSummary`: the counts of ready, delay-waiting, object-waiting and running threads, the number of scheduler spin-watchdog observations since the previous call (then clears that count), and, when a thread is running, its uid, priority, last finished import, that import's return value and its repeat count; a NULL output is skipped. It changes no thread state and nothing guest-visible, and the counts and event format are diagnostics outside the PSP contract (§4). Project decision, as summarized by public issues #1289 and #2875. |
| `sched_watchdog_summary_format` | §4 | Formats an `SrSchedWatchdogSummary` as the stall lines print it: the original `ready= delay= wait= spin=` fields first, in their order, then `running=` and, when a thread is running, `busy_uid= busy_pri= busy_import= busy_import_ret= busy_repeats=`. It reads only its argument and changes no scheduler or guest-visible state. Project decision, as summarized by public issue #2875. |
| `sched_auto_load_enabled` | §3.4 | Reports whether automatic disc-load acceleration is selected and available for the run. Availability is checked against the clock and online-play settings on the first serviced VBLANK. Project decision (enhancement contract section 10.15.1). |
| `sched_auto_load_active` | §3.4 | Reports whether automatic loading currently controls the paced clock. Project decision. |
| `sched_auto_load_disc_read` | §3.4 | Records a completed, positive-length guest disc read. This renews the eight-serviced-VBLANK eligibility window. Project decision. |
| `sched_auto_load_input` | §3.4 | Records whether a controller sample contains input. Active input cancels the current disc-read window and returns automatic loading to normal speed. Project decision. |
| `sched_auto_load_host_input` | §3.4 | A host button or off-centre stick observed while pumping the window cancels automatic acceleration immediately, including when the guest requests digital samples. The guest's pad sample is preserved. Project decision. |
| `sched_auto_load_audible` | §3.4 | Ends automatic acceleration before an output that can play sound, and inhibits re-entry for eight serviced VBLANKs. Project decision. |
| `sched_auto_load_audio_hooks` | §3.4 | Registers the audio backend's silence check and queue handoff. The scheduler checks silence before entry and notifies audio on entry and exit so silent buffers retain their guest-time depth. Project decision. |
| `sched_auto_load_quit` | §3.4 | Cancels automatic loading and prevents further entry during guest shutdown. Initialization and LoadExec clear this state. Project decision. |
| `sched_fast_forward_on` | §3.4 | Reports whether the paced clock runs faster than normal. Manual fast-forward and automatic disc loading use this clock for guest time, VBLANKs and waits (enhancement contract sections 10.15 and 10.15.1). Audio uses a guest-time queue while accelerated. Automatic loading returns control to the host audio path before a block containing sound. Project decision. |
| `sched_fast_forward_epoch` | §3.4 | Counts the times fast forward has started in this run (0 before the first), so a reader can tell a new fast-forward span from the one it last saw; the audio HLE restarts its queue model at each new value. Project decision. |
| `sched_fast_forward_speed` | §3.4 | Reads the current paced-clock multiple. Normal speed is 1, manual fast-forward uses `SCHED_FAST_FORWARD_SPEED`, and automatic loading uses `SCHED_AUTO_LOAD_SPEED`. Late pad sampling drops measurements interrupted by a speed change. Project decision. |
| `sched_resume_switched_out` | §3.2 | Reports whether a thread is parked for a direct save state (#2172, docs/ARCHITECTURE.md "Resume at a PC") and, when it is, gives its switched-out return-boundary records. A thread is parked only while the yield's own switch has it out, which that switch marks on the thread: the running thread (also while its yield services an interrupt), a thread switched out inside a call, and a thread inside an import are refused as not parked, and a thread that has not started or has ended has no frames. Project decision. |
| `sched_state_quiet` | §3.2 | Whether a direct save state (#2146) would hold everything the scheduler has pending: 0, with the reason, while a guest thread or a callback runs, an interrupt is served, or a DMA window, a wait on an object whose table no segment holds, a nested guest call or a runtime service thread exists, none of which the walk below carries. Project decision. |
| `sched_state_walk` | §3.2 | The scheduler's own fields for a direct save state, stated once for save and load: every thread's record with its place in the ready queue, the queue's ends, the interrupt and dispatch masks, the guest clock with its VBLANK deadline and owed episodes, and the stack arena. A load under another `SR_DETERMINISTIC_SLICE_US` is refused. Host clocks, coroutines and call records are left out. Project decision. |
| `sched_state_threads` | §3.2 | Lists the threads that exist, in table order, with the registers each has while switched out, whether it needs host frames, and the import it waits in. Project decision. |
| `sched_state_park` | §3.2 | Where one started thread is switched out: parked by its yield's own switch (`sched_resume_switched_out`), or inside an import, with the import's NID and the kind of block. Project decision. |
| `sched_state_attach` | §3.2 | Gives a loaded thread its checked resume frames and a host stack; it goes on from them the first time it is picked. Project decision. |
| `sched_finish_parked_wait` | §3.2 | What a display wait, a delay, a sleep or `sched_preempt_answer` leaves to do once it has ended, for a thread whose handler frame a load did not rebuild: 0 for a display wait, the release result or 0 for a delay, the sleep's own result (a sleep that serves callbacks goes on in its loop), the kept answer. Project decision. |
| `sched_park_next_block` | §3.2 | Names the current thread's next block for a direct save state (#2146) and keeps two words of the handler's locals with the thread. It changes no wait. Project decision. |
| `sched_park_next_third` | §3.2 | A third word for the block just named, for a handler with three locals to keep. Project decision. |
| `sched_finish_parked_block` | §3.2 | For a restored thread whose handler goes on itself: gives those words back and says whether the timed block ran out, by the test `sched_block_on_timeout` applies. Project decision. |
| `sched_finish_parked_wait_block` | §3.2 | The same for `sched_wait_block`: also names the wait record the thread was blocked in and records the block's outcome there, as the block itself would have. Project decision. |
| `sched_finish_parked_delay` | §3.2 | The same for a delay that serves callbacks: its deadline, and the release result if `sceKernelReleaseWaitThread` ended it. Project decision. |
| `sched_parked_wait` | §3.2 | Which of these waits the current thread is in, or none. Project decision. |
| `sched_preempt_answer` | §3.2 | `sched_preempt` as a handler's last act: the answer stays with the thread while a stronger one runs, so a save state can hold a thread there. Project decision. |
| `sched_preempt_parked` | §3.2 | The same where the handler goes on afterwards: names the wait and its two words, as `sched_park_next_block` does for a block. Project decision. |
| `sr_sched_state_detach` | §3.2 | The detach hooks whose objects' tables a direct save state holds, in the order that numbers them there; a wait record with another refuses the state. Project decision. |
| `sched_delay_parked` | §3.2 | `sched_delay_current` with such a wait and its words: a blocking sound output waits this way. Project decision. |
| `sched_parked_words` | §3.2 | Those words of the current thread, left where they are. Project decision. |
