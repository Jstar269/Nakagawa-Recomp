# GCC and Clang comparison

Nakagawa writes C from a game's code, and a host compiler turns that C into the game's program. A
package build compiles it with GCC at `-O1` (`PACKAGE_RECOMP_OPT` in
[`tools/nk_core/package_cache.py`](../tools/nk_core/package_cache.py)). Issue
[#317](https://github.com/Jstar269/nakagawa-recomp/issues/317) asks whether another compiler or
another set of options would be worth a change.

## The answer

**No. Generated code stays with GCC at `-O1`, on Windows and on Linux.**

The fastest setting on Linux was GCC `-O3`: 9% faster, for 2.9 times the compile time and a program
31% larger. The fastest Windows code came from Clang 23.1 at `-O2`: 6% faster, with 32% more generated
code. Changing only the compiler, to Clang at `-O1`, gains 2 to 3%. It makes the program 35 to 41%
larger on Linux and the generated code 30% larger on Windows, and takes 1.5 to 1.8 times the compile
time on Linux and the same time on Windows.

The rule was fixed before the timed runs below, after one quick look: change the default only for a
setting that

- gives the same result for every program and passes the correctness gates,
- runs the eight programs at least 10% faster than GCC `-O1` (geometric mean),
- and takes at most 1.5 times the compile time and 1.25 times the program size.

No setting meets it on either system. [#1730](https://github.com/Jstar269/nakagawa-recomp/issues/1730)
chose `-O1` over `-O2` on three games, and this comparison gives the same order on public code.

Clang stays a supported choice for someone who builds with it (`make CC=clang`). A package's key and
every cached object already name the compiler that built them ("What a package is keyed on after an
update" in [`RUNTIME_PACKAGING_ARCHITECTURE.md`](RUNTIME_PACKAGING_ARCHITECTURE.md)), so objects from
two compilers never mix.

## How it was measured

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
  has not run on Windows.
- **The machine** did nothing else during the timed runs: a cloud VM with 4 logical CPUs of an Intel Xeon
  at 2.10 GHz and 15 GB of memory, Ubuntu 24.04.5. Its processor is shared with other
  users, though: a single run took up to 2.2 times as long as the fastest run of the same program, and
  compile times differed by up to 40% between repeats, so no single time here is a clean one. The work
  is the same every time and other users only ever add time, so the fastest run counts. Each program
  ran 11 times per setting on Linux and 13 times as Windows code, in two sessions with the settings
  taking turns. The averages of the two sessions agree within 3%. The compile time is that of eight of
  the 30 units, four at a time, fastest of four repeats, and is given to one decimal.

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

## The results are the same

Every setting gave the same eight checksums in all 2,368 timed runs: 18 settings on Linux and 8 as
Windows code. Each Linux setting interpreted the same 33 instructions per round of the eight programs,
and everything else ran as generated code. The cosimulation corpus, built at `-O1` with the
undefined-behaviour sanitizer of GCC 13.3 and of Clang 18.1, reported nothing.

## Builds that give equal bytes

Tested on one unit of 2.6 MB and on the whole program's link.

| What changes | Same bytes? |
| --- | --- |
| Nothing; the same compile twice | Yes, with all four compilers |
| Another checkout and another build folder, given as full paths | Yes, with all four compilers |
| Nothing; the same link twice, with GNU ld or lld | Yes, on both systems |
| Windows, without the two timestamp flags | No. Clang needs `-mno-incremental-linker-compatible` and both linkers need `--no-insert-timestamp`. The Makefile sets both. |
| The compiler's version (GCC 13.3 or 14.2, Clang 18.1 or 20.1) | No |
| GNU ld or lld | No |
| `-march=native` | No, and the result depends on the CPU that compiled it, so a package could not move to another machine |

So Clang would not break equal builds by itself. A change of compiler, compiler version, linker or
options breaks them once: every user's packages and cached objects are built again, and a build from
before the change can no longer be checked byte for byte against one from after it.

## The correctness gates

[`tools/compiler_compare.py`](../tools/compiler_compare.py) runs ten gates for each compiler and
linker before it measures anything, then builds and runs a small synthetic corpus three times. It
measures the corpus at `-O0`, the level of a direct Make build, so its times say nothing about a
package.

GCC 13.3 and Clang 18.1, each with GNU ld 2.42 and with lld 18.1.3, pass all ten gates and all nine
runtime workloads on the same Linux machine (2026-12-28). The gates are the production and display
smokes, the cosimulation and its 52 mutants, the native tests, and the VFPU, float-conversion,
exception and stale-code tests. All twelve repeats print the same: one semantic hash
(`5d652b06…6d888b86`) for both compilers and both linkers.

```bash
SDL_AUDIO_DRIVER=dummy python tools/compiler_compare.py --compilers gcc,clang --linkers default,lld \
  --repeats 3 --veto-jobs 4 --output build/c317
```

| Compiler and linker | Generated C, compile | Link | Compiler memory | Objects | Executables |
| --- | ---: | ---: | ---: | ---: | ---: |
| GCC, GNU ld | 7.5 s | 3.7 s | 49 MiB | 70.9 MB | 70.5 MB |
| GCC, lld | varies by 18% | varies by 14% | 49 MiB | 70.9 MB | 71.6 MB |
| Clang, GNU ld | varies by 7% | varies by 16% | 93 MiB | 70.6 MB | 67.1 MB |
| Clang, lld | varies by 10% | varies by 6% | 93 MiB | 70.6 MB | 67.4 MB |

The tool gives a time only when its three repeats lie within 5% of each other. This machine was quiet
enough for that in the first row alone. Each row was a run of its own, about 55 minutes long, and the
table joins the four reports. Their hashes were taken again, from each repeat's stored output, with the
rule the tool has now: it covers what the programs print and leaves out build paths, host addresses,
host times, counts that follow the host's clock, and a compiler's own warnings.

## Not measured

- Real Windows. The Windows numbers are Windows code under Wine; the build times there are only
  ratios. The run of 2026-11-11 on Windows 11 is no longer listed here: its compile times differed by
  14% between repeats, on a machine that did other work.
- A private game with Clang. #1730's game measurements are GCC only.
- arm64, where Android builds use the NDK's Clang already.
- Link-time and profile-guided optimization. #317 leaves them out until a plain comparison exists.
