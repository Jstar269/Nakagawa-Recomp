# Nakagawa branches that are not on main

State of 28 Dec 2026, 21:55Z, after #6149 landed (main 26371af4c). Sorted by content by the cloud lane rtz-branches. Background, not an instruction.

366 branches are left besides main and the four `claude/rtz-*` lane branches. At 20:13Z there were 537; 171 were deleted since. No commit was lost with them: each one is still on another branch.

| class | branches |
|---|---|
| Finished, and joined on claude/rtz-branches-20261228 | 6 |
| Finished, no final review, not joined | 4 |
| Held by the leads | 24 |
| Unfinished, or waiting for a person | 8 |
| Superseded | 26 |
| On main in substance | 80 |
| Report or review only | 218 |

**Safe to delete now: 312.** Those are the rows marked `yes` below: their code is on main, in the same or a later version, or they hold only a report, no open pull request uses them, and no commit of finished work is on them alone. What goes with a report branch is the text in its last commit message. Not checked: which branches are checked out on a PC.

**Two finished works now hang on a review branch alone, so keep both:** `claude/review-psp-vcodec-stream-r4-20261226` (#286, approved probe) and `claude/review-android-smoke-start-r2-20261225` (#4972, approved emulator job). Their own branches were among the 171.

**Method.** The code head is the newest commit that changes a file. It counts as on main when it is an ancestor of the head of a landed pull request; that was checked against the code, by the share of its added lines that main has. Every branch that failed this was test-merged, and its missing lines were read.


## Finished, and joined on claude/rtz-branches-20261228 (6)

| branch | head | last date | open issues named | safe to delete | evidence |
|---|---|---|---|---|---|
| claude/ecstatic-babbage-dmmnxc-vfpu-widths-on-round | 1c14adc33f | 2026-12-28 | #326 #5706 | no | as f2904f192 (#326 #5706). Read again on 28 Dec: no code error, but the tree still calls its PSP run (case 298) NOT_RUN, and only the lead holds that record |
| claude/ecstatic-babbage-dmmnxc-release-scan | 84e5f1836a | 2026-12-28 | #5989 | no | as 86430be6b (#5989). Read on 28 Dec: approved, two small repairs added |
| claude/nakagawa-recomp-lead-r4vyoa | 97def076b4 | 2026-12-25 | - | no | as aebc99e77: the wording the owner approved on 24 Dec; main still has the older sentence |
| oracle/sas-atrac3-20261223 | 53cc857e65 | 2026-12-24 | #322 | no | as 2989c6dc2 (#322, open PR 5941). main cites its PSP run (boot 366) but does not hold its source. The case is 227 now, because 214 was taken |
| claude/nakagawa-recomp-lead-nomjks | 370bf5b836 | 2026-12-24 | #4301 | no | as 92c7b0682 (closes #4301). Read on 28 Dec: approved; a missing test, a sentence and one self-test repaired. Its other two commits are on main (#5476) |
| fix/sched-mmcss-games-20261210 | fe5989ee42 | 2026-12-23 | #4275 | no | as a5445bc2e (#4275, open PR 4281). Read on 28 Dec: runtime sound, six small repairs added. No game run shows a gain, so the owner decides whether it is on by default |

## Finished, no final review, not joined (4)

| branch | head | last date | open issues named | safe to delete | evidence |
|---|---|---|---|---|---|
| claude/online-switch-server-20261223 | 1e8aeb6145 | 2026-12-24 | #5842 | no | #5842: player count on every server, and Switch server. 18 files clash with main, and its page tests need SDL3, which this lane did not have |
| perf/lite-software-ge-20261223 | eda0caec1b | 2026-12-23 | #3492 | no | #3492, open PR 5643: it rewrites the same triangle loop in ge.c that the held work on #6099, #6057 and #6088 rewrites. Fit it after they land |
| claude/eloquent-johnson-k25x3w | c832aa3e98 | 2026-12-23 | #5498 #5730 #5731 #5732 #5734 | no | #5498 #5730 #5731 #5732 #5734, open PR 5845. Four small text clashes with main, but its list of 65 allowed skips is from 23 Dec and a skip that is not on it fails the step: it needs one hosted run to refresh the list, and the CI approval. It meets PR 6155 in ci.yml |
| feat/android-toolchain-llvm23-20261217 | 1b8887ac91 | 2026-12-17 | #4934 | no | #4934: LLVM 23.1.7 for the on-device kit. Needs a Windows run with the real archive; the owner wants 23.1.8 once it has a Windows package |

## Held by the leads (24)

| branch | head | last date | open issues named | safe to delete | evidence |
|---|---|---|---|---|---|
| claude/unpack-on-first-build-4266-20261228 | 3f1866a939 | 2026-12-28 | #4266 #5987 #5994 #5997 | no | laptop session: #4266, finished, no independent review on record (contains nifty-dijkstra, #5987 #5994 #5997) |
| claude/serene-tesla-yfuneo | 870f881053 | 2026-12-28 | - | no | open PR 6153; its last fix is in the joint pull request |
| claude/relaxed-bohr-xgsh7p-compiler-comparison | 40a4efad07 | 2026-12-28 | - | no | the lead asked for a review; lane 3 has it |
| claude/relaxed-bohr-xgsh7p | 09eb284d99 | 2026-12-28 | - | no | repairs written: #3974 (load a module again) |
| claude/readme-live-badges-20261228 | 65810502ac | 2026-12-28 | - | no | open PR 6156 (README badges) |
| claude/nifty-dijkstra-tssy94 | e8ea2fbf21 | 2026-12-28 | #5987 #5994 #5997 | no | joint pull request or repairs: #5994 #5997 #5987; also inside the laptop branch of #4266 |
| claude/launcher-look-20261228 | feb4e353b8 | 2026-12-28 | #6152 | no | joint pull request: #6152 start screen; its older half is #6145 |
| claude/hopeful-ramanujan-qqof2y | 9e58b8afc2 | 2026-12-28 | - | no | the lead asked for a review; lane 3 has it |
| claude/homebrew-saves-5625-20261228 | 61fea372d5 | 2026-12-28 | #5625 #5900 #5943 #5969 #5988 | no | laptop session: #5625, finished, no independent review on record (contains bold-hopper and codex-rvsaves2; also #5943 #5969 #5988 #5971 #5900 #5869) |
| claude/festive-carson-8ekcab | feff305a75 | 2026-12-28 | - | no | the lead asked for a review; lane 3 has it |
| claude/ecstatic-babbage-dmmnxc | 4adf18c27f | 2026-12-28 | #5961 #5991 #5992 | no | joint pull request: #5961 #5991 #5992 |
| claude/codex-wave2-20261228 | ea9a741694 | 2026-12-28 | #286 #303 #305 #2146 #2172 #2397 #2639 #2808 #3249 #3397 #3401 #3406 #3511 #3910 #3919 #4008 #4076 #4161 #4178 #4253 #4651 #4872 #4913 #4969 #5042 #5197 #5211 #5326 #5328 #5334 #5619 #5621 #5622 #5625 #5680 #5691 #5776 #5861 #5862 #5867 #5868 #5869 #5870 #5891 #5899 #5900 #5943 #5969 #5987 #5988 #5991 #5992 #5994 #5997 #6023 #6057 #6088 #6099 #6101 | no | register of repairs side by side, its tree is main; not for landing. 62 of its commits are on no other branch now, so do not delete it |
| claude/codex-rvsaves2-20261228 | ac67e582ba | 2026-12-28 | #5625 #5900 #5943 #5969 #5988 | no | round 3 or repairs: saves (#5943 #5988 #5969 #5900 #5625); also inside homebrew-saves-5625 |
| claude/codex-gepsp-review-20261228 | 34e8bc8fa1 | 2026-12-28 | #3249 #6057 #6088 | no | repairs written: #3249 #6057 #6088 |
| claude/ci-round-20261228 | 6a21ea08e3 | 2026-12-28 | #2144 #2575 #5440 | no | open PR 6155 (#5440 #2575 #2144) |
| claude/bold-hopper-59fvyk | 16aba82443 | 2026-12-28 | #5625 #5900 #5943 #5969 #5988 | no | round 3 or repairs: saves (#5943 #5988 #5969 #5900 #5625); also inside homebrew-saves-5625 |
| claude/exact-colours-next-20261227 | ca1028e049 | 2026-12-27 | #6099 | no | repairs written: #6099 (exact colours) |
| claude/codex-cmake-wheel-20261228 | 13d17a825e | 2026-12-27 | #5440 | no | open PR 6155 (#5440 #2575 #2144) |
| test/elf-and-routine-evidence-20261226 | 17dac71d74 | 2026-12-26 | #3912 #3913 #5826 | no | joint pull request: #3912 #3913 #5826 (open PR 6116) |
| claude/vertex-colour-cut-20261225 | 55256f0bf5 | 2026-12-26 | #2808 #6099 | no | repairs written: #6099 (exact colours) |
| claude/psp-ge-exact-steps-20261226 | 0734fe40c1 | 2026-12-26 | #6099 | no | repairs written: #6099 (exact colours) |
| claude/stoic-bardeen-wxzsnw | a669d689de | 2026-12-25 | #2146 #2172 | no | repairs written: #2146 #2172 (direct save states); open PR 5816 |
| claude/nakagawa-recomp-lead-fayzga | 822a1134ec | 2026-12-25 | #4645 #4770 #4972 | no | joint pull request closes #4645 #4770, which are its first two commits; the emulator job (#4972) is on no lead list. Open PR 5904; r2 adds two approved commits |
| android/update-check-download-5102-clean-20261221 | 0dfdcbf337 | 2026-12-21 | #5102 | no | cloud lane of open PR 5381 (#5102) |

## Unfinished, or waiting for a person (8)

| branch | head | last date | open issues named | safe to delete | evidence |
|---|---|---|---|---|---|
| claude/psp-sas-effect-20261226 | be0339c652 | 2026-12-26 | - | no | #3413 (closed): probe written, never run on a PSP |
| claude/nakagawa-recomp-lead-8x8zy7 | ba4446d131 | 2026-12-23 | - | no | #286, open PR 5851: with it Hot Shots Tennis freezes in the opening movie (owner run, 26 Dec) |
| docs/media-hold-contract-3396-20261221 | 2cb21fb794 | 2026-12-21 | #3396 | no | #3396, open PR 5390: a contract entry that waits for the owner to admit it |
| ci/nightly-channel-draft-5104 | d0f18f85a7 | 2026-12-19 | - | no | #5104 closed as not planned on 28 Dec; the owner said the branch stays |
| feat/android-on-device-build-20261217 | adb4954ad6 | 2026-12-17 | #4900 | no | #4900, open PR 4903: open findings of 18 Dec, needs a phone |
| docs/agents-md-audit-20261215 | 9c69de87c2 | 2026-12-15 | - | no | open PR 4532: old base, 11 files clash; the rules changed since |
| ui/voice-pass-1-20261211 | ce386d36f4 | 2026-12-11 | - | no | #4307, open PR 4340: two open findings, old base; Factory reset and much of the wording landed another way |
| oracle/psp-night-20261130 | fac96bf415 | 2026-11-30 | - | no | sysclock-more, sysclock-risk and ms-free are on main. 52732dfa8 and 288ab7a0e are not: the first kept a PSP from hanging in the attended dialog probes, and that part is joined as 8c58dc96d; the frames they draw need a bounded GE wait and a teardown on every path before they pass the probe tests |

## Superseded (26)

| branch | head | last date | open issues named | safe to delete | evidence |
|---|---|---|---|---|---|
| claude/third-round-next-20261227 | 5a2ed6eb8c | 2026-12-28 | - | yes | by #6149 (98 % of its lines are there) |
| claude/joined-next-20261228 | 1512e8b282 | 2026-12-28 | - | yes | by #6149: a test branch, older than it, the same tree but for 16 lines |
| claude/two-nearly-done-20261226 | 9e1a213b12 | 2026-12-26 | - | yes | by #6145 (#4877 closed) |
| claude/short-waits-20261226 | a237935f0f | 2026-12-26 | #6101 | no | by 767b43667 inside codex-wave2 (#6101), a later version; this one says UNFINISHED itself |
| claude/homebrew-corpus-make-20261226 | 2d99a063bb | 2026-12-26 | - | yes | by main: the pinned build finds mingw32-make itself (#6032) |
| claude/prepare-code-3-20261225 | ec6632a4a0 | 2026-12-25 | - | yes | by #5785 (#5964 closed) |
| claude/nakagawa-recomp-lead-t5widx | ce351e67e3 | 2026-12-25 | - | yes | by main: nk_font.c has the approved sentences |
| claude/android-trial-20261225 | 1ee83d26a1 | 2026-12-25 | #4645 #4770 #4972 | no | by android-smoke-start-r2 |
| build/smaller-downloads-20261225 | 464b33590d | 2026-12-25 | - | no | by nifty-dijkstra and unpack-on-first-build (#5987 #5997) |
| integration/v0.1.1-a-20261223 | 3ec6eaac09 | 2026-12-24 | #2146 #2172 #4275 | no | trial landing of v0.1.1; its parts have branches of their own |
| claude/nakagawa-recomp-lead-wkl54o | d204a245f8 | 2026-12-24 | - | yes | by #6144 and #6145 (#5799 #5800 closed) |
| claude/nakagawa-recomp-lead-7ot58s | 3304f04db9 | 2026-12-24 | - | yes | by #6145 (#4932 closed) |
| claude/nakagawa-recomp-lead-5yayb5 | d42bf69a99 | 2026-12-24 | - | yes | by #6016 (#5931 closed) |
| fix/atrac-final-call-3776-20261220 | 0a5d65a3a0 | 2026-12-23 | - | yes | by #6059 (#3776 closed) |
| cloud/w-dialog-abort-20261223 | d7bc2c06f4 | 2026-12-23 | #4161 | yes | by main: utility_dialog_abort has the 8th Update rule |
| cloud/issue5440-20261222 | 85ea4fe018 | 2026-12-23 | #5440 | no | by open PR 6155 (#5440); open PR 5456 |
| cloud/fix-portable-20261223 | 5b5b52e278 | 2026-12-23 | - | yes | by #6077 (#5707 closed) |
| cloud/fix-older-20261223 | 3c844ef202 | 2026-12-23 | - | yes | by #6077 (#5727 #5729 closed) |
| cloud/fix-cards-20261223 | 2954878c3a | 2026-12-23 | - | yes | by #6145 (#5056 closed) |
| cloud/fix-cache-20261223 | 610cb42b4f | 2026-12-23 | - | yes | by #6144 (#5702 #5696 closed); #5447 stays open for its unmeasured drives |
| cloud/fix-and-net-20261223 | 680ccf0ade | 2026-12-23 | - | yes | by #6145 and #6035 (free space, cover art, no build in the queue) |
| fix/iso-staging-stack-3427-20261221 | 31c29a1e3d | 2026-12-21 | - | yes | by #5546 (#3427 closed) |
| feat/android-save-export-4495-20261214 | 178b883063 | 2026-12-16 | #4495 | yes | by claude/nakagawa-recomp-lead-lrt6za (PR 5879), inside #6149 |
| fix/cloud-3934-20261209 | 74f8367a39 | 2026-12-10 | - | yes | by #6144 (#3934) |
| freebuff/4cc008b92da24753a734e11f-lle-fixed-owned | 796f569f37 | 2026-12-02 | - | no | by open PR 5851 |
| freebuff/4cc008b92da24753a734e11f-lle-fixed-gp | 9de04d4448 | 2026-12-02 | - | no | by open PR 5851 |

## On main in substance (80)

| branch | head | last date | open issues named | safe to delete | evidence |
|---|---|---|---|---|---|
| claude/runtime-coming-20261228 | 74dde6b2dc | 2026-12-28 | - | yes | 99% of its lines are on main, landed another way |
| claude/contrib-check-scan-shapes-20261228 | 5c8226adc0 | 2026-12-28 | - | yes | 98% of its lines are on main, landed another way |
| claude/codex-onlinetests-20261228 | 0d454ceb2e | 2026-12-28 | #4757 | yes | 98% of its lines are in 6149 |
| claude/android-build-plain-names-5728-20261228 | 5625d93166 | 2026-12-28 | - | yes | its code is an ancestor of main; only a report on top |
| claude/speed-20261227 | 9ecab711fc | 2026-12-27 | #3462 | yes | 98% of its lines are on main, landed another way |
| claude/next-group-tree-6018-20261227 | 2e2d41fe2c | 2026-12-27 | - | yes | rehearsal of a landing; every change in it landed |
| claude/next-group-tree-20261227 | d4d56d2a0f | 2026-12-27 | - | yes | rehearsal of a landing; every change in it landed |
| claude/next-batch-20261227 | 79d1d5617a | 2026-12-27 | - | yes | rehearsal of a landing; every change in it landed |
| batch/desk-20261228T033725Z | b4a620c761 | 2026-12-27 | - | yes | rehearsal of a landing; every change in it landed |
| batch/desk-20261228T011722Z | 508683b502 | 2026-12-27 | - | yes | rehearsal of a landing; every change in it landed |
| claude/texture-cache-plan-20261225 | 513ed40df1 | 2026-12-26 | #3311 #5676 | yes | its code is an ancestor of main; only a report on top |
| claude/texture-cache-counters-20261225 | 29306d02a9 | 2026-12-26 | #3311 #5673 #5676 #5777 | yes | 99% of its lines are in 6149 |
| claude/report-sound-line-20261226 | 8c61a36cef | 2026-12-26 | - | yes | its commits are in the head of a landed pull request, 97% of its lines are on main |
| claude/report-fonts-last-record-20261225 | f7390aca8e | 2026-12-26 | - | yes | its commits are in the head of a landed pull request, 99% of its lines are on main |
| claude/psp-texture-cache-2-20261226 | f424a5c3dd | 2026-12-26 | #5676 | yes | landed in #6117 (the probe and its record are on main) |
| claude/psp-sas-end-20261226 | db24e51f59 | 2026-12-26 | #6094 | yes | landed in #6117 (the probe and its record are on main) |
| claude/proposal-wait-times-20261226 | 0f6db1f60f | 2026-12-26 | #6092 | yes | its code is an ancestor of main; only a report on top |
| claude/ge-lighting-5818-20261225 | 7fdf8ed69f | 2026-12-26 | #5669 #5671 #5687 | yes | 99% of its lines are in 6149 |
| claude/ci-changes-together-20261226 | 6720674195 | 2026-12-26 | - | yes | rehearsal of a landing; every change in it landed |
| claude/zealous-ride-bsu8aw | 0341f9f301 | 2026-12-25 | #5936 | yes | 90% of its lines are on main, landed another way |
| claude/settings-page-slips-r2-20261225 | e280a886f1 | 2026-12-25 | - | yes | its commits are in the head of a landed pull request, 98% of its lines are on main |
| claude/report-graphics-two-20261224 | 3b57481978 | 2026-12-25 | - | yes | its code is an ancestor of main; only a report on top |
| claude/report-approved-texts-20261224 | b2188110b8 | 2026-12-25 | - | yes | its code is an ancestor of main; only a report on top |
| claude/removal-joined-20261225 | ea0015d0b3 | 2026-12-25 | - | yes | its commits are in the head of a landed pull request, 96% of its lines are on main |
| claude/queue-same-disc-20261225 | 0729a15334 | 2026-12-25 | - | yes | 95% of its lines are on main, landed another way |
| claude/play-online-button-r2-20261225 | 693e563f25 | 2026-12-25 | #5842 | yes | its commits are in #6149, 91% of its lines are on main |
| claude/page-down-as-card-opens-20261225 | aad9e098ad | 2026-12-25 | - | yes | its commits are in the head of a landed pull request, 100% of its lines are on main |
| claude/one-source-copy-20261225 | 0cdc09e73f | 2026-12-25 | - | yes | its code is an ancestor of main; only a report on top |
| claude/no-backup-remove-r2-20261225 | 88cf9e0bba | 2026-12-25 | - | yes | its commits are in the head of a landed pull request, 95% of its lines are on main |
| claude/module-log-5787-20261225 | e34dfb1db3 | 2026-12-25 | - | yes | its commits are in the head of a landed pull request, 100% of its lines are on main |
| claude/missing-folder-code-20261225 | 07bafebe96 | 2026-12-25 | - | yes | its commits are in the head of a landed pull request, 100% of its lines are on main |
| claude/memstick-names-r2-20261225 | 3b51eb0f81 | 2026-12-25 | - | yes | its commits are in the head of a landed pull request, 94% of its lines are on main |
| claude/long-paths-20261225 | 53b9405f64 | 2026-12-25 | #6040 | yes | its commits are in the head of a landed pull request, 98% of its lines are on main |
| claude/library-pages-on-settings-20261225 | bbc38791b5 | 2026-12-25 | - | yes | 97% of its lines are on main, landed another way |
| claude/large-text-pages-r3-20261225 | dba54707f8 | 2026-12-25 | - | yes | its commits are in the head of a landed pull request, 98% of its lines are on main |
| claude/kernel-r3-tests-20261225 | 0b973aaa9d | 2026-12-25 | - | yes | 97% of its lines are on main, landed another way |
| claude/join-settings-pages-20261225 | d9dcf41756 | 2026-12-25 | - | yes | its commits are in the head of a landed pull request, 96% of its lines are on main |
| claude/join-savecrypt-20261225 | 56d2b83d8c | 2026-12-25 | #2577 | yes | its commits are in the head of a landed pull request, 99% of its lines are on main |
| claude/join-game-dialogs-r3-20261225 | 588e812555 | 2026-12-25 | - | yes | its commits are in the head of a landed pull request, 98% of its lines are on main |
| claude/import-overlapping-program-r3-20261225 | ede2e92f3d | 2026-12-25 | - | yes | its commits are in the head of a landed pull request, 100% of its lines are on main |
| claude/homebrew-saves-kept-r2-20261225 | 6aec084b8d | 2026-12-25 | - | yes | its commits are in the head of a landed pull request, 96% of its lines are on main |
| claude/high-contrast-frame-20261225 | 7360ab506e | 2026-12-25 | - | yes | its commits are in the head of a landed pull request, 97% of its lines are on main |
| claude/held-files-rest-r2-20261225 | 1e92315ae3 | 2026-12-25 | #5900 | yes | 97% of its lines are on main, landed another way |
| claude/go-offline-switch-r2-20261225 | 6a2d3c7317 | 2026-12-25 | #4959 | yes | its commits are in #6149, 92% of its lines are on main |
| claude/funny-fermi-hn0ozz | a7e61bed7b | 2026-12-25 | - | yes | 88% of its lines are on main, landed another way |
| claude/elegant-goodall-8suxks | 31351301b8 | 2026-12-25 | #5870 | yes | its commits are in the head of a landed pull request, 93% of its lines are on main |
| claude/disc-expand-clock-20261225 | e7ecf19372 | 2026-12-25 | #5967 | yes | its commits are in the head of a landed pull request, 96% of its lines are on main |
| claude/click-not-a-drag-r2-20261225 | a3be6054f3 | 2026-12-25 | - | yes | its commits are in the head of a landed pull request, 100% of its lines are on main |
| claude/cheat-twice-in-list-20261225 | cb3de5d249 | 2026-12-25 | - | yes | its code is an ancestor of main; only a report on top |
| claude/blank-row-test-20261225 | 123c4f8e7c | 2026-12-25 | - | yes | its commits are in the head of a landed pull request, 98% of its lines are on main |
| claude/away-in-a-room-design-20261225 | 935716a78c | 2026-12-25 | #4952 | yes | its commits are in #6149, 96% of its lines are on main |
| claude/atrac-start-end-loop-20261225 | 27aa06da8b | 2026-12-25 | #5685 | yes | its commits are in the head of a landed pull request, 92% of its lines are on main |
| claude/approved-texts-join-covers-20261225 | 5a5d5b4e9b | 2026-12-25 | - | yes | 97% of its lines are on main, landed another way |
| test/pacing-bench-20261210 | 7f22b9e92d | 2026-12-24 | - | no | 96% of its lines are in 6149; open PR 4300 |
| release/freeze-v0.1.0-4535-20261216 | 80eb53b9ec | 2026-12-24 | - | yes | its commits are in the head of a landed pull request, 95% of its lines are on main |
| fix/last-checks-v0.1.0-20261224 | 102a0e9296 | 2026-12-24 | - | yes | its commits are in the head of a landed pull request, 93% of its lines are on main |
| claude/player-count-server-mte70u | c81d6d177b | 2026-12-24 | - | yes | its commits are in the head of a landed pull request, 99% of its lines are on main |
| claude/nakagawa-recomp-other-versions-told-7qlmci | 79594a3cee | 2026-12-24 | - | yes | 91% of its lines are on main, landed another way |
| claude/nakagawa-recomp-lead-i8309b | 85ff7b4a30 | 2026-12-24 | #5680 | yes | its code is an ancestor of main; only a report on top |
| claude/nakagawa-recomp-fixes-eu9xpu | 22df8e7641 | 2026-12-24 | #4577 | yes | its commits are in #6149, 86% of its lines are on main; open PR 5885 |
| ci/history-audit-speed-20261224 | ff6523b499 | 2026-12-24 | - | yes | 99% of its lines are on main, landed another way |
| batch/desk-20261224T190914Z | 699a37f078 | 2026-12-24 | - | yes | rehearsal of a landing; every change in it landed |
| test/player-state-busy-pc-20261223 | b7ed3e6727 | 2026-12-23 | - | yes | its commits are in the head of a landed pull request, 100% of its lines are on main |
| test/launcher-tests-busy-pc-20261223 | ec52b2c682 | 2026-12-23 | - | yes | its commits are in the head of a landed pull request, 100% of its lines are on main |
| fix/route-wait-nid-burst-20261223 | 1b2104ebd5 | 2026-12-23 | - | yes | its commits are in the head of a landed pull request, 100% of its lines are on main |
| cloud/group-tests-docs-20261223 | 2a5ed96996 | 2026-12-23 | - | yes | its commits are in the head of a landed pull request, 96% of its lines are on main |
| claude/nakagawa-recomp-lead-n0xp42 | 4080171d4e | 2026-12-23 | - | yes | its commits are in the head of a landed pull request, 98% of its lines are on main |
| claude/jolly-franklin-hze1ir | 4eb7f73c12 | 2026-12-23 | - | yes | its commits are in the head of a landed pull request, 99% of its lines are on main |
| claude/ge-lighting-material-specular-35dqt7 | 66be928359 | 2026-12-23 | #5669 #5671 #5687 | no | 98% of its lines are in 6149; open PR 5818 |
| claude/codegen-missed-qm0uka | 0832be8fe7 | 2026-12-23 | - | yes | its commits are in the head of a landed pull request, 99% of its lines are on main |
| cloud/pr5226-pad-in-use-followup-20261222 | d1e561918e | 2026-12-22 | - | yes | 94% of its lines are on main, landed another way |
| claude/kind-brahmagupta-v85fh1 | dcbc0a7aa6 | 2026-12-22 | - | yes | 88% of its lines are on main, landed another way |
| fix/two-controllers-4982-20261220 | bd078891dc | 2026-12-20 | - | yes | its commits are in the head of a landed pull request, 96% of its lines are on main |
| fix/stale-code-comments-20261216 | dcefea482f | 2026-12-16 | - | yes | 100% of its lines are in 6149 |
| tests/xb_probe-mutation-pins-20261205 | e9d65d4594 | 2026-12-05 | - | yes | landed as part of #4138 and later test rounds |
| tests/timing_package-mutation-pins-20261205 | 54cc41e374 | 2026-12-05 | - | yes | landed as part of #4138 and later test rounds |
| tests/shader_embed-mutation-pins-20261205 | c6177837ee | 2026-12-05 | - | yes | landed as part of #4138 and later test rounds |
| tests/pspdev_lock-mutation-pins-20261205 | aae02403a7 | 2026-12-05 | - | no | landed as part of #4138 and later test rounds; only a third of its lines are there word for word, so look before deleting |
| tests/pgf_writer-mutation-pins-20261205 | e81ba96342 | 2026-12-05 | - | yes | landed as part of #4138 and later test rounds |
| tests/library_build-mutation-pins-20261205 | 93b71acd4d | 2026-12-05 | - | yes | landed as part of #4138 and later test rounds |

## Report or review only (218)

| branch | head | last date | open issues named | safe to delete | evidence |
|---|---|---|---|---|---|
| claude/lucid-newton-yhuuc0 | 949fd9d71a | 2026-12-28 | - | yes | test bench reports on the joined version; its two code commits are on main |
| claude/save-states-pr-text-20261226 | a8f8b58883 | 2026-12-26 | #2146 #2172 | yes | pull request text only |
| claude/review-xvfb-noreset-r2-20261226 | 51683767e4 | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-vertex-colour-cut-20261226 | 4a0ee91c38 | 2026-12-26 | #2808 #6099 | yes | verdict APPROVE; the code it read is on a branch of its own, or was |
| claude/review-ui-test-waits-r2-20261225 | 26990b9915 | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-ui-test-waits-20261225 | 99b02229fb | 2026-12-26 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-texture-cache-plan-20261225 | 999fd8c5ee | 2026-12-26 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-tennis-hle-84-kernel-r5-20261226 | 04ebfe4284 | 2026-12-26 | #6094 | yes | verdict CHANGES; the code it read is on main |
| claude/review-tennis-hle-84-kernel-r4-20261226 | e112872115 | 2026-12-26 | #6094 | yes | verdict APPROVE; the code it read is on main |
| claude/review-tennis-hle-84-kernel-r3-20261226 | b87624e6d3 | 2026-12-26 | #6094 | yes | verdict APPROVE; the code it read is on main |
| claude/review-tennis-hle-84-kernel-r2-20261225 | 7b9e4426b6 | 2026-12-26 | #6094 | yes | verdict APPROVE; the code it read is on main |
| claude/review-tennis-hle-84-kernel-20261225 | 50622766e6 | 2026-12-26 | #6094 | yes | verdict APPROVE; the code it read is on main |
| claude/review-tennis-hle-84-end-20261226 | 1e6f4d13b8 | 2026-12-26 | #6094 | yes | verdict APPROVE; the code it read is on main |
| claude/review-tennis-hle-84-20261225 | 82d81c8941 | 2026-12-26 | #6094 | yes | verdict APPROVE; the code it read is on main |
| claude/review-sound-set-while-key-down-r3-20261225 | 84c0a57d62 | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-second-stick-r3-20261225 | 94000aa8be | 2026-12-26 | #1791 | yes | verdict APPROVE; the code it read is on main |
| claude/review-saves-record-confirmed-r2-20261225 | 25dbdbc5eb | 2026-12-26 | #5900 | yes | verdict APPROVE; the code it read is on main |
| claude/review-saves-record-confirmed-20261225 | a6ff35f5fd | 2026-12-26 | #5900 | yes | verdict CHANGES; the code it read is on main |
| claude/review-saves-off-thread-r2-20261225 | 7e873ab789 | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-saves-off-thread-20261225 | 69c5442f61 | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-saves-list-off-thread-r3-20261225 | e7d3599558 | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-saves-list-off-thread-r2-20261225 | ad6c58cef6 | 2026-12-26 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-saves-list-off-thread-20261225 | 131985c257 | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-sas-reverb-r3-20261226 | 5113975c33 | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-sas-reverb-r2-20261226 | 7bd324d314 | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-sas-reverb-20261226 | c5a95e5ce4 | 2026-12-26 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-sas-exact-mixer-20261226 | 61355c60c0 | 2026-12-26 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-removal-finishes-deleting-r2-20261225 | 314b179118 | 2026-12-26 | #5900 | yes | verdict APPROVE; the code it read is on main |
| claude/review-psp-vcodec-stream-r4-20261226 | a71c60c1d1 | 2026-12-26 | #286 | no | KEEP: the only branch left with the approved vcodec-words probe (#286, 7f54524a6) |
| claude/review-psp-vcodec-stream-r3-20261226 | b7ef416ecf | 2026-12-26 | #286 | yes | verdict CHANGES; the code it read is on a branch of its own, or was |
| claude/review-psp-vcodec-stream-r2-20261226 | 33f17c61c8 | 2026-12-26 | #286 | yes | verdict CHANGES; the code it read is on a branch of its own, or was |
| claude/review-psp-vcodec-stream-20261226 | 0dfc00aea6 | 2026-12-26 | #286 | yes | verdict CHANGES; the code it read is on a branch of its own, or was |
| claude/review-psp-three-probes-20261226 | 9df3e6ec97 | 2026-12-26 | #6092 | yes | verdict see its message; the code it read is on main |
| claude/review-psp-ge-exact-records-20261226 | e22d515dda | 2026-12-26 | #2808 | yes | verdict APPROVE; the code it read is on main |
| claude/review-psmf-player-exact-r2-20261226 | 34bad413f6 | 2026-12-26 | #6094 | yes | verdict APPROVE; the code it read is on main |
| claude/review-psmf-player-exact-20261226 | dc15721e0a | 2026-12-26 | #6094 | yes | verdict CHANGES; the code it read is on main |
| claude/review-mpeg-ycbcr-exact-20261226 | cb40be45be | 2026-12-26 | #302 | yes | verdict APPROVE; the code it read is on main |
| claude/review-movie-feed-reopens-r2-20261226 | b54787d23f | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-movie-feed-reopens-20261226 | ebd8d38e9d | 2026-12-26 | #286 | yes | verdict CHANGES; the code it read is on main |
| claude/review-memory-pools-unload-answer-20261225 | e13cade7ca | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-launcher-test-story-r2-20261225 | 23386cb61a | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-launcher-test-story-20261225 | 68efa0cd8a | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-lan-host-test-waits-r2-20261225 | 10d87a884c | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-lan-host-test-waits-20261225 | 7e69d4133f | 2026-12-26 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-kernel-r4-after-game-calls-20261225 | c864835fe6 | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-kernel-load-option-20261226 | 472c62f8cb | 2026-12-26 | #6094 | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-test-drafts-r2-20261225 | d2306675ba | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-test-drafts-20261225 | a8bd54f8bd | 2026-12-26 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-join-sound-measured-20261225 | 6a4abfa580 | 2026-12-26 | #6094 | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-rest-drafts-20261225 | cc1da9581b | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-online-drafts-r2-20261225 | 698e6775a2 | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-launcher-drafts-r3-20261225 | bac12a84bd | 2026-12-26 | #4318 | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-launcher-drafts-r2-20261225 | 95d7fd5faa | 2026-12-26 | #4318 | yes | verdict CHANGES; the code it read is on main |
| claude/review-join-launcher-drafts-20261225 | aa5d362fc1 | 2026-12-26 | #5583 #5710 | yes | verdict CHANGES; the code it read is on main |
| claude/review-join-graphics-drafts-second-20261225 | 7ce19f5237 | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-graphics-drafts-20261225 | a1bd074fc0 | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-game-session-drafts-r2-20261225 | e1c5154133 | 2026-12-26 | #4969 | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-game-session-drafts-20261225 | 45f46a75ab | 2026-12-26 | #4969 | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-exact-colours-20261226 | f2602c4189 | 2026-12-26 | #6099 | yes | verdict CHANGES; the code it read is on a branch of its own, or was |
| claude/review-join-android-drafts-r2-20261225 | 799c91ebef | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-io-rename-own-folder-r2-20261226 | 01bf540bbf | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-io-rename-own-folder-20261226 | cce7240fd0 | 2026-12-26 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-idle-step-marks-merge-20261225 | 227c91a235 | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on a branch of its own, or was |
| claude/review-idle-step-marks-20261225 | cc22db52a8 | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on a branch of its own, or was |
| claude/review-ge-interpolation-exact-20261226 | 662a7b61cd | 2026-12-26 | #6099 | yes | verdict CHANGES; the code it read is on a branch of its own, or was |
| claude/review-empty-library-buttons-20261226 | 9f537db949 | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-direct-save-states-20261226 | 0229ba5068 | 2026-12-26 | #2146 #2172 | yes | verdict CHANGES; the code it read is on a branch of its own, or was |
| claude/review-device-words-20261225 | 6f0d420a30 | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-bring-in-r2-20261225 | 6abd47209c | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-bring-in-off-thread-20261225 | 3a2166d297 | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-bilinear-two-steps-r2-20261226 | a271d3f2ae | 2026-12-26 | #6099 | yes | verdict APPROVE; the code it read is on a branch of its own, or was |
| claude/review-bilinear-two-steps-20261226 | 5fca2a1267 | 2026-12-26 | #6099 | yes | verdict CHANGES; the code it read is on a branch of its own, or was |
| claude/review-below-picture-copy-r2-list-20261226 | 64c601257e | 2026-12-26 | #3311 #5673 #5676 #5777 | yes | verdict APPROVE; the code it read is on a branch of its own, or was |
| claude/review-below-picture-copy-r2-20261225 | 82f09e4432 | 2026-12-26 | #3311 #5673 #5676 #5777 | yes | verdict APPROVE; the code it read is on a branch of its own, or was |
| claude/review-below-picture-copy-20261225 | 26898ec714 | 2026-12-26 | #3311 #5673 #5676 #5777 | yes | verdict CHANGES; the code it read is on a branch of its own, or was |
| claude/review-authentic-strict-r2-20261225 | f30a0ec7a4 | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-authentic-strict-20261225 | 806a734339 | 2026-12-26 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-android-smoke-start-r2-20261225 | 92fa351539 | 2026-12-26 | #4645 #4770 #4972 | no | KEEP: the only branch left with the approved emulator job, second round (#4972, 726a0321f df3d0f9e0 6080b1222) |
| claude/review-android-smoke-start-20261225 | c1898a4857 | 2026-12-26 | #4645 #4770 #4972 | yes | verdict CHANGES; the code it read is on a branch of its own, or was |
| claude/review-android-drafts-r3-20261225 | b78bf34c78 | 2026-12-26 | #4577 | yes | verdict APPROVE; the code it read is on main |
| claude/review-android-device-faults-r2-20261226 | f9894fc2ec | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-android-device-faults-20261226 | 7b40912c3e | 2026-12-26 | - | yes | verdict APPROVE; the code it read is on main |
| claude/psp-measurements-pr-text-20261226 | d538abc312 | 2026-12-26 | - | yes | pull request text only |
| claude/review-xvfb-noreset-20261225 | 668ed6e652 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-unused-tools-out-20261225 | 49b4dcd076 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-ui-numbers-once-20261225 | 41377a6837 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-texture-pack-zip-r2-20261225 | c058bb36d4 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-texture-pack-places-20261225 | acee050eae | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-tests-that-fail-for-the-wrong-reason-r2-20261225 | bae711260c | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-tests-that-fail-for-the-wrong-reason-20261225 | 3456f9e951 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-steam-achievements-note-r2-20261225 | 4ebe8f88b9 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-steam-achievements-note-20261225 | 98f39c21d3 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-sound-set-while-key-down-r2-20261225 | f6325f2350 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-sound-set-while-key-down-20261225 | b945b45c11 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-smooth-graphics-r6-20261225 | b3a1e6d231 | 2026-12-25 | #5857 | yes | verdict APPROVE; the code it read is on main |
| claude/review-smooth-graphics-r5-20261225 | 576d033f80 | 2026-12-25 | #5857 | yes | verdict CHANGES; the code it read is on main |
| claude/review-second-stick-r2-20261225 | 5f4eb58f93 | 2026-12-25 | #1791 | yes | verdict APPROVE; the code it read is on main |
| claude/review-second-stick-20261225 | 06d38fcf9d | 2026-12-25 | #1791 | yes | verdict CHANGES; the code it read is on main |
| claude/review-sched-timer-stop-20261225 | ff2c800ab8 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-savecrypt-r2-20261225 | b6f2ee4905 | 2026-12-25 | #2577 | yes | verdict APPROVE; the code it read is on main |
| claude/review-savecrypt-20261225 | af185331db | 2026-12-25 | #2577 | yes | verdict APPROVE; the code it read is on main |
| claude/review-save-states-20261225 | c16a6beef1 | 2026-12-25 | #2146 #2172 | yes | verdict APPROVE; the code it read is on a branch of its own, or was |
| claude/review-removal-tries-saves-first-20261225 | 536aea71e6 | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-removal-finishes-deleting-20261225 | 84bc85e61c | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on a branch of its own, or was |
| claude/review-record-check-before-admission-r2-20261225 | 16054fe582 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-record-check-before-admission-20261225 | ff620b8459 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-port-seam-r2-20261225 | 918cd3fab0 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-port-seam-20261225 | 4f7d696f7f | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-pipe-no-buffer-20261225 | 137602c5ee | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-pause-menu-fits-r2-20261225 | f1bb22f7c8 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-pause-menu-fits-20261225 | 20f9984ab1 | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-online-crossplay-switch-r2-20261225 | 93ca746327 | 2026-12-25 | #4952 | yes | verdict APPROVE; the code it read is on main |
| claude/review-online-cover-tests-r2-20261225 | b35ff5f763 | 2026-12-25 | #4759 #4959 #5894 | yes | verdict APPROVE; the code it read is on main |
| claude/review-online-check-r2-20261225 | 29ab82e022 | 2026-12-25 | #4759 | yes | verdict APPROVE; the code it read is on main |
| claude/review-no-make-on-windows-20261225 | 5482fe9f8d | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-module-stub-sections-20261225 | 8f4de08d74 | 2026-12-25 | #6071 | yes | verdict APPROVE; the code it read is on main |
| claude/review-mod-folder-r2-20261225 | 606c28f686 | 2026-12-25 | #6047 | yes | verdict APPROVE; the code it read is on main |
| claude/review-mod-folder-20261225 | c3bc9b1712 | 2026-12-25 | #6047 | yes | verdict CHANGES; the code it read is on main |
| claude/review-missing-functions-r2-e0f6423c-20261225 | 8aaf8f8fd4 | 2026-12-25 | #4323 | yes | verdict APPROVE; the code it read is on main |
| claude/review-missing-functions-r2-20261225 | 233f5c7774 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-missing-functions-20261225 | 20f808192a | 2026-12-25 | #5680 | yes | verdict CHANGES; the code it read is on main |
| claude/review-markdownlint-by-hash-r3-20261225 | 4bf8ac6018 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-markdownlint-by-hash-r2-20261225 | cf54191cf8 | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-make-flags-both-ways-r2-follow-up-20261225 | 3c8bc385a1 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-make-flags-both-ways-r2-20261225 | dd0da35c1c | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-make-flags-both-ways-messages-20261225 | cf074c9da2 | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-make-flags-both-ways-20261225 | e58be46d84 | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-long-paths-20261225 | 28f4f1864d | 2026-12-25 | #6040 | yes | verdict APPROVE; the code it read is on main |
| claude/review-long-messages-by-touch-r2-20261225 | 595cda4729 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-long-messages-by-touch-20261225 | 8c363e3dcf | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-kernel-r4-tests-20261225 | acf27ad3e4 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-kept-copies-stay-r2-20261225 | b1f761298f | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-test-tools-20261225 | c50783d23d | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-smooth-graphics-r4-20261225 | 56b3c32f7c | 2026-12-25 | #5856 | yes | verdict CHANGES; the code it read is on main |
| claude/review-join-smooth-graphics-r3-20261225 | c7ece8b42a | 2026-12-25 | #5857 | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-smooth-graphics-r2-20261225 | 4d8936fa40 | 2026-12-25 | #5856 #5857 | yes | verdict CHANGES; the code it read is on main |
| claude/review-join-smooth-graphics-20261225 | 4ef07e8d4c | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-small-ui-r2-20261225 | 94ad5d4f8f | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-small-ui-20261225 | b3cc3ae328 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-small-fixes-20261225 | 6da2bbb746 | 2026-12-25 | #5829 | yes | verdict CHANGES; the code it read is on main |
| claude/review-join-settings-pages-r6-20261225 | 6df48402a7 | 2026-12-25 | #5339 | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-settings-pages-r3-20261225 | 6c0b086ae8 | 2026-12-25 | #5339 | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-settings-pages-r2-20261225 | 5f008099a4 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-saves-and-removal-r4-20261225 | 08dff5db44 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-saves-and-removal-r3-20261225 | 097eed53e3 | 2026-12-25 | #6040 | yes | verdict CHANGES; the code it read is on main |
| claude/review-join-saves-and-removal-r2-20261225 | e2214b35db | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-saves-and-removal-20261225 | 68fe04925b | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-join-removing-games-r2-20261225 | 4d0ce3a67c | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-removing-games-20261225 | 44e68bf4bc | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-join-psp-graphics-r3-20261225 | f64c49d724 | 2026-12-25 | #5717 | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-psp-graphics-r2-20261225 | d4a9fcad1f | 2026-12-25 | #3322 #5936 | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-psp-graphics-20261225 | 10714593fd | 2026-12-25 | #3322 #5936 | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-pause-menu-r4-20261225 | 68432fe627 | 2026-12-25 | #5339 | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-pause-menu-r3-20261225 | 7d73672caa | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-pause-menu-20261225 | fd042c1d1e | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-online-r4-20261225 | eed7dfa700 | 2026-12-25 | #4952 | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-online-r3-20261225 | 0b8521f1f0 | 2026-12-25 | #4952 | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-online-r2-20261225 | 14802f4a4f | 2026-12-25 | #5896 | yes | verdict CHANGES; the code it read is on main |
| claude/review-join-online-drafts-20261225 | ca9b87da48 | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-join-online-20261225 | 62341ca9c5 | 2026-12-25 | #4952 | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-memory-stick-20261225 | ad546bc570 | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-join-library-pages-20261225 | 8a891c9480 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-last-topics-20261225 | 95cce040cc | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-kernel-r4-20261225 | e010878b09 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-kernel-r3-20261225 | e41bcc8edf | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-kernel-r2-20261225 | 39cffae08d | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-join-kernel-drafts-20261225 | 2c572d82c6 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-kernel-20261225 | bb89375cc7 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-installer-20261225 | 2d1a9c7915 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-game-files-r3-20261225 | 76810b5652 | 2026-12-25 | #3392 | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-game-files-r2-20261225 | 3df16b0aeb | 2026-12-25 | #5967 | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-game-files-20261225 | 346a5f7167 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-game-dialogs-r2-20261225 | cfc928b436 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-game-calls-r5-20261225 | f9a8f56965 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-game-calls-r4-20261225 | 83aeff1267 | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-join-game-calls-r2-second-20261225 | e41682e2c4 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-game-calls-r2-20261225 | 2f1462539d | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-game-calls-20261225 | 415fb4280e | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-join-controls-r4-20261225 | bf7b8f5676 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-controls-r2-20261225 | 1cbfa0d13a | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-controls-20261225 | e3a07ff99b | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-join-clear-errors-r2-20261225 | c70afaddc0 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-clear-errors-20261225 | 4bc4fb50bb | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-clean-up-20261225 | 45a44d33d6 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-checks-20261225 | 78151d0762 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-build-tools-r3-20261225 | 121f526f86 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-build-tools-r2-20261225 | 57546e12de | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-build-queue-r2-20261225 | e64daa4dc2 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-build-queue-20261225 | 046885f714 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-android-files-20261225 | 1cda694d94 | 2026-12-25 | #4871 | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-android-drafts-20261225 | 5aca6dd5b9 | 2026-12-25 | #4577 #5902 | yes | verdict CHANGES; the code it read is on main |
| claude/review-join-android-builds-r2-20261225 | a6bc4d082f | 2026-12-25 | #3843 | yes | verdict APPROVE; the code it read is on main |
| claude/review-join-android-builds-20261225 | 36f677fb07 | 2026-12-25 | #5109 | yes | verdict APPROVE; the code it read is on main |
| claude/review-installer-checks-r2-20261225 | 07d693c68d | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-installer-checks-20261225 | 9cae129587 | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-import-overlapping-program-r2-20261225 | c728a7b597 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-import-overlapping-program-20261225 | ba1ecd7965 | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-history-audit-speed-2-second-look-20261225 | 0ea57f915e | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-high-contrast-frame-20261225 | 6cff2afc45 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-held-files-rest-r3-b-20261225 | dbda14f62e | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-held-files-rest-r3-20261225 | eca40acb13 | 2026-12-25 | #5900 | yes | verdict CHANGES; the code it read is on main |
| claude/review-held-files-rest-20261225 | 3bf37fd3ad | 2026-12-25 | #5900 | yes | verdict CHANGES; the code it read is on a branch of its own, or was |
| claude/review-gpu-speed-paths-r2-20261225 | 11e4cc1210 | 2026-12-25 | #2578 | yes | verdict APPROVE; the code it read is on main |
| claude/review-go-offline-switch-r2-20261225 | 1c587da4ff | 2026-12-25 | #4959 | yes | verdict APPROVE; the code it read is on main |
| claude/review-go-offline-switch-20261225 | b324a979c3 | 2026-12-25 | #4959 | yes | verdict CHANGES; the code it read is on main |
| claude/review-gcc-clang-parity-r2-20261225 | f2c2e7f241 | 2026-12-25 | #317 | yes | verdict APPROVE; the code it read is on main |
| claude/review-fonts-newer-updaters-r2-20261225 | 0c50f96ce6 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-fonts-newer-updaters-20261225 | 795a3e838f | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-cover-art-test-waits-20261225 | 55fe959e0a | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-contrib-check-picks-readers-20261225 | 406990747d | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-badges-main-20261225 | b0c6f3c5ec | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-awake-elsewhere-r2-20261225 | a0eb9b80cb | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-awake-elsewhere-20261225 | 08901ff382 | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-atrac-refusals-r2-20261225 | 1b9d0be1c7 | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
| claude/review-atrac-refusals-20261225 | 4218eb5880 | 2026-12-25 | - | yes | verdict CHANGES; the code it read is on main |
| claude/review-android-nightly-main-r2-20261225 | d294eec0b9 | 2026-12-25 | #4645 #4770 #4972 | yes | verdict APPROVE; the code it read is on a branch of its own, or was |
| claude/review-android-nightly-main-20261225 | f44e47223e | 2026-12-25 | #4645 #4770 #4972 | yes | verdict CHANGES; the code it read is on a branch of its own, or was |
| claude/review-achievements-hint-20261225 | e30cea32cf | 2026-12-25 | - | yes | verdict APPROVE; the code it read is on main |
