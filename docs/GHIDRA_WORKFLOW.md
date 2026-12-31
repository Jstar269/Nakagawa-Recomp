# Ghidra workflow

This guide shows how to use Ghidra beside the project's own analyzer on a PSP program, and how to carry
what you learn back into a build. The example is the public PSPSDK `gu-cube` sample from the
[homebrew corpus](COMPATIBILITY.md#homebrew-corpus), so you need no game to follow it.

Ghidra is optional. Nothing in the build or the player needs it; it is a second opinion when the analyzer's
view of a program is in doubt.

The commands for the project's own tools were run on a `gu-cube` build, except the `mingw32-make` forms, which
follow the Makefile. The steps marked **Needs your own Ghidra** follow the driver's source and need a local
Ghidra install; they were not run with Ghidra for this guide.

## Keep what you make from a game private

A Ghidra project holds the program's bytes. Its function list, decompiled C, and any symbol map, seed list
or notes you make from a game are game-derived. Keep them on your machine: never commit, attach or upload
them ([`AGENTS.md`](../AGENTS.md), Hard limits and section 5;
[PSP analysis tools](SETUP.md#psp-analysis-tools-optional-never-runtime-dependencies)).

The driver's folders are already ignored by Git: `place_game_here/`, `third_party/` (Ghidra, its projects
and exports) and `logs/`. Keep your own outputs in `build/`, which is ignored too.

## What you need

- **Ghidra 12.** The driver looks for it in `third_party/ghidra/ghidra_12.1_PUBLIC` inside your checkout.
  Set `GHIDRA_HOME` to use another folder.
- **[ghidra-allegrex](https://github.com/kotcrab/ghidra-allegrex)**, the Ghidra extension for the PSP's
  Allegrex CPU. Install exactly one copy, in either `<GHIDRA_HOME>\Ghidra\Extensions\ghidra-allegrex` or
  `%APPDATA%\ghidra\ghidra_<version>_PUBLIC\Extensions\ghidra-allegrex`. The `version` in its
  `extension.properties` must equal `application.version` in Ghidra's `Ghidra\application.properties`.
- **Windows** for `tools/ghidra_headless.py`: it starts Ghidra's `support\analyzeHeadless.bat` through
  `cmd /c`. On Linux or macOS, run Ghidra's `support/analyzeHeadless` yourself with the
  [arguments the driver passes](#running-analyzeheadless-yourself).
- **PSPDEV**, the pinned PSP toolchain, to build the example. It needs a POSIX system, so on Windows it runs
  in WSL 2: [Showcase demos on Windows: WSL 2 and PSPDEV](SETUP.md#showcase-demos-on-windows-wsl-2-and-pspdev)
  installs it in `/usr/local/pspdev`.

## 1. Build the example

In Linux or WSL, from the repository root:

```sh
python tools/homebrew_corpus.py build gu-cube --pspdev /usr/local/pspdev --out build/cube.elf
```

The tool checks the sample's sources against the corpus pins and builds from a temporary copy. `--out` must
name a new file. From WSL, work in your Windows checkout (`/mnt/c/...`) so the Windows steps below see the
same `build/cube.elf`.

`gu-cube` is a fixed-address program: it runs at the addresses in its ELF headers, from `0x08804000` up. That
matters for addresses in steps 5 and 6.

## 2. See what the analyzer finds

No Ghidra is needed for this step or the next.

```sh
python tools/analyze.py build/cube.elf --toml build/cube-functions.toml
python tools/analyze.py build/cube.elf --check build/cube-toml-check
```

`--toml` writes the analyzer's function list: `module`, `entry`, then one `[[function]]` record per function
with its `addr` and `kind`. `--check` writes the list into the folder, applies a sample hand edit (a rename, a
skip and a note), reloads it and reports whether the round trip is lossless.

The build never reads this file: `tools/codegen.py` has no TOML input, so an edited copy changes nothing in
the generated C. Use it to read and compare.

## 3. Build the analysis IR

[`tools/analysis_ir.py`](../tools/analysis_ir.py) turns the code generator's CFG report into one view of the
program: basic blocks, functions, the call graph, cross-references and register effects. It needs the report
from `codegen.py`; a report from `analyze.py --cfg-report` lacks the ownership map, and `build` refuses it.

```sh
python tools/codegen.py build/cube.elf build/cube-recomp.c --cfg-report=build/cube-cfg.json
python tools/analysis_ir.py build --cfg-report build/cube-cfg.json --out build/cube-ir.json
python tools/analysis_ir.py verify --ir build/cube-ir.json --cfg-report build/cube-cfg.json
python tools/analysis_ir.py explain --ir build/cube-ir.json <ADDR>
python tools/analysis_ir.py pseudocode --ir build/cube-ir.json <ENTRY>
```

`verify` checks that the IR's ownership matches the report. `explain` prints what the IR knows about one
address, for example the `entry` value from the TOML: its instruction, block, owning function and how it is
reached. The IR is advisory: it never feeds the build.

`pseudocode` shows integer expressions, word loads and stores, and transfers for one entry.
It marks delay slots, unresolved targets and unknown expressions. Read the lines in address
order, with branch conditions and targets sampled before the delay slot. To inspect an API
call, match its target to `imports[].address` or run `explain` there. The IR shares the
[exporter's declarations](DECOMPME_INTEGRATION.md) and records their source and confidence.

### Breakout's graphics switch

During a static bring-up check of the [Breakout game](../tests/fixtures/showcase/breakout/main.c)
I found 22 apparent functions inside `sceGuDisable`. To repeat it, use the showcase Makefile
with PSPDEV v20261203 and run step 3 on `showcase_breakout_app.prx` with
`--base=0x08804000 --profile=none` on codegen. Addresses below are for this build.

- `psp-nm -nS` on the linked ELF gives offset `0x2c04`, size `0x3bc`. At `0x08806c04`,
  pseudocode shows an unsigned bound of 22, an index scaled by four and a word load from
  the table at `0x088247d8`. `explain` leaves the jump at `0x08806c20` unresolved.
- I took the 22 `jump_table_candidates` in table order through `0x0882482c` and annotated
  the jump with `switch-table` and those targets. For the second target, `0x08806f14`,
  I added `not-function-start`. Both notes used manual evidence and high confidence.
- `annotate` reported one advisory and one disagreement. `explain` showed a callable
  entry reached from `.rodata` at `0x088247dc`. This is a switch arm inside the ELF symbol,
  consistent with [PSPSDK's switch](https://github.com/pspdev/pspsdk/blob/6958d673dc3f52e90c52e8f45ab079ec2941a04a/src/gu/sceGuDisable.c).
  Keep the entry for dispatch and group the arms under one function for source review.
  This check establishes no runtime target.

## 4. Import the program into Ghidra

**Needs your own Ghidra.**

The driver works on one fixed input, with no option to name another file:

- the program `place_game_here/EBOOT.elf`;
- the project `HST` in `third_party/ghidra/projects`, which keeps the program under the name `EBOOT.elf`;
- the function list `third_party/ghidra/exports/functions.csv`.

So copy the sample to that path and keep the name `EBOOT.elf`; the later commands open the program by that
name. If `place_game_here/EBOOT.elf` already holds a game you work with, use a second checkout for the sample
(`git worktree add --detach ../nk-ghidra-sample`), because the driver keeps one input and one project per
checkout.

```powershell
New-Item -ItemType Directory -Force place_game_here
Copy-Item build\cube.elf place_game_here\EBOOT.elf
python tools/ghidra_headless.py info
python tools/ghidra_headless.py validate
python tools/ghidra_headless.py analyze
python tools/ghidra_headless.py export-functions
```

- `info` shows the Ghidra folder and version, each ghidra-allegrex copy it finds, the project, the input file
  and the function list, and the image base once the list is exported.
- `validate` checks for exactly one ghidra-allegrex copy whose version matches Ghidra's, imports the program
  into a throwaway project without analysis, and looks in the log for
  `Using Loader: PSP Executable (ELF)`, `Using Language/Compiler: Allegrex:LE:32:default:default` and
  `REPORT: Import succeeded`.
- `analyze` imports the program with the `PspElfLoader` loader and the `Allegrex:LE:32:default` processor and
  runs Ghidra's auto-analysis, with a limit of 3600 seconds. If the project exists, it does nothing; pass
  `--force` to delete the project and analyze again, for example after you replace `EBOOT.elf`.
- `export-functions` runs `ExportFunctionsCSV.java` and writes the function list.

When the driver starts Ghidra, it writes the command and Ghidra's output to `logs/ghidra_<name>.log`
(`ghidra_export_functions.log` for `export-functions`). `info` does not start Ghidra.

The function list starts with a `# imageBase=0x...` line and one
`# block name=... start=... end=... exec=... initialized=...` line per memory block, then an
`entry,size,name,thunk` header and one row per function.

To look at the program in Ghidra's own window, import the same file there and choose the PSP Executable
(ELF) loader and the Allegrex language that `validate` checks for. The project's three scripts take their
arguments from the headless command line, so this guide runs them only through the driver.

### Running analyzeHeadless yourself

Off Windows, or to see what the driver does, these are the arguments it passes after the project folder and
the project name (`third_party/ghidra/projects HST`):

```text
analyze:          -import <program> -loader PspElfLoader -processor Allegrex:LE:32:default -analysisTimeoutPerFile 3600
export-functions: -process EBOOT.elf -noanalysis -scriptPath tools/ghidra_scripts -postScript ExportFunctionsCSV.java <functions.csv>
decompile:        -process EBOOT.elf -noanalysis -scriptPath tools/ghidra_scripts -postScript DecompileList.java <out folder> <address>...
refs:             -process EBOOT.elf -noanalysis -scriptPath tools/ghidra_scripts -postScript ListRefsTo.java <address>...
```

`-process` opens the program by the name it was imported under, the file's name, so keep the input named
`EBOOT.elf` or change `-process` to match. The addresses here are in Ghidra's address space. Running Ghidra
this way off Windows was not tested.

## 5. Decompile and list references

**Needs your own Ghidra.**

```powershell
python tools/ghidra_headless.py decompile --raw <ADDR> [<ADDR> ...]
python tools/ghidra_headless.py refs --raw <ADDR> [<ADDR> ...]
```

Addresses: without `--raw`, the driver reads each address as the analyzer's base-0 view of a relocatable
program and adds the image base from the function list, so run `export-functions` first. With `--raw`, it
passes the address to Ghidra unchanged. For a fixed-address program like `gu-cube`, use `--raw` with the
address Ghidra shows.

- `decompile` writes one file per address to `third_party/ghidra/exports/decomp/`, named by the Ghidra address
  (`0x%08x.c`). It decompiles the function that contains the address, with a limit of 120 seconds per
  function. When it cannot, the file says why and the log prints `NO FUNCTION` or `FAILED`.
- `refs` prints, for each address, a `TARGET` line with the first instruction there, then one `REF` line per
  reference to it (where from, the reference type and the function it is in), or `(no references)`.

## 6. Compare Ghidra with the analyzer

**Needs your own Ghidra** for the function list.

```powershell
python tools/ghidra_crosscheck.py --json build/crosscheck.json
```

The defaults are the driver's files, `third_party/ghidra/exports/functions.csv` and
`place_game_here/EBOOT.elf`; pass `--csv` and `--elf` to use others. The tool runs the analyzer on the program,
drops Ghidra's thunks and the entries outside its executable blocks, subtracts the image base from the rest,
and compares the two lists inside the ranges the analyzer scans. It prints the image base, the counts, then:

- `ghidra-only`: entries Ghidra has and the analyzer does not (the first 40);
- `analyze-only`: entries only the analyzer has (the first 10), often jump-table targets;
- `--json` writes both full lists, with Ghidra's size and name for each Ghidra-only entry.

`--strict` exits with status 1 while any Ghidra-only entry remains. The tool is a triage aid, not a gate: the
two can rightly disagree about jump-table landing pads and data inside code. It reads an extra executable
span from `TITLE_EXTRA_SPANS` (`LO,HI`), the variable the Make build uses.

The analyzer reads a relocatable program at base 0 and a fixed-address program at its own addresses. So on a
fixed-address program like `gu-cube`, the comparison lines up only when the reported image base is 0. If it
is not, the two lists are in different address spaces and the counts mean nothing. Which image base Ghidra
records for `gu-cube` was not checked.

## 7. Bring names and entries back to the build

No tool in the repository converts Ghidra's function list into the build's inputs, or the analyzer's lists
into a Ghidra project. You write the files below yourself. Check one known function in both tools before you
convert a whole list, so the addresses match.

### Names: a symbol map

```sh
mingw32-make SYMBOL_MAP=<symbols.txt>
python tools/codegen.py build/cube.elf build/cube-named.c --symbol-map=<symbols.txt>
```

The first form is for a Make build, the second for a direct run. The map holds one GNU ld assignment per line:

```text
cube_entry = 0x088040dc; // type:func size:0x40
```

Use the addresses in the generated names (`f_<address>`). A named function becomes `f_<address>_<name>`. A map
only renames functions the analyzer already found: it never adds one.
[Naming generated functions from a symbol map](DEBUGGING.md#naming-generated-functions-from-a-symbol-map)
gives the full rules, and `NAME_IMPORTS=1`, which names import stubs from
[`tools/nid_corpus.json`](../tools/nid_corpus.json) with no map.

### Function entries: a seed list

When Ghidra finds a function the analyzer missed, give its address to the analyzer as a seed:

```text
# nakagawa-miss-seeds-v1
0x08804044
```

```sh
python tools/analyze.py build/cube.elf --miss-seeds <seeds.txt>
```

The first line is the format's header; then comes one address per line, and `#` starts a comment.
`analyze.py` previews the result
(`MISS_SEEDS_APPLIED seeds=... applied=... known=... ignored=...`), and `codegen.py --miss-seeds=<seeds.txt>`
(in Make: `CODEGEN_USER_ARGS=--miss-seeds=<seeds.txt>`) uses it in the build. The build judges every seed and
ignores, with a reason, one it cannot use. The same file format comes from runs: `SR_MISS_SEEDS` and
`tools/miss_seeds.py merge`, under "Feeding misses back into analysis" in
[Execution share and static coverage](DEBUGGING.md#execution-share-and-static-coverage).

### Code outside the scanned ranges: an extra span

If Ghidra shows code in a range the analyzer does not scan, pass `--extra-span LO,HI` to `analyze.py`,
`--extra-span=LO,HI` to `codegen.py`, or declare `executable.extra_executable_spans` in a title manifest
([`PORTING.md`](PORTING.md)).

### Ghidra's view as annotations

To record what Ghidra says without changing anything, write it as annotations and compare them with the IR
from step 3:

```json
{"schema": "nakagawa-analysis-annotations-v1",
 "annotations": [
  {"address": 142622940, "kind": "function-start", "source": "ghidra",
   "evidence_class": "decompiler", "confidence": "medium"},
  {"address": 142622940, "kind": "function-name", "name": "cube_entry", "source": "ghidra",
   "evidence_class": "decompiler", "confidence": "low"}
 ]}
```

```sh
python tools/analysis_ir.py annotate --ir build/cube-ir.json --annotations <notes.json> --out build/cube-notes-report.json
python tools/analysis_ir.py explain --ir build/cube-ir.json --annotation-report build/cube-notes-report.json <ADDR>
```

`address` is a JSON integer (`142622940` is `0x088040dc`). `kind` is one of `function-start`,
`not-function-start`, `function-name` (needs `name`), `indirect-targets` or `switch-table` (both need a
`targets` list of integers), `no-return`, `constant` (integer `value`) or `stack-variable`
(`name` and integer `offset` from the stack pointer at this instruction).
Constants and stack variables are advice. `evidence_class` is one of `analyzer`, `decompiler`, `manual`,
`runtime` or `hardware`, and `confidence` one of `low`, `medium` or `high`. `annotate` counts agreements,
advisories and disagreements; an annotation never adds, removes or renames anything the analyzer decided.

### From the analyzer to Ghidra

`analysis_ir.py export-annotations --ir build/cube-ir.json --out <notes.json>` writes the analyzer's entries
and names in the same format, and step 2's TOML lists them too. No script loads either into Ghidra: apply
them by hand or with a Ghidra script of your own.

## The tools

| Tool | What it does |
| --- | --- |
| [`tools/ghidra_headless.py`](../tools/ghidra_headless.py) | Runs Ghidra headless on Windows: `info`, `validate`, `analyze`, `export-functions`, `decompile`, `refs` |
| [`tools/ghidra_scripts/`](../tools/ghidra_scripts/) | The three Ghidra scripts the driver runs: `ExportFunctionsCSV.java`, `DecompileList.java`, `ListRefsTo.java` |
| [`tools/ghidra_crosscheck.py`](../tools/ghidra_crosscheck.py) | Compares Ghidra's function list with the analyzer's |
| [`tools/analyze.py`](../tools/analyze.py) | Finds function entries; writes the TOML list; takes extra spans and seeds |
| [`tools/codegen.py`](../tools/codegen.py) | Generates C; writes the CFG report; takes a symbol map, extra spans and seeds |
| [`tools/analysis_ir.py`](../tools/analysis_ir.py) | Builds the advisory IR; compares and exports annotations |
| [`tools/miss_seeds.py`](../tools/miss_seeds.py) | Merges the miss files of runs into a seed list |
| [`tools/homebrew_corpus.py`](../tools/homebrew_corpus.py) | Builds the corpus samples from the pinned PSPDEV |

[`tools/README.md`](../tools/README.md) lists every tool, [`CODE_TOUR.md`](CODE_TOUR.md) shows where the
analyzer and the code generator sit in the pipeline, and [`ARCHITECTURE.md`](ARCHITECTURE.md) holds their
contracts.
