# Release candidate scope and qualification guide

Status: CURRENT. This guide covers release candidates. The [release manifest](../assets/release_manifest.json)
sets the version to package. This document does not create a Git tag, GitHub Release or release asset (AGENTS.md § 3).

## Release version

[v0.1.0](RELEASE_NOTES_v0.1.0.md) is the first full release. It is built from an exact, reproducible,
publication-clean commit on `main`, whose release manifest and player version read `0.1.0`. After it, `main`
builds `0.1.1-dev`, toward v0.1.1, which follows the same procedure.
Each release follows the procedure below and updates the supported-versions table in
[`SECURITY.md`](../SECURITY.md#supported-versions). An older proposal for a `0.1.0-preview.1` version is withdrawn.

Tags, releases, release assets and published versions follow `AGENTS.md` section 3. This document is the
maintainer's candidate specification and reproduction procedure.

## What this release contains

The release is a Windows public-source and reproducibility package built from the sanitized source tree:

- **Synthetic production smoke:** `mingw32-make production-smoke` generates a synthetic PSP PRX fixture from checked-in generator source into `build/`, statically translates MIPS to C, compiles native code, and verifies and runs the AOT result.
- **Fail-closed dispatch floor:** `mingw32-make production-smoke-gap` runs the same synthetic workload with one function deliberately omitted from AOT emission, exercising the production dispatch seam.
- **Differential cosimulation:** `mingw32-make cosim-selftest` compares the source-owned AOT and interpreter lanes over the synthetic corpus, including its fail-closed negative cases.
- **Platform ladder:** `mingw32-make platform-ladder` builds and runs the source-owned synthetic workload ladder, including relocation, scheduler, filesystem, FPU, title-2, and negative cases.
- **Core runtime selftests:** `mingw32-make selftest sched-selftest hle-thread-selftest public-safe-verify` runs the native interpreter, scheduler, HLE/thread, and public-safe object gates.
- **Native player application:** `mingw32-make player` builds `build/nakagawa_player.exe` from `src/player/`. The standalone SDL3 desktop application provides direct C ISO9660 PVD reading, `PARAM.SFO` metadata parsing (`DISC_ID`, `TITLE`), asset census staging, gamepad navigation, and structured error views.
- **Display smoke & player launch:** `mingw32-make display-smoke` proves the two-phase pipeline, loader, NID imports, vblank delivery and display latch without proprietary inputs. Its player-launch variant, `mingw32-make display-smoke-player`, needs a display and is not run by hosted CI.
- **Media subsystem:** PSMF MPEG-PS demuxing and H.264 video decoding pipelines for in-game cutscenes.
- **User interface:** The native player is the only UI in the public repository.

The package includes both `nakagawa_player.exe` (native player desktop application) and `production_smoke.exe` (synthetic verification binary) under `bin/`.

The package also includes the public documentation selected by the packaging command, `LICENSE`, `NOTICE.md`, `CREDITS.md`, and the reviewed third-party notice files. It excludes generated build intermediates and title inputs.

## What this release does not do

This is the limitations section, not a footnote:

- **Not every disc goes from image to Play.** This release is an experimental preview. The player takes a disc image you own through setup, **BUILD GAME** and **PLAY**, and few titles are playable yet. How far games get is in [`COMPATIBILITY.md`](COMPATIBILITY.md#whole-library).
- **Generic raw-ISO to Play coverage is limited.** The player decrypts the encrypted executable and modules of a UMD disc image you own, locally ([#1494](https://github.com/Jstar269/nakagawa-recomp/pull/1494)); one it can't decrypt fails closed by name. PGD-protected data files on that disc are read in memory while the game runs, automatically and with no setting ([#4908](https://github.com/Jstar269/Nakagawa-Recomp/issues/4908)). Game files locked to one PSP also need [that PSP's Fuse ID](SETUP.md#console-bound-content-your-psps-fuse-id). The in-product staging wizard and **BUILD GAME** action are connected ([#487](https://github.com/Jstar269/nakagawa-recomp/pull/487)). The release ZIP carries the build tools under `prereqs/`, so **BUILD GAME** downloads nothing. A source build without them offers one consent to download and verify the pinned build prerequisites from their declared official hosts ([#547](https://github.com/Jstar269/nakagawa-recomp/pull/547)); unsupported title profiles and imports stop at named boundaries.
- **Audio output requires a connected audio device.** Public builds drive one SDL3 audio stream per sceAudio channel ([#301](https://github.com/Jstar269/nakagawa-recomp/issues/301), [#411](https://github.com/Jstar269/nakagawa-recomp/pull/411)); with no audio device the game runs silently after one message.
- **Windows 11 x64 only.** Verified on Windows 11 x64 only. It makes no Linux ([#306](https://github.com/Jstar269/nakagawa-recomp/issues/306)), macOS ([#329](https://github.com/Jstar269/nakagawa-recomp/issues/329)), or Android ([#360](https://github.com/Jstar269/nakagawa-recomp/issues/360)) support claim.
- **Synthetic executables prove synthetic contracts only.** They do not prove commercial-title compatibility, complete Allegrex interpreter coverage, software/Vulkan agreement with a PSP, or physical PSP correctness.
- **No proprietary content.** No retail executable, ISO, asset, decrypted module, generated retail C, save, key, private trace/capture, private route, private path, or firmware font is shipped.
- **Local passes are not hosted-CI or publication authority.** The final publication requires maintainer-controlled provenance refresh, green hosted CI, and the gates described in [`PUBLICATION_READINESS.md`](PUBLICATION_READINESS.md).

### Historical candidate notes

- The dated preview candidate at base `a699000` had no `src/player/` tree and no `player` Make target.
- The older `b3f87be` packaging exercise proved toolchain reproducibility for an earlier snapshot, but predated PR #277 (PSMF MPEG-2 flag corrections and media work) and #293 (public export immutability).
- Both stay recorded as packaging evidence; neither defines a release's scope.

## Supported host contract

The verified native host contract is the Windows contract in [`SETUP.md`](SETUP.md):

- Windows 11 x64.
- PowerShell 7.6 or newer for the commands you type; Windows PowerShell 5.1 is not supported for those.
  The player's build steps use PowerShell 7 when it is installed and fall back to 5.1 otherwise.
- CPython 3.15.x (3.14.x is also accepted).
- MSYS2 UCRT64 GCC/G++, GNU Make, SDL3, and Vulkan loader packages.
- Explicit SDL3 dependency discovery ([#331](https://github.com/Jstar269/nakagawa-recomp/issues/331)).
- A current Vulkan SDK and Vulkan-capable GPU.

## Reproduce from a clean checkout

The following is the source-owned Windows sequence. It uses no retail input:

```powershell
git clone https://github.com/Jstar269/nakagawa-recomp.git nakagawa-recomp-release
Set-Location .\nakagawa-recomp-release
python -m pip install .

mingw32-make --no-print-directory production-smoke
mingw32-make --no-print-directory production-smoke-gap
mingw32-make --no-print-directory cosim-selftest
mingw32-make --no-print-directory platform-ladder
mingw32-make --no-print-directory selftest
mingw32-make --no-print-directory sched-selftest
mingw32-make --no-print-directory hle-thread-selftest
mingw32-make --no-print-directory public-safe-verify
mingw32-make --no-print-directory shader-verify
mingw32-make --no-print-directory player
mingw32-make --no-print-directory display-smoke
```

## Recreate the package

Before freezing the candidate, match `docs/RELEASE_NOTES_v<version>.md` to the version in
`assets/release_manifest.json`. Finish the download checks for the files being shipped, resolve and remove
all release-day comments, and replace the draft status. Keep the licence and copyright comments.
Stop the freeze if any of these steps is incomplete.

Both Windows layouts use that version for the notes and the link in `START HERE.txt`. When a linked page
is only in the bundled source, the packaged copy points there so it opens offline. A missing target stops
packaging before the ZIP is written.

Start from the fresh clone above. The full-history check visits every local ref, including stashes,
so a long-lived development checkout can make it much slower.

Before running the recipe, set `$env:TEMP` in this PowerShell session to an existing, writable folder
with a short absolute path near a drive root. Do not change the system-wide setting. Both layouts
are built beneath this directory before the ZIP is written. The default per-user temp directory can
make the staging path too long for Git for Windows. If the export stops at `git add .` with exit code
128 and the staging path is long, use a shorter temp path and start again with a new artifact directory.
[Issue #4194](https://github.com/Jstar269/Nakagawa-Recomp/issues/4194) records why the second layout
can fail even if the first succeeds.

The binary staging step passes `-ExcludeOptionalFonts` to `tools/copy_build_assets.ps1`, so the optional repository font directory is not copied into the attested bundle.

The attestation workflow runs `"$PYTHON" tools/stage_runtime_dlls.py --target dist/bin --include-ui-fonts --runtime-manifest` (Windows CPython 3.15.3) under `set -euo pipefail`, then checks the result with `--verify-runtime-manifest`, which with `--require-identical` also fails unless `dist/bin/SDL3.dll` has the bytes of the locked UCRT64 install's `SDL3.dll` (`STAGED_FILE_MISMATCH`, or `STAGED_FILE_UNREADABLE` when one of the two cannot be read); a nonzero exit aborts the job before artifact upload. The runtime manifest, `bin/runtime-manifest.json`, is attested with the binaries ([layout](RUNTIME_PACKAGING_ARCHITECTURE.md#8-portable-layout-runtime-identity-and-user-state)). Packaging copies the verified runtime files byte-for-byte and does not run the stager again.

Complete the exact candidate's local release gates and hosted CI before packaging. The binary bundle must come from the [Trusted provenance attestation workflow](../.github/workflows/provenance-attestation.yml), which runs on `main` only after a maintainer freezes the exact candidate SHA. It checks that the required `candidate_sha` equals the workflow's checked-out commit, builds `nakagawa_player.exe` and `production_smoke.exe`, stages their runtime files and `toolchain.json`, builds the two showcase demos into `dist/bin/demos/` (where the player finds them and lists them under **Test this device**), creates SLSA Build L2 attestations for every file under `dist/`, and uploads a workflow artifact. The demos' PSP programs need PSPDEV, so its `showcase_prx` job first builds them on Linux with the PSPDEV pinned in `assets/upstream/pspdev.lock.json` (`tests/fixtures/showcase/showcase.py build-prx`); the Windows job then builds their packages from those PRXs with its own toolchain (`showcase.py build --prebuilt-prx-dir`). This workflow does not create a tag, release, or release asset.

The public-safe export command filters the source with `assets/public_source_profile.json` and needs the maintainer-controlled publication inputs before the output can be called a release asset. The package retains the source tree under `source/` so the player can resolve its BUILD GAME CLI from the installed layout.

The attested `toolchain.json` records the full source commit, clean-tree status, release-manifest version and SHA-256, and hashes for the compiler, Make, Python, SDL3 link/runtime files, and optional `glslc`. `glslc` is not a standard release-build input because checked-in shader embeddings are used; its absence is acceptable only when checked-in shader verification passes and no shader regeneration is required. This record binds an environment snapshot to the candidate; it does not by itself prove reproducible builds or hosted/private acceptance.

An SLSA Build L3 isolated builder is not part of this Build L2 procedure.

### Release-cut page checklist

In the release commit, update every page that names the latest release (keep download-check names in step with `tools/test_release_notes_download_checks.py`):

- `docs/FIRST_GAME.md`: update the latest release name, ZIP and `.sha256` names, `Get-FileHash` command and published hash, release-notes links, build-tools and update wording, how long extraction takes (from v0.1.1 the ZIP holds its tools packed, [#4266](https://github.com/Jstar269/nakagawa-recomp/issues/4266)), and any `On main` or draft-notes references.
- `README.md`: point both download links (the top line and **Download the latest release**) to the new release's tag, and the "how to check the download" link to its release notes.
- After updating the release notes' `Status:` lines (below), the player's version and the Download column in `docs/PLATFORMS.md`, run `python tools/gen_badges.py`. It updates the current README row and redraws the local badges. The live release badge follows GitHub after publication.
- `ACCESSIBILITY.md`: update the current-release and next-release sentences near the top.
- `docs/README.md`: point the current-release and latest-notes entries to the new release, update the status table (`DRAFT` to `CURRENT`, previous release to `HISTORICAL`), and change the example tag in the "Which version is this?" banner.
- `docs/SETUP.md` and `docs/YOUR_OWN_GAMES.md`: change the example tag in the "Which version is this?" banner.
- `SECURITY.md`: add the new supported release row with its release-notes link, and mark the previous release superseded with no fixes.
- `.github/ISSUE_TEMPLATE/bug_report.yml`: update the example version and placeholder in the `Version` field.
- `.github/ISSUE_TEMPLATE/smoke_test_report.yml`: update the example version and placeholder in the `Version` field.
- `docs/STATUS.md`: update the latest release name and its release-notes link.
- `docs/RELEASE_NOTES_v0.1.0.md`: change `Status: CURRENT` to `Status: HISTORICAL` and link the new release notes.
- `docs/RELEASE_NOTES_v0.0.1.md`, `docs/RELEASE_NOTES_v0.0.2.md`, `docs/RELEASE_NOTES_v0.0.3.md`, `docs/RELEASE_NOTES_v0.0.4.md`: update the header's "The current release is ..." line and notes link.

Once the release commit is frozen, give the release its own set of saved files, so later versions are tested against
what its players have (v0.1.0 is the next to need one). In a pull request to `main`, before the release after it is cut:

- Add `tests/fixtures/user_data/v<version>/` with `library.json`, `settings.json` and `input_profile.json`, written by
  that commit's own code as [the folder's README](../tests/fixtures/user_data/README.md) describes, with every new
  setting at a value that is not its default. Add the three rows to its table.
- Load the set in `tests/native/test_player_state.c`, `tests/native/test_input_profile.c` and `tools/test_nk_core.py`.
  The last one fails when a release in the table has no set or the native tests do not load it.

After the release is published:

- `docs/index.html`, in its own pull request that lands right after publishing, because its download links lead to the published files: update the meta descriptions, hero status and download button; add the new release as the first row of the download table, with the `Latest` badge (version, date, size, tag link); keep the previous release's row and remove its `Latest` badge (the page fills the first row's button and outlines the rest by position, so no button is edited by hand); then update the ZIP/installer and update notes, "What's new" section, release-notes links, and next-release line.
- Move `main` to the next development version in its own pull request, before any other code lands, so that a
  build from `main` can't be mistaken for the release. Set `NK_PLAYER_VERSION` in `src/player/ui/player_ui_nk.h`
  and `version` in `assets/release_manifest.json` to `X.Y.Z-dev`, where `X.Y.Z` is the next release, and update
  `tests/fixtures/nk_ui/title.golden` and the development version in `docs/STATUS.md`, `docs/SETUP.md` and this page.
- Follow the release-day steps in [`PUBLISHING.md`](PUBLISHING.md#release-day) for every listing outside GitHub.

### Download and verify the Build L2 bundle

After the maintainer freezes the approved 40-character `main` SHA and the workflow run succeeds, download that run's `nakagawa-windows-x64-binaries-<SHA>` artifact. Set `$CandidateSha` to the approved full SHA and `$RunId` to the successful workflow run ID:

```powershell
$CandidateSha = '<approved-40-character-main-SHA>'
$RunId = '<successful-workflow-run-id>'
$AttestedBundle = Join-Path $env:TEMP "nakagawa-attested-$CandidateSha"
$ArtifactName = "nakagawa-windows-x64-binaries-$CandidateSha"

if ($CandidateSha -notmatch '^[0-9a-f]{40}$') {
    throw 'Use the maintainer-approved full 40-character candidate SHA.'
}
if (Test-Path -LiteralPath $AttestedBundle) {
    throw "Attested bundle directory already exists: $AttestedBundle"
}
New-Item -ItemType Directory -Path $AttestedBundle | Out-Null
gh run download $RunId --repo Jstar269/Nakagawa-Recomp --name $ArtifactName --dir $AttestedBundle
if ($LASTEXITCODE -ne 0) { throw 'Could not download the selected workflow artifact.' }

$SignerWorkflow = 'Jstar269/Nakagawa-Recomp/.github/workflows/provenance-attestation.yml'
$AttestedFiles = Get-ChildItem -LiteralPath $AttestedBundle -Recurse -File
if ($AttestedFiles.Count -eq 0) { throw 'The workflow artifact is empty.' }
foreach ($File in $AttestedFiles) {
    gh attestation verify $File.FullName --repo Jstar269/Nakagawa-Recomp --signer-workflow $SignerWorkflow --source-ref refs/heads/main --source-digest $CandidateSha
    if ($LASTEXITCODE -ne 0) { throw "Attestation verification failed for $($File.Name)." }
}

$ToolchainIdentity = Join-Path $AttestedBundle 'toolchain.json'
$Toolchain = Get-Content -LiteralPath $ToolchainIdentity -Raw | ConvertFrom-Json
if ($Toolchain.candidate.commit -ne $CandidateSha -or -not $Toolchain.candidate.working_tree_clean) {
    throw 'The attested toolchain record does not identify this clean candidate.'
}
$env:NAKAGAWA_ATTESTED_BUNDLE = $AttestedBundle
$env:NAKAGAWA_CANDIDATE_SHA = $CandidateSha
```

`gh attestation verify <file> -R Jstar269/Nakagawa-Recomp` is the basic user command. The fuller loop above also checks the signer workflow, `main` source ref, and exact source commit. Run it for the downloaded executable, runtime DLLs, and toolchain record. See the [GitHub CLI verification reference](https://cli.github.com/manual/gh_attestation_verify).

The packaged player binaries and runtime closure are copied byte-for-byte from the verified bundle. The package script below repeats the attestation checks and confirms the bundle's `toolchain.json` matches the frozen source SHA; it does not rebuild or restage those binaries locally. The resulting ZIP is a packaging container, not a subject of this Build L2 workflow: after extracting it, verify each executable and runtime DLL individually with gh attestation verify.

At candidate freeze, the maintainer-selected trust anchor is the detailed `IMPLEMENTATION_PROVENANCE.json` from the external authority repository, never a candidate-committed public ledger. Verify the frozen main commit's admissions, commit and push truthful authority changes, then copy the ledger from that exact authority commit to an external immutable file. Record the full candidate SHA, authority commit SHA, and copied ledger SHA-256 together in #278. Set `NAKAGAWA_TRUSTED_PUBLIC_LEDGER` to that detailed copy and do not edit or regenerate it. Different source bytes require a fresh freeze and binding. The export audit consumes a hashed public `entries` projection; the commands below independently generate and verify that projection from the selected detailed authority instead of trusting the candidate's copy, which carries claims only.

```powershell
$Version = (Get-Content -LiteralPath 'assets/release_manifest.json' -Raw -ErrorAction Stop | ConvertFrom-Json -ErrorAction Stop).version
if ($Version -notmatch '^\d+\.\d+\.\d+(-[0-9A-Za-z.]+)?$') { throw 'Invalid release manifest version.' }
$CandidateSha = $env:NAKAGAWA_CANDIDATE_SHA
$FrozenCandidateSha = (git rev-parse HEAD).Trim()
if ($CandidateSha -notmatch '^[0-9a-f]{40}$' -or $FrozenCandidateSha -ne $CandidateSha) {
    throw 'The clean source checkout must be the same full SHA as the attested bundle.'
}
$AttestedBundle = $env:NAKAGAWA_ATTESTED_BUNDLE
if (-not $AttestedBundle -or -not (Test-Path -LiteralPath $AttestedBundle -PathType Container)) {
    throw 'Set NAKAGAWA_ATTESTED_BUNDLE to the verified Build L2 artifact directory.'
}
$AttestedBin = Join-Path $AttestedBundle 'bin'
$ToolchainIdentity = Join-Path $AttestedBundle 'toolchain.json'
if (-not (Test-Path -LiteralPath $AttestedBin -PathType Container) -or
    -not (Test-Path -LiteralPath $ToolchainIdentity -PathType Leaf)) {
    throw 'The verified artifact must contain bin/ and toolchain.json.'
}
$Toolchain = Get-Content -LiteralPath $ToolchainIdentity -Raw | ConvertFrom-Json
if ($Toolchain.candidate.commit -ne $CandidateSha -or -not $Toolchain.candidate.working_tree_clean) {
    throw 'The toolchain record does not identify this clean candidate.'
}
$SignerWorkflow = 'Jstar269/Nakagawa-Recomp/.github/workflows/provenance-attestation.yml'
$AttestedFiles = Get-ChildItem -LiteralPath $AttestedBundle -Recurse -File
if ($AttestedFiles.Count -eq 0) { throw 'The verified bundle is empty.' }
foreach ($File in $AttestedFiles) {
    gh attestation verify $File.FullName --repo Jstar269/Nakagawa-Recomp --signer-workflow $SignerWorkflow --source-ref refs/heads/main --source-digest $CandidateSha
    if ($LASTEXITCODE -ne 0) { throw "Attestation verification failed for $($File.Name)." }
}
$CandidateShort = $CandidateSha.Substring(0, 12)
$ArtifactRoot = Join-Path $env:TEMP "nakagawa-recomp-$Version-$CandidateShort"
$DetailedLedger = $env:NAKAGAWA_TRUSTED_PUBLIC_LEDGER
$Stage = Join-Path $ArtifactRoot "nakagawa-recomp-$Version-windows-x64"
$Bin = Join-Path $Stage 'bin'
$Source = Join-Path $Stage 'source'
$Zip = Join-Path $ArtifactRoot "nakagawa-recomp-$Version-windows-x64.zip"
$ZipRecord = Join-Path $ArtifactRoot 'portable-zip-record.json'
# Your own games' files to compare the finished ZIP with ("Scan for original game bytes" below), for example
# @('--original-bytes', '<disc image>', '--original-bytes', '<folder of decrypted modules>').
$OriginalInputs = @()
# Set this to $true only to package without that scan, and say so in the release evidence.
$SkipOriginalBytesScan = $false

if ($OriginalInputs.Count -eq 0 -and -not $SkipOriginalBytesScan) {
    throw 'Fill in $OriginalInputs, or set $SkipOriginalBytesScan to package without the scan for original game bytes.'
}
if (Test-Path -LiteralPath $ArtifactRoot) {
    throw "Candidate output already exists; choose a new artifact directory: $ArtifactRoot"
}
if (-not $DetailedLedger -or -not (Test-Path -LiteralPath $DetailedLedger -PathType Leaf)) {
    throw 'Set NAKAGAWA_TRUSTED_PUBLIC_LEDGER to the frozen external detailed authority ledger copy.'
}
$TrustScratch = Join-Path ([System.IO.Path]::GetTempPath()) ('nk-release-trust-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $TrustScratch | Out-Null
$TrustBaseline = Join-Path $TrustScratch 'authority-baseline.json'
$TrustControls = Join-Path $TrustScratch 'verified-controls'
python tools/provenance_attest_verify.py --repo . --base $FrozenCandidateSha `
    --trusted-ledger $DetailedLedger --emit-authority-baseline $TrustBaseline
if ($LASTEXITCODE -ne 0) { throw 'Frozen authority baseline generation failed.' }
python tools/provenance_attest_verify.py --repo . --base $FrozenCandidateSha `
    --candidate $FrozenCandidateSha --require-immutable-revisions --ephemeral `
    --trusted-ledger $DetailedLedger --trusted-baseline $TrustBaseline --output-dir $TrustControls
if ($LASTEXITCODE -ne 0) { throw 'Frozen candidate trusted attestation failed.' }
# The hashed generation is the content anchor; public_provenance_ledger.json next to it is
# the committed claims form, which binds no bytes.
$TrustedLedger = Join-Path $TrustControls 'public_provenance_ledger.hashed.json'
New-Item -ItemType Directory -Path $ArtifactRoot | Out-Null
# Reconstruct the prerequisite input outside both release layouts. The frozen
# manifest pins the upstream binary archives before the production tool lays out their files.
$ApprovedPrereqs = Join-Path $ArtifactRoot 'approved-prereqs'
$PrereqCache = Join-Path $ArtifactRoot 'prereq-archives'
python -m tools.nk_core.prereq_fetcher --manifest assets/prereq_manifest.json `
    --bundle-dest $ApprovedPrereqs --download-cache $PrereqCache
if ($LASTEXITCODE -ne 0) { throw 'Staging the pinned build prerequisites failed.' }
$SourceZip = Join-Path $ArtifactRoot "nakagawa-recomp-$Version-prerequisite-sources.zip"
python -m tools.nk_core.prereq_fetcher --manifest assets/prereq_manifest.json `
    --source-archive $SourceZip --download-cache $PrereqCache
if ($LASTEXITCODE -ne 0) { throw 'Writing the prerequisite source archive failed.' }

$ApprovedBundle = $AttestedBundle
# For a signed release, make a separate copy of the verified bundle outside both
# layouts. Point $ApprovedBundle at that copy and sign it once before assembly.
# The signing record binds the signed derivatives to the verified originals.
# See RELEASE_SIGNING.md, "Sign the Windows binaries".
#   pwsh tools/sign_release_binaries.ps1 -Stage $ApprovedBundle -Thumbprint <thumbprint> -TimestampUrl <RFC 3161 URL>

function New-WindowsReleaseLayout([string]$Layout) {
    $Bin = Join-Path $Layout 'bin'
    $Source = Join-Path $Layout 'source'
    New-Item -ItemType Directory -Path $Source -Force | Out-Null
    python tools/build_public_export.py --public-safe-profile --export-dir $Source --trusted-ledger $TrustedLedger
    if ($LASTEXITCODE -ne 0) { throw 'Building the frozen source export failed.' }

    New-Item -ItemType Directory -Path $Bin -Force | Out-Null
    Get-ChildItem -LiteralPath (Join-Path $ApprovedBundle 'bin') -Force | ForEach-Object {
        Copy-Item -LiteralPath $_.FullName -Destination $Bin -Recurse -Force
    }
    foreach ($Required in @('nakagawa_player.exe', 'production_smoke.exe', 'SDL3.dll', 'SDL3_ttf.dll',
                           'assets/fonts/ui/manifest.json')) {
        if (-not (Test-Path -LiteralPath (Join-Path $Bin $Required) -PathType Leaf)) {
            throw "The verified binary bundle is missing $Required."
        }
    }
    # Use the exact toolchain record shipped and attested with the binary bundle.
    Copy-Item -LiteralPath (Join-Path $ApprovedBundle 'toolchain.json') -Destination (Join-Path $Layout 'toolchain.json')
    $SigningRecord = Join-Path $ApprovedBundle 'signing-record.json'
    if (Test-Path -LiteralPath $SigningRecord -PathType Leaf) {
        Copy-Item -LiteralPath $SigningRecord -Destination (Join-Path $Layout 'signing-record.json')
    }
    Copy-Item LICENSE, NOTICE.md, CREDITS.md (Join-Path $Layout '.')
    Copy-Item README.md (Join-Path $Layout '.')
    # RecompLauncher reads its setup file at the top of the ZIP, beside bin\ (docs/SETUP.md).
    Copy-Item recomplauncher.json (Join-Path $Layout '.')
    # The mark at the top of the root README, light and dark. Its large pictures are in source/docs/ once:
    # --stage-release-docs points the packaged page there (#5987).
    $ReadmeMarks = Select-String -LiteralPath README.md -Pattern 'docs/images/brand/[A-Za-z0-9._/-]+' -AllMatches |
        ForEach-Object { $_.Matches.Value } | Sort-Object -Unique
    foreach ($Image in $ReadmeMarks) {
        $Destination = Join-Path $Layout $Image
        New-Item -ItemType Directory -Path (Split-Path -Parent $Destination) -Force | Out-Null
        Copy-Item -LiteralPath $Image -Destination $Destination
    }
    Copy-Item (Join-Path $Bin 'THIRD_PARTY_NOTICES') $Layout -Recurse
    Copy-Item (Join-Path $Bin 'THIRD_PARTY_NOTICES.txt'), (Join-Path $Bin 'SOURCE.txt'), (Join-Path $Bin 'RELINK.md') $Layout
    Copy-Item -LiteralPath $ApprovedPrereqs -Destination (Join-Path $Layout 'prereqs') -Recurse

    # A bundle attested before #324 has no runtime manifest: record it here, from the verified files.
    if (-not (Test-Path -LiteralPath (Join-Path $Bin 'runtime-manifest.json') -PathType Leaf)) {
        python tools/stage_runtime_dlls.py --target $Bin --write-runtime-manifest-only
        if ($LASTEXITCODE -ne 0) { throw 'Recording the runtime manifest failed.' }
    }
    # Strip Git metadata generated by the export before forming its portable layout.
    $ExportRoot = (Resolve-Path -LiteralPath $Source).Path
    $ExportGit = (Resolve-Path -LiteralPath (Join-Path $Source '.git')).Path
    if (-not $ExportGit.StartsWith($ExportRoot + [IO.Path]::DirectorySeparatorChar,
                                  [StringComparison]::OrdinalIgnoreCase)) {
        throw 'Export metadata is outside the source export folder.'
    }
    Remove-Item -LiteralPath $ExportGit -Recurse -Force
    # Audit the exact exported bytes (#293). Then take out of source/ the fonts, the music and the disc list,
    # which bin/assets holds too (a build from source/ finds them there), and with the reader pages the
    # website's own clip and pictures, which no page in the package shows (#5987).
    python tools/publish_audit.py --candidate-root $Source --candidate-tree --public-scope --provenance-ledger $TrustedLedger
    if ($LASTEXITCODE -ne 0) { throw 'Publication audit (trusted ledger) failed.' }
    python tools/publish_audit.py --candidate-root $Source --candidate-tree --public-scope --provenance-self-consistency
    if ($LASTEXITCODE -ne 0) { throw 'Publication audit (self-consistency) failed.' }
    python tools/stage_install.py --assets-once $Layout
    if ($LASTEXITCODE -ne 0) { throw 'Taking the second copies of the assets out of source/ failed.' }
    python tools/stage_install.py --stage-release-docs $Layout $Version
    if ($LASTEXITCODE -ne 0) { throw 'Staging or checking the release pages failed.' }

    # Last, the SBOMs of the finished layout. They carry the SHA-256 the runtime manifest records for every
    # executable and DLL in bin/; both steps check the manifest against the files first, and stop on any
    # difference.
    python tools/generate_sbom.py --package-dir $Bin `
        --spdx-out (Join-Path $Layout 'SBOM.spdx.json') `
        --spdx3-out (Join-Path $Layout 'SBOM.spdx3.jsonld') `
        --cyclonedx-out (Join-Path $Layout 'SBOM.cyclonedx.json')
    if ($LASTEXITCODE -ne 0) { throw 'Generating the SBOMs failed.' }
    python tools/verify_sbom.py --expected-release-version $Version `
        --observed-toolchain $ToolchainIdentity `
        --spdx (Join-Path $Layout 'SBOM.spdx.json') `
        --spdx3 (Join-Path $Layout 'SBOM.spdx3.jsonld') `
        --cyclonedx (Join-Path $Layout 'SBOM.cyclonedx.json') `
        --package-dir $Bin
    if ($LASTEXITCODE -ne 0) { throw 'The SBOMs do not match the package.' }
}

# Assemble both layouts from the verified inputs. A copy of $Stage supplies no
# independent reference. The still-separate bundle and prerequisite inputs bind
# the protected executable and showcase bytes again at ZIP time.
$ReferenceLayout = Join-Path $ArtifactRoot 'expected-windows-layout'
New-WindowsReleaseLayout $ReferenceLayout
New-WindowsReleaseLayout $Stage
# The closed temporary ZIP is audited before it can take the final name. Its
# record binds the ZIP and checksum list to the source SHA. Both outputs stay
# outside the candidate layout, reference layout, and approved input directories.
$SigningEvidence = @()
if ($ApprovedBundle -ne $AttestedBundle) {
    $SigningEvidence = @('--attested-bundle', $AttestedBundle)
}
python tools/stage_install.py --portable-zip $Zip --zip-stage $Stage --revision $CandidateSha --record $ZipRecord `
    --artifact-reference $ReferenceLayout --approved-bundle $ApprovedBundle --approved-prereqs $ApprovedPrereqs @SigningEvidence @OriginalInputs
if ($LASTEXITCODE -ne 0) { throw 'Writing the portable ZIP failed.' }
# The ZIP itself is a container, not an attested subject: publish its SHA-256 next to it so a
# download can be checked before it is extracted. The source archive gets the same.
foreach ($Asset in @($Zip, $SourceZip)) {
    $AssetHash = (Get-FileHash -LiteralPath $Asset -Algorithm SHA256).Hash.ToLowerInvariant()
    "$AssetHash  $(Split-Path -Leaf $Asset)" | Set-Content -LiteralPath "$Asset.sha256" -Encoding utf8NoBOM
}
Write-Output $Zip, "$Zip.sha256", $SourceZip, "$SourceZip.sha256"
# The record is release evidence for the maintainer, not a release asset: keep it, never upload it.
Write-Output "Record: $ZipRecord"
```

The package contains the native player and synthetic verification binary under `bin/`, the showcase demos under `bin/demos/`, the mechanically resolved SDL3/SDL3_ttf runtime DLL closures and their notices, the public-safe source export under `source/`, setup and smoke instructions, root README/license/notices/credits, `recomplauncher.json` (the [RecompLauncher](SETUP.md#recomplauncher) setup file, at the top of the ZIP beside `bin/`), `SOURCE.txt`, LGPL relinking material, the third-party notice bundle, three SBOM formats (each records the SHA-256 of every executable and DLL directly in `bin/`, from `bin/runtime-manifest.json`), and `SHA256SUMS.txt`. It does not copy the whole `build/` tree, generated translation units, fixture PRXs, Vulkan SDK files, local databases, or title outputs. `SHA256SUMS.txt` covers every staged file except itself, in ordinal path order.

The ZIP holds most of `source/` and `prereqs/` in two archives of its own, `source.zip` and `prereqs/build-tools.zip`, so that unpacking the download takes seconds ([#4266](https://github.com/Jstar269/nakagawa-recomp/issues/4266)). `prereqs/unpack-list.txt` names every file of the two whole folders with its size and SHA-256, and its head line gives the source tree's build identity. The player unpacks both once, when a build first needs them, and checks each file against that list ([`SETUP.md`](SETUP.md#player-build-game-prerequisites)). Outside the archives stay the licence texts, the bundle's record, what the library reads itself, and the documentation with every file and folder it links. The ZIP's own `SHA256SUMS.txt` covers what the ZIP holds. The stage stays whole, with a checksum list of its own: the installer below is built from it. Two runs of this script on the same commit with the same attested bundle, trusted ledger and prerequisite pins give a byte-identical ZIP when the same CPython writes it (Deflate output depends on the zlib build, which `--portable-zip` reports as `zlib`). Attach `nakagawa-recomp-<version>-windows-x64.zip.sha256` to the release next to the ZIP: the release binaries are not Authenticode-signed, so the published checksum and the per-file build attestations are how a user checks a download.

Then sign that checksum file twice on the offline signing machine, once with each update-signing key, as [`RELEASE_SIGNING.md`](RELEASE_SIGNING.md#sign-a-release) describes, and attach `nakagawa-recomp-<version>-windows-x64.zip.sha256.minisig` (Ed25519) and `nakagawa-recomp-<version>-windows-x64.zip.sha256.minisig2` (post-quantum SLH-DSA) next to it. The player's update download (v0.0.2 and later) trusts the checksum only under valid signatures from the update-signing keys built into it; from v0.1.0 it needs both, so a release without the `.minisig` or the `.minisig2` is not downloaded by the player, which offers its release page instead. Build the release only from a commit that has `assets/update_signing_key.pub` and `assets/update_signing_key_pq.pub`: the build then embeds both keys, and `test_update_check` in `native-core-tests` checks that the embedded keys read back. A player built without the files can't download any later update itself. No release so far (v0.0.2 and v0.0.3) is built with the file, because `assets/update_signing_key.pub` does not exist yet, so each of their players links to the release page for every later version. By the owner's decision of 2026-12-04, v0.0.4 follows that v0.0.3 precedent: it is built without the file and published without a `.minisig`, so its player, too, links to the release page.

`prereqs/` carries the pinned build prerequisites from `assets/prereq_manifest.json`, CPython and the MSYS2 UCRT64 packages, unpacked in the layout the per-user download installs, plus `installed.json` and `bundle-inventory.txt` ([#1285](https://github.com/Jstar269/nakagawa-recomp/issues/1285)). BUILD GAME uses it without a consent card or a download ([`SETUP.md`](SETUP.md#player-build-game-prerequisites)). The staging step downloads each archive from its pinned host into the cache, or reuses a cached copy, checks its exact size and SHA-256, unpacks it with the per-user installer's path and link rules (a package link becomes a copy of its target, because a ZIP cannot carry links), leaves out the files no game build uses ([#5987](https://github.com/Jstar269/nakagawa-recomp/issues/5987), policy below), writes `notices/SOURCES.txt`, and then verifies the whole tree, file contents included. It prints the bundle's `file_count`, `unpacked_bytes` and `left_out`: record the first two in the release notes. The ZIP's own size and SHA-256 go on the release page, not in the notes, because the notes are inside the ZIP. The bundled third-party executables keep their upstream bytes and are not re-signed. From the source checkout, `python -m tools.nk_core.prereq_fetcher --manifest assets/prereq_manifest.json --verify-bundle <data folder>/tools/<name>/prereqs` repeats the full check on the copy a player unpacked. A ZIP that contains `prereqs/` is published only together with its prerequisite source archive, in the same release ([policy below](#bundled-prerequisite-licensing-policy)).

The source archive step writes `nakagawa-recomp-<version>-prerequisite-sources.zip` beside the ZIP, outside the stage. It downloads each pinned source file into the same cache, or reuses a cached copy, checks its exact size and SHA-256, stores it unchanged under one top-level folder with `SOURCES.txt`, and verifies the archive again, contents included. The three MinGW-w64 source packages repeat most of each other's files, so they are packed together, unchanged, in `mingw-w64.tar.xz` in that folder; `SOURCES.txt` names it beside each of them. It prints `source_count`, `source_bytes`, `archive_bytes` and `archive_sha256`: record the archive size in the release notes next to the ZIP figures, and attach the archive and its `.sha256` to the same release as the ZIP. `python -m tools.nk_core.prereq_fetcher --manifest assets/prereq_manifest.json --verify-source-archive <archive>` repeats the check on a downloaded copy.

The artifact auditor binds all finished ZIP members to their paths, expected roles, sizes, and SHA-256 values. The files inside `source.zip` and `prereqs/build-tools.zip` pass the same checks at the place they unpack to, so the ZIP holds each file of the layout exactly once. It derives the unpack list and the ZIP's checksum list from the independent layout. The approved release inputs pin the host executables and both bundled source-owned showcase demos. The artifact auditor checks those `bin/` members directly against the approved bundle. The source tree's `assets/release_manifest.json` records presentation assets separately. For an older bundle without a runtime manifest, the packer verifies the derived manifest against those same runtime files. It checks the prerequisite subtree against the separate reconstruction from the pinned archives. When the approved bundle includes `signing-record.json`, both layouts carry those exact bytes at the root. For a signed release, keep the complete, verified pre-sign workflow bundle and pass it as `--attested-bundle`. The audit binds the signing record's original executable and inventory hashes to that bundle and its signed or refreshed hashes to the archive. The signing record may use an explicit `null` for the inventory's original hash only when the verified pre-sign bundle had no inventory. The toolchain record identifies the frozen source commit in both layouts and the bundle. `--artifact-reference` can also read an independently reviewed pin JSON with `format` set to `nakagawa-release-artifact-reference`, `schema_version` set to 1, `source_commit`, an `empty_folders` list with trailing slashes, and `files` rows containing `path`, `role`, `size` and `sha256`. The roles are `runtime` under `bin/`, `showcase` under `bin/demos/`, `prerequisite` under `prereqs/`, `source` under `source/`, and `distribution` elsewhere. Omit `SHA256SUMS.txt` from the pin rows. Keep both reference forms outside the staged folder and release archive.

Repeating the same layout and ZIP proves reproducibility. The workflow attestation, frozen source export and pinned prerequisite reconstruction establish the origin of the inputs. A matching copy of the candidate supplies no such evidence.

### Scan for original game bytes

`--original-bytes <path>` makes `--portable-zip` and `--portable-tar` compare every file of the finished archive,
the files inside the ZIP's own two archives included, with a game's own files
([#3907](https://github.com/Jstar269/nakagawa-recomp/issues/3907)). A file that shares a
run of 64 or more bytes with one stops the packaging (`ORIGINAL_BYTES_FOUND`), and no archive is written. The bytes
that do not count, and the rule for long runs of simple data, are below. Give the option once for each input: the
uncompressed disc image, and the title's folder of decrypted modules, which the disc image holds only in encrypted
form. This project's own records in the folder are left out: its JSON files, and the `.source` note beside a
decrypted copy, if it holds two checksums and nothing else and the second one is that copy's.

An input that shares no run with what it holds is refused: a compressed disc image, and an encrypted module
(`~PSP`, or `~SCE` in front of it) without its decrypted one. In a folder, every encrypted module needs its decrypted
file beside it. That file holds the module's name and has a size that the encrypted header gives: the module's, or
the data's when the data is not compressed, because that is what a decryptor writes. A copy of another size counts
when its `.source` note names the encrypted file. The refusal counts the modules that lack one and gives their places
among the folder's encrypted files, sorted by path.

The recipes for the ZIP and the Linux archive stop when no input is given, unless you set the skip they name. The
tool itself runs without the option, and the printed event then says `"original_bytes_scan": "NOT_RUN"`. The
archive's record never mentions the scan. To scan a package that already exists, such as an APK or a staged folder:

```text
python tools/stage_install.py --scan-package <package> --original-bytes <disc image> --original-bytes <module folder>
```

The inputs are private, so this runs only on the maintainer's PC and only the pass or fail result is reported. A
refusal lists every run by package file, offset and length, with the number of the input, never an input's name or
bytes. The list ends early, and says so, when the package shares megabytes with an input.
The tool reads every input once for each 256 MB of package. In measurements a 1.3 GB disc took one minute against
a package of a few files and 13 minutes against 450 MB, so allow up to an hour for a full package. Two made-up discs
of 3.2 GB together took 7 minutes against v0.1.0's APK, 10 against its Linux archive and 38 against its Windows ZIP,
with up to 3 GB of memory.
Inputs with much uncompressed simple data take longer: 64 MB of masks against 64 MB of masks took two minutes.

Programs built with the same library share its tables and texts. `_public_tables` in `tools/stage_install.py`
lists those that a public source defines byte for byte. In a shared run of at least 64 bytes the scan sets aside
every whole value of that list and every 32 bytes in a row from one of its tables, and joins what is left.
The scan refuses a match if 32 bytes in a row remain outside filler.
Fewer are no finding: two files often share the next number or a few bytes of padding beside a table. Add a
value only when the scan has reported it and a public source defines every byte.

Two kinds of short match can get past this rule. A whole copied file is far longer than either.

- A piece of a public table that is flat or rises by one constant step is not set aside. The limit beside it
  stays 64 bytes, so 32 bytes of a game next to 32 bytes of such a piece are not reported.
- At some positions in a package the scan does not see all of a short match beside filler or public data.
  The limit beside it is then 64 bytes too.

Depending on alignment, up to 13 leading bytes of dtoa's powers of ten used to disappear, because the first
block looked like filler. The scan now looks up such blocks too.
Filler cannot take a byte beside the low-bit masks or the 8-bit digits of 2/pi.

For other runs the scan reports 64 consecutive bytes outside filler, or a hit under either rule below.
A 32-byte block counts as filler if it has fewer than 8 different byte values, at least 24 zeros, a pattern
that repeats every 16 bytes or less, or bytes or whole 16-, 32- or 64-bit numbers with one constant step.

Simple data, such as a picture with a few palette entries, a mask or a table of small numbers, can be filler in every
32-byte stretch. The second rule judges a long shared run as a whole. It leaves out only the patterns of 16 bytes or
less and the constant steps, and compresses the rest with deflate. A run of 1,024 bytes or more is
always reported when that rest needs 200 bytes or more and no left-out part is longer than 448 bytes. A run under
512 bytes, or one whose rest needs less than 128 bytes, is not reported by this rule. A run between those limits may
be.

The third rule is for pictures and maps of flat areas, in which nearly everything is left out. It takes all runs of
512 bytes or more in one package file that the other rules do not report, and judges them together. Each is written
as an outline: the rest, and the first 16 bytes and the length of every left-out part. Runs
with the same outline count once. The runs are reported when they have 4,096 bytes or more and their outlines need
400 bytes or more after deflate. A left-out part of up to 4,000 bytes stays inside a run of 8 KiB or more, and one of
up to 32,000 bytes inside a run of 64 KiB or more. A longer one may divide the run.

The bytes of a ZIP or APK outside its entries' data are scanned too: anything before the first entry or between two,
the headers, a signing block and the comment. They are listed as `(archive bytes outside the entries, from <offset>)`.

What the scan does not show:

- A shorter or simpler run than the three rules report is missed, also beside or between such stretches. Examples are
  a small icon of flat colours, however many files hold one each, and a large picture that holds only a rectangle.
- A module that is still encrypted inside a disc image or an `EBOOT.PBP` is compared as it is stored, and nothing says
  so. Give its decrypted module as well.
- The bytes of a `.tar.gz` outside its files, such as the headers and the padding, are not scanned.
- A compressed or encrypted file inside the package is compared as it is stored. What it holds is not seen. The
  Windows ZIP's `source.zip` and `prereqs/build-tools.zip` are the exception: the files inside them are scanned too.
- Other public code and tables that the game carries too are reported like any other run. Check every listed run.
  To see what to expect, a made-up PSP program that links zlib, libpng, libjpeg, Lua, Vorbis, Expat, Mbed TLS and the
  C++ runtime was compared with v0.1.0's files. The APK shares one run with it and the Linux archive three, all
  tables of Vorbis and libjpeg. The Windows ZIP shares mostly the messages of libpng and of the C++ runtime. The
  bundled demos share the PSPDEV C library with any program built with PSPDEV.

### Linux archive

The optional `nakagawa-recomp-<version>-linux-x64.tar.gz` ([asset names](#release-asset-names)) is written the same way, on Linux ([#306](https://github.com/Jstar269/nakagawa-recomp/issues/306)).

Its binaries come from the same dispatch of the [Trusted provenance attestation workflow](../.github/workflows/provenance-attestation.yml) as the Windows bundle ([#4052](https://github.com/Jstar269/Nakagawa-Recomp/issues/4052)). The `candidate_linux_binary_l2` job builds on Ubuntu 22.04. It checks the runner for glibc 2.35 and every staged ELF with `python tools/linux_portable.py --check-bin dist/bin`. It builds the pinned SDL3 and SDL3_ttf in the run, stages the player with `tools/stage_install.py` and keeps that install's `bin/` (the player, `libSDL3.so.0` and `libSDL3_ttf.so.0` as regular files, their notices, the UI fonts and `runtime-manifest.json`), adds SDL3's public headers from that build as `bin/include/SDL3` (Ubuntu 22.04 packages no SDL3, so a package build there compiles against these), the showcase demos and `toolchain.json`, attests the bundle and uploads it as `nakagawa-linux-x64-binaries-<SHA>`. The `candidate_linux_start` job then starts that bundle on a runner with no SDL3 installed.

SDL3 picks its video, audio and controller backends when it is built, from the development packages installed then, and opens them at run time by library name, so a library built without them looks like any other to the runtime manifest. Before the attestation the job runs `python tools/stage_runtime_dlls.py --target dist/bin --verify-desktop-backends`, which reads `libSDL3.so.0` and refuses one that does not name the X11, Wayland, libdecor, PipeWire, PulseAudio, ALSA, udev and D-Bus libraries (`RUNTIME_LIBRARY_BACKEND_MISSING`, [#4055](https://github.com/Jstar269/Nakagawa-Recomp/issues/4055)). It checks that SDL3 can open each one, not that a given desktop has it. Run the same command on any stage built outside that job.

Download and verify the artifact as for the Windows bundle (`gh attestation verify` for every file). A workflow artifact keeps no file modes, so set them again on a Linux file system before the stage is assembled: 0755 for each ELF file, 0644 for every other file.

```sh
find "$BUNDLE" -type f -exec chmod 0644 {} +
find "$BUNDLE/bin" -type f -exec sh -c 'for f; do if [ "$(head -c 4 "$f" | od -An -tx1 | tr -d "[:space:]")" = 7f454c46 ]; then chmod 0755 "$f"; fi; done' sh {} +
```

Assemble the stage and its independent reference layout as for the ZIP, without `prereqs/` (the Linux package build uses the system's compiler, Make and CPython): `bin/` and `toolchain.json` from the bundle, `source/` from the frozen export, and the root release files. Run both publication-audit legs on each layout's `source/`, then `python3 tools/stage_install.py --assets-once <layout>` and `python3 tools/stage_install.py --stage-release-docs <layout> <version>` on each layout. Then write the archive, with the downloaded bundle as `--approved-bundle`:

```bash
# Your own games' files, as for the ZIP: (--original-bytes '<disc image>' --original-bytes '<module folder>').
ORIGINAL_INPUTS=()
# Set this to 1 only to package without the scan for original game bytes, and say so in the release evidence.
SKIP_ORIGINAL_BYTES_SCAN=0
if [ "${#ORIGINAL_INPUTS[@]}" -eq 0 ] && [ "$SKIP_ORIGINAL_BYTES_SCAN" != 1 ]; then
  echo 'Fill in ORIGINAL_INPUTS, or set SKIP_ORIGINAL_BYTES_SCAN=1 to package without the scan.' >&2
else
  python3 tools/stage_install.py --portable-tar "$OUT/nakagawa-recomp-$VERSION-linux-x64.tar.gz" \
    --archive-stage "$STAGE" --revision "$CANDIDATE_SHA" --record "$OUT/portable-tar-record.json" \
    --artifact-reference "$REFERENCE" --approved-bundle "$BUNDLE" "${ORIGINAL_INPUTS[@]}"
fi
```

Sign its checksum file, `nakagawa-recomp-<version>-linux-x64.tar.gz.sha256`, twice as for the ZIP ([`RELEASE_SIGNING.md`](RELEASE_SIGNING.md#sign-a-release)) and attach `nakagawa-recomp-<version>-linux-x64.tar.gz.sha256.minisig` and `nakagawa-recomp-<version>-linux-x64.tar.gz.sha256.minisig2` beside it: the Linux player downloads and installs an update only under both signatures, as the Windows player does ([#5102](https://github.com/Jstar269/Nakagawa-Recomp/issues/5102)).

`--archive-stage` and `--zip-stage` are the same option. The checks are the ZIP's: `SHA256SUMS.txt` is rewritten, the runtime manifest in `bin/` is verified, links, special files and `.git` are refused, and the closed archive is audited against the reference before it gets its final name. Every entry sits under one folder named after the archive (`nakagawa-recomp-<version>-linux-x64/`), so unpacking it never spreads files into the current folder; each folder has its own entry. Entries are PAX, in ordinal path order, owned by user and group 0 with no names, dated `SOURCE_DATE_EPOCH`, with mode 0755 for folders and for files that have an execute bit in the stage and 0644 for the rest; the gzip stream carries no file name and time 0. The audit holds the archive to that form: it reads the gzip stream through its CRC-32 and length trailer and refuses anything after it, and it refuses a folder that is not 0755, a file that is neither 0644 nor 0755, and a `bin/nakagawa_player` that is not 0755. An output name that is a link to another file name is refused (`PORTABLE_TAR_ALIAS`), because the top-level folder is named after the file the archive lands in. Write it on a Linux file system: on Windows the tool refuses (`PORTABLE_TAR_MODE_UNKNOWN`), because the stage's execute bits are not known there. `python tools/publish_audit.py --artifact <archive> --artifact-reference <pins>` repeats the audit on a downloaded copy.

The two Linux jobs run only on a dispatch from `main` for a frozen candidate. Both passed on the dispatch at `dcb62d987` on 2026-12-21 ([run 50882838657](https://github.com/Jstar269/nakagawa-recomp/actions/runs/50882838657)). The start check runs the staged folder with offscreen and dummy drivers, so it shows no window, sound or controller; the packed archive has its own check [below](#start-the-finished-linux-archive). A failure in a later run is a defect in the job, not a reason to skip it. Without `--approved-bundle` the reference must be a separately approved pin map (the `nakagawa-release-artifact-reference` JSON above). The Linux archive has no `production_smoke` binary.

#### Start the finished Linux archive

Before publishing, run this Bash check on clean Ubuntu 22.04 and Debian 12 hosts with `xvfb`, `xauth` and the X11 runtime libraries. Use the same `OUT`, `VERSION` and full `CANDIDATE_SHA` as above. The hosted `candidate_linux_start` check exercises the staged folder offscreen. This check opens an X server and starts the player from the audited download in a fresh folder, without repairing any file modes.

```bash
(
  set -euo pipefail
  name="nakagawa-recomp-${VERSION:?}-linux-x64"
  archive="${OUT:?}/$name.tar.gz"
  digest=$(sha256sum < "$archive" | cut -d' ' -f1)
  python3 - "$OUT/portable-tar-record.json" "${CANDIDATE_SHA:?}" "$digest" <<'PY'
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    record = json.load(f)
if (record["source_commit"], record["sha256"]) != tuple(sys.argv[2:]):
    sys.exit("Wrong candidate or archive digest")
PY
  work=$(mktemp -d)
  work=$(realpath "$work")
  trap 'rm -rf -- "$work"' EXIT
  mkdir "$work/test install" "$work/home"
  tar -xzf "$archive" -C "$work/test install"
  bin="$work/test install/$name/bin"
  (cd "$bin/.." && sha256sum --quiet -c SHA256SUMS.txt)
  player="$bin/nakagawa_player"
  test -x "$player"
  for file in "$player" "$bin/libSDL3.so.0" "$bin/libSDL3_ttf.so.0"; do
    test -f "$file"
    test ! -L "$file"
  done
  cd "$work"
  env -i PATH=/usr/bin:/bin ldd "$player" | grep -F "libSDL3.so.0 => $bin/libSDL3.so.0 (" >/dev/null
  clean=(env -i PATH=/usr/bin:/bin HOME="$work/home" SDL_VIDEO_DRIVER=x11
         SDL_AUDIO_DRIVER=dummy SDL_LOGGING=trace)
  rc=0
  "${clean[@]}" timeout 60s "$player" --screenshot "$work/no-display.bmp" >control.log 2>&1 || rc=$?
  test "$rc" = 1
  grep -Fq 'SDL_Init failed' control.log
  "${clean[@]}" xvfb-run -a -s '-screen 0 1280x800x24 -nolisten tcp' \
    timeout 60s "$player" --screenshot "$work/player.bmp" >player.log 2>&1
  grep -F "SDL chose video backend 'x11'" player.log
  python3 - <<'PY'
import pathlib, struct, sys
bmp = pathlib.Path("player.bmp").read_bytes()
if bmp[:2] != b"BM" or len(bmp) < 54:
    sys.exit("Missing BMP header")
width, height = struct.unpack_from("<ii", bmp, 18)
offset, = struct.unpack_from("<I", bmp, 10)
bits, = struct.unpack_from("<H", bmp, 28)
stride = ((width * bits + 31) // 32) * 4
if width <= 0 or height == 0 or bits not in (24, 32) or len(bmp) < offset + stride * abs(height):
    sys.exit("Incomplete screenshot")
print(f"Player image {width}x{abs(height)}")
PY
  echo "PASS candidate=$CANDIDATE_SHA archive=$name.tar.gz sha256=$digest SDL_video=x11"
)
```

Keep the final line, SDL's backend message and the image dimensions with the candidate's release evidence. The first launch must fail at video initialization with no display. The second must report X11 and render the player. A screenshot alone can succeed with a dummy driver. A failed command or missing result blocks this check. On both systems, use the same archive to build and play a game with the [host tools](SETUP.md#linux-x64-archive-experimental). Record the game and result for each system. Audio output and controller input still need a person to try them on a desktop.

### Build the Windows installer

The installer is a per-user `Setup.exe` that carries the ZIP's files, all of them unpacked ([#2208](https://github.com/Jstar269/nakagawa-recomp/issues/2208)).
It needs no administrator, installs to `%LOCALAPPDATA%\Programs\Nakagawa Recomp`, adds a Start-menu entry, and lists
itself under Apps & features. It is built from the staged layout the ZIP was written from and audited against, not from
the repository, so it holds what the attested ZIP holds. Build it after the ZIP above, with the Inno Setup version that
[`assets/upstream/innosetup.lock.json`](../assets/upstream/innosetup.lock.json) pins (7.1.1 x64). Install that version for
your user only and the build finds it in `%LOCALAPPDATA%\Programs\Inno Setup 7.1.1` (or set `NK_INNO_SETUP_DIR`); the
build refuses a compiler whose files do not match the lock's SHA-256 values.

```powershell
$SetupExe = Join-Path $ArtifactRoot "nakagawa-recomp-$Version-windows-x64-setup.exe"
$Epoch = git show -s --format=%ct $CandidateSha
python tools/build_installer.py --package-dir $Stage --version $Version --out-dir $ArtifactRoot --source-date-epoch $Epoch
if ($LASTEXITCODE -ne 0) { throw 'Building the installer failed.' }
```

The build writes `nakagawa-recomp-<version>-windows-x64-setup.exe.sha256` beside the installer. Two builds of the
same package with the same `SOURCE_DATE_EPOCH` give the same bytes, from any folder.

#### Check the installer where no real data lives

**Never run the installer check, or the owner checks below, on a PC or Windows account that holds real Nakagawa
data.** `tools/verify_installer.py` says why in its own warning: it plants and removes marker files in the real
`%LOCALAPPDATA%\Nakagawa` folders, and it writes the real per-user uninstall entry, Start-menu shortcut and Desktop
shortcut while it runs. Owner check 4 below deletes those folders outright. Use a throwaway Windows user account,
Windows Sandbox or a virtual machine that has never held a Nakagawa install or data. Copy `$SetupExe`, the unpacked
package `$Stage` and a checkout of `$CandidateSha` there, and install Python and the pinned Inno Setup for that user
only. Then run the check from the checkout:

```powershell
# In the throwaway account, Windows Sandbox or virtual machine only: never where real Nakagawa data lives.
python tools/verify_installer.py --installer $SetupExe --package-dir $Stage
if ($LASTEXITCODE -ne 0) { throw 'The installer check failed.' }
```

The check installs into a temporary folder, compares every file with `SHA256SUMS.txt`, reads the shortcut's
taskbar identity and the HKCU-only uninstall entry back, then uninstalls and checks that the person's files and
the marker files were not touched. It then checks an upgrade in place: it builds an older synthetic release (this
package plus files a newer release dropped) with the pinned compiler, installs it, adds files and changes one
installed file, runs `$SetupExe` over it, and requires the folder to equal this package's `SHA256SUMS.txt` plus
exactly the added and changed files. It also checks the optional Desktop shortcut, against a second copy that it makes
up: with the task selected, Setup stops when a Desktop shortcut of that name starts the other copy; without the task,
that shortcut stays as it is through an install and its uninstall. The upgrade then selects the task with no such
shortcut there: Setup makes one that starts the installed player, and the uninstall removes it. The check refuses to
run where a `Nakagawa Recomp` shortcut (`.lnk`, `.pif` or `.url`) in the Start menu or on the Desktop, or the
installer's uninstall entry, already exists. The delete routines themselves (the uninstall box's and the upgrade's) are checked on temporary folders
with junctions, symbolic links and a read-only file by `RealProbeTests` in `tools/test_installer.py`, which the hosted
`windows_installer` job runs.

The check itself removes only what it or its Setup made. A shortcut of that name that appears while the check runs is
left there and named, and the check fails. The exception is one that appears while Setup or its uninstaller runs: they
delete that name themselves, and the check can't prevent it. After a check that was interrupted, look for the shortcut
in the Start menu and on the Desktop and for the uninstall entry, or throw the environment away: Setup and its
uninstaller can go on for a moment after Ctrl+C, and a closed window cleans up nothing.

Before publishing a release that carries the installer, the owner does these checks with the release candidate's
`Setup.exe`, in the same throwaway account, Windows Sandbox or virtual machine (they need the uninstall page, which a
silent run never shows):

1. Start-menu shortcut: the icon shows, and the running player groups with it on the taskbar.
2. Apps & features lists Nakagawa Recomp at the release version.
3. Uninstall page: the box is unchecked by default, Cancel changes nothing, and OK without the box keeps
   `%LOCALAPPDATA%\Nakagawa`.
4. Delete prompts (throwaway account, Windows Sandbox or virtual machine only: this deletes `%LOCALAPPDATA%\Nakagawa`):
   tick the box and choose Uninstall; a second prompt asks again with No as the default. Answer Yes and confirm the
   five data folders (`config`, `data`, `cache`, `logs` and `saves`) are gone. Anything else in
   `%LOCALAPPDATA%\Nakagawa` stays, such as a factory-reset backup (`<folder>-backup-<time>`), and so does that folder
   while it holds anything. One of the five that is a junction or symbolic link stays too: nothing is deleted through
   a link. Data outside that folder stays as well; [the setup guide](SETUP.md#install-update-and-uninstall-windows)
   lists where it can be.
5. Uninstall while the player runs: Retry/Cancel appears and nothing is removed until the player is closed.
6. The SmartScreen text on first run matches [the first-game guide](FIRST_GAME.md#3-extract-and-start).

The installer is not Authenticode-signed, so Windows SmartScreen may warn on first run; say so in the release
notes. Attach the installer and its `.sha256`; signing the `.sha256` is optional, because the player never
downloads the installer. A copy that Setup installed updates by running the next release's Setup (the player's
Settings shows the release page for it). That Setup replaces every file the new release ships, even one the person
edited. It then deletes the files the previous version installed and the new one no longer ships, each only if it is
a plain file with no junction or symbolic link on its path and is unchanged since it was installed. It skips that
cleanup, and deletes nothing, when the folder is not the one Setup last installed to or has no `unins000.dat`, or
when the old or new `SHA256SUMS.txt` is missing or not valid. A file the person added is left alone unless the new
release ships a file with the same name in the same folder. Edited files the new release no longer ships, a portable
`bin\data`, `bin\portable.txt` and `%LOCALAPPDATA%\Nakagawa` are left alone. Uninstalling removes the program and
keeps your data unless you tick the box on the uninstall page.

### Check that the package is reproducible

Two builds of one package must give the same bytes: the same commit, the same attested bundle, the same
trusted ledger copy and the same prerequisite pins. Run the recipe twice, into two different artifact roots (the recipe writes under `$env:TEMP`; set
`$env:TEMP` to another folder for the second run), and compare the results:

Each run's `$Zip`, `$SourceZip` and `$ZipRecord` are the first and second values below.

```powershell
python tools/package_repro_check.py $ZipFirst $ZipSecond
if ($LASTEXITCODE -ne 0) { throw 'The portable ZIPs differ.' }
python tools/package_repro_check.py $SourceZipFirst $SourceZipSecond
if ($LASTEXITCODE -ne 0) { throw 'The prerequisite-source ZIPs differ.' }
# The two records must be byte-identical: same ZIP SHA-256, same source commit, same zlib.
if ((Get-FileHash -LiteralPath $ZipRecordFirst).Hash -ne (Get-FileHash -LiteralPath $ZipRecordSecond).Hash) {
    throw 'The ZIP records differ.'
}
```

This is the release dry run: it publishes nothing. Keep one record with the candidate's release evidence: its
`sha256` is the ZIP's SHA-256 and its `source_commit` the commit the package was built from, so the published
`.sha256` traces back to one commit.

Identical files print `IDENTICAL` and the SHA-256 and exit 0. Anything else exits 1 and names each difference
with its cause: an entry on one side only, an entry stored in another order, different content, a different
time, permission bits or flags, or the same content deflated differently. Run the tool on the two staged
folders next to find the file behind a content difference. The causes that are known and allowed are:

- **Deflate output.** The bytes depend on the zlib build of the CPython that wrote the ZIP. Use the same
  CPython for both runs; `--portable-zip` reports the zlib version it used.
- **A different attested bundle.** Two workflow runs of one commit are two bundles. Both runs of the check use
  the same downloaded bundle.
- **A signature.** Two signed packages differ in the signatures and in every file that describes the signed
  bytes ([`RELEASE_SIGNING.md`](RELEASE_SIGNING.md#sign-the-windows-binaries-authenticode)); check the unsigned
  build instead.

One cause was found by this check and is fixed rather than allowed. `tools/build_public_export.py` leaves a
one-commit repository in `source/.git`, and its commit time and index timestamps change on every export, so two
otherwise identical packages differed in five files and in `SHA256SUMS.txt`. The recipe deletes it before
archiving and `--portable-zip` refuses a stage that still has a `.git` entry. The package stays complete: the
installed `source/` (`tools/stage_install.py --dest`) has never had a `.git`, and the package identity, the
export manifest and the prerequisite check do not use it. One consumer is the Makefile's build-identity lookup
(`git rev-parse HEAD`): a title built from the packaged `source/` now records no build identity, the documented
state for a source drop, where it used to record the export commit's id, which named no real commit and changed
on every export. `tools/flight_diff.py` refuses a bundle without an identity.

Before a maintainer treats the zip as publishable, inspect it with:

```powershell
$files = Get-ChildItem -LiteralPath $Stage -Recurse -File -Force
$forbidden = @($files | Where-Object {
    $relative = [System.IO.Path]::GetRelativePath($Stage, $_.FullName).Replace('\', '/')
    $_.Extension -match '^\.(iso|prx|elf|pbp|cso|sfo|bin|edat|pmf|at3|vag|gim|psar|chd|dax|sav|key|pgf|pgd)$' -and
        $relative -notmatch '^bin/font/nk[^/]*\.pgf$' -and
        $relative -notlike 'bin/demos/*'
})
if ($forbidden.Count -ne 0) {
    $forbidden | ForEach-Object { Write-Error $_.FullName }
    throw 'forbidden package file found'
}
# Every top-level entry except source/: the recipe ran both publish-audit legs on source/, and its
# tests carry synthetic private-path strings on purpose. Fixed strings catch this machine's
# own folders in backslash, slash and JSON-escaped spelling; add any other folder you build from.
$roots = @($env:USERPROFILE, [IO.Path]::GetTempPath().TrimEnd('\')) |
    Where-Object { $_ } |
    ForEach-Object { $_; $_.Replace('\', '/'); $_.Replace('\', '\\') } |
    Sort-Object -Unique
$targets = @(Get-ChildItem -LiteralPath $Stage -Force |
    Where-Object Name -ne 'source' | ForEach-Object FullName)
$privateMatches = @(
    @(foreach ($root in $roots) { rg -a -l -i -F -- $root @targets 2>$null }) +
    @(rg -a -l -i '[A-Z]:([\\/][^\r\n]*)?[\\/](private|\.codex)([\\/]|$)' @targets 2>$null) |
        Sort-Object -Unique
)
if ($privateMatches.Count -ne 0) {
    $privateMatches | ForEach-Object { Write-Error $_ }
    throw 'private path found in package'
}
```

The extension filter exempts two project-authored, attested trees and nothing else: the player's own project fonts, `bin/font/nk*.pgf`, and the showcase demos under `bin/demos/` (their disc images, packages and PSPSDK notice), which the candidate job builds from the `showcase_prx` job's PRXs and attests with the player. The expected result is no output from the extension filter and no private-path match. An empty scan is evidence about this package only; it does not clear the repository history or the publication provenance gate.

Both publication-audit legs run inside `New-WindowsReleaseLayout`, against the exact exported bytes of each layout (#293). They need the whole export, so they come before `--assets-once` and `--stage-release-docs` ([#5987](https://github.com/Jstar269/nakagawa-recomp/issues/5987)). The first leaves each asset in the package once, and a packer refuses a layout that still holds one twice (`PORTABLE_ASSET_TWICE`). The second leaves out the files of `source/docs/media` that no page in the package shows, which are the website's, and prints their names; `source/PUBLIC_EXPORT.json` and `source/assets/release_manifest.json` still list them.

### Bundled prerequisite licensing policy

As agreed in [#5994](https://github.com/Jstar269/Nakagawa-Recomp/issues/5994#issuecomment-8146487959),
the source ZIP keeps the complete `mingw-w64-crt`, `mingw-w64-headers` and `mingw-w64-winpthreads` packages.
Unpack `mingw-w64.tar.xz` inside the ZIP to get all three. Compressing them together saves space because
they share a Git repository. Use the same liblzma version for both reproducibility runs.
Both copies of `SOURCES.txt` name the inner archive for each package. Staging checks each original file
against its pinned size and SHA-256 before packing it. Verification repeats those checks inside the archive.

The policy agreed on [#1285](https://github.com/Jstar269/nakagawa-recomp/issues/1285), implemented by the package script above:

- **Corresponding source ships with the release, not as a written offer.** The prerequisite source archive holds, for every bundled prerequisite, the source it was built from: the MSYS2 source package (`*.src.tar.zst`, with the PKGBUILD, the MSYS2 patches and the upstream source tarballs) of each MSYS2 package's pkgbase at the pinned version, the python.org source release of CPython, and the exact source inputs for CPython's Windows runtime libraries (below). It is published next to the ZIP in the same release.
- **Every bundled package is covered**, not only the copyleft ones, so no licence classification decides what ships.
- **Pins.** Each source is pinned by URL, size and SHA-256 in the `sources` list of `assets/prereq_manifest.json`, and each artifact names its entry in `source`. The MSYS2 source pins come from files whose detached package signatures (`.sig`) verified with `gpgv` against the official MSYS2 keyring; `signing_key_fingerprint` records the key. The CPython pin is python.org's release-file SHA-256, the method used for the embeddable runtime; each runtime library's `sha256_source` records how its pin was checked. Staging refuses an artifact without a pinned source (`SOURCE_UNPINNED`) and a source whose version differs from its artifact's (`SOURCE_VERSION_MISMATCH`), so a prerequisite update changes the artifact pin and its source pin together in one pull request.
- **What is left out.** The staged tree carries what a game build uses, once ([#5987](https://github.com/Jstar269/nakagawa-recomp/issues/5987), [#5997](https://github.com/Jstar269/nakagawa-recomp/issues/5997)). `tools/nk_core/prereq_fetcher.py` has the rules: `BUNDLE_REQUIRED_FILES` lists the programs, startup objects and import libraries; the headers are the ones this repository's C sources include, directly or through another header; the DLLs are the ones those programs, SDL3, SDL3_ttf and the Vulkan loader load. `tools/test_bundle_build_inputs.py` holds the lists against the build's own command and link lines. `--verify-bundle` refuses a tree that lacks a required file or holds one the rules leave out. So it has no second names of the compiler, C++ compiler, link-time optimiser, translations or GFDL-licensed manuals (`share/doc`, `share/info`, `share/man`); the source archive holds the packages' whole source, documentation included. Every package's licence and copying files stay in `prereqs/notices`, including the ones a package keeps only under `share/doc`, such as MPFR's `COPYING.LESSER`. Five MSYS2 packages carry no licence file in their binary package (`cc-libs`, `gmp`, `isl`, `mpc`, `windows-default-manifest`): staging copies the licence files named in their `source_notices`, each pinned by member path, size and SHA-256, out of their pinned source packages into `prereqs/notices/<artifact>/sources/`. `windows-default-manifest` has no licence file at all; its PKGBUILD, which declares `license=('custom:Public Domain')`, is copied instead. `prereqs/notices/SOURCES.txt`, the same text as the archive's `SOURCES.txt`, names each artifact's source file with its size and SHA-256.
- **Network.** The maintainer staging commands use `www.python.org` and `repo.msys2.org` for the pinned
  artifacts and their primary source archives. The CPython Windows library sources come from `github.com`,
  which redirects tag archive downloads to `codeload.github.com`. A release with `prereqs/` makes no
  connection ([`SETUP.md`](SETUP.md#network-use)).

The CPython 3.15.3 AMD64 embeddable package uses the source tags listed in
[CPython's Windows build script](https://github.com/python/cpython/blob/v3.15.3/PCbuild/get_externals.bat).
Each source archive matches the SHA-256 in both the
[embeddable package SBOM](https://www.python.org/ftp/python/3.15.3/python-3.15.3-embed-amd64.zip.spdx.json)
and CPython's `Misc/externals.spdx.json`.

| Library | CPython source tag | In the runtime |
| --- | --- | --- |
| OpenSSL | `openssl-3.5.10` | `libcrypto-3.dll`, `libssl-3.dll` |
| libffi | `libffi-3.4.4` | `libffi-8.dll` |
| SQLite | `sqlite-3.53.4.0` | `sqlite3.dll` |
| bzip2 | `bzip2-1.0.8` | `_bz2.pyd` |
| XZ Utils | `xz-5.8.1.1` | `_lzma.pyd` |
| zlib-ng | `zlib-ng-2.2.5` | `python315.dll` |
| Zstandard | `zstd-1.6.0` | `_zstd.pyd` |
| mpdecimal | `mpdecimal-4.0.0` | `_decimal.pyd` |
| LibTomMath | `tcl-9.0.5.0` | `libtommath.dll` |

The CPython source release covers libraries CPython carries in its own tree, including Expat 2.11.0, HACL*
and mimalloc. The pinned licence files, including Expat's `COPYING` and the LibTomMath licence from the Tcl
archive, go into `prereqs/notices/cpython-embed-amd64/sources/`. The SQLite amalgamation carries a public-domain
blessing. Staging refuses a runtime library that no pinned source accounts for (`BUNDLE_SOURCE_UNACCOUNTED`),
a pinned library absent from the runtime (`BUNDLE_SOURCE_DRIFT`), and a library pin tied to a different CPython
version (`SOURCE_VERSION_MISMATCH`).

The Microsoft Visual C++ runtime (`vcruntime140.dll`, `vcruntime140_1.dll`) has no public source. It is redistributed under the terms python.org ships with the runtime, the section "Additional Conditions for this Windows binary build" of `prereqs/notices/cpython-embed-amd64/LICENSE.txt`; staging refuses a runtime whose notice lacks that section (`BUNDLE_NOTICE_MISSING`), and `SOURCES.txt` names both files under "No public source".

## Release asset names

A release is laid out so that a catalogue launcher, which picks a download by file name, and a person read
it the same way ([#1876](https://github.com/Jstar269/nakagawa-recomp/issues/1876)). Such a launcher skips
checksum, signature, source and debug files, ranks the archives that are left, reads the platform from the
name, and refuses a file whose checksum changed after it first recorded it. The contract:

- **One player archive per OS and architecture**, with the platform in its name.
  `nakagawa-recomp-<version>-windows-x64.zip` is required.
  `nakagawa-recomp-<version>-linux-x64.tar.gz` is optional and preserves Linux executable permissions.
  Each archive requires its own `.sha256`. The Windows installer below is the only extra download
  allowed for the same platform.
- **One Android APK when shipping Android.** Use `nakagawa-recomp-<version>-android-arm64.apk`
  and its `.sha256`. Obtainium selects the APK separately from the desktop archives. Leave debug and
  showcase APKs out of the release. Follow the [Android signing steps](RELEASE_SIGNING.md) before publishing.
  Run `--scan-package` on the signed APK too ([how](#scan-for-original-game-bytes)): its build does not scan.
- **The installer, optional, beside the ZIP and never alone**:
  `nakagawa-recomp-<version>-windows-x64-setup.exe` with its `.sha256` (and optional `.minisig`). It is not a name
  a filter drops, so the contract relies on how a launcher ranks files: Quiver Launcher ranks a ZIP ahead of an
  `.exe` (its `FORMATS` list) and keeps only the best rank, so the ZIP stays the one candidate; the installer is for
  people on the release page. An installer without the same version's ZIP fails the check.
  This rests on that ranking, which has **not been verified against a running launcher**: nothing in the
  `-setup.exe` name is a word a filter drops. It is an accepted, unverified risk. Before publishing a release
  that carries both files, open it in a catalogue launcher that applies this contract (Quiver Launcher) and
  confirm it offers the ZIP only; if it offers the installer, publish the ZIP alone.
- **Every other file carries a word a name filter drops**: `.sha256` (`...zip.sha256`), `.minisig`
  (`...zip.sha256.minisig` and the post-quantum `...zip.sha256.minisig2`, the two signatures of the checksum
  file, optional), and `source`
  (`nakagawa-recomp-<version>-prerequisite-sources.zip` and its `.sha256`). The SBOMs and
  `SHA256SUMS.txt` live inside the ZIP, not beside it.
- **One version** in every name.
- **A published asset is never replaced or edited.** A changed file is a new version, so a recorded checksum
  stays true.

`--check-assets` takes either one folder that holds only the files to publish, or the files themselves. It
checks the names and exits 1 with a named problem (`ASSET_PLATFORM_DUPLICATE`, `ASSET_SECOND_ARCHIVE`,
`ASSET_PLAYER_MISSING`, `ASSET_SOURCE_MISSING`, `ASSET_SOURCE_DUPLICATE`, `ASSET_CHECKSUM_MISSING`,
`ASSET_ORPHAN`, `ASSET_INSTALLER_WITHOUT_ZIP`, `ASSET_VERSION_MIXED`, `ASSET_FILTER_MISMATCH`, `ASSET_NAME_UNKNOWN`). The recipe's
`$ArtifactRoot` also holds the staged folder, so name the files:

```powershell
python tools/stage_install.py --check-assets $Zip "$Zip.sha256" $SourceZip "$SourceZip.sha256"
```

With the installer, add `$SetupExe` and `"$SetupExe.sha256"` to that list. If the release includes
the Linux archive, add its `.tar.gz` and `.tar.gz.sha256` files as well (see
[the Linux asset-name starter task](https://github.com/Jstar269/Nakagawa-Recomp/issues/2648)).

For Android, add `$Apk` and `"$Apk.sha256"`, where `$Apk` names the signed Android package.
Check the list before signing the checksums. Check it again with `"$Zip.sha256.minisig"` and
`"$Zip.sha256.minisig2"`, for the Linux archive its `.tar.gz.sha256.minisig` and `.tar.gz.sha256.minisig2`,
and, for Android, `"$Apk.sha256.minisig"` and `"$Apk.sha256.minisig2"`.
Do both checks before attaching files to a release. The check validates names only.
`tools/test_stage_install.py` keeps the rule from drifting.

Wine and Proton: the Windows ZIP is the build used there. The smoke run and its known limits are in
[`SETUP.md`](SETUP.md#wine-and-proton).

## Record the candidate performance baseline

From v0.1.0 onward, measure the frozen candidate on the reference PC using the
[two gameplay windows and reporting convention](COMPATIBILITY.md#release-performance-baselines).
Build each title's runtime package from the same candidate as the launcher. Verify both route
landmarks with a private input replay for that runtime and mode. `SR_REPLAY` requires the
recording's executable and uses the unpaced deterministic clock. For frame-delivery measurements,
repeat the qualified inputs from the same starting state with normal real-time pacing. Verify
both landmarks each time, in Authentic and in Ace where the title has a timing package. Use the
[guarded benchmark runs from #2574, stage 4](https://github.com/Jstar269/Nakagawa-Recomp/issues/2574).

One command does the paced runs. Prepare its
[private plan](DEBUGGING.md#the-release-baseline-in-one-command-2750) before release day, and check it
against the candidate without `--baseline-out`. Then leave the PC idle and start:

```powershell
python tools/perf_attribution.py --release-baseline <private plan.json> --candidate <full candidate commit> `
    --baseline-out <private folder>
```

It refuses an invalid run by name, repeats it where that can help, and prints the table rows for the compatibility
document and the lines for the release notes. Each row says how many runs were refused. The replay check of both landmarks above stays a separate step.

For each title and mode, match the flip observations and wall-clock intervals from the same
paced run to both guarded edges. Preserve the order of events that share a VBlank. The ordered
`SR_PRESENT_TRACE` log can place observed flips relative to the guard records, and the matching
`SR_PERF_FRAMES` rows give the wall-clock intervals. Exclude runs if the guard is unavailable or
refuses the run, if the flip count or interval endpoints cannot be matched to the window, or if
there are no complete intervals. Record the reason privately and keep results pending until a
run qualifies.

Add the accepted aggregate results to the compatibility document and link that section from
the release notes. Compare releases on the same route, PC, mode and presentation settings.
When conditions change, identify the change and start a new series. Replays, saves, captures
and per-frame logs stay private.

## Clean-VM offline acceptance

This is the acceptance run for the bundled prerequisites ([#1285](https://github.com/Jstar269/nakagawa-recomp/issues/1285)) and a release gate: an ordinary user, on a machine that has never seen a development tool and has no network, goes from the release ZIP to playing their own game with no download prompt. Run it on the exact ZIP that will be published, after the package script and the checks above.

You need:

- the candidate `nakagawa-recomp-<version>-windows-x64.zip` and its `.sha256`;
- your own copy of a title listed in [`COMPATIBILITY.md`](COMPATIBILITY.md), with the files [`YOUR_OWN_GAMES.md`](YOUR_OWN_GAMES.md) asks you to supply for it;
- a fresh Windows 11 x64 virtual machine with no MSYS2, Python, Git, compiler or Vulkan SDK installed. Its display adapter must provide Vulkan with a current driver, for example Hyper-V GPU partitioning (Hyper-V needs Windows 11 Pro or Enterprise on the host); a spare physical PC with a fresh Windows install and its network cable unplugged works the same way. Without a Vulkan driver the Play step cannot pass for a reason outside #1285: record that run as `BLOCKED`, not as a bundle failure.

Steps:

1. Install Windows 11 and the GPU driver, then take a snapshot so the run can be repeated from the same state.
2. Turn networking off before copying anything: disconnect the VM's network adapter (in Hyper-V, set the adapter's virtual switch to "Not connected"). In the VM, confirm that no adapter is up, that the package hosts are unreachable, and that no toolchain is on `PATH`; a `python.exe` under `WindowsApps` is only Windows' Microsoft Store alias and does not count:

   ```powershell
   Get-NetAdapter | Where-Object Status -eq 'Up'
   Test-NetConnection repo.msys2.org -Port 443 -InformationLevel Quiet
   Get-Command python, gcc, mingw32-make -ErrorAction SilentlyContinue | Select-Object Source
   ```

   Expected: no adapter, `False`, and no toolchain.
3. Copy the ZIP, its `.sha256` and your game image into the VM without the guest network, for example with Hyper-V Enhanced Session drive redirection or an attached data disk, into a short folder such as `%USERPROFILE%\Acceptance`.
4. Check the download and extract it:

   ```powershell
   $Version = Read-Host 'Enter the release version without the leading v'
   $Zip = Join-Path $env:USERPROFILE "Acceptance\nakagawa-recomp-$Version-windows-x64.zip"
   $Expected = (Get-Content -LiteralPath "$Zip.sha256" -Raw).Split(' ')[0]
   if ((Get-FileHash -LiteralPath $Zip -Algorithm SHA256).Hash.ToLowerInvariant() -ne $Expected) { throw 'ZIP hash mismatch' }
   Expand-Archive -LiteralPath $Zip -DestinationPath (Join-Path $env:USERPROFILE 'Nakagawa')
   ```

5. Start `%USERPROFILE%\Nakagawa\bin\nakagawa_player.exe` from Explorer. Releases are not Authenticode-signed, so a SmartScreen warning is possible: record its exact text for [#1284](https://github.com/Jstar269/nakagawa-recomp/issues/1284), check the download as the release notes describe, and continue only when those checks pass. An antivirus detection or quarantine is a separate result, not something to allow: stop, record the exact detection and treat it as a failure to investigate. Neither is a download prompt.
6. Click **START SETUP WIZARD** and add your game image. On its disc page choose **Skip**, which adds the game without building it, so that the next step shows the unpacking. The player decrypts an encrypted executable itself, on this device ([Encrypted executables](SETUP.md#encrypted-executables)). If the game card names a file it could not decrypt, record the card's text.
7. Select **BUILD GAME** on the game's page. Pass: **Unpacking the build tools** appears with a progress bar, no consent card and no download prompt appear, and the build starts by itself and completes. A `PREREQUISITE_BUNDLE_INVALID` card names the damaged file: record the name, it is a failure. Any build-tool consent card is a failure.
8. Check the unpacked prerequisites with their own bundled CPython, still offline. Expected: one JSON line with `"event": "bundle-verified"` and the `file_count` recorded in the release notes.

   ```powershell
   Set-Location (Get-ChildItem (Join-Path $env:LOCALAPPDATA 'Nakagawa\data\tools') -Directory).FullName
   .\prereqs\python\python.exe -c "import runpy, sys; sys.path.insert(0, 'source'); sys.argv = ['prereq_fetcher', '--manifest', 'source/assets/prereq_manifest.json', '--verify-bundle', 'prereqs']; runpy.run_module('tools.nk_core.prereq_fetcher', run_name='__main__')"
   ```

9. Select **Play**. Pass: the title reaches its first interactive screen and accepts input.
10. Open **Settings → Third-party notices**. Pass: under **Build tools and their licenses** it lists the bundled components, and **OPEN LICENSE TEXTS** opens `%USERPROFILE%\Nakagawa\prereqs\notices`, which contains `SOURCES.txt`.
11. Repeat the commands of step 2. Expected: still no adapter up.

Report the result in the release pull request: the ZIP SHA-256, the Windows build and VM type, the GPU, the time for extraction, for unpacking the build tools and for BUILD GAME, and `PASS`, `FAIL` or `BLOCKED` for each step. Evidence about the title stays private (AGENTS.md section 5): report the title's catalog name and the step results only, with no captures, logs or paths from the run.

## Check the final Windows player with a multi-engine scanner

Before publishing, look up the SHA-256 of `nakagawa_player.exe` extracted from the final release ZIP on a
multi-engine scanner. Submit only the hash for the lookup. If a scan is needed, upload only that exact release
binary built by the project. Keep the SHA-256, scan date, detections out of the total engines, and each detecting
engine's name and label with the release records. Report each false positive to the vendor of the detecting engine.

In the release notes, point readers who get an antivirus detection to the download's checksum and build
attestation checks. If both checks pass, ask them to report the detection as a possible false positive to their
antivirus vendor. [Download guidance](FIRST_GAME.md#3-extract-and-start)

## Withdraw a harmful release

The maintainer decides whether to withdraw a release when a confirmed regression can lose or corrupt
user data, prevent startup for many users, or expose users to a security vulnerability
([withdrawal tracking issue](https://github.com/Jstar269/Nakagawa-Recomp/issues/2746)).
Only the maintainer changes GitHub releases. Contributors can draft the notice and prepare the fix.

1. **Warn users immediately.** As soon as the maintainer decides to withdraw the release, publish a
   stop-use notice with the affected version, symptoms, immediate action, and the safe version to use.
   Post it in a public issue or discussion. For a security issue, coordinate the notice through the
   [security advisory process](../SECURITY.md#how-reports-are-handled). If the signing key was
   exposed, follow the [signing key replacement procedure](RELEASE_SIGNING.md#replace-a-key).
   Mark the version withdrawn in its `docs/RELEASE_NOTES_v<version>.md` and update the current
   release references in the [README](../README.md) and [compatibility guide](COMPATIBILITY.md).
2. **Remove the download and verify.** Delete the affected GitHub release entry. Preserve the Git
   tag on the original commit, retire the version number permanently, and leave the published asset
   names and bytes intact until removal. See
   [GitHub's release deletion instructions](https://docs.github.com/en/repositories/releasing-projects-on-github/managing-releases-in-a-repository#deleting-a-release).
   From a signed-out session, confirm that the public Releases API omits the affected version and
   that each packaged asset is unavailable. Record removal as verified only when both checks
   succeed. If a check fails, the feed still lists the release, or an asset remains downloadable,
   keep the warning visible, record removal as unconfirmed, and retry or escalate.
3. **Publish the fix under a new version.** Build a new patch release, include a regression check
   for the original problem, and run the normal packaging, signing, and acceptance steps in this
   guide and the [release signing guide](RELEASE_SIGNING.md). Link the fixed version from the
   withdrawal notice and identify the withdrawn version in the replacement's release notes.

### If you already installed the affected version

Close the affected player and start the last safe version from its own installation folder. If
needed, download that version from the link in the withdrawal notice and install it separately.
A newer ZIP unpacks into a new folder and leaves per-user data where it is.

If the older player refuses a settings or controls file written by the affected version, close
both players. In the [user data folders](RUNTIME_PACKAGING_ARCHITECTURE.md#7-per-user-data-formats-and-versions), copy the current file
somewhere safe, then copy the compatible `<file>.v<version>.bak` over the original filename.
Keep the backup and the saved copy. If no compatible backup exists, follow the withdrawal
notice for that version before changing any files. The
[per-user schema rules](RUNTIME_PACKAGING_ARCHITECTURE.md#7-per-user-data-formats-and-versions)
list the files that have versioned backups.

### What players see when they check for updates

The [update checker](../src/player/update_check.h) asks GitHub for the single full release
selected as **Latest** (`releases/latest`). Publish a new Early Release as a full release and
select it as **Latest** on GitHub. If GitHub keeps an older release selected, the updater keeps
seeing that older version. Publish Nightlies as pre-releases so they stay out of the Latest
selection. The updater also skips a version named with a date (`0.1.1-20261225`, a Nightly's
name). v0.0.x players read the ten newest entries and
still count pre-releases. On a fresh successful check
after the release entry is gone, an older player can be offered the next eligible version above
its own. A player already running the withdrawn version only offers an update when a higher
version is available. It continues running its installed build and has no withdrawal alert or
automatic downgrade. The withdrawal notice supplies the rollback instructions until the fix ships.

## Nightly dev builds

Every night at 06:20 UTC, [`nightly.yml`](../.github/workflows/nightly.yml) builds the newest `main` for Windows and
Linux and, once signed, Android. It puts the packages on one pre-release, `nightly`
([#5104](https://github.com/Jstar269/Nakagawa-Recomp/issues/5104)). It skips a night without a new commit, unless
a manual run sets `force`. Nobody has tested such a build, and it is no release candidate: nothing in the procedure
above is replaced by it.

**What is in it.**

- `nakagawa-recomp-nightly-<YYYYMMDD>-<first 7 of the commit>-windows-x64.zip` and `-linux-x64.tar.gz`, each with
  its `.sha256`. The date is the build's, in UTC.
- The player with its libraries, `source/` as that commit has it and, for Windows, the build tools in `prereqs/`.
  The release's own writer (`tools/stage_install.py --portable-zip` and `--portable-tar`) makes both files, with its audit.
- An empty `bin/portable.txt`, so a dev build keeps its library, saves and settings in its own `bin/data`
  ([portable mode](SETUP.md#portable-mode-portabletxt)).
- The player shows the version of `main`, such as `v0.1.1-dev`, with the commit's date. **About** and a problem
  report also name the commit.

**What a release has and a nightly has not:** the showcase demos, the release notes and other reader pages, the
SBOMs, the installer, the `.minisig` signatures, the trusted provenance attestation, and the
[scan for original game bytes](#scan-for-original-game-bytes), whose inputs are private. A nightly has GitHub's
build attestation instead: `gh attestation verify <file> --repo Jstar269/Nakagawa-Recomp`.

**What it must pass.** Each finished desktop package goes to a fresh machine. There its checksums and the two scans of
[Recreate the package](#recreate-the-package) run, for forbidden files and for private paths. Then the packaged player
draws a page without a window and builds a source-owned title with `--prepare`. On Linux it must then present eight frames of that title under Xvfb.
On Windows the only build tools it can
find are the package's own, which it unpacks itself. It must leave nothing in the user's own folders. If anything fails, nothing is
published and the last build stays.

**How it is published.** There is one tag and one pre-release, both renewed in place: the title says that
the build is being updated, the new files go up, the tag moves forward, the old files go, and only then the title
names the new build. The next night finishes a run that stopped in between. The job touches no other tag or release and never marks the nightly as the latest release, so the
player's update check never offers it. The text of the page is in the workflow's last step. In a clone that already has
the `nightly` tag, `git fetch --tags` refuses to move it; that is expected.

**Source code of the bundled build tools.** While the latest release pins the same prerequisites, the page links that
release's `-prerequisite-sources.zip`. Otherwise the nightly carries an archive of its own.

**Android** ([#6302](https://github.com/Jstar269/Nakagawa-Recomp/issues/6302)).
With the [nightly key](RELEASE_SIGNING.md#the-key-for-nightly-android-apps) set up, the same page carries
`nakagawa-recomp-nightly-<YYYYMMDD>-<first 7 of the commit>-android-arm64.apk` and its `.sha256`.
The APK passes the release's 16 KB checks. The signer checks its ID, labels, version, signature and alignment.
The [nightly app](ANDROID_DEVELOPMENT.md#the-nightly-apk) updates the previous nightly in place.
The channel choice in Settings is still open.

## Attribution boundary

`NOTICE.md`, `third_party/licenses/`, `assets/release_manifest.json`, `assets/upstream/`, and the vendored ATRAC3+ license record attribution and third-party license data for a release candidate. The packaged native binaries also require the generated `THIRD_PARTY_NOTICES` bundle and `RELINK.md` described above.
