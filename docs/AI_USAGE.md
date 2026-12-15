# AI-assisted development

AI tools can help with research, review, tests, and implementation, but their output is treated
like any other untrusted contribution: a human must understand it, verify it, and preserve
licensing and provenance.

## Information boundaries

- Never send proprietary game or firmware files, decrypted modules, extracted assets, oracle
  traces, raw memory/framebuffer dumps, credentials, private keys, private vulnerability reports,
  or embargoed material to any AI service other than the agent doing the authorized task in your
  private workspace ([AGENTS.md](../AGENTS.md#hard-limits): the clause under the first two limits, and
  Section 3).
- Keep authorized game inputs local. When assistance is needed, provide the smallest sanitized
  source excerpt or diagnostic message that demonstrates the problem.
- Remove usernames, absolute paths, account details, tokens, and unrelated log content before
  sharing a diagnostic excerpt.
- Diagnostic bundles that contain local databases, execution telemetry, extracted game inventory, or similar title-derived information are PRIVATE DIAGNOSTIC DATA. Do not upload them to public AI services, issue trackers, or public repositories.
- Follow the provider and organization policies that apply to the chosen tool. Prefer approved
  local or private processing when the task necessarily touches non-public inputs.

## Review and provenance

- Review AI-assisted changes line by line and run checks proportional to their risk.
- Do not use generated text or code to conceal copying or to bypass a third party's license.
  AI assistance does not erase derivative-work obligations.
- Preserve SPDX identifiers, attribution, notices, and exact upstream hashes. Record any new
  third-party source or material AI-assisted translation in the pull request.
- Provenance notes an AI helped write are engineering evidence, not legal conclusions.
- Do not let an automated tool disclose a vulnerability (a security advisory, or its details in an
  issue, pull request or commit) without the maintainer's explicit review and authorization.
  Security advisories are the maintainer's; report a vulnerability privately as
  [SECURITY.md](../SECURITY.md) says.
- Releases, merges and security settings follow `AGENTS.md` sections 3 and 10.

## Evidence and completion claims

[AGENTS.md section 6](../AGENTS.md#6-correctness-and-evidence) points here; these rules bind every claim of a result.
AI-generated summaries must describe what the exact diff and tests actually prove.

- Keep source correctness, provenance/publication readiness, private title acceptance, physical PSP correctness,
  visual evidence and release readiness as separate claims. Public CI and private title routes are different
  evidence classes. A private title run proves only its route; a white-box fixture is not a production syscall
  proof; software/Vulkan agreement is not a PSP hardware oracle.
- Missing private or oracle inputs are `NOT_RUN`, `BLOCKED` or `SKIP`, never silent passes.
- Distinguish registered production-NID/entry execution from helper-level, white-box, model, and
  source-shape tests. Do not promote a weaker test category into a public-behavior claim.
- A test that manually seeds a postcondition does not prove the production operation created that
  state. A defined-but-uninvoked NID does not prove that variant was tested.
- Map each claimed issue/acceptance criterion to a concrete code change and a concrete assertion or
  recorded route. State residual criteria explicitly.
- Before proposing a merge, compare the PR against its intended base and inspect the changed-file
  list (branching and history rules: `AGENTS.md` section 10).
- Local test success is not GitHub CI. When Actions are blocked, skipped, or fail before steps run,
  report the exact local gates and the CI limitation separately.
- Dependency/security remediation must be checked against the current advisory's affected/fixed
  range and the resolved lock graph. Changing a manifest version without synchronizing the lockfile
  and exercising the real consumer is not a verified fix.

### The final report

[AGENTS.md section 11](../AGENTS.md#11-reporting-and-cleanup) points here. End an implementation task with exact
facts, not a play-by-play. Fields that do not apply say `N/A`; a contributor's agent puts its branch name in `LANE`.

```text
LANE:
MISSION:
BASE_SHA:
HEAD_SHA:
PR:
STATUS: DRAFT / READY / BLOCKED
RESULT:
ROOT_CAUSE:
CHANGED_FILES:
NEW_PATH_PROVENANCE:
FAILING_BEFORE:
TESTS:
PRIVATE_ACCEPTANCE:
HARDWARE:
UNRESOLVED:
DISCOVERED_FOLLOWUPS:
NOT_PERFORMED:
READY_QUALITY: YES/NO
```

`NOT_PERFORMED` names each tag, release, asset, version, hardware or private-input operation intentionally not
performed, or says `none`.

## DCO and commit identity

A `Signed-off-by:` trailer is a contributor's rights certification, made only by that person
([DCO policy](DCO_POLICY.md) section 4; no agent adds one, `AGENTS.md` section 3). Keep
AI-assistance disclosure separate from DCO: disclosure records how work was produced; DCO records
the contributor's right to submit it.

## Disclosing AI help in commits

Every commit that an AI tool helped produce says so in its last lines, one line per tool:

```text
Assisted-by: Example Tool (example-model-name)
```

- Name the tool. If it reports its model, include the model in parentheses. When it does not, the
  tool name alone is a complete line (`Assisted-by: Example Tool`); never guess a model name. Name
  whatever tool you used.
- Apply this rule to each tool, so one commit may carry both forms. A uniform, honest record is
  the point: it lets anyone see which changes had AI help without inferring it.
- `Assisted-by:` is a disclosure, not authorship. Do not add `Co-Authored-By:` for an AI
  tool: an AI is not a contributor of record and cannot certify anything.
- `Assisted-by:` never replaces DCO. A sign-off is optional; a human contributor who wants one
  adds their own `Signed-off-by:` after reviewing the final diff, and no tool adds it for them.
- A commit written entirely by a person carries no `Assisted-by:` line.

This rule dates from 2026-10-08 ([#758](https://github.com/Jstar269/Nakagawa-Recomp/pull/758)). Every commit since
2026-10-31 carries an `Assisted-by:` line naming the AI tools that helped with it; earlier commits name them in an
`Assisted-by:` or `Co-Authored-By:` line, or not at all. The history is not rewritten to change that.

## How each tool reads these rules

[`AGENTS.md`](../AGENTS.md) holds the rules. Codex, Cursor, Jules, Antigravity, OpenCode and most other agents read
it on their own, and so do Copilot's coding agent, code review and command line. Claude Code reads `CLAUDE.md`, which
imports it. Copilot Chat on github.com reads only `.github/copilot-instructions.md`, which points to it. Gemini CLI
reads only `GEMINI.md` unless told otherwise: set `"context": {"fileName": ["AGENTS.md"]}` in your own
`.gemini/settings.json`. With Aider, pass `--read AGENTS.md`.

A tool loads the text of that file, not the pages it links to: an agent reads a linked section only when it follows
the link. So a rule that must hold in every session is stated in `AGENTS.md` itself, and a rule for one kind of change
sits behind a line there that says when to read it. A subagent may start without the file, as Claude Code's built-in
Explore and Plan agents do: put the rules it needs in its prompt.

Some tools cut a long file. Antigravity cuts a rules file after 24,000 bytes
([its rules page](https://antigravity.google/docs/rules)), and Codex stops adding instruction files once the chain,
which starts with the user's own global file, reaches 32 KiB
([its guide](https://developers.openai.com/codex/guides/agents-md)). `AGENTS.md` therefore stays under 24,000 bytes,
and `tools/test_dco_policy.py` checks it. When the file is full, move a rule that only one kind of change needs to the
document that change already reads, and leave the line that says when to read it. Never delete a rule to make room.

Repository-specific contribution and disclosure rules remain authoritative:
[AGENTS.md](../AGENTS.md), [CONTRIBUTING.md](../CONTRIBUTING.md), [NOTICE.md](../NOTICE.md), and
[SECURITY.md](../SECURITY.md).
