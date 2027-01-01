# GCC and Clang comparison

Nakagawa writes C from a game's code, and a host compiler turns that C into the game's program.
A desktop package build defaults to GCC at `-O1` (`PACKAGE_RECOMP_OPT` in
[`tools/nk_core/package_cache.py`](../tools/nk_core/package_cache.py)). Issue
[#317](https://github.com/Jstar269/nakagawa-recomp/issues/317) asks whether another compiler or
another set of options would be worth a change.

This page records three experiments with public programs on Linux. The first measured generated
code on 2026-12-28. The second ran [the gates](#the-gates) on 2026-12-24. The third checked
[the nine workloads](#the-nine-workloads) on 2026-12-29.

## The answer

**Nothing measured here is worth a change. Generated code stays with GCC at `-O1`, on Windows and on
Linux.** The Windows numbers are Windows code that ran under Wine on Linux, not on Windows.

The fastest setting on Linux was GCC `-O3`: 9% faster, for 2.9 times the compile time and a program
31% larger. The fastest Windows code came from Clang 23.1 at `-O2`: 6% faster, with 32% more generated
code. Changing only the compiler, to Clang at `-O1`, gives an average 2 to 3% higher, which is no more
than two sessions of the same measurement differ by. It makes the program 35 to 41% larger on Linux and
the generated code 30% larger on Windows, and takes 1.5 to 1.8 times the compile time on Linux and the
same time on Windows.

The rule was fixed before the timed runs below, after one quick look: change the default only for a
setting that

- gives the same result for every program and passes the correctness gates,
- runs the eight programs at least 10% faster than GCC `-O1` (geometric mean),
- and takes at most 1.5 times the compile time and 1.25 times the program size.

No setting meets it on either system. [#1730](https://github.com/Jstar269/nakagawa-recomp/issues/1730)
chose `-O1` on three games, where `-O2` was no faster. On this public code `-O2` is 4 to 6% faster, short
of the 10%, and takes 1.9 times the compile time, so the choice is the same.

Clang stays a supported choice for someone who builds with it (`make CC=clang`). A package's key and
every cached object already name the compiler that built them ("What a package is keyed on after an
update" in [`RUNTIME_PACKAGING_ARCHITECTURE.md`](RUNTIME_PACKAGING_ARCHITECTURE.md)), so objects from
two compilers never mix.

## How the speed was measured

One PSP program, built from public libraries only, went through the whole translator once. Each
setting then compiled the same C.

- **The program** runs eight jobs of about the same length, each with a checksum: a falling stack of
  100 boxes in Bullet 3.25, a pyramid in Box2D 3.1, a Lua 5.4.6 script, SQLite 3.7.4 on an in-memory
  database, zlib 1.3.1, libjpeg-turbo 3.1.3, and two project-written loops that transform vertices,
  one on the FPU and one on the VFPU. The libraries are the ones PSPDEV ships for the PSP, so their
  MIPS code is what a real toolchain gives (GCC 15.2.0, PSPSDK `c3da4314d783`; an earlier build than
  the release `assets/upstream/pspdev.lock.json` pins).
- **Its size** is that of a game: 605,362 instructions in 8,199 functions, 112 MB of C in 30 units of
  4 MB, cut as a package build cuts them. Hot Shots Tennis has 165 MB (#1730).
- **Linux:** the production runtime, built once with GCC 13.3 at `-O2`, linked with each setting's
  generated code. The time is the CPU time of the whole process less its start.
- **Windows:** the Windows compilers themselves, run under Wine 9.0: GCC 16.2.0-7, which
  `assets/prereq_manifest.json` pins for the player, and MSYS2's Clang 23.1.3. The generated code ran in
  a small runner without a window, scheduler or HLE. This is Windows code on a Linux machine. It
  has not run on Windows, and no correctness gate ran with these two compilers.
- **The machine** did nothing else during the timed runs: a cloud VM with 4 logical CPUs of an Intel Xeon
  at 2.10 GHz and 15 GB of memory, Ubuntu 24.04.5. Its processor is shared with other
  users, though: a single run took up to 2.2 times as long as the fastest run of the same program, and
  compile times differed by up to 40% between repeats, so no single time here is a clean one. The work
  is the same every time and other users only ever add time, so the fastest run counts. Each program
  ran 11 times per setting on Linux and 13 times as Windows code, in two sessions with the settings
  taking turns. The averages of the two sessions agree within 3%. The compile time is that of eight of
  the 30 units, four at a time, fastest of four repeats, and is given to one decimal.
- **The results** were the same: every setting gave the same eight checksums in every timed run, more
  than 2,300 of them.

Speed is relative to GCC `-O1` on the same system; higher is faster. Every setting used the flags of
a package build, `-ffp-contract=off` and `-fno-strict-aliasing` included.

### Linux

| Generated code built with | Speed | Compile time | Program |
| --- | ---: | ---: | ---: |
| GCC 13.3 `-O1`, as packages are built today | 1.00 | 1.0 | 36.1 MB |
| GCC 13.3 `-Os` | 0.76 | 1.1 | 26.1 MB (-28%) |
| GCC 13.3 `-O2` | 1.06 | 1.9 | 38.5 MB (+6%) |
| GCC 13.3 `-O3` | 1.09 | 2.9 | 47.4 MB (+31%) |
| GCC 13.3 `-O1`, larger inlining budget | 1.04 | 1.5 | 46.2 MB (+28%) |
| Clang 18.1 `-O1` | 1.03 | 1.8 | 50.9 MB (+41%) |
| Clang 18.1 `-O2` | 1.05 | 2.2 | 50.2 MB (+39%) |
| Clang 20.1 `-O1` | 1.02 | 1.5 | 48.8 MB (+35%) |
| Clang 20.1 `-O2` | 1.07 | 2.0 | 49.1 MB (+36%) |

| Speed of each program | Bullet | Box2D | Lua | SQLite | zlib | JPEG | FPU loop | VFPU loop |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| GCC 13.3 `-Os` | 0.86 | 0.93 | 0.65 | 0.66 | 0.62 | 0.67 | 0.69 | 1.09 |
| GCC 13.3 `-O2` | 1.04 | 0.98 | 1.00 | 1.08 | 1.17 | 1.11 | 0.86 | 1.31 |
| GCC 13.3 `-O3` | 1.06 | 1.01 | 1.05 | 1.13 | 1.22 | 1.19 | 0.83 | 1.33 |
| GCC 13.3 `-O1`, larger inlining budget | 1.13 | 1.03 | 1.00 | 1.07 | 1.04 | 1.04 | 1.01 | 0.98 |
| Clang 18.1 `-O1` | 1.06 | 1.01 | 0.97 | 1.02 | 1.00 | 0.94 | 0.97 | 1.31 |
| Clang 18.1 `-O2` | 1.08 | 1.03 | 1.00 | 1.10 | 1.09 | 1.08 | 0.79 | 1.31 |
| Clang 20.1 `-O1` | 1.09 | 1.04 | 0.98 | 1.06 | 1.02 | 0.95 | 0.79 | 1.30 |
| Clang 20.1 `-O2` | 1.26 | 1.02 | 1.03 | 1.08 | 1.09 | 1.03 | 0.83 | 1.33 |

### Windows code

| Generated code built with | Speed | Compile time | Generated code |
| --- | ---: | ---: | ---: |
| GCC 16.2 `-O1`, as packages are built today | 1.00 | 1.0 | 32.0 MB |
| GCC 16.2 `-Os` | 0.71 | 1.1 | 18.9 MB (-41%) |
| GCC 16.2 `-O2` | 1.04 | 1.9 | 33.6 MB (+5%) |
| Clang 23.1 `-O1` | 1.02 | 1.0 | 41.7 MB (+30%) |
| Clang 23.1 `-O2` | 1.06 | 1.2 | 42.3 MB (+32%) |

| Speed of each program | Bullet | Box2D | Lua | SQLite | zlib | JPEG | FPU loop | VFPU loop |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| GCC 16.2 `-Os` | 0.82 | 0.78 | 0.68 | 0.67 | 0.64 | 0.61 | 0.75 | 0.80 |
| GCC 16.2 `-O2` | 1.00 | 1.00 | 1.04 | 1.07 | 1.14 | 1.09 | 1.00 | 0.99 |
| Clang 23.1 `-O1` | 1.07 | 1.03 | 1.00 | 1.04 | 1.06 | 0.99 | 0.97 | 1.01 |
| Clang 23.1 `-O2` | 1.16 | 1.02 | 1.02 | 1.05 | 1.14 | 1.08 | 1.02 | 1.02 |

### What the numbers say

- **Why Clang's code is larger.** Clang puts the memory helpers of `src/rt/recomp.h` into every guest
  load and store. GCC stops when its inlining budget for the unit is spent and calls them instead.
  With a larger budget (`--param inline-unit-growth=400 --param large-unit-insns=100000000`) GCC's
  code grows by a similar amount and gains 3 to 4%, so the copies buy little.
- **`-O2` and `-O3`** help zlib, JPEG and SQLite and slow the FPU loop on Linux by 14 to 21%, with
  both compilers. Turning vectorising off does not bring that loop back.
- **`-Os`** gives up a quarter of the speed for 28% less program on Linux.
- **The VFPU loop on Linux** pays for the stack protector that Ubuntu's GCC adds on its own. Without
  that hardening (`-fno-stack-protector -fcf-protection=none -U_FORTIFY_SOURCE`) GCC `-O1` gains 25%
  there, about what Clang and `-O2` gain, and 3% overall. The Windows GCC adds none, and that column
  does not move there.
- **Clang at `-O1` on Linux** gains only in that loop. Over the other seven programs Clang 18.1 runs at
  0.995 of GCC's speed and Clang 20.1 at 0.985.
- **`-march=x86-64-v3`** is slower, not faster: 0.94 overall and 0.63 for the FPU loop with GCC. Such a
  package would also need a CPU with AVX2.
- **`-O0`**, what a direct Make build uses, runs at 0.35 of a package's speed. Judge a game's speed in
  a package build.
- **Compiler memory** for the largest unit was 396 MB with GCC 13.3 `-O1`, 652 MB with Clang 18.1 and
  406 MB with Clang 20.1.

### Repeat it

The program that calls the libraries is not in the repository. Any PSP program can take its place:

```bash
make GAME_NAME=demo GAME_ELF=demo.elf GAME_BASE=0x08804000 GAME_ENTRY=<entry address> \
  BUILD_DIR=build/demo-clang CHUNK_TARGET_BYTES=4000000 PUBLIC_SAFE=1 \
  RUNTIME_OPT=-O2 RECOMP_OPT=-O1 CC=clang all
SR_HLELOG=1 build/demo-clang/demo --image build/demo-clang/demo_image.bin \
  0x08804000 <entry address> none none --sched
```

`SR_HLELOG=1` shows what the program prints, so a checksum it prints can be compared between two
builds. The run ends with the number of instructions it interpreted (`EXEC_SHARE`).

## Builds that give equal bytes

Tested on one unit of 2.6 MB and on the whole program's link.

| What changes | Same bytes? |
| --- | --- |
| Nothing; the same compile twice | Yes, with every compiler tried |
| Another checkout and another build folder, given as full paths | Yes, with every compiler tried |
| Nothing; the same link twice, with GNU ld or lld | Yes, on both systems |
| Windows, without the two timestamp flags | No. Clang needs `-mno-incremental-linker-compatible` and both linkers need `--no-insert-timestamp`. The Makefile sets both. |
| The compiler's version (GCC 13.3 or 14.2, Clang 18.1 or 20.1) | No |
| GNU ld or lld | No |
| `-march=native` | No, and the result depends on the CPU that compiled it, so a package could not move to another machine |

So Clang would not break equal builds by itself. A change of compiler, compiler version, linker or
options breaks them once: every user's packages and cached objects are built again, and a build from
before the change can no longer be checked byte for byte against one from after it.

## The gates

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

## The nine workloads

**The veto stopped all four rows.** On base `501af486f2bd` with the workload changes, each row
passed production-smoke and production-smoke-gap. Gate 3 of 13, display-smoke, failed in each.
The remaining gates and all comparison timings are `NOT_RUN`.

| Compiler and linker | First failure in display-smoke |
| --- | --- |
| GCC and GNU ld | The glyph scene without the key differed from Authentic in VRAM at 0x04000000 on VBLANK 1. |
| GCC and lld | Loading the direct save left different PRX staging base, length and capacity. |
| Clang and GNU ld | After loading the direct save, the CTRL segment differed at frame 50. |
| Clang and lld | After loading the direct save, the CTRL segment differed at frame 50. |

The shared Debian 13 x86-64 container had four CPUs worth of quota on a Xeon Platinum 8573C
and 16 GiB of memory. It used Python 3.12.14, GNU Make 4.4.1, GCC 14.2.0, Clang 19.1.7,
GNU ld 2.44, lld 19.1.7, SDL 3.4.22 offscreen and Mesa 25.0.7 lavapipe. We ran the tool's
veto with four Make jobs, direct levels (`-O0` for runtime and generated C), the same three
floating-point flags as above and `-fuse-ld=lld` only for lld.

To repeat the comparison on Linux, run

```sh
python tools/compiler_compare.py --make make --compilers gcc,clang --linkers default,lld --optimization direct --repeats 3 --veto-jobs 4 --output build/cc317
```

Separately, we checked the workload programs without timing them. With
`PERF_AOT_INSTRUCTIONS=1`, the counts per run agreed across all four builds.

| Workload | Translated | Interpreted |
| --- | ---: | ---: |
| production-smoke-gap | 40 | 7 |
| cosim | 30,943 | 2,925 |
| psmf-media, audio, audio-resampler and atrac3p | 0 | 0 |
| platform-ladder-gap, platform-ladder-sched and platform-ladder-fs | unavailable | unavailable |

The ladder drivers clear `SR_*` and check their own guest results. Eight workloads gave the
same result across compilers. In psmf-media both compilers reported zero failed checks,
but GCC logged 32 ATRAC3 decoder refusals and Clang logged 34 across the two invocations,
with either linker. That difference alone would invalidate a speed comparison. These checks
cannot tell us whether the decoders received identical inputs or which compiler is faster.

After all gates pass, the tool builds each workload once per row and checks it. That step
keeps its own `duration_s`. Each repeat then starts the finished program. The JSON `samples`
record wall seconds from launch through exit and user plus kernel CPU seconds. The clocks
exclude Make, compilation and the Python fixture drivers. Media adds both runs when FFmpeg
is enabled. Windows reads the child handle with `GetProcessTimes`. Unavailable values are
`null` in JSON and a dash in the table.

The tool compares the checked results and both instruction counts within and across rows.
It ignores host addresses, build paths, resampler pass times and audio starvation times.
For audio it compares the test output on stdout. The device log includes live queue levels.
A failed run or a mismatch invalidates the comparison.

## What remains for #317

1. Resolve the display failures and the media difference, then repeat the comparison on Linux.
2. Run the same comparison on a quiet Windows PC with both UCRT64 compilers and linkers.

   ```sh
   python tools/compiler_compare.py --make mingw32-make --compilers gcc,clang --linkers default,lld --optimization direct --repeats 3 --veto-jobs 4 --output build/cc317
   ```

   The Windows child clock test passed under Wine. A Windows comparison still needs Windows.
3. A default-compiler change also needs the private-title evidence and the maintainer's decision
   that #317 asks for.

Hosted CI, private-title acceptance, Android and hardware acceptance are `NOT_RUN`.
