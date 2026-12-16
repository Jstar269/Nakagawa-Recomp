---
applyTo: "build/**/*.c"
---
# Generated recompiler code — never hand-edit

Every file under `build/` is build output. The C translation units there (`<game>_recomp.c`,
`<game>_recomp_*.c`, `nk_lib_*.c`) and their header are written by `tools/codegen.py` and overwritten on the next
pipeline run. For different output, change the generator, analysis, or runtime source and
regenerate. See the [hard limits](../../AGENTS.md#hard-limits) and the
[correctness and evidence rules](../../AGENTS.md#6-correctness-and-evidence).
