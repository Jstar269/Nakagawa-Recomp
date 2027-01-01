# Release signing

Status: CURRENT. The player's **DOWNLOAD** on Settings > Updates fetches a release only when that release's
checksum file carries two valid signatures, one from each of the project's two update-signing keys, and the
public halves of both keys are built into the player. One key is Ed25519; the other is post-quantum,
SLH-DSA-SHA2-128s (FIPS 205). This page is the owner's procedure: making the keys, keeping them, signing each
release, and replacing a key. The signing tool is [minisign](https://github.com/jedisct1/minisign) 2.0.0 or
later. The player reads minisign's Ed25519 format (`nk_minisign_verify` in `src/core/nk_sig.c`; minisign 2 still
writes it with `-E`) and minisign 2's SLH-DSA format (`nk_minisign2_verify`, same file). Signing happens on an
offline machine. Private release keys and passwords stay out of the repository and CI.

## What is signed and what the player checks

Each release gets two signatures of the ZIP's checksum file `nakagawa-recomp-<version>-windows-x64.zip.sha256`,
attached to the release beside it:

- `nakagawa-recomp-<version>-windows-x64.zip.sha256.minisig`, made with the Ed25519 key;
- `nakagawa-recomp-<version>-windows-x64.zip.sha256.minisig2`, made with the SLH-DSA key.

The ZIP itself is not signed directly; its SHA-256 is in the signed file. A release with the Linux archive
signs its checksum file, `nakagawa-recomp-<version>-linux-x64.tar.gz.sha256`, the same way, with both keys
(`.tar.gz.sha256.minisig` and `.tar.gz.sha256.minisig2`): the Linux player checks it exactly as the Windows
player checks the ZIP's before it downloads and installs an update
([#5102](https://github.com/Jstar269/Nakagawa-Recomp/issues/5102)). The [Android APK](#sign-the-apk) also
has both signatures on its checksum file, separate from Android's own APK signature.

**Why two.** The player needs both signatures to hold (#3949). A forger must then break Ed25519 *and* SLH-DSA.
SLH-DSA rests only on SHA-256, so a future quantum computer that breaks Ed25519 does not let anyone sign an
update; and the Ed25519 check, which has years of use behind it, still guards the download if the newer
SLH-DSA reader or minisign's new format ever turns out to have a flaw. The cost is one more file per signed checksum
(about 10.6 KB) and a second key to keep.

When the user selects **DOWNLOAD**, the player (`src/player/update_check.c`):

1. stops before any request if the build lacks either update-signing key, or if the release lists no checksum
   file or lacks the `.minisig` or the `.minisig2`;
2. fetches the checksum file, the `.minisig` (each at most 4096 bytes) and the `.minisig2` (at most 20480 bytes)
   from the release's own download URLs;
3. checks the `.minisig`: its key ID is the built-in Ed25519 key's, the signature is valid for the exact bytes
   of the checksum file (the default prehashed `ED` form, or the legacy `Ed` form of `minisign -l`), and the
   global signature over the trusted comment is valid;
4. checks the `.minisig2`: it is an `SL` signature, its key ID is the built-in SLH-DSA key's, and its SLH-DSA
   signature (context `minisign`) is valid for the SHA-256 of the exact bytes of the checksum file followed by
   the trusted comment;
5. only then reads the checksum file, which must name this release's ZIP, Linux archive or APK. The name carries the version,
   so a validly signed checksum file of another release, served under a newer tag, names another file and is
   refused (`UPDATE_CHECKSUM_WRONG_FILE`). That is the rollback and swap check: it relies on the signed bytes,
   not on the trusted comment, so it holds whatever comment a release was signed with;
6. fetches the file and keeps it only if its SHA-256 matches, and matches GitHub's own digest of the asset when
   GitHub lists one.

Any failure stops the download with a card in plain words. The card offers the release page, except when
the signature is wrong or made with an unknown key, the download does not match its SHA-256, or the signed checksum and
GitHub's own disagree: the player does not send anyone to a release it has a reason to distrust. The signature
codes: `UPDATE_NO_SIGNING_KEY` (this build lacks a key), `UPDATE_SIGNATURE_MISSING` (the release lacks one or both
signatures; a release signed only the Ed25519 way is refused), `UPDATE_SIGNATURE_UNREADABLE` (a signature file
is not in its minisign form, or the two are swapped), `UPDATE_SIGNATURE_UNKNOWN_KEY` (signed with another key)
and `UPDATE_SIGNATURE_INVALID` (the checksum file or the trusted comment was changed). The player checks the
trusted comment's signature but not its text.

The signatures prove that the checksum file is the one the keys' holder signed. They do not stop someone who
controls the release list on GitHub from hiding a newer release, and they do not cover the release notes or
the release page.

## The public keys in the build

The public keys are two files, each exactly as minisign writes it: an `untrusted comment:` line naming the key
ID, then one base64 line.

| File | Made by | Key line starts with |
| --- | --- | --- |
| `assets/update_signing_key.pub` | `minisign -G -E` (Ed25519) | `RW` (base64 of `Ed`) |
| `assets/update_signing_key_pq.pub` | `minisign -G` (SLH-DSA-SHA2-128s, minisign 2's default) | `U0` (base64 of `SL`) |

The Makefile and `CMakeLists.txt` read them at build time and compile their key lines into the player as
`NK_UPDATE_SIGNING_KEY` and `NK_UPDATE_SIGNING_KEY_PQ`. The files are the only input, so two builds of one
commit carry the same keys. A file that is there but is not a minisign public key of its kind stops the build
("is not a minisign public key"; for the SLH-DSA file the Makefile says "is not a minisign 2 SLH-DSA public
key"), and so does one file without the other ("committed together or not at all").

Both files are in the repository since v0.1.0. A build without them, as v0.0.4 and earlier are, carries no key.
Such a player still checks for updates and shows the newer version, but says "This build can't check update
signatures" and offers only the release page; a download it is asked for fails with `UPDATE_NO_SIGNING_KEY`
before any request. There is no placeholder key:
each file holds the owner's real public key or does not exist.

`mingw32-make --no-print-directory native-core-tests` runs `test_update_check`, which, when the files are
there, checks that the keys the build embedded read back and that they verify v0.1.0's published signatures.

## Make the keys

Do this once, on a machine that is offline and stays offline while the secret keys are in use.

1. Download minisign 2.0.0 or later from [its releases page](https://github.com/jedisct1/minisign/releases) on
   another machine and check the archive's signature as the minisign README describes, with the public key
   published there. Copy it to the offline machine. minisign 0.12 and earlier cannot make or check the
   SLH-DSA key.
2. Make the two key pairs. `-E` makes the Ed25519 one; without it, minisign 2 makes an SLH-DSA one:

   ```powershell
   minisign -G -E -p update_signing_key.pub -s nakagawa-update.key
   minisign -G -p update_signing_key_pq.pub -s nakagawa-update-pq.key
   ```

   minisign asks for a password for each, which encrypts its secret key file. Use a long passphrase of several
   random words for each, and keep them in a password manager, apart from the key files.
3. Check the kinds: the second line of `update_signing_key.pub` starts with `RW`, and the second line of
   `update_signing_key_pq.pub` starts with `U0`. If they are the other way round, the build refuses them; make
   them again.
4. Keep `nakagawa-update.key` and `nakagawa-update-pq.key` on the offline machine and on two removable drives,
   for example `<drive>:\nakagawa-update.key`, stored in different places. Never put them in the repository,
   CI secrets, a cloud-synced folder, email or chat. Losing a key file or its password means replacing that
   key (see [Replace a key](#replace-a-key)).
5. Bring only `update_signing_key.pub` and `update_signing_key_pq.pub` to the development machine and commit
   them, unchanged and in one commit, as `assets/update_signing_key.pub` and `assets/update_signing_key_pq.pub`.
   They are new public paths, so they need provenance admission like any other. Note both key IDs (the 16
   hexadecimal digits in each first line) in the next release notes.

## Sign a release

After the package step in [`PREVIEW_RELEASE.md`](PREVIEW_RELEASE.md#recreate-the-package) writes
`nakagawa-recomp-<version>-windows-x64.zip.sha256`:

1. Copy that `.sha256` file, and nothing else, to the offline machine.
2. Sign it twice, once with each key, with the same trusted comment:

   ```powershell
   minisign -Sm nakagawa-recomp-<version>-windows-x64.zip.sha256 -s <drive>:\nakagawa-update.key `
       -t "nakagawa-recomp <version> windows-x64 zip checksum"
   minisign -Sm nakagawa-recomp-<version>-windows-x64.zip.sha256 -s <drive>:\nakagawa-update-pq.key `
       -t "nakagawa-recomp <version> windows-x64 zip checksum"
   ```

   minisign picks the signature's kind and file name from the key: the Ed25519 key writes
   `nakagawa-recomp-<version>-windows-x64.zip.sha256.minisig` in the default prehashed form (do not add `-l`),
   and the SLH-DSA key writes `nakagawa-recomp-<version>-windows-x64.zip.sha256.minisig2`. Keep the trusted
   comment to one short line.
3. Copy both signature files back and check each against its committed public key, naming the signature file:

   ```powershell
   minisign -Vm nakagawa-recomp-<version>-windows-x64.zip.sha256 -p assets/update_signing_key.pub `
       -x nakagawa-recomp-<version>-windows-x64.zip.sha256.minisig
   minisign -Vm nakagawa-recomp-<version>-windows-x64.zip.sha256 -p assets/update_signing_key_pq.pub `
       -x nakagawa-recomp-<version>-windows-x64.zip.sha256.minisig2
   ```

   Expected: a verified message and the trusted comment from each.
4. Attach the `.sha256`, the `.sha256.minisig` and the `.sha256.minisig2` to the release next to the ZIP. Do
   not change the `.sha256` after signing, not even its line ends: both signatures cover its exact bytes.
5. With the Linux archive, repeat steps 1 to 4 for `nakagawa-recomp-<version>-linux-x64.tar.gz.sha256`, with
   the trusted comment `nakagawa-recomp <version> linux-x64 tar.gz checksum`, and attach its three files next
   to the archive.

### Check the v0.1.1 update on Windows

For v0.1.1 the owner signs `nakagawa-recomp-0.1.1-windows-x64.zip.sha256` with both release keys
offline as above. Keep both private keys out of CI.

1. After publication, start the player from the v0.1.0 ZIP on Windows 11 x64. In **Settings > Updates**,
   choose **Check for updates**, then **DOWNLOAD**. The player must verify both signatures with its
   built-in keys, download the v0.1.1 ZIP and check its SHA-256 against the signed file.
2. Choose **INSTALL**. Start `bin\nakagawa_player.exe` from the new folder. Check that
   **Settings > Updates** shows 0.1.1 as the running version.
3. Test refusals offline with the v0.1.0 Windows UI test build. Point `NK_UI_TEST_UPDATE_DIR` at a
   folder with GitHub's `releases/latest` response saved as `releases.json`, the v0.1.1 ZIP, its
   checksum and both signatures. Leave out key files so the player uses its built-in keys. Repeat
   the download with intact copies first, then change one file at a time. A changed checksum or a
   wrong signature of either kind must stop the download before the player requests the ZIP.
   A changed ZIP must fail the checksum check. In each case the player must refuse to install.
4. Post the v0.1.1 release record on [#4978](https://github.com/Jstar269/Nakagawa-Recomp/issues/4978).
   Give the Windows version, both player versions and the result of each step, including each refusal.

## Replace a key

Both public keys are compiled into each player, so a player trusts exactly the keys it was built with. These
rules hold for either key; replace one without touching the other, and commit its new `.pub` in place of the
old one.

- **Planned change.** Make the new key pair as above and commit the new `.pub`. The first release built with
  the new key is signed with the **old** key, so installed players can download it; every release after it is
  signed with the new key. Players older than that release see "Signed with another key" for later releases
  and get no link to the release page, so keep the changeover release as the newest one for a while before
  publishing the next.
- **The test that holds a signed release.** `test_published_release` in `tests/native/test_update_check.c` checks
  v0.1.0's signatures with the keys in the build, so the commit that replaces a key takes that test out, and the
  first release signed with the new key brings it back with that release's checksum file and signatures.
- **Lost key or password.** Make a new key pair, commit it and sign the next release with it. Installed players
  refuse that release ("Signed with another key") and don't offer its release page, so users have to download it by
  hand once, from the project's page on GitHub. Say so in the release notes and where users are told of releases.
- **Leaked key.** Do the same as for a lost key, and also publish a security advisory naming the leaked key ID.
  A leaked key alone does not let anyone sign an update the player accepts, because the other key's signature
  is still needed; replace it anyway, before the other key could leak too. Players built with the leaked key
  keep trusting it until their users update by hand, so the advisory tells users to download the new version
  from the release page.

## Sign the Windows binaries (Authenticode)

This is a separate signature. The minisign signatures above protect the player's update download.
An Authenticode signature is what Windows reads: it names the publisher in the file's Properties and in
SmartScreen. Releases through v0.1.0 lack that signature. The release notes explain the SmartScreen prompt. The procedure below
applies once the maintainer has a code-signing certificate. It signs on the maintainer's machine:
no certificate, key or password is in the repository, CI or a script argument.

**Status ([#1284](https://github.com/Jstar269/nakagawa-recomp/issues/1284)).** The project takes only a free signing
route; a paid certificate is out of scope. No free route to a publicly trusted Authenticode certificate is in place,
so releases ship unsigned until one is. That does not weaken the other checks: the SHA-256, `.minisig` and
`.minisig2` of the checksum file above, the SLSA build attestations (`gh attestation verify`) and the reproducible
package let anyone check what they downloaded, and the release notes explain the SmartScreen prompt. A self-signed certificate is not
a route: Windows does not trust it, so it would not remove the prompt. When a free route exists, only the
**Requirements** step below changes.

**What is signed.** `bin/nakagawa_player.exe` and `bin/production_smoke.exe`, the two executables this
project builds. Third-party DLLs keep the bytes their upstream shipped. The showcase demo executables under
`bin/demos/` stay unsigned: each demo's `completion-manifest.json` lists its executable's SHA-256, and the
player hides a demo whose file no longer matches.

**What the attestations cover.** The SLSA Build L2 attestations cover the bytes the workflow built, which
are unsigned. A signature changes a file's SHA-256, so `gh attestation verify` passes on the unsigned file and
fails on the signed one. Re-keying `bin/runtime-manifest.json` (below) changes a third attested file the same
way. The tool therefore writes `signing-record.json` at the package root: the unsigned and the signed SHA-256
of each signed file, the attested and the refreshed SHA-256 of the runtime manifest, and the signer. For an older
attested bundle with no original runtime manifest, the original inventory digest is explicitly `null`.
Keep the complete verified pre-sign bundle to substantiate that absence and the original executable hashes.
A downloader checks the attestations on the unsigned bundle, which the maintainer keeps with the release
records (a workflow artifact expires after 90 days), and matches its hashes to the record. The release notes
say so.

**Requirements.** The Windows SDK (`signtool.exe`), PowerShell 7.6 or later, Python on `PATH` (or
`$env:PYTHON`) for the runtime manifest, and one of:

- a code-signing certificate in a Windows certificate store, chosen by its SHA-1 thumbprint. A certificate on a
  hardware token or behind a cloud signing provider's key storage provider shows up there too;
- a cloud signing provider that signtool drives through a plug-in: pass its `/dlib` and `/dmdf` arguments
  with `-ExtraSigntoolArgument`.

A certificate file (`.pfx`) is imported into the store as non-exportable first. The script does not take
passwords.

**Steps.** On the signing machine, make a copy of the verified attested bundle outside the release layouts.
Set `$ApprovedBundle` to that copy and sign it before assembling either layout in
[the portable release recipe](PREVIEW_RELEASE.md#recreate-the-package). Both layouts, their SBOMs and
checksums, and the content audit then use the same verified signed bytes. The ZIP includes the approved
`signing-record.json` at its root. The audit checks its recorded final hashes against the two signed
executables and refreshed runtime manifest.

```powershell
pwsh tools/sign_release_binaries.ps1 -Stage $ApprovedBundle -Thumbprint <certificate SHA-1 thumbprint> `
    -TimestampUrl <RFC 3161 timestamp service URL>
```

The script refuses a stage that is already signed or has a `signing-record.json`, signs with SHA-256 digests
and an RFC 3161 timestamp, checks every file with `signtool verify /pa /all`, refreshes
`bin/runtime-manifest.json` and verifies it, and writes `signing-record.json`. The timestamp service is the
maintainer's choice. To check a package again later, run the script with `-VerifyOnly`.

`-TestCertificate` rehearses the steps with a self-signed certificate (no timestamp, no trust check). Such a
package is never published.

Signing the binaries in the attestation workflow, so that the attestation covers the signed bytes, needs the
key to be reachable from CI. That is a separate decision and is not part of this procedure.

**If a step fails**, the script restores the unsigned executables and the previous runtime manifest and
removes the record, so the stage is either untouched or completely signed.

**Reproducibility.** An unsigned package is byte-for-byte reproducible
([check](PREVIEW_RELEASE.md#check-that-the-package-is-reproducible)). Two signed runs differ in the two
signatures (each timestamp is different) and in everything that describes the signed bytes: the three SBOMs,
`bin/runtime-manifest.json`, `SHA256SUMS.txt` and `signing-record.json`. Check a signed package by building the
same inputs unsigned and comparing it with the unsigned bundle's hashes in `signing-record.json`.

## Android APK

The Android app is released as an APK
([#4004](https://github.com/Jstar269/Nakagawa-Recomp/issues/4004)), signed with the owner's Android
signing key: a third key, apart from the two minisign keys, made and kept the same way. Android reads
the APK's signature, not minisign's: it installs only a signed APK, and it installs an update only
when the update is signed with the certificate of the installed copy. The in-app update check on
Android (Experimental, [`ONLINE_FEATURES.md`](ONLINE_FEATURES.md#update-check)) downloads the APK only
after the release's `.sha256` file verifies against both update-signing keys and the APK matches it, and
hands it to the system installer only when it is signed with the installed app's certificate. An update
can also be installed by hand or through a tool such as Obtainium, which reads the release's assets and
checks the same certificate.

**The same certificate signs every release, forever.** An APK signed with another key does not
install over the old one: the user has to uninstall the app, and its data (the user's saves,
settings and imported discs) does not carry over. Losing the keystore or its password therefore
costs every user their data on the next update; keep two backups.

### Make the APK key

Once, on the offline machine, with `keytool` from a JDK 17 or later:

```powershell
keytool -genkeypair -v -keystore nakagawa-android.keystore -storetype PKCS12 -alias nakagawa `
    -keyalg RSA -keysize 4096 -validity 36500 -dname "CN=Nakagawa Recomp"
```

`keytool` asks for the keystore's password (a PKCS12 keystore uses it for the key too). Use a long
passphrase of several random words and keep it in a password manager, apart from the file. Keep
`nakagawa-android.keystore` on the offline machine and on two removable drives stored in different
places, as the minisign keys are; never in the repository, CI secrets, a cloud-synced folder, email
or chat. Then print the certificate's SHA-256 fingerprint and publish it once, in the README and the
first release's notes, so that users and Obtainium can pin it:

```powershell
keytool -list -v -keystore nakagawa-android.keystore -alias nakagawa
```

### Sign the APK

1. Build `app-release-unsigned.apk` from the release's commit by
   [`ANDROID_DEVELOPMENT.md`](ANDROID_DEVELOPMENT.md#the-release-apk), run its 16 KB check, and
   check that a second build of the commit gives the same bytes
   ([how](ANDROID_DEVELOPMENT.md#check-that-the-release-apk-is-reproducible)). Copy that APK, and
   nothing else, to the offline machine.
2. Sign it there with `apksigner` from the Android SDK's build-tools, which asks for the passwords
   and picks the signature schemes from the APK's minimum API level. For API 30, build-tools
   37.0.0's `apksigner` writes a v3 signature alone, which every device the app installs on reads:

   ```powershell
   apksigner sign --ks <drive>:\nakagawa-android.keystore --ks-key-alias nakagawa `
       --out nakagawa-recomp-<version>-android-arm64.apk app-release-unsigned.apk
   apksigner verify --verbose --print-certs nakagawa-recomp-<version>-android-arm64.apk
   ```

   Expected: `Verifies`, and the published SHA-256 fingerprint as the signer's certificate digest.
3. Copy the signed APK back to the development machine, into the current folder of the PowerShell 7
   session that ran the package step in [`PREVIEW_RELEASE.md`](PREVIEW_RELEASE.md#recreate-the-package),
   where `$Zip` and `$SourceZip` name the release's other files. Write the APK's checksum file there
   the way the ZIP's is written: one line with the SHA-256 in lower case, two spaces and the file name
   alone, in UTF-8 without a byte-order mark:

   ```powershell
   $Apk = 'nakagawa-recomp-<version>-android-arm64.apk'
   $ApkHash = (Get-FileHash -LiteralPath $Apk -Algorithm SHA256).Hash.ToLowerInvariant()
   "$ApkHash  $(Split-Path -Leaf $Apk)" | Set-Content -LiteralPath "$Apk.sha256" -Encoding utf8NoBOM
   ```

   Then check that `$Apk` names the APK you copied back and that the checksum file holds that APK's
   hash. If the name in step 2's `--out` differs from `$Apk`, `Get-FileHash` fails but the last line
   still writes a checksum file with no hash, and a hash left from an earlier run would not be this
   APK's. If this check stops with an error, sign nothing: fix the name in step 2, or `$Apk`, and
   write the file again.

   ```powershell
   foreach ($File in $Apk, "$Apk.sha256") {
       if (-not (Test-Path -LiteralPath $File -PathType Leaf)) { throw "There is no file named $File here." }
   }
   [string]$Line = Get-Content -LiteralPath "$Apk.sha256" -Raw
   if ($Line -cnotmatch ('^[0-9a-f]{64}  ' + [regex]::Escape((Split-Path -Leaf $Apk)) + '\r?\n?$')) {
       throw "$Apk.sha256 is not one line of a lower-case SHA-256, two spaces and the APK's name."
   }
   if ($Line.Substring(0, 64) -cne (Get-FileHash -LiteralPath $Apk -Algorithm SHA256 -ErrorAction Stop).Hash.ToLowerInvariant()) {
       throw "$Apk.sha256 does not hold the SHA-256 of $Apk."
   }
   ```

   Before anything is signed, check the names of the release's whole list, as
   [Release asset names](PREVIEW_RELEASE.md#release-asset-names) gives it, with the APK and its
   `.sha256` added (and the Linux archive and the installer with their `.sha256`, if the release
   carries them). The check reads names only and needs no signature, so this list passes when every
   name is right. A mistyped APK name fails it here (`ASSET_NAME_UNKNOWN`, or `ASSET_VERSION_MIXED`
   for another version), before an offline session is spent on it:

   ```powershell
   python tools/stage_install.py --check-assets $Zip "$Zip.sha256" $SourceZip "$SourceZip.sha256" $Apk "$Apk.sha256"
   ```

   Then sign `nakagawa-recomp-<version>-android-arm64.apk.sha256` twice and check both signatures,
   as the ZIP's checksum file is signed in [Sign a release](#sign-a-release), with the trusted
   comment `nakagawa-recomp <version> android-arm64 apk checksum`. The signatures let a person check
   the download by hand.
4. Check the names again with the signatures added, over the same whole list. The check covers the
   whole release: run on the APK's files alone it reports `ASSET_PLAYER_MISSING` and
   `ASSET_SOURCE_MISSING`, because every release carries the Windows ZIP and the source archive.

   ```powershell
   python tools/stage_install.py --check-assets $Zip "$Zip.sha256" "$Zip.sha256.minisig" "$Zip.sha256.minisig2" `
       $SourceZip "$SourceZip.sha256" $Apk "$Apk.sha256" "$Apk.sha256.minisig" "$Apk.sha256.minisig2"
   ```

   Then attach the APK, its `.sha256`, `.sha256.minisig` and `.sha256.minisig2` to the release. Attach
   no other `.apk` (a debug or showcase APK would match Obtainium's pattern too).

Instead of step 2, the owner's own signing machine can let Gradle sign the release build: the four
settings in [`ANDROID_DEVELOPMENT.md`](ANDROID_DEVELOPMENT.md#the-release-apk) name the keystore
and alias, with both passwords in the environment, and Gradle writes `app-release.apk`, signed with
the v2 scheme. Either route's APK updates the other's, because Android compares the certificate, not
the scheme. Hosted CI never signs the normal app.

## The key for nightly Android apps

The owner does this once with PowerShell 7.4 or later, a JDK on PATH and `gh` signed in.
Use a private folder outside the checkout and an encrypted USB drive. Never use the release key.

The `nightly-android` environment already allows only the `main` branch. **Only for a new environment**,
set that rule before adding secrets.

```powershell
$api = 'repos/Jstar269/Nakagawa-Recomp/environments/nightly-android'
'{"deployment_branch_policy":{"protected_branches":false,"custom_branch_policies":true}}' |
    gh api -X PUT $api --input - --silent
gh api -X POST "$api/deployment-branch-policies" -f name=main -f type=branch --silent
```

Run this block once. If an upload fails, retry with the saved files. Keep the drive offline.

```powershell
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true
$repo = 'Jstar269/Nakagawa-Recomp'
$dir = Join-Path $HOME 'nakagawa-keys\nightly-android'
$usb = Read-Host 'Folder on the USB drive for the second copy'
New-Item -ItemType Directory -Path $dir | Out-Null
icacls $dir /inheritance:r /grant:r "$([Security.Principal.WindowsIdentity]::GetCurrent().Name):(OI)(CI)F" | Out-Null
$key = Join-Path $dir 'nakagawa-nightly.keystore'
$cert = Join-Path $dir 'nakagawa-nightly.cer'
$env:NK_NIGHTLY_PASS = [Convert]::ToHexString([Security.Cryptography.RandomNumberGenerator]::GetBytes(32))
try {
    keytool -genkeypair -keystore $key -storetype PKCS12 -alias nakagawa-nightly -keyalg RSA `
        -keysize 4096 -validity 12775 -dname 'CN=Nakagawa Nightly' -storepass:env NK_NIGHTLY_PASS
    [IO.File]::WriteAllText("$dir\password.txt", $env:NK_NIGHTLY_PASS)
    keytool -exportcert -keystore $key -alias nakagawa-nightly -file $cert -storepass:env NK_NIGHTLY_PASS
    Copy-Item $dir $usb -Recurse
    [Convert]::ToBase64String([IO.File]::ReadAllBytes($key)) |
        gh secret set NK_NIGHTLY_ANDROID_KEYSTORE --env nightly-android --repo $repo
    $env:NK_NIGHTLY_PASS | gh secret set NK_NIGHTLY_ANDROID_PASSWORD --env nightly-android --repo $repo
    (Get-FileHash $cert -Algorithm SHA256).Hash.ToLowerInvariant()
} finally { Remove-Item Env:NK_NIGHTLY_PASS }
```

Put only the printed public hash in `NK_NIGHTLY_ANDROID_CERT_SHA256` in
[`nightly.yml`](../.github/workflows/nightly.yml). Keep both secrets at environment scope only.
If the key or password is lost, use a new app ID or have people reinstall and risk losing their data.

Someone with the key and password can sign a false nightly update.
If installed, it could read or erase the nightly app's saves.
The key alone gives no right to publish on GitHub.
Android keeps the normal app's data under a separate ID.
Even an APK made with the normal ID cannot update it without its own release certificate.

## Tests

The tests never touch the internet and never sign with the update-signing keys. `tests/native/test_nk_sig.c` checks
`nk_minisign_verify` against real minisign 0.12 output made with a TEST-ONLY key whose secret half was deleted,
and `nk_slhdsa_sha2_128s_verify` against NIST's ACVP SLH-DSA-SHA2-128s known answers (key generation, signing
and the accept and reject cases of signature verification, from `usnistgov/ACVP-Server` at revision
`c719d09ba78c58c8a2083f0967c23fafb2e088bc`). It checks `nk_minisign2_verify` on `.minisig2` files written in
minisign 2.0.0's format by a TEST-ONLY signer. `tests/native/test_update_check.c` also holds one real release's
files, v0.1.0's Windows checksum file with the `.minisig` and the `.minisig2` that the `minisign` program made with
the update-signing keys. It checks them through the player's own functions with the public keys the build embeds, and
refuses them after one changed character
([#4978](https://github.com/Jstar269/nakagawa-recomp/issues/4978)). No test downloads or installs that release's
283 MB ZIP. `tests/native/test_update_check.c` and `tests/native/test_player_ui.py` sign with TEST-ONLY keys derived
from a fixed label at run time: valid `ED`, `Ed` and `SL` signatures, a changed checksum file or trusted
comment, another key ID, another key, cut or garbled base64, a missing `.minisig` or `.minisig2` (a release
signed only the Ed25519 way included), the two swapped, a build without both keys, and another release's
signed checksum file.
