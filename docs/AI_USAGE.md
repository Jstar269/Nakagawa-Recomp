# AI-assisted development

AI tools can help with research, review, tests, and implementation, but their output is treated
like any other untrusted contribution: a human must understand it, verify it, and preserve
licensing and provenance.

## Information boundaries

- Never send proprietary game or firmware files, decrypted modules, extracted assets, oracle
  traces, raw memory/framebuffer dumps, credentials, private keys, private vulnerability reports,
  or embargoed material to a public AI service.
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
- Treat legal/provenance packets produced with AI assistance as engineering evidence for qualified
  review, not as legal clearance. Open publication blockers remain open until their actual
  acceptance criteria and human review are complete.
- Do not let an automated tool publish releases, disclose vulnerabilities, merge changes, or
  alter repository security settings without explicit human review and authorization.

## Evidence and completion claims

[AGENTS.md section 6](../AGENTS.md#6-correctness-and-evidence) points here; these rules bind every claim of a result.
AI-generated summaries must describe what the exact diff and tests actually prove.

- Keep source correctness, provenance/publication readiness, private title acceptance, physical PSP correctness,
  visual evidence and release readiness as separate claims. Public CI and private title routes are different
  evidence classes. A private title run proves only its route; a white-box fixture is not a production syscall
  proof; software/Vulkan agreement is not a PSP hardware oracle.
- Missing private or oracle inputs are `NOT_RUN`, `BLOCKED` or `SKIP`, never silent passes. A source/configuration
  mission runs title or hardware routes only when required. Remote host work stays reversible and non-overlapping.
- A mutation is evidence only when it generates, compiles, executes, and fails for the intended semantic reason;
  build-only or in-place tracked-file mutations are not kills.
- Distinguish registered production-NID/entry execution from helper-level, white-box, model, and
  source-shape tests. Do not promote a weaker test category into a public-behavior claim.
- A test that manually seeds a postcondition does not prove the production operation created that
  state. A defined-but-uninvoked NID does not prove that variant was tested.
- Map each claimed issue/acceptance criterion to a concrete code change and a concrete assertion or
  recorded route. State residual criteria explicitly.
- Before proposing a merge, compare the PR against its intended base and inspect the changed-file
  list. Never stack pull requests: start a fresh branch from `origin/main` with only the focused
  work and cherry-pick onto it if needed. Never rebase or force-push a pushed branch (`AGENTS.md`
  Section 10).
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

A `Signed-off-by:` trailer is a contributor rights certification, not decoration.

- AI tools and automated agents must not invent a human, vendor, or tool identity for DCO sign-off
  and must not add a sign-off on the maintainer's behalf.
- When an AI-capable connector creates an otherwise unsigned commit, leave the attestation for the
  actual contributor/maintainer to make deliberately after reviewing the final diff. Before the
  first push, that person may sign the commit with `git commit -s`; after a branch is pushed they add
  a new signed-off commit and never rebase or force-push it (`AGENTS.md` Section 10).
- Do not retroactively fabricate sign-offs for historical commits.
- Keep AI-assistance disclosure separate from DCO: disclosure records how work was produced; DCO
  records the contributor's rights/authority to submit it.

## Disclosing AI help in commits

Every commit that an AI tool helped produce says so in its last lines, one line per tool:

```text
Assisted-by: Claude Code (Claude Opus 5.5)
Assisted-by: Codex (GPT-6 Luna)
```

- Name the tool and, in parentheses, the model it ran. Both are required: a line without the model
  is incomplete, so find out which model a tool used before you commit. A contributor names
  whatever tool they used, such as Cursor or Gemini CLI. The tools the maintainer's own agents use
  are Claude Code, Codex, Antigravity, OpenCode, Kilo, Cline, Codebuff, GitHub Copilot,
  Android Studio, and Jules (Google's coding agent); the maintainer adds a new tool to this list before using it.
- Use the same form for every tool. A uniform, honest record is the point: it lets anyone
  see which changes had AI help without inferring it.
- `Assisted-by:` is a disclosure, not authorship. Do not add `Co-Authored-By:` for an AI
  tool: an AI is not a contributor of record and cannot certify anything.
- `Assisted-by:` never replaces DCO. A sign-off is optional; a human contributor who wants one
  adds their own `Signed-off-by:` after reviewing the final diff, and no tool adds it for them.
- A commit written entirely by a person carries no `Assisted-by:` line.

## How each tool reads these rules

[`AGENTS.md`](../AGENTS.md) holds the rules. Codex, Cursor, Jules and most other agents read it on
their own. Claude Code reaches it through `CLAUDE.md`, and Copilot through
`.github/copilot-instructions.md`. Gemini CLI reads only `GEMINI.md` unless told otherwise: set
`"context": {"fileName": ["AGENTS.md"]}` in your own `.gemini/settings.json`. With Aider, pass
`--read AGENTS.md`.

Repository-specific contribution and disclosure rules remain authoritative:
[AGENTS.md](../AGENTS.md), [CONTRIBUTING.md](../CONTRIBUTING.md), [NOTICE.md](../NOTICE.md), and
[SECURITY.md](../SECURITY.md).
