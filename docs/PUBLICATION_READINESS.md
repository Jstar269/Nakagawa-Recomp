# Public-source publication gates

This is the engineering gate definition for changes to the active sanitized
public repository and for any fresh source candidate or release export derived
from it. It is not legal advice, legal clearance, a binary-release approval, or
evidence that a title runtime is playable. The machine-readable policy and the
exact tree being assessed are authoritative; this page explains the decision
boundary.

## Scope

The active public source tree, and any candidate derived from it, contains
generic recompiler/runtime source, synthetic fixtures, reviewed third-party
notices, title configuration that holds no game bytes (`assets/titles/*.json`,
the HST manifest `hst-ucus98701.json` among them), and the curated presentation
media that [AGENTS.md section 5](../AGENTS.md#5-private-and-public-boundaries)
allows (`docs/media/`). It must not contain game binaries or assets,
decrypted modules, generated retail translation units, saves, keys, raw captures,
oracle traces, private routes, private repository metadata, or derived bytes.
Private engineering/review documents are listed in the `exclude_paths` of
`assets/public_source_profile.json`, so the publication audit fails any tree
that tracks one.

The current public source profile also excludes the lineage-sensitive PGF/font surface, the retired
private PGD/amctrl backend and its tooling, plus the sal063-derived ISO/VFS and SDL audio
implementations. Public builds link the project-authored PGF reader, ISO backend and SDL3 audio
backend, and the disc PGD reader `src/rt/pgd.c`. That path was excluded until 2026-12-17, while it
was the retired backend's name. The reader has the name now, and the path is held to it by its
bytes: the release manifest pins its SHA-256 (`tools/test_release_manifest.py`), and
`PgdReaderPathTests` in `tools/test_public_ci_wiring.py` refuses any other file there. A commit that
changes the reader updates the pin.

### Public channels outside the source tree

Content can also reach the public through channels that no source-tree gate
inspects. Each is listed here with its control:

| Channel | Control |
| --- | --- |
| Repository wiki | Disabled. The maintained documents in `docs/` are the only reference. |
| Discussions, issues, and PR/review comments | Maintainer-moderated. The same boundary rules apply; private evidence is described, never attached. |
| Releases and release assets | Every tag, release, and release-asset operation follows AGENTS.md section 3. Deleting or moving a tag is blocked by the `release-tags-locked` ruleset; creating one is not, so the authorization rule is the control. Packages follow `PREVIEW_RELEASE.md` and its fail-closed scan, a content control, not authorization. |
| GitHub Actions logs and job summaries | Public on this repository. Workflows must not print private paths, inputs, evidence, or trusted-authority material, and must not upload artifacts containing them; the provenance attestation job writes only its verdict summary to the step summary and never the trusted ledger. A workflow change that adds output is reviewed against these rules. |

## Required predicates

Every predicate below must pass for the same exact tree and history under review. A local
pass is not a hosted-CI pass, a hardware pass, a visual pass, a DCO attestation,
or a human legal decision.

1. **Exact tree binding.** The audit binds to the `git write-tree` result for the
   audited index, or to an immutable committed tree. A worktree with untracked or
   modified bytes is not publication evidence.
2. **Explicit policy and provenance.** Every included path is enumerated in the
   profile and has a concrete record in the externally trusted provenance ledger.
   Missing, unresolved, substituted, or self-authorized records fail closed.
3. **Candidate export.** `tools/build_public_export.py` materializes the exact
   audited Git index (never a different tree) and produces one deterministic
   single-commit export. The tree is built in a staging directory; the
   candidate-tree audit runs against those staging bytes and the staging tree
   is promoted to the target path only on audit pass, so an interrupted or
   rejected generation never creates the target path (a failed audit may
   leave a `*.not-cleared` diagnostic sibling of the target instead). No
   provenance-pinned candidate file is mutated after `PUBLIC_EXPORT.json`
   freezes the candidate's identity. The candidate's policy, ledger, manifest,
   export digest, counts, and excluded paths are re-audited from the final
   materialized bytes. The export commit id and its timestamps are
   intentionally variable snapshot metadata; tracked identity is the tree plus
   `included_content_sha256`, both deterministic for a given source index.
4. **History and object audit.** A clean tip is not sufficient, so
   `tools/history_audit.py` reads the whole history that the clone's refs reach:
   every commit's message and every file, a file or folder that only a tag or
   another ref names included. It looks for local paths, secrets, private
   repositories and the policy's `private_roots` in text, for prohibited paths, and
   for the headers of PSP files, so a renamed and removed `PARAM.SFO` is found. It
   does not follow replacement refs (`git replace`). It does not read an annotated
   tag's message, a ref's name or a commit's author, and a shallow or grafted clone
   shows it less than the whole history. Published history is never rewritten;
   a historical blob or commit message the maintainer has reviewed and accepted
   is listed by its exact blob or commit id, finding code, path and reason in
   `assets/history_audit_reviewed.json`, and is reported separately instead of
   failing the audit. Any other blob or message is still a finding.
5. **Supply-chain inventory.** The release manifest and SBOM cover every provenance
   family `assets/release_manifest.json` lists, with synchronized notices and lock data.
6. **Build and tests.** The public-safe target builds its generic source
   target and runs the source-owned regression gates. Missing private inputs or
   external oracles are reported as blocked/unavailable, never as passes.
7. **Documentation and governance.** Documentation contains no private work product
   or stale topology claims. Rulesets and Actions behaviour are verified against the
   live repository.
8. **Trusted merge verdict.** A required hosted check counts only when the trusted gate
   produced it. `Trusted CI verdict` ([`docs/CI.md`](CI.md#trusted-ci-verdict)) judges
   `CI required`, `Hygiene and security`, `OSV Vulnerability Scan`, `dependency-review`
   and the provenance attestation by producer at the exact head, and refuses an
   unapproved change to a workflow or CI tool. The ruleset requires it, with `CodeQL`,
   so it is merge-enforcing.

## Refreshing after an ordinary change

The committed ledger carries claims only (#1673): each entry holds a path, its
classification and its evidence, and no content hash. An edit to an existing
public path therefore changes neither control, and the hosted attestation binds
the new bytes by regenerating every hash from the trusted authority. Run the
helper after merging `main`, when a path is added, removed or reclassified, or
to confirm the controls are current; it runs the steps in the one order that
converges:

```bash
python tools/provenance_refresh.py \
    --implementation-ledger <private-authority>/docs/provenance/IMPLEMENTATION_PROVENANCE.json
```

The generator reads the **index** (`git write-tree`), never the worktree, so the
helper refuses unstaged edits to tracked files (`CANDIDATE_INDEX_STALE`): stage
your changes first. It then generates the ledger and the export together from
that staged tree, writes both in one atomic step, stages them, and audits both
legs (the index, then the worktree). The committed `PUBLIC_EXPORT.json` records
no ledger or content digest: the fields its `tree_derived_fields` names, such as
`provenance_ledger_sha256` and `included_content_sha256`, are recomputed at
verification, so the export does not depend on the ledger's bytes.
`provenance_ledger.py --export-output` is **silently ignored** in full-build
mode, because only the `refresh-reviewed` subcommand reads it.

The helper deliberately does not create provenance records or attest new paths:
admission is not a hash refresh, and path authority lives in the
maintainer-controlled external ledger. Ordinary edits to an already-authorized
implementation path change no committed control and need only the automated
checks. It also refuses to widen `include_paths` without `--apply-policy`,
because putting a file on the public surface is a publication decision rather
than a build step.

Push any required new-path authority **before** pushing the branch: the hosted
attestation fetches the authority from its GitHub repository at run time. The
legacy per-revision blob review is not part of the normal workflow and is only
checked when `--require-reviewed-blobs` is explicitly requested.

## Reproducible local sequence

```text
python tools/provenance_ledger.py --check
python tools/policy_sync.py --regen-export
python tools/history_audit.py --json
python tools/verify_sbom.py
python tools/build_public_export.py --public-safe-profile --export-dir <staging> \
  --trusted-ledger <verified-controls>/public_provenance_ledger.hashed.json
python tools/publish_audit.py --candidate-root <staging> --candidate-tree --public-scope \
  --provenance-ledger <verified-controls>/public_provenance_ledger.hashed.json
```

The first command validates the committed claims ledger without regenerating
it. The committed ledger is generated by `tools/provenance_refresh.py`, which
calls the hosted attestation's generator; `provenance_ledger.py` without
`--check` writes a hashed development ledger from an in-tree detailed ledger,
and only to an explicit `--output`. Classification is fail-closed: a
path-specific record is the only way an implementation path is attested,
`tools/*`-style wildcard records are never expanded, and every generator
refuses to write a ledger while any included path is unresolved.
`<verified-controls>` is the `--output-dir` of the trusted ephemeral
attestation of the candidate ([`PREVIEW_RELEASE.md`](PREVIEW_RELEASE.md)): it
holds the committed claims form and `public_provenance_ledger.hashed.json`, the
hashed generation that anchors content.

**The ledger is evidence, never an authorization source.** A candidate's own
checked-in ledger cannot attest its own provenance: a contributor could edit
`assets/public_provenance_ledger.json` to name a plausible detailed-ledger
record that is not present in the trusted release evidence. The audit
therefore fails closed on the trust anchor:

* with `--provenance-ledger <trusted copy>` the trusted copy must be the hashed
generation (`PROVENANCE_LEDGER_UNHASHED` otherwise); the audited ledger must
match it byte-for-byte, or match its claims form when the audited ledger is the
committed claims form, so any self-authored record fails; every published
file's bytes are checked against the trusted hashes, and an entry with no hash
is refused (`PROVENANCE_CONTENT_UNHASHED`), never skipped;
* a bare audit (no flag) reports `PROVENANCE_UNVERIFIED` and fails instead of
passing on the candidate's own bytes;
* `--provenance-self-consistency` is the explicitly non-attesting developer
tripwire scope (pre-commit and `tools/nk_manager.ps1 -Action Verify`): coverage,
resolution and claims are enforced against the audited ledger itself, but no
attestation claim is made or cleared. A claims-only ledger binds no bytes, so
this scope makes no content check on it (a hash in any of its entries is
refused); a hashed ledger's hashes are still checked.

### Out-of-band private root detection

The publication audit checks for local user-profile and absolute paths (`LOCAL_PATH`).
It also reports as `LOCAL_PATH` any file that names a developer workspace root listed in
the `private_roots` of `assets/public_source_profile.json`, the one file allowed to name
them. That list is tracked, so every audit applies it, hosted CI included, and
`tools/history_audit.py` checks every reachable text file and commit message against it.
Further roots that should not be published in tracked code are supplied out of band via
`--private-root <path>` or the `PUBLISH_AUDIT_PRIVATE_ROOTS` environment variable
(semicolon, comma, or newline separated). When no out-of-band root is configured, the
out-of-band rule remains inert;
hosted CI gates only enforce out-of-band roots if the corresponding secret or environment
variable is supplied to the runner.

The release flow above regenerates the ledger from the detailed development
ledger and then attests the export against that regenerated copy. Candidate
hashes prove bytes, not authorization; only a record in the trusted detailed
ledger attests a path.

## Path authority and mechanical content binding

Provenance has one human authority decision and several automated integrity
checks. The trusted detailed ledger answers whether an implementation path may
be published and which public class it carries. The candidate ledger, Git blob
hashes, export recomputation, policy floor, scope floor, and CI then check that
the submitted tree is internally coherent and remains within that authority.

| Control | Question | Where it lives | Failure code |
| --- | --- | --- | --- |
| Path authority | may this path be published, and as what class? | `records` in the trusted detailed ledger, plus the deterministic classifier | `TRUSTED_PATH_MISSING`, `TRUSTED_PATH_UNQUALIFIED` |
| Content binding | do the committed controls equal what the trusted inputs and the actual candidate bytes generate? | candidate Git objects and the ledger/export regenerated from the trusted authority | `LEGACY_CONTROL_MISMATCH`, `CONTENT_MISMATCH` (a hashed schema-1 ledger), `EXPORT_FIELD_MISMATCH` |
| Scope and policy | did the candidate hide or newly expose protected content? | trusted base policy/tree and the trusted verifier | `TRUSTED_SCOPE_VIOLATION`, `POLICY_SUBSTITUTION` |
| Declared coverage | does every path the profile publishes still resolve to a tracked file? | candidate tree against the candidate policy's `include_paths` | `INCLUDED_PATH_UNTRACKED` |

An exact implementation record authorizes a path across ordinary revisions. A
routine edit therefore needs no second private approval: it changes no committed
control and goes through the automated checks above. A genuinely new
implementation path still needs an exact external path record, and
`admit-new-reviewed` still requires an external admission statement binding the
exact candidate path and SHA-256 on its first entry. Wildcard records remain
inert for new-path classification.

The legacy `reviewed_blobs` array is retained as optional audit history. The
normal verifier and admission command ignore it; callers that deliberately need
the former per-revision policy can opt into `--require-reviewed-blobs`. This
keeps a high-assurance escape hatch without making routine progress wait on a
new human approval for every implementation edit.

| Class | Exact record? | Fresh human approval when bytes change? |
| --- | --- | --- |
| `project_authored_attested`, `upstream_derived`, `generated_from_public_source` | yes | no; automated content binding and CI apply |
| `reviewed_documentation`, `reviewed_configuration`, `public_factual_metadata`, `reviewed_other` | no, deterministic | no |
| `synthetic_fixture` (non-executable data under `tests/fixtures/`, synthetic tests that are pure data) | no, deterministic | no |
| `synthetic_fixture` for a project test the [test-file class rule](#the-test-file-class-rule) admits | no; the rule reads the bytes at every head | no, while the rule still admits them |
| `reviewed_documentation` for a new page the [documentation class rule](#the-documentation-class-rule) admits | no, deterministic; the rule only saves the policy delta | no |
| `unresolved` | cannot be published | — |

Deterministic classes describe what a file *is* by its path shape, so they can
never certify executable or security-sensitive content regardless of where it
sits. Executable tests/tools and source/script files (`*.py`, `*.ps1`, `*.sh`,
`*.cmd`/`*.bat`, C/C++ and other source suffixes, anything under `src/` or
`tools/`), CI workflows and actions (`.github/workflows/*`,
`.github/actions/*`), build and packaging fragments (Makefile, CMake,
`meson.build`, `*.mk`), and pre-commit hook/config surfaces are admitted or
refreshed only on implementation-grade authority with an exact record; a
strict caller may also require a legacy blob approval -- a filename such as
`tools/test_*.py` can no more certify an executable test as synthetic data than
a `docs/` prefix can certify a script as documentation (`ADMISSION_CLASS_ESCAPE`).
The one exception is the [test-file class rule](#the-test-file-class-rule): it reads
the bytes as well as the path, and a file it refuses keeps this route.

An approval must cite the exact record already covering that path and a
classification agreeing with what authority derives; a mismatch is refused rather
than accepted. Never create a record just to turn a check green — if no record
covers the path, that is the finding.

## Every tracked change touches the published surface

Every tracked file in this repository is inside the published surface: it needs
a publication-policy decision and a ledger claim, and the trusted attestation
binds its bytes by regenerating every hash. A change that adds or removes any
path — including a documentation-only one — therefore invalidates the profile
and the ledger until they are regenerated, and one that reclassifies a path
invalidates the ledger. `PUBLIC_EXPORT.json` records no per-path or content
digest, so it changes only when the profile's name, version or exclusion lists
do (step 1 of [Step by step](#step-by-step-a-pull-request-that-adds-a-public-path)).
That is why the publication audit runs ungated in the CI hygiene
job on every event rather than being path-routed, and why a cheap docs-only
classification is nonetheless safe.

## Reviewed refresh of an existing public path

A legitimate edit to an already-qualified public path changes no committed
claim, and the candidate must not be able to turn that edit into its own
provenance claim. To regenerate or check the controls in a local working tree,
run the single refresh command:

```bash
NK_TRUSTED_LEDGER=/path/to/IMPLEMENTATION_PROVENANCE.json \
mingw32-make --no-print-directory provenance-refresh
```

Stage the intended candidate changes first. This command calls the same
`generate_ephemeral_controls()` implementation as hosted attestation, generates
the exact base commit's baseline from the trusted authority (the base commit's
committed ledger is not an input), checks every changed existing public
path against the trusted authority, and generates both controls in one pass. It
stages the generated ledger and export, plus the profile when `--apply-policy`
is selected. The committed ledger stays a per-path claims document (schema 2):
it carries no content hash, and it never carries the tree-wide `refresh` or
`admission` audit block, because one slot holding the base tree,
the candidate tree and the changed path list was rewritten by every landing and
conflicted between two independent refreshes, so landing one reviewed change
forced a control resync on every other open one. The refresh audit lives in the
commit, the hosted verdict, and the external authority document. A ledger that
still carries a block is accepted only when the block exactly describes this
candidate against this base; any other block is refused. If `PROVENANCE_BASE_SHA` is
omitted, the command uses `merge-base(HEAD, origin/main)`.
When the candidate publication profile changed, the command finds the V4
authority named after the change beside the trusted ledger
(`policy-deltas-v4/<selector sha256>.json`). Supply
`PROVENANCE_POLICY_DELTA_AUTHORITY` only for a V3 authority, alone, or a V1/V2
record together with `PROVENANCE_TRUSTED_CANDIDATE_POLICY`; the command stops
when the shape is wrong or the authority is missing.

### Contributor refresh of existing public paths (PR #849)

Contributors without access to the private trusted ledger can refresh both public controls
(`PUBLIC_EXPORT.json` and `assets/public_provenance_ledger.json`) for changes to existing
public paths using `python tools/contrib_refresh.py`:

```bash
python tools/contrib_refresh.py
```

This verifies that no new or removed public paths are introduced, keeps every changed path's claim,
and writes both controls in their committed form from the public controls alone; for an ordinary
change neither file changes. Stage your own changes first: it refuses unstaged edits
(`CANDIDATE_INDEX_STALE`), and it stages the controls it writes, so commit what it stages.
`make contrib-refresh` (`mingw32-make contrib-refresh` on Windows) runs it. `contrib_refresh.py` is a contributor
convenience, not provenance authorization; external trusted attestation still decides acceptance.

For an existing path, the refresh compares the staged class and evidence and the base tip's claim
with their common ancestor. It keeps a branch change, takes a change made only on the base, and
stops with `CLAIM_CONFLICT` if both changed the claim differently. During `regen_all.py --resolve-merge`,
the branch side of a ledger conflict is HEAD. A maintainer resolves competing claims with
`tools/provenance_refresh.py --trusted-ledger`. A successful refresh or `regen_all.py --check` gives
no approval. The hosted attestation rejects any claim the trusted records do not support.

For a change of class, open the pull request carrying the regenerated claim first. Publish the
maintainer's record when that pull request is ready for attestation, then rerun the check before
landing. Alternatively, publish both together and refresh every open head at the same time.
Once the record changes, heads with the old claim fail attestation until refreshed.

The lower-level exact-path API remains available for narrowly scoped refresh
operations and is useful for testing the underlying path checks. It is a legacy
route that writes the hashed trusted form with its `refresh` block (usable as a
trusted snapshot), so prefer `make provenance-refresh` for pull requests, which
writes the committed claims form:

```text
python tools/provenance_ledger.py refresh-reviewed \
  --trusted-ledger <external-trusted-ledger-or-detailed-ledger> \
  --candidate-tree <clean-candidate-worktree-or-immutable-ref> \
  --trusted-tree <trusted-baseline-worktree-or-immutable-ref> \
  --trusted-policy <external-trusted-policy> \
  --trusted-manifest <external-trusted-manifest> \
  --paths <exact-existing-public-path> [<exact-path> ...]
```

The trusted ledger and policy must be outside the candidate checkout. When the
trusted baseline is supplied as a worktree, it must also be outside the
candidate checkout; the refresh outputs may not overwrite that trusted tree. A public
ledger snapshot supplies the existing public entry objects; the command also
accepts an external detailed ledger with exact `records` entries, and the two
may be paired so a detailed ledger refreshes an existing snapshot. When pairing
them the detailed ledger goes to `--trusted-ledger` and the public snapshot to
`--trusted-baseline-ledger`, not the other way round; `--implementation-ledger`
belongs to the generate flow and is not read here. `--trusted-tree` accepts a Git
tree-ish, so pass the exact `BASE_SHA` the mission recorded. A remote-tracking
ref such as `origin/main` is mutable: once it advances past the commit the
candidate branched from it names a different tree, and the refresh then
compares against unrelated newer changes. A plain exported directory is
rejected outright because it is not a repository. Refreshing an
**implementation** class (`project_authored_attested`, `upstream_derived`,
`generated_from_public_source`) always requires the detailed ledger and an exact
record for that path: a snapshot alone cannot re-attest new bytes, because
historical snapshots still carry entries minted by removed fail-open rules and a
wildcard-derived claim must not follow a path onto content it never described.
Documentation, configuration, public metadata, and synthetic fixture paths may
still refresh from a snapshot alone while their deterministic class is unchanged.

Two consequences are worth stating plainly, because both look like tool faults:

* A refresh aborts with `CANDIDATE_TREE_STALE` when the candidate tree changes any
  path that was not named in `--paths`. Name every changed path. Mixing classes in
  one refresh is supported: given the required implementation records, a single
  invocation refreshes deterministic and implementation paths together, which
  `tools/test_provenance_ledger.py` covers directly. Splitting a branch is a remedy
  for the missing-record case below, not a rule about mixing.
* An implementation path whose public entry exists but which has **no record in the
  detailed ledger** cannot be refreshed by anyone, and fails with `TRUSTED_PATH_MISSING`.
  Such entries exist: they were minted by the retired `tools/*` wildcard expansion and
  the former per-directory configuration override, and the fail-closed rules deliberately refuse to
  carry them onto new bytes. Editing one of those paths blocks the publication gate until
  a genuine record is authored for it. Authoring that record is a maintainer attestation
  about who wrote the code; an agent must stop with `PROVENANCE_UNRESOLVED` instead.

The command never treats the candidate's
`assets/public_provenance_ledger.json`, policy, manifest, or export as trusted.
The candidate's current ledger and export may differ from the trusted baseline
because they are the two generated outputs of this operation; those bytes are
ignored as inputs and replaced by the deterministic outputs below. The policy
and manifest remain independently checked against their external trusted copies.

Before writing either generated artifact, the command verifies all of the
following: the candidate worktree is clean; the candidate and trusted trees
have the same path set; every unrequested blob is byte-identical to the trusted
baseline; the candidate policy matches the external policy; the requested paths
are explicit exact files already present in the trusted tree; their trusted
ledger class is either an implementation class backed by an exact detailed
record or a matching deterministic public class; and the trusted public ledger
covers the complete trusted public tree. Wildcards, directory authorizations,
missing implementation records, new paths, stale candidates, policy
substitutions, and private or unclassified tree content fail closed. Existing
documentation, configuration, public metadata, and synthetic fixture paths may
refresh their hash only when their deterministic class remains unchanged. Only
the `sha256` values for the listed paths are changed. The output records the
trusted and candidate tree IDs and the exact refreshed path set without
inventing a person, DCO trailer, or provenance attestation.

That `refresh` block is audit ancestry, not an identity claim about the tree
that carries the ledger. The candidate tree it names is the tree read *before*
the regenerated ledger and export were written, so it can never equal the tree
that then contains them; a snapshot is instead bound to a tree by content, since
validation requires every non-control entry hash to equal that tree's blob.
A generated public ledger is therefore reusable as the next trusted baseline
once its outputs are committed, and a snapshot from any other tree still fails
closed on the first hash that disagrees.

For each changed or new path, use this disposition before invoking the command:

This table is a manual triage vocabulary, not the set of codes the tools print. Use it to decide what to do before invoking the command; each row names the tool's own refusal code.

| Disposition | Meaning |
| --- | --- |
| `PASS` | The path is unchanged from the trusted tree; no refresh is needed. |
| `TRUSTED_REFRESHABLE` | The path already exists in the trusted tree and has either an exact trusted implementation record or an unchanged deterministic class. A tool may still refuse with `TRUSTED_RECORD_REQUIRED`, `TRUSTED_PATH_MISSING` or `TRUSTED_PATH_UNQUALIFIED`. |
| `PROVENANCE_RECORD_REQUIRED` | The path is new or implementation-bearing without an exact trusted detailed record; create or confirm that record in the trusted ledger first, or the tool prints `TRUSTED_RECORD_REQUIRED` or `TRUSTED_PATH_MISSING`. |
| `UNRESOLVED` | The trusted class is unresolved, substituted, or disagrees with the detailed record; stop and report the missing fact. |

The command accepts only paths triaged `TRUSTED_REFRESHABLE`; a path it cannot
refresh fails with `REFRESH_PATH_NOT_REFRESHABLE`. A new implementation
path is always `PROVENANCE_RECORD_REQUIRED`, even if a candidate adds a public
ledger entry for it. Candidate-controlled ledger, policy, manifest, and export
bytes never change these dispositions.

The resulting ledger and `PUBLIC_EXPORT.json` are mechanical outputs, not
authorization. The release process must copy the refreshed ledger to its
trusted location, run `publish_audit.py` against that external copy and the
trusted manifest, and then run the non-attesting
`--provenance-self-consistency` tripwire. An implementation file such as
`tools/new_feature.py` cannot use a
`reviewed_configuration` record; it remains blocked until a maintainer creates
or confirms an exact trusted implementation record. The refresh command does
not merge or otherwise authorize an unrelated source change.

## Reviewed refresh across an exact publication-policy delta

`refresh-reviewed` also requires the candidate's publication policy to equal
the trusted tree's policy, which makes a candidate that *also* carries a
reviewed policy change unrefreshable by the plain route. That is correct for an
unreviewed substitution, but it is not the same as an **independently blessed
delta**: the baseline was reviewed under the old policy, and a maintainer or
independent reviewer has separately reviewed the new policy's exact bytes and
the exact semantic difference. Pull request #156 is the first real case (removing the
phantom `TODO.md` include entry -- the file was never tracked).

To cross such a delta the executor supplies the external
`--policy-delta-authority`. A V4 (or earlier V3) authority comes alone: it
records the change itself, and the candidate's own profile is checked against it
(see "V4 policy deltas" below). A V1/V2 record from an earlier admission also needs
`--trusted-candidate-policy` (the blessed candidate policy bytes, never read
from the candidate tree), because it binds the baseline digest, the blessed
candidate digest, and the exact allowed semantic delta:

```text
python tools/provenance_ledger.py refresh-reviewed \
  --trusted-ledger <external-trusted-ledger> \
  --candidate-tree <clean-candidate-worktree-or-immutable-ref> \
  --trusted-tree <trusted-baseline-worktree-or-immutable-ref> \
  --trusted-policy <external-baseline-policy> \
  --trusted-manifest <external-trusted-manifest> \
  --trusted-candidate-policy <external-blessed-candidate-policy.json> \
  --policy-delta-authority <external-policy-delta-authority.json> \
  --paths <exact-existing-public-path> [<exact-path> ...]
```

```json
{
  "schema_version": 1,
  "kind": "policy-delta-authority",
  "baseline_policy_sha256": "<sha256 of the trusted baseline policy bytes>",
  "candidate_policy_sha256": "<sha256 of the blessed candidate policy bytes>",
  "allowed_delta": {
    "include_added": [],
    "include_removed": ["TODO.md"],
    "exclude_added": [],
    "exclude_removed": [],
    "rule_changes": []
  }
}
```

Two policy contexts are kept strictly separate. The **trusted baseline** (its
tree, its public snapshot) is validated under the **baseline** policy; the
**candidate output** (tree boundary, refreshed paths, policy ledger entry,
`PUBLIC_EXPORT.json`) is validated under the **blessed candidate** policy. The
old snapshot is never re-validated under the new policy, and the new bytes are
never judged by the old one. The semantic delta is classified element-by-element
into `include_added`, `include_removed`, `exclude_added`, `exclude_removed`,
and `rule_changes`, and the computed delta must equal the authority's
`allowed_delta` exactly -- an extra include removal, an include addition, an
exclusion change, or any rule/control change the authority does not bind fails
closed. A V1 authority refuses every rule change on its face
(`POLICY_DELTA_AUTHORITY_INVALID`). A V2 authority (`"schema_version": 2`) may
carry rule changes, each an object naming the field and the SHA-256 of its exact
baseline and candidate values (canonical JSON with sorted keys, `null` when the
field is absent on that side):

```json
"rule_changes": [
  {"key": "exclude_rationale", "baseline_sha256": "<64 hex>", "candidate_sha256": "<64 hex>"}
]
```

A rule change named without its values, a V2 authority with no rule change (a
path-only delta stays V1), a path list named as a rule, or a value digest that
does not match the actual policy (`POLICY_DELTA_RULE_VALUE_MISMATCH`) fails
closed. The policy's own ledger entry is
then updated to the blessed bytes and `PUBLIC_EXPORT.json` is regenerated under
the blessed policy; both are mechanical outputs of the trusted inputs, and the
candidate's own policy ledger entry is never read. A blessed file that equals
the baseline (`POLICY_DELTA_EMPTY`), an authority whose digests do not match
the actual files, unpaired flags, candidate-controlled inputs, or a candidate
whose policy differs from the blessed bytes all fail closed.

The policy file itself is one of the generated outputs of this operation, and
both it and the ledger/export are written as one transaction (see below); the
committed policy is then used as the next baseline for later refreshes.

## Transactional control outputs

Every mutating provenance command computes and validates all generated output
bytes first, stages each file next to its target, promotes the whole group only
after every stage succeeds, and rolls already-promoted files back to their
original bytes if any promotion fails. On a *detected* promotion failure the
affected worktree therefore ends in the complete old state, never a hybrid of a
new policy with an old ledger. This is staged replacement with rollback, not
crash or power-loss durability: if the rollback itself fails, or the process
dies between promotions, a hybrid can survive on disk. That residual is
fail-closed downstream rather than trusted -- the external attestation
re-validates the ledger/export/policy digest cross-checks, so partially written
controls are rejected instead of being read as authority. The generated control
set is:

* `assets/public_provenance_ledger.json` and `PUBLIC_EXPORT.json` for a
  `refresh-reviewed`;
* those two plus `assets/public_source_profile.json` for an
  `admit-new-reviewed` and for a `refresh-reviewed` crossing a blessed policy
delta.

A generated control is written to the literal path the publication policy
names, or not at all. The candidate's own control files are exempt from the
unrequested-change rule -- they are this operation's outputs -- so a candidate
*can* commit whatever it likes at those names, including a symlink. Containment
already refuses an output that leaves the candidate worktree; the write path
additionally refuses a symlinked component anywhere below the candidate root
and any target that is a symlink or not a regular file, so an in-worktree alias
can never steer a mechanical write onto another candidate file
(`REFRESH_OUTPUT_INVALID`, `ADMISSION_OUTPUT_INVALID`). Staging files are
created inside the target's own directory, written through the descriptor that
created them rather than reopened by name, and swept whether the write
succeeds, fails, or is rolled back.

Ledger ancestry stays a single current record, not a growing second history:
an `admit-new-reviewed` overwrites any prior `admission` block with the newest
admission, and a subsequent `refresh-reviewed` drops the `admission` block
entirely (its `refresh` block records the operation). The admission transaction
audit lives in the external authority document and the commit that carried it,
not inside the canonical ledger.

## The test-file class rule

A new project test needs no exact record in the private detailed ledger, no admission and no policy delta when the
trusted test-file class rule admits it (#3231). Before the rule, each new test took three private records and a private push, and its pull
request's **Trusted provenance attestation** stayed red until then.

**What it admits.** `provenance_ledger.rule_refusal_for_test_file` returns no reason for a path and its bytes when
all of these hold:

* the path is `tools/test_<name>.py`, where `<name>` is lower-case letters and digits in words joined by single
  `_`, and the name matches none of the patterns `tools/policy_sync.py --apply` never adds on its own (fonts,
  binary formats, PGF/PGD, key, secret, token, oracle and private-input words);
* the file is UTF-8, at most 1 MiB, and holds no control character other than tab and newline (so no CR or NUL),
  no format character (a byte-order mark, a bidi override, a zero-width space), no space other than U+0020 (such
  as a no-break space), and no private-use, surrogate or unassigned code point;
* it opens with the project's own header: `# SPDX-License-Identifier: GPL-3.0-or-later` and
  `# Copyright (C) <year> the Nakagawa Recomp authors` (a year `20[0-9][0-9]`, or a range of two), after an
  optional `#!/usr/bin/env python3`;
* after that header it carries no licence identifier, copyright or `©` notice, `(C)` or `(c) <year>`, licence
  wording ("permission is hereby granted", "licensed under", "all rights reserved", "without warranty",
  "redistribution and use"), licence name (MIT, BSD, ISC, Apache, MPL, GPL, LGPL, AGPL, CC-BY, CC0, Unlicense,
  Zlib, WTFPL followed by "licence" or a version), `author:` or `@author` line, "Written by" before a capitalised
  name, `(c)` before a name, "Original:" before a URL, or origin wording ("ported", "translated", "adapted",
  "copied" or "lifted from", "a port of"; "based on", "derived from", "taken from", "imported from", "borrowed
  from" or "courtesy of" before a capitalised name; and, in any case, "based on", "from", "same cases as", "port
  of" or "courtesy of" before PPSSPP, JPCSP, uofw, PSPSDK, pspdev, FFmpeg, MAME, RPCS3, Dolphin, libretro or
  PSPLINK), matched across comment markers and line breaks;
* it passes the encoded-data screen: no run of more than 200 base64 or hex alphabet characters, no run of more than
  128 `\x`, octal, `\u` or `\U` escapes, no list of more than 256 numbers (comments between them do not break the
  list), no 400 characters without whitespace, and at most 8192 characters in all the encoded-looking runs together
  (alphabet runs of 24 or more with a digit, `+` or `/`, runs of 32 or more letters, escape runs of 8 or more,
  number lists of 16 or more);
* it is a plain `unittest` module, decided by parsing it (nothing runs). At module level it holds only a
  docstring, imports (never `from <module> import *`), function and class definitions, assignments to plain names,
  `sys.path.insert` or `sys.path.append` (also inside `if <dir> not in sys.path:`), `if TYPE_CHECKING:` imports,
  `try` blocks of imports, and an `if __name__ == "__main__":` block (either operand order) that only calls
  `unittest.main()`. A class body holds only a docstring, definitions, assignments and `pass`. The code these run
  when the module is imported (assigned values, class bodies, decorators, default values, annotations, base
  classes, a metaclass, the `sys.path` guard and the arguments of the `sys.path` and `unittest.main()` calls) is
  screened against a list of known shapes: a call to a function the module or the class defines or to a name bound
  to one, a lambda, `print`, `exec`, `eval`, `compile`,
  `__import__`, `input`, `getattr`, `setattr`, `delattr`, `globals`, `vars`, `locals`, `exit`, anything from
  `subprocess`, `runpy`, `pty` or `code`, `os.system`, `os.popen`, the `os` exec and spawn calls and `sys.exit`.
  It is a list, not a proof (see below). `unittest`,
  `TestCase` and `__name__` are bound by their imports alone and never rebound, and a class derived from the real
  `unittest.TestCase` or `IsolatedAsyncioTestCase` (directly, or through classes the module defines) has a `test`
  method;
* no file other than a covered test, a document (`.md` or `.rst` anywhere, `.txt` under `docs/` other than a
  `CMakeLists.txt`), the three provenance controls or `tools/ci_test_weights.json` names its module: any
  `test_<name>` word counts (an import in any form, a string, a build or CI line), in any letter case (a
  case-insensitive file system opens `tools/Test_Name.py` as the covered file), with backslash-newline
  continuations joined first and NUL bytes dropped, so UTF-16 and UTF-32 text is read too.

The rule is narrow on purpose. On the tree it was written against it admits 89 of the 272 `tools/test_*.py` files.
Of the rest, 71 are named by a Makefile, a workflow, a tool or a build file, 66 open with an older header or carry
a further notice, 30 run code at import time in a shape the screen refuses (a module-level `if`, a call to a
helper the module defines), 9 have a high-risk name and 7 hold an unusual character. A test that derives from
`ut.TestCase` after `import unittest as ut` is refused too. Each of those keeps the per-path route; the rule only
saves the per-path steps for a plain new test.

Such a path takes the class `synthetic_fixture` with evidence of its own: source `test-file class rule`, no
`record_id`, and a statement that no path-specific record exists and the rule admitted the file at the attested
head. An exact trusted record, when one exists, still decides its claim. A test the rule refuses keeps the census
evidence and the per-path route. So does everything else: native tests (the build files cannot tell a test target
from a product target, so the rule could not show that the player never links a C file), test data under
`tests/fixtures/`, headers, helpers and harnesses, and a test inherited from or ported from another project that
keeps that project's header or notices.

**Where it takes effect.** The rule is code in the trusted checkout: the hosted attestation runs the default
branch's `tools/provenance_ledger.py` and `tools/provenance_attest_verify.py` against the candidate's Git objects,
so a pull request cannot change the rule it is judged by, and a change to the rule is a CI-protected change the
owner approves. No byte the candidate writes grants anything: each condition can only withhold the rule.

* *Exact record.* An added or changed test path with no exact record is accepted when the rule admits its bytes at
  that head (`_exact_record_finding_for_change`); otherwise it is `TRUSTED_PATH_MISSING` as before.
* *Every head.* A test the base ledger lists under the rule is judged again at every head, even when its own bytes
  did not change. When the base tree carries no readable ledger, every test of the rule's shape with no exact
  record that the rule admits at the base counts instead, so deleting the ledger takes nothing out of the
  re-judging (the pull request's own publication audit also reports `PROVENANCE_LEDGER_MISSING`). A later change
  elsewhere that names it, or a rule change that refuses it, gives `TEST_RULE_REFUSED`, a maintainer finding that
  names the rule's reason: the test then needs an exact record, or the change that made the rule refuse it must
  go.
* *Profile change.* `provenance_attest_verify.rule_test_split` takes out of the profile change every added path that
  is new to the base tree, unclassified by the base profile, included by the candidate profile and admitted by the
  rule, and every dropped path the base ledger lists under the rule (it has no exact record) whose file is gone and
  which the candidate profile leaves unclassified. When nothing else changed, no policy-delta authority is needed.
  Otherwise an authority must equal, byte for byte, the derivation of what is left (an admission made with the
  rule) or of the whole change (one made before it, which named the test too); anything else fails as before. A
  test moved out of a base exclusion, a test added beside any other profile change, and the removal of a test with
  its own record (which the admission withdraws) still need that change admitted.
* *Lookup.* Both attestation workflows derive the residual name first, in a step of its own that holds no token.
  When the profile changed, it runs `--policy-delta-key-v4-residual`, which prints `none` when the rule leaves
  nothing, and passes on only a name of 64 hexadecimal characters, `none` or `unchanged`. With `none`, no authority
  is fetched. Otherwise the authority step fetches the V4 delta under the whole change's name
  (`--policy-delta-key-v4`), then, after a confirmed 404, under the residual name, then falls back to V3 and the
  legacy layouts as before.
* *Tools.* `tools/contrib_refresh.py` adds a covered test to the profile (or drops a deleted one the ledger lists
  under the rule), writes its ledger entry and stages both, byte for byte what `tools/provenance_refresh.py`
  generates from the trusted side. `tools/provenance_refresh.py` needs no delta for such a test and finds a
  residual delta beside the trusted ledger. `tools/admit_paths.py` refuses to admit a test the rule covers
  (`ADMISSION_NOT_NEEDED`), so a delta is never filed under a name the attestation does not look up, and
  `--compose-v4` composes what the rule leaves of a batch (`COMPOSE_V4_NOT_NEEDED` when that is nothing).

**What it cannot see.** The rule decides from a test's own bytes and the words of the other files in the tree. It
is a screen, not a proof: it trusts what review and the publication audit already check for every edit of an
existing file, that a file written to look project-authored is. It does not stop:

* copied code whose third-party notice and origin wording were stripped, just as pasting the same code into an
  existing implementation file is not stopped, since exact records cover a path across revisions;
* encoded data kept under the screen's limits: base64 or hex split into chunks shorter than the runs it counts, or
  totalling 8192 characters or fewer; base85 or another alphabet with punctuation in it; octal or other escapes in
  short runs; numbers in short lists; any lower-density encoding;
* a module name built at run time from pieces (`importlib.import_module("tools." + "test_" + name)`), which no
  file names whole, or a document another tool reads and runs; a test used that way is implementation the rule
  never admitted;
* code a test runs when it is imported in a shape the screen does not list: a method of an object
  (`Tool().run()`), a class the module defines, a function body a decorator or a default value reaches
  indirectly, a library call the list does not name (`importlib.import_module`), or any other indirect call
  (`[f() for f in (main,)]`);
* a covered test that only another covered test names, where that other test is itself used by a tool;
* a notice or origin written so the screen does not match it: a homoglyph (a Cyrillic letter in "Copyright"),
  spaced-out letters, another language, or a project the list does not name;
* data a test reads at run time from another file (that file is a public path of its own, on the per-path route).

Review, hosted CI and the publication audit, which reads every byte of the candidate tree, still apply.

## The documentation class rule

A new project-authored documentation page needs no admission and no policy delta when the trusted documentation
class rule admits it (#3275), as a test does under the [test-file class rule](#the-test-file-class-rule). A page
needs no exact record in any case (documentation is a deterministic class), so before the rule only the policy delta
was missing, and **Trusted provenance attestation** stayed red until the maintainer filed it.

**What it admits.** `provenance_ledger.rule_refusal_for_doc_file` returns no reason for a path and its bytes when
all of these hold:

* the path is `docs/<name>.md`, or `docs/<area>/<name>.md` for an allow-listed area (`decisions`, `research`),
  where `<name>` is letters and digits in words joined by single `_` or `-`. The areas `provenance`, `archive` and
  `cleanroom`, media and images, deeper folders and every path outside `docs/` (`third_party/` and the provenance
  controls among them) keep the per-path route;
* the name is not `PROVENANCE`, `CREDITS`, `NOTICE`, `LICENSE`, `LICENCE`, `COPYING` or `AUTHORS` (any letter case),
  and matches none of the patterns `tools/policy_sync.py --apply` never adds on its own (font, binary format,
  PGF/PGD, key, secret, token, oracle and private-input words);
* no other path of the tree equals it under case and Unicode folding;
* the tree's `docs/README.md` has a row for it in its document status table (a table line whose first cell is
  the path below `docs/` in backticks), the row `tools/lint_docs.py` asks every page for. The row is the
  candidate's own text, so it can only withhold the rule, never widen it;
* the file is UTF-8, at most 1 MiB, and holds no control character other than tab and newline (so no CR or NUL),
  no format character (a byte-order mark, a bidi override, a zero-width space), no space other than U+0020, and no
  private-use, surrogate or unassigned code point;
* it carries no licence identifier, copyright, licence wording, licence name, author line or origin wording, the
  test-file rule's list word for word, and no quotation wording ("quoted", "excerpted", "reproduced", "reprinted"
  or "verbatim" before "from"). Pages carry no header (owner decision 2026-11-30), so nothing is exempt;
* it holds no quoted block outside fenced code: a run of `>` lines must open with a bold label (`> **Status:**`) or
  a GitHub alert (`> [!NOTE]` and its siblings), the project's two note forms;
* it inlines nothing and runs nothing: no data URI, no `script`, `style`, `iframe`, `object`, `embed`, `applet`,
  `svg`, `math` or `form` element, no `link`, `meta`, `base`, `frame` or `input` element with an attribute, and no
  event-handler attribute on an image or link;
* it passes the test-file rule's encoded-data screen unchanged.

On the tree it was written against it admits 36 of the 63 pages of its shape. Of the rest, 23 discuss licences or
where code came from in the words the screen reads ("translated from", "from PPSSPP", "GPL-3"), three open a quoted
block, and the index itself has no row of its own; each keeps the per-path route.

Such a page takes the class `reviewed_documentation` with the evidence every page has; the rule adds no record and
no evidence of its own, because a page needed no record before it either.

**Where it takes effect.** The rule is code in the trusted checkout, beside the test-file rule, and every condition
can only withhold it: `provenance_ledger.split_rule_test_files` takes an added page out of the profile change
under exactly the conditions it applies to a test (new to the base tree, unclassified by the base profile, included
by the candidate profile, admitted by a rule), so the residual name, the lookup, `contrib_refresh.py`,
`provenance_refresh.py` and `admit_paths.py` (`ADMISSION_NOT_NEEDED`, `COMPOSE_V4_NOT_NEEDED`) treat a covered page as
they treat a covered test. Unlike a test, a page is never dropped by the rule: removing a published page, or
renaming one (the old path is a removal), still needs the maintainer's admission, and so does a byte-identical
import.

**What it relies on.** The rule reads a page's own bytes, the paths beside it and the index row. What a page says
is checked where every edit of an existing page is checked: review, `python tools/lint_docs.py` (a broken link)
and both publication-audit legs (a local path, a private input, a secret), which run on every head. It is a screen,
not a proof, and it does not stop:

* text copied from another project with its notice and origin wording stripped, as pasting it into an existing page
  is not stopped;
* a quotation set as plain paragraphs, or a quoted block that opens with a bold label;
* a notice written so the screen does not match it (a homoglyph, spaced-out letters, another language), and
  encoded data under the screen's limits;
* an image or other file the page links to: that file is a public path of its own, on the per-path route.

Review, hosted CI and the publication audit still apply.

## Issue forms, title manifests and Ace packages

The owner approved these three class rules in #5197. As for a [new page](#the-documentation-class-rule),
`make contrib-refresh` adds the path and its usual ledger entry. No per-path admission or policy delta is
needed. The trusted verifier checks additions only. The path must be absent and unclassified at the base
and included at the head. Removals, exclusions and other policy changes still need authority.

Each file must be UTF-8, at most 64 KiB and free of the [test rule](#the-test-file-class-rule)'s encoded
data shapes. A name that `policy_sync.py --apply` refuses or that collides under case and Unicode folding
stays on the per-path route.

* **Issue form** (`reviewed_configuration`). Use `.github/ISSUE_TEMPLATE/<name>.yml` with lowercase words
  joined by underscores. `config.yml` is excluded. The documentation content checks apply. Use two-space
  YAML block mappings and lists, simple one-line values or literal blocks. Labels, assignees and projects
  can also use simple inline lists. Use only `name`, `description`, `title`, `labels`, `assignees`, `projects`,
  `type` and `body`. Give a name, a description and a nonempty body. Each item must have type `markdown`,
  `textarea`, `input`, `dropdown` or `checkboxes`. Use full HTTPS links to this GitHub repository.
  Other links, ambiguous syntax and YAML outside this subset need review.
* **Game description** (`public_factual_metadata`). Use `assets/titles/TEST00001.json`, replacing
  `TEST00001` with the manifest's `disc.id` (four uppercase letters and five digits).
* **Ace package** (`reviewed_configuration`). Use `assets/enhancements/test00001-widget.json` with the
  lowercase disc ID and kind that the publication audit requires. The published package checks apply,
  including the disc ID match. The audit passes over an Experimental package, so the rule takes one only with
  its hooks and declared guest addresses. One with sites, data files or file patches, or with an address, an
  instruction or encoded bytes in its text, needs an admission. Private patch declarations stay private.

Both JSON rules check keys and values for the 512-character string limit and screen decoded text too.
Duplicate keys fail. The verifier reads the schema and runs the validator from its own trusted checkout
(`assets/title_manifest.schema.json` and `tools/title_manifest.py`, or `assets/enhancement_package.schema.json`
and `tools/enhancement_package.py`). A candidate cannot change those checks for itself. Review, hosted CI
and both publication audits still apply.

## Trusted admission of a genuinely new public path

`refresh-reviewed` can only re-attest bytes on a path a trusted baseline
already authorizes. A genuinely new path has no baseline authority at all, so
admitting one needs a second, deliberately distinct command:
`provenance_ledger.py admit-new-reviewed`. It is the initial trusted authority
for an exact path; `refresh-reviewed` is the subsequent content refresh. The
two commands fail closed against each other's inputs:

* a path already present in the trusted tree is refused by `admit-new-reviewed`
  with a pointer to `refresh-reviewed`;
* a path absent from the trusted tree is refused by `refresh-reviewed` with a
  pointer to `admit-new-reviewed`;
* a batch mixing existing and new paths is refused outright -- separate the
  refresh batch from the admission batch.

The trust boundary is the same as refresh, plus one new external input. All of
the following must live outside the candidate checkout: the trusted ledger
(public snapshot and/or the detailed development ledger), the trusted policy,
the optional trusted manifest, and an **admission authority** document the
independent reviewer produces after reviewing the exact candidate bytes:

```text
python tools/provenance_ledger.py admit-new-reviewed \
  --trusted-ledger <external-trusted-ledger-or-detailed-ledger> \
  --admission-authority <external-admission-authority.json> \
  --candidate-tree <clean-candidate-worktree> \
  --trusted-tree <trusted-baseline-worktree-or-immutable-ref> \
  --trusted-policy <external-trusted-policy> \
  --trusted-manifest <external-trusted-manifest> \
  --paths <exact-new-public-path> [<exact-path> ...]
```

The admission authority is the candidate-independent review decision. Each
statement binds one exact repository-relative path to one exact lowercase
SHA-256 of the bytes the reviewer approved, and names the public classification:

```json
{
  "schema_version": 1,
  "kind": "admission-authority",
  "reviewed_new_paths": [
    {"path": "docs/research/NEW_RESEARCH_NOTE.md",
     "sha256": "<64 lowercase hex>",
     "classification": "reviewed_documentation",
     "origin": "newly authored Nakagawa research documentation reviewed against public sources"}
  ]
}
```

Candidate bytes can never create their own authority. The command verifies all
of the following before it writes anything: the candidate worktree is clean;
the candidate differs from the trusted tree by exactly the admitted path set
and nothing else; every unrequested blob is byte-identical to the trusted
baseline; the candidate policy is semantically exactly the external trusted
policy plus include entries for the admitted paths; each path is absent from
the trusted tree and present (tracked) in the candidate; each authority digest
equals the candidate blob's SHA-256; and the trusted public ledger covers the
complete trusted public tree. The policy include, the ledger entry, and
`PUBLIC_EXPORT.json` are then regenerated mechanically from the external
inputs -- never accepted from the candidate -- and the ledger records the
`admission` block (workflow, trusted/candidate trees, admitted paths, and a
SHA-256 of the authority document) as audit ancestry.

Authority classes are not one size. Deterministic public material --
documentation, configuration, public factual metadata, and non-executable
synthetic data fixtures -- is admitted from the independent
exact-path/exact-bytes review alone, and the deterministic classifier derives
the class; the entry carries no record id. Executable tests/tools, source and
script files, CI workflows/actions, build/packaging fragments, and pre-commit
hook/config surfaces can never use a deterministic class even when their path
resembles one (`ADMISSION_CLASS_ESCAPE`); a test the
[test-file class rule](#the-test-file-class-rule) admits, or a page the
[documentation class rule](#the-documentation-class-rule) admits, needs no admission. The same applies to
[qualifying forms, titles and Ace packages](#issue-forms-title-manifests-and-ace-packages). An implementation/source path
additionally requires an exact `records` entry in the external trusted detailed
ledger, plus an authority statement declaring `origin_kind`
(`authored_from_scratch`, `derived_adapted`, or `third_party`), an origin
statement, and a license basis. The statement's `record_id` must equal the
exact covering detailed record's id, so the admission text cannot drift from
the trust anchor it claims to cite. Its
`origin`/`license` fields are descriptive reviewer metadata: they prove the
reviewer considered origin and license, but they never authorize anything --
the public entry's class, origin, and license claims derive from the trusted
detailed record alone. Without the private-ledger record the command refuses
(`TRUSTED_PATH_MISSING` or `TRUSTED_RECORD_REQUIRED`); a documentation-class authority can never admit
implementation, and anything the trusted policy excludes is unadmittable
through this route (`ADMISSION_PATH_EXCLUDED`).
Wildcards, directories, prefix/extension authority, duplicate paths,
path-traversal spellings, an authority naming different paths or different
bytes than the candidate carries, candidate-controlled trusted inputs, and
unrequested candidate mutations all fail closed.

Because this command creates the *initial* entry, the independent reviewer
must have reviewed the exact bytes before producing the admission authority
document. The implementer who authored the candidate does not create the
authority; separation of duties is a process rule enforced by the machine
checks above. The exact path/hash admission statement is the one initial
content decision; a duplicate `reviewed_blobs` entry is not required unless
`--require-reviewed-blobs` is explicitly supplied.
After admission, commit the regenerated policy/ledger/export, then the release
process must still copy the resulting ledger to its trusted location, run
`publish_audit.py` against that external copy and the trusted manifest, and
run the non-attesting `--provenance-self-consistency` tripwire. Git
Issues/Projects/Milestones remain the live authority for which paths are
awaiting admission; this page only defines the route.

The repository or export is not cleared merely because these commands are
available. Record the exact commit/tree, outputs, and remaining human/hosted
gates.

## Step by step: a pull request that adds a public path

The sections above define each command. This is the order that works for an ordinary pull request that adds or
removes a public file, with the failure each skipped step produces. Skip these steps for a covered
[test](#the-test-file-class-rule), [page](#the-documentation-class-rule),
[issue form, title or Ace package](#issue-forms-title-manifests-and-ace-packages). `make contrib-refresh` publishes
it, and the steps below concern only the pull request's other new paths. The maintainer runs these steps. A
contributor's pull request only says where each new file came from
([`AGENTS.md`](../AGENTS.md#new-files-what-to-put-in-the-pull-request)) and leaves the rest to the maintainer.

1. **Commit the files with their publication entries.** `python tools/policy_sync.py --apply --regen-export` adds the
   paths to `assets/public_source_profile.json` and regenerates `PUBLIC_EXPORT.json`; commit both with the files. The
   candidate policy hash is the SHA-256 of that committed profile. The committed export does not record it: the
   publication audit and the attestation recompute the policy digest from the committed profile. So the export
   changes only when the profile's name, version or exclusion lists do, and two path-adding pull requests do not
   conflict on it.
2. **Record the authority in the private authority checkout on `main`:**
   * an admission authority document under `docs/provenance/admissions/` recording each new path, its
     classification, the SHA-256 of the bytes that were reviewed, and its binding when that is not the default;
   * for an implementation path, its exact record in `docs/provenance/IMPLEMENTATION_PROVENANCE.json`;
   * a V4 policy delta, `docs/provenance/policy-deltas-v4/<selector sha256>.json`: the profile change alone, with
     each added path bound to its origin claim. Only a byte-identical import is also bound to the SHA-256 of
     its bytes (see "V4 policy deltas" below). V3 deltas
     (`policy-deltas-v3/`, every added path bound to its bytes) from admissions made before V4 stay readable.
     So do nested `policy-deltas/<candidate sha256>/<baseline sha256>/` and flat
     `policy-deltas/<candidate sha256>/` V1/V2 records, for a profile change that adds no path. Nothing writes
     either one now. A V1/V2 record binds no claim and no bytes, so one that adds a path is refused
     (`POLICY_DELTA_LEGACY_ADDS_PATHS`), and its admission needs one `--rekey`.
3. **Push the private `main` commit.** The hosted "Trusted provenance attestation" check reads the authority from
   `main`; local-only records fail with HTTP 404. A head that was attested before this push failed; attest it
   again with `gh workflow run provenance-attestation.yml -f pull_request_number=<n> -f head_sha=<head SHA>`, then
   dispatch the verdict ([Re-running](CI.md#trusted-ci-verdict)).
4. **Refresh the controls** on the pull request's branch with `python tools/provenance_refresh.py --trusted-ledger
   <private IMPLEMENTATION_PROVENANCE.json>`. It applies the hosted rule. The base is `merge-base(HEAD, origin/main)`.
   When the profile differs from it, the refresh finds the step 2 V4 file by the name the hosted check derives,
   `policy-deltas-v4/<selector sha256>.json` beside the trusted ledger. An added or removed path is accepted
   only when that verified V3 or V4 delta approves exactly that path. Every refresh then replays the hosted verdict
   on the tree it is about to stage and refuses on any fatal finding (`REFRESH_HOSTED_VERDICT_FAIL`). That covers
   what the checks before it leave to the hosted check, such as a profile change that leaves the tree alone or a
   drifted byte-identical import. The refresh is stricter in one place: a tracked file the base did not carry
   refuses unless the delta lists it in `include_added`, even when the delta newly excludes it; the hosted check
   decides that case. The replay records the tree as an unreferenced commit, which `git gc` removes later. No
   admission commit is needed as a base, so the refresh works on whatever `main` the branch has merged. Pass
   `--policy-delta-authority` only for a V3 file or a V1/V2 record (which also needs `--trusted-candidate-policy`).
   Always pass the trusted ledger: a V4 delta is checked against the origin claims it derives from it.
5. **Stage the generated controls with the change.** The pre-commit publication audit reads the index, so an unstaged
   ledger or profile reports the old state.

| Failure | Cause | Fix |
| --- | --- | --- |
| `REFRESH_NEW_PATH_REQUIRES_ADMISSION` | An added or removed path is not approved by the verified delta | Admit it (step 2), or drop the path |
| `POLICY_DELTA_AUTHORITY_REQUIRED` | The profile changed and no delta named after the change sits beside the trusted ledger, or `origin/main` is stale, so the change is measured from an older base | Fetch `origin`, record step 2 for exactly this change, or fast-forward the authority checkout |
| `REFRESH_HOSTED_VERDICT_FAIL` | The hosted attestation would fail the refreshed tree | Fix each finding it names |
| Hosted check: HTTP 404 fetching the policy delta | The private records are not on the private `main` | Step 3 |
| `ADMIT_HOOKS_WOULD_REWRITE` | A pre-commit hook, or Git's line-ending normalization, would change a byte of a path being admitted | Fix it on the pull request branch, then admit |
| `POLICY_DELTA_CLAIM_MISMATCH` | A new path's class, record, upstream, revision or licence differs from its admission | Restore the claim, or admit the new claim (a new decision) |
| `POLICY_DELTA_ADDED_BYTES_MISMATCH` | A byte-bound import changed after its admission | Restore the upstream bytes, or admit it again: as a LOCAL DELTA with `--binding claim`, or, for a binary file, a path under `assets/vfpu/` or a path the release manifest waives, bound to its new bytes |
| `ADMISSION_BINDING_BYTES_REQUIRED` | A binary file, a path under `assets/vfpu/` or a path the release manifest waives was to be admitted bound to its claim only | Admit it bound to its bytes; under `--rekey`, admit it again without `--rekey` |
| `ADMIT_MANIFEST_UNREADABLE` | The pull request's `assets/release_manifest.json` cannot be read, so the admission cannot tell which paths it waives | Fix the manifest on the pull request branch, then admit |
| `VENDORED_BYTES_DRIFT` | A `PROVENANCE.md` row says byte-identical but the file differs | Restore the upstream bytes, or move the row to LOCAL DELTA |
| `POLICY_DELTA_UNAUTHORIZED` | The profile changes something the admission did not approve | Remove the extra change, or admit it |
| `TRUSTED_BASELINE_INVALID` | The local private authority checkout is behind its `main` | Fast-forward it and rerun |

**One command for step 2.** After step 1, a maintainer can run:

```text
python tools/admit_paths.py <pr-worktree> <path> [<path> ...] --approval-basis "<the human decision>" \
  --private-repo <authority checkout on main>
```

It first checks each path's blob at `HEAD` against the rules of the byte-rewriting pre-commit hooks:
trailing whitespace, exactly one final line ending, LF line endings, and no UTF-8 byte-order mark. The check is
pure Python and runs nothing from the pull request. It never runs `pre-commit`, a hook the pull request defines,
or a module it ships. The rules and their exclusions come from the trusted base's `.pre-commit-config.yaml`: only
the hooks it declares apply, with their exclusions (top-level and per hook). CRLF in a text path is refused even
without `mixed-line-ending`, because Git's text normalization rewrites those bytes; when the base has no
configuration, all four rules apply with no exclusion. The line-ending rule skips a file that the base's
`.gitattributes` marks `-text`, unless a declared `mixed-line-ending` hook would rewrite it. For the hooks, a file
is typed as pre-commit types it: by its name first (a `.txt` file is text whatever its first bytes hold), by its
content only when the name says neither. That takes the installed `identify` package (a pre-commit dependency);
without it, a file whose content looks binary is refused by name (`ADMIT_HOOKS_TYPING_UNAVAILABLE`). Git does not
type files by name, so the line-ending rule also applies to a file whose name `identify` calls binary (a `.jar`,
an `.eps`) when its content is text. If a hook or Git would change a byte, it refuses with
`ADMIT_HOOKS_WOULD_REWRITE` and names each path and rule. Fix them on the pull request branch first, so the next
commit cannot reshape what was just admitted. A base configuration this reader cannot parse is refused
(`ADMIT_HOOKS_CONFIG_INVALID`). The reader takes a hook as declared only from a list item whose first key is `id`
(`- id: trailing-whitespace`). While a byte-rewriting hook is not declared that way, a configuration is refused the
same way if its text names that hook's id anywhere, a comment included (`id` as a later key, a flow sequence, a
quoted key), or if any line holds both a double quote and a backslash, since a double-quoted escape could spell the
id. A second declaration of a hook the reader did read is not detected.
Then it
reads each path's committed bytes
and derives its class with the gate's classifier. An implementation path needs an exact record already in
`IMPLEMENTATION_PROVENANCE.json`; the command never writes one. It writes and locally
commits the admission and V4 policy-delta records under `docs/provenance/`, builds the clean candidate, runs
`admit-new-reviewed`, and leaves the result on a local `admit/<slug>-<date>` branch, whose ledger is in the committed
claims form. That branch shows the admitted result; the pull request does not merge it. The command then prints the
commands still to run: the private push (step 3, skipped with `--push`), the step 4 refresh on the pull request's own
branch, its commit and the push. `tools/test_admit_paths.py` replays the 2026-10-22 `.recomp.json` admission
against the private authority and requires the same admission record and the same tree, apart from the canonical
profile order and the claims-form ledger.

Each path is bound to its claim unless its origin is `third_party`, which is bound to its bytes. Override that per
path with `"binding"` in `--origin-json`, or for every path with `--binding claim|bytes`. Bind an authored or
adapted file to its claim. Bind a file imported unchanged to its bytes, because there the bytes are the claim.
A binary file, any new file under `assets/vfpu/` (text included) and a path the candidate's release manifest waives
are always bound to their bytes, and a claim binding for one is refused (`ADMISSION_BINDING_BYTES_REQUIRED`): for a
new path the publication audit holds such bytes only to the pull request's own pin, or exempts them by their path
([Approved binaries in the release manifest](#approved-binaries-in-the-release-manifest)).

For path-adding pull requests approved together, use `--batch <file.json>` with entries shaped like:

```json
[
  {
    "pr_worktree": "../docs-a",
    "paths": ["docs/a.md"],
    "slug": "docs-a",
    "approval_basis": "Owner decision recorded for this PR."
  },
  {
    "pr_worktree": "../docs-b",
    "paths": ["docs/b.md"],
    "slug": "docs-b",
    "approval_basis": "Owner decision recorded for this PR."
  }
]
```

Each entry has its own admission, its own V4 delta and its own `admit/<slug>-<date>` controls branch. All use one
shared `--base`; the tool commits their records in one local private commit and refuses overlapping paths. There is
no batch-size cap. `--push`, when used, pushes only private `main`.

**Landing order.** Any order. A V4 delta records only its own pull request's change, so it stays valid when another
path-adding pull request lands first: the verifier checks it against whatever base the pull request lands on. Two
admissions that insert at the same sorted position make Git conflict on the profile and the ledger. The conflict
procedure needs no re-key and no private push:

1. merge `origin/main` into the pull request;
2. run `python tools/admit_paths.py --merge-profile <worktree>`, which writes and stages the merged profile, the
   merged ledger and the export for the merged profile;
3. commit the merge;
4. run the step 4 refresh and commit what it changes as its own commit.

`--merge-profile` merges `include_paths` and `exclude_paths` three ways, so a path either side added stays and a
path either side removed or moved stays out. It refuses if another profile field differs or a path would end up both
included and excluded. It reads the merge base, ours and theirs from the index stages Git leaves for the conflicted
profile, so it works the same in a merge, a squash merge (`git merge --squash`), a cherry-pick and a rebase. When
Git merged the profile cleanly during a real merge, it reads `HEAD`, `MERGE_HEAD` and their merge base. When the
ledger is unmerged it merges its entries the same way, one path at a time, and refuses when both sides changed one
entry differently. So the merge commit already records every path either side admitted, and the commit-stage
publication audit passes with the hooks installed as [CONTRIBUTING.md](../CONTRIBUTING.md) describes. When the
export is unmerged it writes the export for the merged profile, which depends on the profile alone. The refresh in
step 4 regenerates both controls from the trusted inputs and decides their bytes; it changes nothing when the
merged ledger already matches. Keep unrelated ready PRs moving.

`--rekey` (one pull request) and `--batch-resume` (a JSON list of entries) are only for pull requests admitted
before V4 deltas existed. A V4 admission never needs them, whatever lands first. A V1/V2 delta binds nothing and
is refused for a path addition. A V3 delta still works while every
added path keeps its admitted bytes, but any edit breaks it. They reuse the admission recorded for exactly these
paths and record no new decision. A claim-bound path may have changed since; a byte-bound path must still have its
recorded bytes. They take each claim from the current trusted record and write the V4 delta, so later edits and
landings need no further re-key:

```text
python tools/admit_paths.py --batch-resume <file.json> --base <new-base> --private-repo <authority checkout>
```

A landing batch that folds several profile-changing pull requests changes the profile by the union of their
changes, and the attestation looks up the one V4 delta named after that union. The desk writes it from the pull
requests' admitted V4 deltas:

```text
python tools/admit_paths.py --compose-v4 <batch worktree> --base <main> --components <key> <key> [...] \
    --private-repo <authority checkout> --push
```

Like `--rekey`, it records no new decision: the private commit names only the component deltas. Every component
must be a V4 admission. A pull request admitted with a V3 or older delta has no V4 file under its name, so re-key it
with `--rekey` before it joins a composed batch. It refuses (`COMPOSE_V4_*`) when:

* fewer than two distinct components are named, or a name is not 64 hex digits (`COMPOSE_V4_COMPONENTS_INVALID`);
* a component has no V4 file in the authority checkout (`COMPOSE_V4_COMPONENT_MISSING`), which is what a V3 or older
  admission gives;
* a component file does not parse or is not in canonical form (`COMPOSE_V4_COMPONENT_INVALID`), or is not filed under
  the name of its own selector (`COMPOSE_V4_COMPONENT_KEY_MISMATCH`);
* two components name the same added, removed or excluded path (`COMPOSE_V4_PATH_OVERLAP`,
  `COMPOSE_V4_EXCLUDE_OVERLAP`), or more than one carries rule changes (`COMPOSE_V4_RULE_CHANGES_SHARED`);
* a component's claim, or a byte-bound path's bytes, no longer matches (`COMPOSE_V4_CLAIM_MISMATCH`,
  `COMPOSE_V4_BYTES_MISMATCH`);
* the batch's profile change has a path no component covers, or lacks one a component names
  (`COMPOSE_V4_PATH_UNCOVERED`, `COMPOSE_V4_COMPONENT_NOT_IN_CANDIDATE`), or the union differs from the delta derived
  from the two profiles (`COMPOSE_V4_UNION_MISMATCH`).

When it refuses, the desk takes the pull request the refusal names out of the batch (it needs a re-key or a new
admission) and builds the batch again with the others; when the refusal names none, it keeps only the first profile
pull request and the rest wait for a later batch. A composed record that was pushed stays on private `main`
if the batch later fails; it grants nothing a component did not already grant.

### Pushing before admission

A branch that adds a public path can be committed and pushed before the maintainer admits the path, so its pull
request can open first. This is the maintainer's decision of 2026-12-01. The commit and push hooks run
`tools/policy_sync.py`, `tools/publish_audit.py` and `tools/provenance_record_gap.py --check` with
`--admission-pending-base origin/main`. A path is new when
`merge-base(HEAD, origin/main)` does not carry it.
During a merge of one commit from `origin/main`, even an older one, the hooks use that commit as the base and
accept its binary waivers only for the same bytes.
For a new path, the findings that only say it is not admitted
yet print as an `ADMISSION_PENDING` warning that names the path, and the hook passes. pre-commit shows a passing
hook's output only when the hook sets `verbose: true`, so all three set it: the warning, and each hook's OK line,
print on every `git commit`, `git push` and `python -m pre_commit run`. Those findings are:

* `POLICY_UNCLASSIFIED`, and the `UNRESOLVED_PUBLIC` it causes: the profile does not list the path yet;
* `PROVENANCE_MISSING`: step 1 added the path to the profile, and the ledger has no entry for it yet;
* a production path without a disposition in `docs/INDEPENDENCE_CAMPAIGN.md`, while no ledger entry speaks for it. A
  path that the ledger calls upstream-derived needs one before the push, new or not. So does a renamed or copied
  one, also when only capitals changed: the hook compares the branch with the base as
  `git diff --find-renames --find-copies-harder` does, fails for such a path and names both. Git calls two files
  alike when at least half of their content is the same; a file changed more than that prints as a new one.

Everything else still fails the hook:

* any other finding of the path, such as a forbidden name, extension or format magic, a key, or a private local
  path; the path's admission findings then fail with it. A release-manifest pin in the branch's own tree does not
  clear format magic before admission: the hooks hold every binary waiver to the base, as
  the trusted attestation does, so a replacement of bytes the base approves fails as `APPROVED_BINARY_CHANGED`,
  and a binary the base does not hold passes only as a clean PNG under `docs/media/` or `docs/images/` (a valid
  signature and CRCs; only the chunks a screenshot needs, each at most once, at the exact size the PNG
  specification gives it for the image's colour type, a palette and its transparency at most 256 entries, no
  `iCCP` profile and no text; every chunk before the image data, in the specification's order; image data that
  is one run of `IDAT` and inflates to exactly its rows; nothing after `IEND`; at most 8 MiB and 4096 pixels a
  side). Any other new binary fails as `BINARY_NOT_ADMITTED` with its `MAGIC`, and waits for the maintainer's
  admission ([#5111](https://github.com/Jstar269/Nakagawa-Recomp/issues/5111)). With no `origin/main` to take a
  merge base from, the hooks cannot tell approved bytes from a re-pinned replacement, so every waived binary,
  and every binary VFPU table, fails until `origin/main` is fetched;
* `UNRESOLVED_PUBLIC` without `POLICY_UNCLASSIFIED`;
* a name that `tools/policy_sync.py --apply` never adds on its own: fonts, binary and game formats, PGF/PGD, key,
  secret and token names, and the oracle and private-input names;
* a path the base already carries;
* every finding, when the base cannot be read (no `origin/main`, or no history shared with it);
* every finding, on a hosted runner (`GITHUB_ACTIONS=true`).

Only local runs get the relief. Both tools ignore the option when `GITHUB_ACTIONS` is `true`, which GitHub Actions
sets in every job, and print that every finding stays fatal. The hosted **Hygiene and security** job, a required
check, runs the same hooks (`pre-commit run --all-files`), so it still fails a pull request that adds an unadmitted
path until the admission. The hosted **Trusted provenance attestation** audits with `--committed-tree`, and a
release audit with `--candidate-root`; both refuse the option, so the attestation stays red too and an unadmitted
path cannot land. `make readiness` and `contrib-check` run both tools without it.

A contributor's own hook refuses such a binary even after its admission, because the ledger is only on the maintainer's
computer. The maintainer admits the file and pushes it, like this:

1. Admit the file, so that its record is in the detailed ledger and its admission in `policy-deltas-v4/` beside it
   binds the file's bytes. The branch carries the file's `approved_binary` entry in `assets/release_manifest.json`.
2. Set `NK_TRUSTED_LEDGER` to the path of that ledger, outside this repository, then commit and push as usual.

The hook then accepts the file only at the admitted path with the admitted SHA-256, and prints it as
`BINARY_ADMITTED`. A `.ttf` or `.otf` font is accepted in the same way, but its branch must also carry the refreshed
profile and public ledger that list it, because a font never counts as awaiting admission. Every other name in the
high-risk list above is still refused until `main` has the file, and so is a font whose path has another part that
the list names, such as a `font/` folder or the word `token`. A ledger that is missing, unreadable or malformed, or
that has no `policy-deltas-v4/` folder beside it, stops the hook with an error. Only `tools/publish_audit.py` with
`--admission-pending-base` uses the ledger this way, and a hosted run ignores it.

### V4 policy deltas

A V4 policy-delta authority records only what a pull request changes in the profile. It binds each added path to
its origin claim, not to its bytes:

```json
{
  "exclude_added": [],
  "exclude_removed": [],
  "include_added": [
    {
      "binding": "claim",
      "claim": {"classification": "project_authored_attested", "record_classification": "project_authored_attested",
                "record_id": "<record id>", "upstream": null, "upstream_license": null, "upstream_revision": null},
      "path": "tools/new_tool.py"
    },
    {
      "binding": "bytes",
      "claim": {"classification": "upstream_derived", "record_classification": "upstream_derived",
                "record_id": "<record id>", "upstream": "<project>", "upstream_license": "MIT",
                "upstream_revision": "<exact revision>"},
      "path": "third_party/lib/lib.h",
      "sha256": "<SHA-256 of the admitted bytes>"
    }
  ],
  "include_removed": [],
  "kind": "policy-delta-authority",
  "rule_changes": [{"key": "<field>", "baseline_sha256": "<digest or null>", "candidate_sha256": "<digest or null>"}],
  "schema_version": 4
}
```

The claim is what the gate itself derives for the path: the class `_class_for` gives it. When that class comes from
the path's exact record in the trusted `IMPLEMENTATION_PROVENANCE.json`, the claim also holds the record's id,
classification, upstream, upstream revision and upstream licence. A deterministic class such as
`reviewed_documentation` carries nulls there. The admission and the verifier both compute it from the same trusted
record with `provenance_ledger.admission_claim`.

Its name depends on the two profiles alone. It is the SHA-256 of the canonical selector: the same document with
`include_added` reduced to the bare paths. It is stored as `docs/provenance/policy-deltas-v4/<that digest>.json`
(sorted keys, two-space JSON, one final LF). The name therefore does not move when a claim-bound file is edited.
Both attestation workflows derive it from the trusted checkout with
`python tools/provenance_attest_verify.py --policy-delta-key-v4 --base <base> --candidate <head>` and fetch it at
the pinned authority revision. When a class rule took files out of the change, an HTTP 404 there is
followed by a lookup under the name of what is left, which a step holding no token
derives first with `--policy-delta-key-v4-residual`.
Only an HTTP 404 falls back to the V3 name and then to the V1/V2 layouts; any other fetch error fails the job.

The name only selects. The verifier derives the document again from the base profile, the candidate profile, the
candidate's blobs and the trusted records, with each path's binding taken from the fetched document. It requires
the fetched bytes to equal the derived document exactly. Beyond the V3 refusals below, that gives five codes:

| Refusal | What happened |
| --- | --- |
| `POLICY_DELTA_CLAIM_MISMATCH` | an added path's class, record id, record class, upstream, revision or licence differs from the claim its admission approved |
| `POLICY_DELTA_CLAIM_UNRESOLVED` | an added path no longer resolves to any class (for example, its record no longer covers it) |
| `POLICY_DELTA_ADDED_BYTES_MISMATCH` | a byte-bound path's bytes differ from the digest its admission approved |
| `POLICY_DELTA_BINARY_CLAIM_BOUND` | a binary file, a path under `assets/vfpu/` or a path the release manifest waives is admitted bound to its claim only |
| `POLICY_DELTA_MANIFEST_UNREADABLE` | a V4 delta binds a path to its claim and the candidate's `assets/release_manifest.json` cannot be read, so the verifier cannot tell whether it waives that path |

What it still protects:

* An added or removed path still needs a delta on the private `main`, except a test the trusted
  [test-file class rule](#the-test-file-class-rule) admits, or drops when the ledger lists it under the rule, and a
  new [page](#the-documentation-class-rule), [form, title or Ace package](#issue-forms-title-manifests-and-ace-packages)
  a class rule admits. The candidate cannot supply it, and the verifier
  refuses any profile change the delta does not record.
* A claim cannot change silently. Editing the trusted record, or moving a path to a class the gate derives
  differently, breaks the exact comparison. Because the record decides the claim, a contributor cannot edit their
  way into another one.
* A byte-identical import cannot drift. Its delta binds its bytes. After it lands, the `PROVENANCE.md` manifest
  check holds it (see below).

Limit: a claim-bound delta accepts any content for its paths, as long as the claim holds, except that a binary
file, a path under `assets/vfpu/` or a path the release manifest waives is never claim-bound
(`POLICY_DELTA_BINARY_CLAIM_BOUND`). It does so in every pull request whose profile change is exactly the one it
records, and the verdict is for the exact head it ran on. That is the authority a landed path already has. Hosted CI, review and the publication audit still check the content.
To withdraw an approval before the pull request lands, delete the V4 file from the private `main`.

### Byte-identical manifest rows

Every `PROVENANCE.md` in the candidate tree is read as a manifest. A table row whose kind says the file was imported
byte-identical is checked against the candidate: its blob-ID column against the file's Git blob ID, and its
SHA-256 column against the file's SHA-256. The check runs in both attestation paths, on every pull request,
whether or not the profile changed:

| Finding | What happened |
| --- | --- |
| `VENDORED_BYTES_DRIFT` | the file no longer matches its row |
| `VENDORED_FILE_MISSING` | the row names a file the candidate does not carry |
| `VENDORED_ROW_UNVERIFIABLE` | the row has no blob ID or SHA-256 to check against |
| `VENDORED_ROW_REMOVED` | the base listed the file byte-identical, the candidate keeps the file but drops the row |
| `VENDORED_ROW_RECLASSIFIED` | the base row became a kind other than LOCAL DELTA |
| `VENDORED_ROW_REPINNED` | a row byte-identical in both base and candidate changed a cell or header: its blob ID, its SHA-256, or the upstream revision its header names |
| `VENDORED_ROW_LOCAL_DELTA` | a base byte-identical row became a LOCAL DELTA row |
| `VENDORED_MANIFEST_UNREADABLE` | the manifest is not UTF-8 |

The candidate's manifest cannot vouch for itself over a landed import. Otherwise, rewriting a file and its pinned
hash together would pass. A new pin (an upstream update) and a move to LOCAL DELTA (which changes the file's
claim) are therefore both `maintainer_action` findings. They stay fatal until the maintainer approves the
candidate's exact bytes in the trusted ledger. The approval is a `reviewed_blobs` entry for the path, at the
SHA-256 of the new bytes, citing the path's own exact record. The verifier reads those entries only when such a
change needs one. The trusted record's `upstream_revision` should be updated in the same private commit. A
byte-identical file outside any manifest (for example a font) has no row to check. After it lands it is held by
review, and by the next section when the release manifest approves it as a binary. For a vendored binary the
release manifest waives (a font, an image, a sound), a `reviewed_blobs` approval does not let an in-place change
through: the publication audit refuses other bytes at that path regardless, and the update lands as a new path
([Approved binaries in the release manifest](#approved-binaries-in-the-release-manifest)).

### Approved binaries in the release manifest

The publication audit reports binary content: `MAGIC` for a known binary format, `MAGIC_UNKNOWN` for other
binary bytes, and `PATH` for a prohibited extension. Two things waive those findings, and each approves bytes,
not a path:

* a component of `assets/release_manifest.json` whose disposition is `approved_binary` (a screenshot, a font, a
  clip, a prebuilt fixture) or `optional_excluded_if_unverified`. It pins the approved bytes in `hashes.sha256`,
  and only `approved_binary` waives the extension rule;
* the `assets/vfpu/` exemption from `MAGIC_UNKNOWN`, for the VFPU lookup tables.

A component of any other disposition waives nothing. When a waived file's bytes are not the approved ones, the
findings the waiver would have dropped are reported, with one more that says why:

| Finding | What happened |
| --- | --- |
| `APPROVED_BINARY_CHANGED` | the file's bytes are not the approved ones, or the manifest's pin is not the file's SHA-256 |
| `APPROVED_BINARY_UNPINNED` | the component has no `hashes.sha256`, or the trusted base does not record that waiver |

The manifest is part of the tree under audit, so its own pin is not an approval: it shows only that a file and
its pin still agree. The trusted attestation therefore runs the audit with `--trusted-base <verdict base>`, the
merge base of the head with the default branch, and the base decides for every path it already carries, its
manifest already waives or its profile (`assets/public_source_profile.json`) already declares:

* The base's manifest must record the same waiver for the path. A component the base does not have, or whose
  disposition differs from the base's, waives nothing there.
* The bytes must be the ones the base vouches for: the file it carries, or, for a path it waives without
  carrying the file, the SHA-256 its manifest pins. No pin, the base's included, approves other bytes at a path
  whose file the base has. A path the base only declares has no bytes the base vouches for, so no waiver holds
  there.
* The pin must be as the base has it, so the pull request did not touch the approval, or be exactly the file's
  SHA-256; the second is how a pull request corrects a pin that does not match the file the base carries.
* Every refused waiver for a file the audited tree carries is reported, whether or not its bytes raise a binary
  finding, so the base never comes to hold such a waiver or pin that this check refuses. A component for a path
  the tree does not carry is not compared with the base: the path can only appear later with an admission, and
  that pull request is held to the base like any other.
* A VFPU table the base carries is exempt only as the bytes the base carries, and one the base only declares is
  not exempt.

A path the base neither carries, waives nor declares is new. Before admission the local hooks refuse a new
binary under `assets/vfpu/` even if the branch pins it. At attestation the candidate's pin or the VFPU
exemption applies to a new path and the trusted admission decides whether it may be published. A new waived
file, any new file under `assets/vfpu/` (text included) and any other new binary is therefore admitted bound to
its bytes (`"binding": "bytes"`), which approves exactly one file; the verifier refuses a claim-bound admission
for it ([V4 policy deltas](#v4-policy-deltas)).

The audit has no input that approves new binary bytes at a path the base already holds. Replacing an approved
binary or a VFPU table in place with other binary bytes, or changing the kind of a waiver in place for such
bytes, therefore fails the trusted attestation. A replacement lands as a new path: the new file under a new name
with its own manifest component, the old file and its component removed, and the profile change admitted by the
maintainer.

Text in place of a VFPU table is audited as text. A waiver stays held to the bytes the base vouches for even when
the file is text, so text at a path the manifest waives is audited as text only once its component no longer
waives it. To edit a text file the manifest lists as `approved_binary` (such as the brand SVGs), change its
component to a disposition that is not a waiver, such as `included`, in the same pull request.

A local run without `--trusted-base` (pre-commit, `contrib-check`, the hygiene job) compares the tree's own pins
and applies the path exemption as it stands; it is a tripwire, not this check.

### V3 policy deltas

V3 is the earlier byte-bound form. Admissions made before V4 left these, and the verifier still reads them; nothing
writes one now. A V3 policy-delta authority records only what a pull request changes in the profile:

```json
{
  "exclude_added": [],
  "exclude_removed": [],
  "include_added": [{"path": "docs/new.md", "sha256": "<SHA-256 of the admitted bytes>"}],
  "include_removed": [],
  "kind": "policy-delta-authority",
  "rule_changes": [{"key": "<field>", "baseline_sha256": "<digest or null>", "candidate_sha256": "<digest or null>"}],
  "schema_version": 3
}
```

It is stored as `docs/provenance/policy-deltas-v3/<sha256 of these bytes>.json` (sorted keys, two-space JSON, one final
LF). Both attestation workflows derive that name with `python tools/provenance_attest_verify.py --policy-delta-key
--base <base> --candidate <head>` from the trusted checkout, fetch the file at the pinned authority revision, and
fall back to the nested and flat V1/V2 layouts when it is absent. The name only selects. The verifier derives the
document again from the base profile, the candidate profile and the candidate's blobs, requires the fetched bytes to
equal it exactly, and refuses, each with its own code:

| Refusal | What happened |
| --- | --- |
| `POLICY_DELTA_ADDED_BYTES_MISMATCH` | a new file's bytes differ from the digest its admission approved |
| `POLICY_DELTA_PATH_EXISTS` | an added path is already published by the base, or exists in the base tree at all |
| `POLICY_DELTA_PATH_COLLISION` | an added path equals another path under case and Unicode folding |
| `POLICY_DELTA_BASE_MISMATCH` | a removed or excluded path's precondition no longer holds in the base |
| `POLICY_DELTA_RULE_VALUE_MISMATCH` | a changed rule field's earlier value moved in the base |
| `POLICY_DELTA_UNCLASSIFIED_PATH` | a removed exclusion leaves a file in the tree unclassified |
| `POLICY_DELTA_UNAUTHORIZED` | the profile changes anything the delta does not record |
| `CANDIDATE_POLICY_NOT_CANONICAL` | the candidate profile is not in canonical form |
| `POLICY_DELTA_ARGUMENT_REQUIRED` | a V3 or V4 authority came with a blessed candidate policy, or a V1/V2 one without |
| `POLICY_DELTA_LEGACY_ADDS_PATHS` | a V1/V2 record, which binds no claim or bytes, tried to admit a path; re-key it to V4 |

Limits: `exclude_rationale` is one rule field, so two pull requests that each add an exclusion still conflict and
the second needs a new delta; a removed `exclude_globs` or `exclude_prefixes` entry is refused whatever the delta
says. To withdraw an approval before its pull request lands, delete its V4 or V3 file from the private `main` (a legacy
V1/V2 record left beside it cannot admit the path either); reproducing an approved change needs the exact approved
bytes.

A profile change that adds no path (a removed path, an exclude-list change, or a rule change such as an
`exclude_rationale` edit) needs a policy delta but no admission. Commit the canonical profile on the PR branch, then:

```text
python tools/admit_paths.py --policy-delta <pr-worktree> --approval-basis "<the human decision>" \
    --private-repo <authority checkout> [--push]
```

It reads the change from the profile at the merge-base with `origin/main` (or `--base`) to the profile at `HEAD`,
writes a V4 authority, and records the approval basis in the private commit. It refuses a delta that adds a path
(`POLICY_DELTA_ADDS_PATHS`: admit those instead), an empty delta, and a non-canonical profile. The delta stays valid
when unrelated profile changes land; issue it again only if `main` changed one of its removed or excluded paths, or
one of its changed rule fields, too.
