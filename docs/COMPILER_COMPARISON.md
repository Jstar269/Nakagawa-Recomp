# GCC and Clang comparison

This snapshot records issue #317 on Linux at the optimization levels player packages use. The
experiment used only public synthetic fixtures. No game, private input, hardware or title route
was used, and nothing here is a claim about a game.

BASE_SHA: `484eabb9a19300790bc7c2dd20fbd86e3e9092d9`
EXPERIMENT_SHA: `4025b0fcf6a1f536b936bbe284702b8d31ebb4b2`

The experiment commit is the last code commit of the change that carries this snapshot.

**Result.** GCC and Clang, each with GNU ld and with lld, passed the same 13 correctness gates, and
the normalised output of the measured fixtures was identical in all 12 trials. No difference in
behaviour was found. The timings do not establish a faster compiler. The default compiler is
unchanged.

The matrix ran on 2026-12-24 from clean checkouts of the experiment commit. It replaces the Windows
snapshot of 2026-11-11, in which only GCC with GNU ld passed the gates. Windows has not been
measured again (see [What remains](#what-remains-for-317)).

## Command

Each compiler ran in its own checkout and process, both at the same time:

```sh
python tools/compiler_compare.py --make make --compilers gcc --linkers lld,default --optimization package --veto-jobs 2 --output build/cc
python tools/compiler_compare.py --make make --compilers clang --linkers lld,default --optimization package --veto-jobs 2 --output build/cc
```

Both exited 0. The gates built with two jobs, the measured trials with one. One tool run compares
hashes only within its own rows, so the comparison between GCC and Clang below was made by reading
the hashes in the two reports.

The machine was a shared cloud VM with four virtual CPUs. The two runs competed with each other, so
their times are not clean timings.

## Toolchains and flags

| Component | Version and target |
| --- | --- |
| Python | 3.15.2 |
| GNU Make | 4.3, x86_64-pc-linux-gnu |
| GCC | 13.3.0, x86_64-linux-gnu |
| Clang | 18.1.3, x86_64-pc-linux-gnu |
| Default linker | GNU ld 2.42 |
| lld | 18.1.3 |

Every row built the runtime at `-O2` and the generated code at `-O1`, with `-fno-fast-math`,
`-fno-associative-math` and `-ffp-contract=off`. The lld rows added `-fuse-ld=lld`. GCC-only
`-ftrack-macro-expansion=0` was omitted from every row.

## Correctness gates

| Compiler/linker | Result | Gates passed | Semantic hash, three trials |
| --- | --- | ---: | --- |
| GCC/default | MEASURED | 13 of 13 | `57f89b48…8ab2`, stable |
| GCC/lld | MEASURED | 13 of 13 | `57f89b48…8ab2`, stable |
| Clang/default | MEASURED | 13 of 13 | `57f89b48…8ab2`, stable |
| Clang/lld | MEASURED | 13 of 13 | `57f89b48…8ab2`, stable |

The gates are production-smoke, production-smoke-gap, display-smoke, cosim-selftest, cosim-mutants,
native-core-tests, vfpu-interp-selftest, fp-convert-selftest, cpu-lle-selftest,
stale-code-selftest, dispatch-selftest, form-sweep-selftest and verify-selftest.

The hash covers the output of production-smoke, production-smoke-gap, display-smoke and
cosim-selftest, 7,951 lines a trial. Build paths and digests, host addresses and host timing are
masked first, so the hash says nothing about those.

The form sweep compares each generated instruction form with the reference interpreter. In every
row 1,830 instances matched, none differed, and 17 could not be checked. The four result files are
byte-identical.

**Generated code against the interpreter.** The production-smoke-gap fixture leaves one function out
of the generated code on purpose. Built with `PERF_AOT_INSTRUCTIONS=1` after the matrix, once with
each compiler and GNU ld, it ran 40 generated and 7 interpreted instructions both times, with one
interpreter entry (`interp_instruction_share=0.148936`).

**Undefined behaviour.** During development, form-sweep-selftest and cosim-selftest were also built
at these levels with each compiler's `-fsanitize=undefined`, leaving out the alignment check. Neither
compiler reported a finding. This was a separate check on earlier commits of the same change, not
part of the matrix, and it does not cover the other gates.

## Measurements

Three trials a row, given as minimum / median / maximum. Sizes did not vary between trials.

| Measurement | GCC/default | GCC/lld | Clang/default | Clang/lld |
| --- | ---: | ---: | ---: | ---: |
| Generated-C compile time (s) | 15.03 / 15.65 / 16.06 | 14.01 / 14.76 / 15.02 | 18.88 / 18.88 / 20.64 | 17.08 / 18.62 / 20.32 |
| Peak working set (MiB) | 56.5 / 56.5 / 58.7 | 56.1 / 56.1 / 56.6 | 107.4 / 107.4 / 107.4 | 107.4 / 107.5 / 107.7 |
| Link time (s) | 9.40 / 10.37 / 10.42 | 8.91 / 9.14 / 9.46 | 8.05 / 8.09 / 10.10 | 7.73 / 8.28 / 8.39 |
| Object bytes | 58,674,048 | 58,674,048 | 61,772,432 | 61,772,432 |
| Executable bytes | 51,735,288 | 51,832,632 | 53,893,520 | 53,978,824 |

On this corpus Clang used about 1.9 times GCC's peak memory and took about a fifth to a quarter longer
to compile the generated C.

### Speed of the generated code

CPU seconds for a fixed number of calls into generated code, minimum / median / maximum. `drive` is
a loop of direct calls, `spin` a loop with a yield point, and the others are short bodies entered
from the host.

| Fixture | GCC/default | GCC/lld | Clang/default | Clang/lld |
| --- | ---: | ---: | ---: | ---: |
| drive | 0.49 / 0.75 / 0.76 | 0.48 / 0.51 / 0.84 | 0.44 / 0.72 / 0.76 | 0.65 / 0.70 / 0.76 |
| spin | 0.20 / 0.24 / 0.26 | 0.26 / 0.27 / 0.29 | 0.21 / 0.24 / 0.28 | 0.20 / 0.25 / 0.29 |
| alu | 1.00 / 1.06 / 1.10 | 0.95 / 0.99 / 1.00 | 0.78 / 0.81 / 0.87 | 0.86 / 0.88 / 1.13 |
| ldst | 1.04 / 1.18 / 1.35 | 0.97 / 0.99 / 1.01 | 0.95 / 1.08 / 1.25 | 0.86 / 0.91 / 0.96 |
| fpu | 1.27 / 1.53 / 1.69 | 1.19 / 1.29 / 1.33 | 1.04 / 1.06 / 1.60 | 1.03 / 1.15 / 1.42 |

The same programs were timed again after the matrix, one at a time and in turn, five times each:

| Fixture | GCC/default | GCC/lld | Clang/default | Clang/lld |
| --- | ---: | ---: | ---: | ---: |
| drive | 0.54 / 0.59 / 0.64 | 0.48 / 0.59 / 0.83 | 0.40 / 0.41 / 0.76 | 0.42 / 0.50 / 0.75 |
| spin | 0.20 / 0.21 / 0.28 | 0.20 / 0.21 / 0.27 | 0.21 / 0.23 / 0.25 | 0.18 / 0.24 / 0.26 |
| alu | 0.94 / 1.02 / 1.29 | 0.93 / 1.02 / 1.18 | 0.86 / 1.17 / 1.21 | 0.85 / 0.95 / 1.33 |
| ldst | 0.96 / 1.02 / 1.46 | 0.98 / 1.05 / 1.07 | 0.94 / 1.10 / 1.30 | 0.86 / 1.06 / 1.40 |
| fpu | 1.18 / 1.33 / 1.63 | 1.20 / 1.23 / 1.35 | 1.00 / 1.03 / 1.11 | 1.00 / 1.07 / 1.45 |

The spread within a row is often larger than the gap between rows, even on the quiet machine. Only
`fpu` had a lower median with Clang under both linkers in both passes by more than a tenth. These
are small loops; they do not predict the speed of a game.

### Runtime workloads

All nine workloads passed in every row. The times are single runs that include building the
workload, so they are not runtime comparisons.

| Workload (s) | GCC/default | GCC/lld | Clang/default | Clang/lld |
| --- | ---: | ---: | ---: | ---: |
| production-smoke-gap | 153.8 | 141.4 | 112.8 | 129.2 |
| cosim | 23.6 | 26.2 | 24.2 | 30.5 |
| psmf-media | 182.0 | 182.0 | 140.4 | 159.2 |
| audio | 14.3 | 13.6 | 14.0 | 13.5 |
| audio-resampler | 4.6 | 3.5 | 3.4 | 3.9 |
| atrac3p | 9.3 | 8.6 | 8.3 | 7.8 |
| platform-ladder-gap | 167.8 | 348.8 | 117.2 | 109.8 |
| platform-ladder-sched | 149.7 | 162.6 | 120.8 | 112.4 |
| platform-ladder-fs | 157.5 | 145.9 | 120.6 | 110.5 |

## What remains for #317

1. Windows: run the matrix again with the UCRT64 toolchains. The fixes made for this snapshot were
   built and tested on Linux only.
2. Repeat on a dedicated machine before drawing any conclusion about speed.
3. A default-compiler change also needs the private-title evidence and the maintainer's decision
   that #317 asks for.

Hosted CI, private-title acceptance, Android and hardware acceptance are `NOT_RUN`.
