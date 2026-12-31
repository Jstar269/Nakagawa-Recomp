# Failure codes

Every failure Nakagawa Recomp reports carries a stable code. This page lists all of them, grouped
by the pipeline stage that produces them, and says what each one means.
[`assets/failure_codes.json`](../assets/failure_codes.json) is the machine-readable form of the
same list. `tools/test_failure_codes.py` checks that this page, that file and every program that
emits a code agree, so a code that appears in a report, a log or the player is always listed
here.

## How codes work

- **Stable.** A code is never renamed, and its meaning never changes. When nothing emits a code
  any more it moves to the `retired` list in `failure_codes.json` and is not reused.
- **Named, not bucketed.** There is no "unclassified" code. When a stage stops for a reason no
  more specific code covers, the code says what is known: `ANALYZER_INTERNAL_ERROR`, for
  example, means the analyzer itself failed (a defect in Nakagawa), not that the game is
  unsupported.
- **One stage each.** Each code belongs to one stage, the place in the pipeline where it
  normally stops a title. Some codes can also stop an earlier or later stage: the import-table
  codes, for example, can stop the import stage when a guest module's table is planned there.

The stages, in pipeline order:

| Stage | What runs | Bring-up report stage |
| --- | --- | --- |
| `inspect` | Reading the disc image, its title information and its executable layout | `inspect` |
| `decrypt` | Built-in decryption of the game's own executable and modules, or a separate updater font import | game decryption runs before `inspect` |
| `import` | Staging the game's files and guest modules and planning their load addresses | `prepare_import` |
| `analyze` | Finding the code, imports and executable regions in the executable and modules | `analyze` |
| `codegen` | Generating C from the analyzed code | `codegen` |
| `compile` | Compiling the generated C with the runtime | `compile` |
| `package` | Assembling the runnable package | `build_package` |
| `run` | Launching the package and watching the game start | `launch` |
| `host` | The player and the tools themselves: downloads, updates, settings, the library | none |

## Where codes appear

`tools/test_production_smoke.py` forces one failure at each of the seven bring-up stages
and checks both the report code and the explanation printed by `nk_cli.py bringup`.
It tests a disc that fails decryption separately. `tools/test_player_package_route.py`
checks the player's `--prepare` output for each build stage.

The **Where** column of each table names the places a code can appear:

| Name | Where |
| --- | --- |
| `report` | The bring-up report's `failure_class` (`nk_cli.py bringup`, [`assets/bringup_report.schema.json`](../assets/bringup_report.schema.json)). `tools/library_build.py`, `tools/library_sweep.py` and `tools/title_qualification.py` record the same value. |
| `route` | The code a tool stops with and prints, such as `title_codegen_plan.py` (`PackageRouteError`), the import-table reader (`ImportTableError`) and the disc inspector (`IsoInspectionError`). A bring-up report names these through the `report` code they map to. |
| `staging` | The code a game-file staging run returns (`nk_core.prep_engine`). |
| `decrypt` | The built-in decryption result: `nk_psp_status_name`, the status word `nk_decrypt` prints, the player's disc check, and `decrypt_step.first_failure_code` in a `library_build` record. |
| `disc` | A disc image, PlayStation Store package or Redump datafile the player or the tools refuse (`nk_disc_expand`, the PBP rules in `nk_iso.c`, `nk_disc_verify`). |
| player | A code shown on a player card, in Copy details, or in a build log the player gives you access to. A detail code can appear under a different card code. |
| `library` | A `tools/library_build.py` or `tools/library_sweep.py` record, beyond the report codes those tools copy. |

## inspect

| Code | Where | Meaning |
| --- | --- | --- |
| `DISC_DAT_EMPTY` | disc | The Redump datafile lists no disc with a SHA-1 hash. |
| `DISC_DAT_ENTITY_REFUSED` | disc | The Redump datafile declares entities or a DTD of its own, carries other `<!` markup a Redump list does not use (a second `<!DOCTYPE>`, a comment, CDATA), or refers to an entity XML does not predefine; it is refused unread. |
| `DISC_DAT_NOT_DATAFILE` | disc | The file chosen as a Redump datafile is not one in the format both readers accept ([COMPATIBILITY.md](COMPATIBILITY.md#what-a-list-must-look-like)): it has no complete `<datafile>` element, is not UTF-8 text, holds a control character, a malformed tag or an element out of place, or a header field or `<serial>` past its bound. The message names the rule and the byte offset. |
| `DISC_DAT_READ_FAILED` | disc | The Redump datafile could not be read. |
| `DISC_DAT_TOO_LARGE` | disc | The Redump datafile is larger than 16 MiB (for a zip, the `.dat` in it, by its own size field before it is inflated), or has more than 40,000 discs, 480,000 tags or 80,000 disc IDs. |
| `DISC_DAT_WRITE_FAILED` | disc | The imported Redump datafile could not be saved in the data folder. |
| `DISC_DAT_ZIP_INVALID` | disc | A zip given as a Redump datafile is not laid out as Redump's zip is (one `.dat` entry, stored or deflated, with no comment, ZIP64, data descriptor or encryption, its headers agreeing), or fails its own checks (offsets, inflating within its declared size, CRC-32). |
| `DISC_IDENTIFY_FAILED` | library | The disc's title information could not be read, so the library could not identify the disc. The record's `identify_detail` says why. |
| `DISC_IMAGE_BLOCK_CORRUPT` | disc, player | A compressed disc image has a block that does not decompress. |
| `DISC_IMAGE_CHD_CD_UNSUPPORTED` | disc, player | The CHD file holds a CD image, not a PSP UMD. |
| `DISC_IMAGE_CHD_INVALID` | disc, player | The CHD file is damaged or not a CHD file. |
| `DISC_IMAGE_CHD_UNAVAILABLE` | disc, player | This build cannot read CHD files. |
| `DISC_IMAGE_CHD_UNSUPPORTED` | disc, player | The CHD file uses a layout or codec Nakagawa does not read. |
| `DISC_IMAGE_EXPANDED_INVALID` | disc, player | The compressed file expanded, but the result is not a readable disc image. |
| `DISC_IMAGE_HEADER_INVALID` | disc, player | The compressed disc image's header is invalid. |
| `DISC_IMAGE_ID_MISSING` | disc, player | The disc image has no disc ID in its title information. |
| `DISC_IMAGE_IMPORT_BUSY` | disc, player | The same compressed disc image is already being expanded by another window or tool. |
| `DISC_IMAGE_INDEX_INVALID` | disc, player | The compressed disc image's block index is invalid. |
| `DISC_IMAGE_NOT_COMPRESSED` | disc, player | The file given to the disc expander does not start with a CSO, ZSO or CHD signature. |
| `DISC_IMAGE_NOT_EXPANDED` | disc, player | A compressed disc image was given to the disc inspector, which reads only the plain ISO made when the image is added to the library. |
| `DISC_IMAGE_READ_FAILED` | disc, player | The disc image could not be read. |
| `DISC_IMAGE_REFUSED` | report | A compressed disc image could not be expanded into a plain ISO; the run's output names the `disc` code. |
| `DISC_IMAGE_SIZE_INVALID` | disc, player | The compressed image's header names an expanded size no PSP disc has. |
| `DISC_IMAGE_TRUNCATED` | disc, player | The disc image ends before its data does. |
| `DISC_IMAGE_VERSION_UNSUPPORTED` | disc, player | The compressed disc image uses a format version Nakagawa does not read. |
| `DISC_IMAGE_WRITE_FAILED` | disc, player | The expanded disc image could not be written. |
| `DISC_IMAGE_WRONG_DISC` | disc, player | `--prepare --expect-disc` was given a compressed disc image of another game; its expansion and anything else the import made were removed. |
| `DISC_NOT_PSP` | disc, player | The disc image is not a PSP game: it has no `PSP_GAME` folder. |
| `DISC_PATH_IS_DEVICE` | disc, player | The disc image path names a Windows device (a `\\.\` or `\??\` path, or a name such as `NUL` or `COM1`), not a file, so it was not opened. The add, the setup step and the game's checks name it here; the runtime logs the same name when `PSP_ISO` is such a path. |
| `EXECUTABLE_UNSUPPORTED` | report | The disc's executable is missing, encrypted with no decrypted copy, or breaks a PSP layout rule. |
| `INVALID_ISO` | report | The input is not a readable PSP disc image, or its title information is invalid. |
| `HOMEBREW_ALREADY_ADDED` | player | The same homebrew `EBOOT.PBP` was added before from another folder; a program is added from one folder. |
| `HOMEBREW_FOLDER_UNSUPPORTED` | player | The homebrew program's folder cannot come with it: too large, a link or cloud file inside, a name a Memory Stick cannot hold, a personal folder, or a package not named `EBOOT.PBP`. |
| `HOMEBREW_KERNEL_MODE_UNSUPPORTED` | player | The homebrew program declares kernel mode. Nakagawa runs user-mode homebrew. |
| `HOMEBREW_KEY_TAKEN` | player | Another program already has the library key this homebrew program would get. |
| `ISO_CORRUPT` | player | The picked file is not a PSP disc image. |
| `LIBRARY_RECORD_INVALID` | report | A record in the bring-up library holds a field Nakagawa cannot read, such as a `disc_key_version` other than 0, 1 or 2; the run's output names the record and the field. |
| `MODIFIED_DUMP_CFW_LOADER` | report | The disc image was modified by a custom-firmware patch; its real executable needs a decrypted copy. |
| `PBP_HEADER_TRUNCATED` | report, route, disc, player | The PlayStation Store package (PBP) ends inside its header. |
| `PBP_OFFSETS_INVALID` | report, route, disc, player | The PBP's section offsets are out of order or outside the file. |
| `PBP_PACKAGE_UNSUPPORTED` | report, route, disc, player | The PBP is neither a PSN release of a UMD game nor homebrew, the only kinds Nakagawa converts. A package whose program is encrypted and whose `DATA.PSAR` holds data that is not a disc image is refused this way before any key is read ([Encrypted executables](SETUP.md#encrypted-executables)). |
| `PBP_SFO_INVALID` | report, route, disc, player | The PBP's title information (`PARAM.SFO`) cannot be read. |
| `SOURCE_NOT_FOUND` | player | The file chosen to add is not there: it may have been moved or deleted. |

## decrypt

The `PSAR_FONT_*` codes apply only to the [Experimental updater font import](SETUP.md#your-own-firmware).
This explicit action reports `PSAR_FONT_OK` for all 18 fonts and `PSAR_FONT_PARTIAL` for 1 to 17.
Both include the count. `PSAR_FONT_INSTALLED_WITH_WARNING` means the cache already contains the
reported fonts, but saving the firmware copy, syncing or cleanup needs attention. These three
outcomes exit zero. A refusal reports zero committed fonts and exits nonzero from `nk_decrypt psar-fonts`.
The player's **Get fonts from a game disc** (Settings > PSP fonts) shows a refusal as a next step, then its
message and code, and puts both in the developer log.

| Code | Where | Meaning |
| --- | --- | --- |
| `CONTEXT_REQUIRED` | decrypt, player | The file is bound to the console that installed it (its fuse ID). It is refused unless your own PSP's Fuse ID is in `<user data>/keys/console_fuse_id.json` ([Console-bound content](SETUP.md#console-bound-content-your-psps-fuse-id)). The PGD and PSP-EDAT readers report `PGD_CONTEXT_REQUIRED` and `EDATA_CONTEXT_REQUIRED` for a missing Fuse ID. |
| `DECOMPRESS_FAILURE` | decrypt, player | The decrypted payload does not decompress; the file looks damaged or changed. |
| `DISC_DECRYPT_MEMBER_MISSING` | decrypt | An encrypted file found on the disc image was gone when the tools came to decrypt it: the image changed or was cut short during the run. The disc's other files are still decrypted. |
| `FIRMWARE_OUT_OF_SCOPE` | decrypt, player | The file is PSP system software, is read from the `PSP_GAME/SYSDIR/UPDATE` folder of a disc image, is a loose file or package whose module header declares the VSH (system menu) attribute, or carries a tag firmware uses and is not one of the game's own library modules read from `PSP_GAME/USRDIR` of its disc image ([Encrypted executables](SETUP.md#encrypted-executables)). Nakagawa refuses such a file before any key is read. The Experimental updater font importer runs separately ([Your own firmware](SETUP.md#your-own-firmware)). |
| `INTEGRITY_FAILURE` | decrypt, player | The file's signature or hash check failed; the file looks damaged or changed. |
| `IO_FAILURE` | decrypt, disc, player | The input could not be read or the output could not be written; for a disc image added from the command line, the library that chooses its folder could not be read. |
| `KEY_FILE_INVALID` | decrypt, player | The supplied key file could not be loaded. For a missing file, `nk_decrypt` prints a note and continues with an empty key store. |
| `KEY_REQUIRED` | decrypt, player | The file needs a key the built-in table does not carry; `nk_decrypt` names the entry. |
| `MALFORMED_INPUT` | decrypt, player | The encrypted container is malformed. |
| `OUTPUT_EXISTS` | decrypt, player | A file is already where the decrypted copy would go. |
| `PSAR_FONT_CACHE_CONFLICT` | decrypt, player | A slot of the existing cache contains different bytes. Check existing imports before retrying. |
| `PSAR_FONT_CACHE_DAMAGED` | decrypt, player | The existing cache is damaged: its list is malformed, a listed font is missing or does not match the list, or a font's name in the cache is a folder, a link or a file of an impossible size. Nothing was changed. Remove the imported fonts, then retry. |
| `PSAR_FONT_CACHE_UNREADABLE` | decrypt, player | A file of the existing cache is there but could not be read. Nothing was changed; try again. |
| `PSAR_FONT_DECODE` | decrypt, player | An encrypted block failed authentication, uses an unsupported recipe or the font stream is invalid. For a file list that needs another key, the message gives its tag. |
| `PSAR_FONT_FIRMWARE_CONFLICT` | decrypt, player | A prior firmware folder at this version does not have matching copies of the requested fonts. |
| `PSAR_FONT_FORMAT` | decrypt, player | A disc directory record, PBP, archive, record or declared size is malformed, truncated or outside the supported bounds. |
| `PSAR_FONT_LAYOUT` | decrypt, player | The updater gives neither direct paths nor a file list ahead of its numbered files. The reader will not try other payloads as file lists. |
| `PSAR_FONT_MEMORY` | decrypt, player | The reader could not allocate space for a bounded record. |
| `PSAR_FONT_NAME` | decrypt, player | A record name is unsafe, ambiguous, duplicated or resembles a system font without matching it exactly, or a font or its number comes twice in one group. |
| `PSAR_FONT_NONE` | decrypt, player | No named font passed both the PGF and script checks. |
| `PSAR_FONT_NO_UPDATER` | decrypt, player | The disc lookup found no updater file at the required path. |
| `PSAR_FONT_READ_FAILED` | decrypt, player | The selected file could not be opened, or a read of it failed part way. |
| `PSAR_FONT_RECOVERY_REQUIRED` | decrypt, player | No new fonts were committed. Retry the import to recover unlisted files. If recovery still fails, check the cache and its pending record. |
| `PSAR_FONT_VERSION` | decrypt, player | The archive revision or declared updater version is missing, unsafe or unsupported. The import reads updaters up to version 6.61; try a disc with version 6.61 or older. |
| `PSAR_FONT_WRITE_FAILED` | decrypt, player | A folder, lock, recovery, staging or publication step failed before the cache manifest was committed. Check the message before retrying. |
| `PSONE_CLASSIC_UNSUPPORTED` | decrypt, disc, player | The package is a PSOne Classic, a PlayStation game for the PSP's emulator, which Nakagawa does not support yet. |
| `RESOURCE_LIMIT` | decrypt, player | The file on the disc is empty or over the decryption size limit, or memory for it could not be allocated. |
| `UNSUPPORTED_SCHEME` | decrypt, player | The file uses an encryption form Nakagawa does not cover. |
| `VALIDATION_FAILURE` | decrypt, player | The decrypted file failed its check, so it was not kept. |

## import

| Code | Where | Meaning |
| --- | --- | --- |
| `BUILD_KNOWN_BAD` | staging | The disc's executable is a build the title's manifest marks known-bad; the manifest's reason is in the message. |
| `DISC_FILES_STAGE_FAILED` | report | The game's files on the disc could not be staged; the output says why. |
| `EXECUTABLE_LOAD_BINDING_REQUIRED` | route | A relocatable executable has no load address bound to it. |
| `EXPERIMENTAL_CODEGEN_PROFILE_MISSING` | route | An experimental title's profile has no `codegen_profile` setting and is not the player's untouched default profile. |
| `EXPERIMENTAL_IMPORT_FAILED` | report | An experimental title's files could not be imported; the output names the step. |
| `EXPERIMENTAL_PROFILE_FAILED` | player | An experimental title's profile could not be saved. |
| `FIXED_ADDRESS_EXECUTABLE_OUTSIDE_GUEST_RAM` | route | A fixed-address executable loads outside PSP user memory. |
| `GAME_FILES_NOT_READY` | player | The game's files have not been set up yet. |
| `GENERIC_EXPERIMENTAL_PROFILE_UNAVAILABLE` | route | The executable's layout does not fit the generic experimental profile, so the profile could not be rebuilt. |
| `GUEST_MODULE_DECRYPTION_REQUIRED` | report, route | A guest module is encrypted and no decrypted copy is in the title's folder. |
| `GUEST_MODULE_DISCOVERY_FAILED` | report, route | The disc's guest modules could not be listed, for example two modules share a name. |
| `GUEST_MODULE_FORMAT_UNSUPPORTED` | report, route | A guest module breaks a PSP layout rule or uses kernel-mode code. |
| `GUEST_MODULE_LOAD_ADDRESS_LAYOUT_UNAVAILABLE` | report, route | The guest modules and the executable do not fit in PSP user memory together. |
| `GUEST_MODULE_LOAD_BINDING_REQUIRED` | report, route | A guest module needs an explicit load address. |
| `GUEST_MODULE_STAGE_FAILED` | report, route | A guest module could not be copied into the title's folder. |
| `ISO_UNQUALIFIED_REVISION` | staging | The disc's title needs a local compatibility record, and none is registered or the recorded one no longer matches the disc. |
| `ISO_UNSUPPORTED_TITLE` | staging | No catalogued title profile matches the disc's ID. |
| `PLAYER_NOT_FOUND` | staging | The native player, which stages the files, was not found. |
| `PLAYER_START_FAILED` | staging | The native player could not be started to stage the files. |
| `PREPARATION_BUSY` | staging | Another preparation holds this title's lock while recovering, staging or promoting files. Try again when it finishes. |
| `PREPARATION_CANCELLED` | staging | Staging was cancelled. |
| `PREPARATION_FAILED` | staging | Staging failed; the message says why. |
| `PREPARATION_OUTPUT_INVALID` | staging | Staging finished but its output failed the check. |
| `PREPARATION_RECOVERY_REQUIRED` | staging | A preparation was interrupted or could not finish its cleanup, and it will not guess: the message names an ambiguous retired folder, a linked or unexpected entry inside the games folder, or the filesystem operation that failed, and says where the previous install is. Keep the named folders and resolve the problem before preparing again. |
| `RELOCATABLE_ELF_LOAD_BINDING_REQUIRED` | report | The executable is relocatable and needs a load address binding. |
| `RUNTIME_HLE_REGISTRY_UNAVAILABLE` | report, route | The runtime's list of built-in system functions could not be read; the installation may be incomplete. |
| `TITLE_PROFILE_MISSING` | player | No catalogued title manifest matches the library entry's title ID. |

If the Python preparation of a raw disc stops unexpectedly, run the same `prepare`
command again. Before creating new files, it takes the title's lock and restores
the previous install when exactly one retired folder remains and the installed
folder is missing. It then removes this title's abandoned staging folders. The
lock stays held through recovery, staging and promotion, so another preparation
returns `PREPARATION_BUSY` while those files are in use.

A retired folder can hold your previous install, so it is deleted only while the
title's folder passes the same output check that a new install passes before it
is moved into place. Otherwise the retired folder is kept, progress names it, and
it goes once a new, checked install is in place. Before a retired folder goes, what
`prepare` didn't make in it, such as your notes and the saves in a `memstick` folder,
moves to the title's folder. Progress names each folder that is restored, kept or
removed.

`PREPARATION_RECOVERY_REQUIRED` names the entries and leaves them in place when:

- there are several retired folders and no install;
- an entry inside the games folder that belongs to this title is a link, a
  junction or not a directory;
- `prepare` can't tell from its `manifest.json` that it made the title's folder for this
  disc, or a file of yours is at a name `prepare` writes itself, such as `disc/game.iso`.
  The title's folder is left as it was: move it, or the named files, somewhere else;
- an older, retired folder and the title's folder both hold a file of yours with the
  same name, such as a `memstick` folder. Both are kept;
- a folder cannot be restored or removed. A removal failure after the new install
  was moved into place says that the new install is in place;
- the new files could not be moved into place and the previous install could not
  be moved back. The message names the retired folder that holds it.

Keep those folders until you have chosen which install to restore or resolved the
reported filesystem error. The games folder itself may be a symbolic link or a
junction, for a library kept on another drive: preparation resolves it once and
works in the folder it names. A disc image marked read-only keeps that attribute;
on Windows the staged link to it is removed without changing it. Archive discs use
the native player's separate staging transaction.

| Code | Where | Meaning |
| --- | --- | --- |
| `DISC_MODULE_CANDIDATE_LIMIT` | player | The disc exceeded the allowed number of guest-module candidates. See the module-discovery advice below. |
| `DISC_MODULE_DIRECTORY_LIMIT` | player | The scanner reached its limit for disc-module directories. See the module-discovery advice below. |
| `DISC_MODULE_EMBEDDED_OVERLAP` | player | During an experimental build, embedded module headers claim images that together exceed the scan's size limit for one disc file. See the build log and the module-discovery advice below. |
| `DISC_MODULE_PATH_LIMIT` | player | A member path in the ISO's module tree exceeds the scanner's limit. This can happen before the member is identified as a module. See the module-discovery advice below. |
| `DISC_MODULE_SCAN_ALLOCATION_FAILED` | player | The scan could not allocate memory for module discovery. Close other programs and retry without deleting disc files or saves. |
| `DISC_MODULE_TREE_INVALID` | player | A module directory could not be read or its layout is invalid. See the module-discovery advice below. |
| `DISC_MODULE_TREE_OPEN_FAILED` | player | The ISO could not be opened for module discovery. Check that the original image and its storage are readable; keep the original. |
| `DUPLICATE_DISC_MODULE_BASENAME` | player | Two discovered modules would use the same host filename. See the module-discovery advice below. |

**Module-discovery advice:** Keep the source image unchanged. If it might be incomplete, check it against a known
matching copy. If the error repeats with a verified copy, report the code and the relevant lines from **Copy details** or the build log, whichever contains it. Review those lines before sharing.
Do not rename, remove or rewrite modules in the original image.

## analyze

| Code | Where | Meaning |
| --- | --- | --- |
| `ANALYZER_ELF_INVALID` | report | The executable or one of its modules is not an ELF image the analyzer can read. |
| `ANALYZER_IMPORT_LIBRARY_NAME_UNMAPPED` | report, route | An import entry's library-name pointer is null, or the name runs outside mapped data. |
| `ANALYZER_IMPORT_NID_TABLE_MISSING` | report, route | The import table declares functions without NID data. |
| `ANALYZER_IMPORT_REGIONS_MISMATCH` | report, route | The import stub and NID regions do not pair one to one. |
| `ANALYZER_IMPORT_TABLE_INVALID` | report, route | The import table is invalid or outside mapped data. |
| `ANALYZER_INPUT_MISSING` | report | An input the analyzer needs (the executable, a module or the module folder) is missing. |
| `ANALYZER_INTERNAL_ERROR` | report | The analyzer stopped on an internal error. This is a defect in Nakagawa, not an unsupported game feature; the run's private diagnostic names it. |
| `ANALYZER_NO_EXECUTABLE_REGIONS` | report | The analyzer found no executable code in the executable or one of its modules. |
| `PACKAGE_INVALID_ELF` | route | The executable or a module is not a valid ELF image. |
| `PACKAGE_INVALID_IMPORT_TABLE` | route | The import table could not be read. |
| `PACKAGE_MODULE_DIR_REQUIRED` | route | A guest module was planned without the folder that holds it. |
| `PACKAGE_NO_EXECUTABLE_REGIONS` | route | The image has no file-backed executable region. |

## codegen

| Code | Where | Meaning |
| --- | --- | --- |
| `CODEGEN_FAILED` | report | C generation failed. |
| `PACKAGE_INVALID_CODEGEN_REPORT` | route | The code generator's report is missing or invalid. |

## compile

| Code | Where | Meaning |
| --- | --- | --- |
| `COMPILE_FAILED` | report | The generated C did not compile. |
| `PACKAGE_TOOLCHAIN_MISSING` | route | The C compiler or a build tool was not found. |
| `PACKAGE_TOOLCHAIN_VERSION_FAILED` | route | Make or the C compiler did not report a version. |
| `PRODUCTION_RUNTIME_BACKEND_UNAVAILABLE` | report | The report recognized a message about missing private PGF and PGD backends. The Makefile accepts only `PUBLIC_SAFE=1`. |

## package

| Code | Where | Meaning |
| --- | --- | --- |
| `ANDROID_EXPORT_STOCK_ONLY` | player | Build for Android makes the stock package only: the app imports no enhanced or Ace package. |
| `ANDROID_MODULE_NAME_TOO_LONG` | player | Build for Android: one of the game's own modules has a file name longer than the 64 characters that the exported file allows. The message names it. |
| `BUILD_PACKAGE_FAILED` | report | The package could not be assembled. |
| `ENHANCEMENT_UNAVAILABLE` | player | 60 FPS game logic is on for the game, but its enhancement package is missing or not valid. |
| `N3DS_CODE_WINDOW_EXCEEDED` | route | Build for 3DS: the compiled game is bigger than the 63 MiB a 3DS program can have. No files are written for the SD card. |
| `N3DS_DISC_UNREADABLE` | route | Build for 3DS: the disc image has no `PARAM.SFO`, or the game's title file names no disc. |
| `N3DS_EXPORT_FILE_IN_THE_WAY` | route | Build for 3DS: a file or a link in the last export's folder is not from Nakagawa, and the new export cannot take it along to the same place. The last export stays as it was. Move the file the message names, then build again. |
| `N3DS_EXPORT_STOCK_ONLY` | route | Build for 3DS: an enhanced or Ace build was asked for. A 3DS build makes the unchanged game only. |
| `N3DS_MEMORY_BUDGET_EXCEEDED` | route | Build for 3DS: the program, the game's memory and the working memory together are more than a New 3DS gives a program. No files are written for the SD card. |
| `N3DS_PSP_64M_RAM_REQUIRED` | route | Build for 3DS: the game asks for the 64 MB of memory of a later PSP. A 3DS build has room for 32 MB. Refused before anything is compiled. |
| `TEXTURE_PACK_REFUSED` | player | The texture pack chosen for the game was not kept or not used: its folder or `textures.ini` cannot be read, its `[games]` section lists other games only or more than 64, its path is not a full UTF-8 path under 512 bytes, or 256 games already have one. A pack's .zip is also refused when it is damaged, in a form Nakagawa doesn't read, has an unsafe file name, holds no pack or doesn't fit in the free space (the details name the reader's `ZIP_...` code), and a pack added from a .zip is not changed while a game runs. A game whose stored pack no longer reads is never started with it: **Play without the pack** starts that run without it and keeps the choice. |
| `PACKAGE_AMBIENT_ENHANCEMENT` | route | An enhancement setting from the environment would change the package; it must be explicit. |
| `PACKAGE_BUILD_FAILED` | route, player | The package build failed; the problem report's reason gives the tool's message. |
| `PACKAGE_BUILD_INCOMPLETE` | route | The build finished without every file the package needs. |
| `PACKAGE_BUILD_IN_PROGRESS` | player | A package build is already running. |
| `PACKAGE_BUILD_REFUSED` | player | The build's preflight refused to start it. |
| `PACKAGE_CHEAT_REFUSED` | route | The build refused a code cheat. The reason names the failed check. |
| `PACKAGE_CODE_CAPTURE_INVALID` | route | A code capture a run recorded for the title (#1933) is damaged, or its name does not match its bytes, so the build's preflight refuses it rather than build without it. The message names the file and its folder: close the game, move that named capture out of its capture folder to a separate backup location, and build again. Keep the original if you need to investigate or recover the recorded code. The player shows it on the **Build not started** card (`PACKAGE_BUILD_REFUSED`). |
| `PACKAGE_DISK_FULL` | route, player | The disk filled up during the build, or a drive the build needs has too little room for it. The message names the drive when the build stops before it starts. |
| `PACKAGE_INPUT_CHANGED` | route | An input changed while the package was being built. |
| `PACKAGE_INPUT_MISSING` | route | An input file the package needs is missing. |
| `PACKAGE_INVALID_ENHANCEMENT` | route | An enhancement setting is invalid. |
| `PACKAGE_INVALID_GAME_NAME` | route | The game name is not a valid package name. |
| `PACKAGE_INVALID_IDENTITY` | route | The title input identity is unreadable, or does not match the manifest, executable or modules being built. |
| `PACKAGE_INVALID_MANIFEST` | route | The title manifest is invalid. |
| `PACKAGE_INVALID_PATH` | route | A path given to the build is invalid. |
| `PACKAGE_INVALID_PLAN` | route | The build plan is invalid. |
| `PACKAGE_INVALID_TARGET` | route | The package target is not one the build supports (`host` or `android`). |
| `PACKAGE_LICENSE_RECORD_MISSING` | route | A bundled component has no licence record. |
| `PACKAGE_LICENSE_RECORD_MISMATCH` | route | A copied DLL is not the file its package record describes, so its package version cannot be stated. |
| `PACKAGE_LICENSE_TEXT_MISSING` | route | A bundled component's licence text is missing. |
| `PACKAGE_OUTPUT_CONFLICT` | route | The output folder holds files from a different build. |
| `PACKAGE_OUTPUT_NOT_DEDICATED` | route | The output folder is the repository, its `build/` folder, or a folder that contains the repository. |
| `PACKAGE_OUTPUT_NOT_UNTRACKED` | route | The output folder is inside the repository but not ignored by Git. |
| `PACKAGE_OVERLAY_REFUSED` | route | A required code overlay cannot be translated because its MWo3 constructor list names a target outside its code, so the build stops. An optional one is left out of the analysis and named in the build's diagnostics. |
| `PACKAGE_PORT_SOURCES_UNSUPPORTED` | route | `NK_PORT_SOURCES` or `NK_PORT_API` is set: a package can't hold a port's own code yet. |
| `PACKAGE_PRIVATE_IDENTITY_PATH` | route | A retail title's package, which records local executable and module hashes, would be written inside the repository. |
| `PACKAGE_PSP_HEADER_REQUIRED` | route | The manifest takes BSS metadata from the PSP header, and no `--psp-header` was given. |
| `PACKAGE_REBUILD_NOT_INCOMPATIBLE` | player | Rebuild was asked for, but the package is not marked incompatible (it is missing or already usable). |
| `PACKAGE_REPORT_TOO_LARGE` | route | The package's `build-report.json` would exceed the size or structure limits of the package reader. |
| `PACKAGE_REUSE_INVALID` | route | The reusable generated-code source is missing, incomplete or fails its cache check, or the reuse options conflict. |
| `PACKAGE_REUSE_REFUSED` | route | The reusable package's cache key differs from this build's, so its generated C is not reused. |
| `PACKAGE_REVALIDATION_FAILED` | player | The installed package failed its check. |
| `PACKAGE_ROUTE_FAILED` | route | The package route stopped on a file-system or value error that carries no more specific route code. |
| `PACKAGE_UNSUPPORTED_PATH` | route | A path has spaces or characters the Make recipes cannot quote, and no short-name form exists. For the output directory this also means that no other folder could be used for the build: not beside the data folder, not the temporary folder and not the drive's root. `NK_BUILD_ROOT` can name one. For an enhancement data root, the build could find no usable name or link. Move it to a folder with a plain name. On Windows also: the folder's name has a letter or a character the build tools can't read, and no other name for it could be made in `C:\ProgramData`; use folders with plain letters (`--user-data-root`). |
| `RUNTIME_PACKAGE_NOT_READY` | player | The game has no usable package for this launch. It may be missing, incompatible, or a transferred Android package may have been refused (`ANDROID_IMPORT_*`, each with its own sentence on the card). Use **Copy details** to see the reason. On a PC, use the build or repair action the game page offers. On Android, check the matching stock export ([exported file or inbox](ANDROID_DEVELOPMENT.md#import-a-pc-package-for-a-disc-in-the-library)). The app does not build a replacement. |
| `PACKAGE_FOLDER_LOCKED` | route, player | On Windows, the builder could not move the new package folder into place because access to it was denied. Often another program, such as a security scan of the new files, still had it open: wait a moment and build again. If it keeps happening, read the path in **Copy details** and check that you are allowed to write to that folder. Keep the package cache and leave security software enabled. |
| `PACKAGE_RESTORE_UNREADABLE` | player | The builder could not list the cache for a package left aside by an interrupted swap. Keep the cache and previous copies, check the drive and folder access, then retry the build. |
| `ENCRYPTED_EXECUTABLE` | player | The disc's EBOOT.BIN could not be decrypted by the built-in check, and no usable decrypted executable was available. Read the reason in **Copy details**. If you have a decrypted EBOOT.elf from your own disc, place it in the per-title folder named in the details. Keep the original image unchanged. |
| `ENCRYPTED_MODULE` | player | A disc module is encrypted and no usable decrypted copy was available. Read the details for the module name and the reason. If you have a decrypted copy from your own disc, place it in the per-title folder named there. Keep the original image unchanged. |
| `SELECTED_EXECUTABLE_CHANGED` | player | The executable selected by the current disc check differs from the one recorded in the library, or the library has no recorded selection. Verify that this is the intended image and add that image again without removing the old entry or editing library files. |
| `SOURCE_ISO_IDENTITY_MISMATCH` | player | The image at the saved path does not match the entry's disc identity. Add the intended image from a separate path. Keep both images, the old entry and its saves; do not overwrite the file at the saved path. |
| `SOURCE_ISO_MISSING` | player | The source ISO recorded in the library is not available. Put the original image back or add it from its retained location. Keep the old library and saves while checking. |
| `SOURCE_ISO_SFO_MISSING` | player | The player could not read the source ISO’s game information (PARAM.SFO). Add the correct original disc image; do not alter its metadata to force a match. |
| `SOURCE_ISO_UNREADABLE` | player | The player found a source path but could not inspect its ISO. Check access to the original image or add a verified copy; do not overwrite the only copy. |
| `TITLE_PROFILE_DATA_ROOT_UNAVAILABLE` | player | The build check could not resolve the per-user data folder. Check the selected root in About and that the drive is available; do not start a blank profile in place of your old one. |
| `TITLE_PROFILE_IDENTITY_MISMATCH` | player | The image matches the entry's disc identity, but the current built-in title lookup returned no title or a different title ID. Verify the image and report the reviewed **Copy details** if the mismatch persists. Do not edit the image or the library identity. |
| `TITLE_PROFILE_IDENTITY_MISSING` | player | The library entry does not identify a title and disc for the build. Keep the entry and its saves; add the correct original disc image again. |

## run

| Code | Where | Meaning |
| --- | --- | --- |
| `BRING_IN_COPY_MISMATCH` | player | The copy Bring in made of an old save folder into its scratch area did not match the fingerprint it was meant to have, so it was not published to the stick. No save was added to the stick, and nothing of this attempt stays. Try Bring in again. |
| `BRING_IN_DESTINATION_CONFLICT` | player | The place Bring in was to put an old save already holds something different (or, for a save the stick already has, a copy whose bytes differ), or its parent folder could not be made. Bring in never replaces it, so that save was not brought in. This attempt's intent record may stay. |
| `BRING_IN_INVALID` | player | Bring in was asked for something it refuses: a folder name that is not a valid old save folder, an offer whose save name or folder does not match, or a destination choice it does not know. Nothing was changed. |
| `BRING_IN_IO` | player | A read or write failed during Bring in, as on a full disk. Usually nothing of the attempt stays. If the whole save was already in its place, only the completion receipt or a folder sync is missing. Choose Bring in again; it carries on from there and does not copy the save twice. |
| `BRING_IN_JOURNAL_DAMAGED` | player | A Bring in record is damaged or does not agree with the offer: the journal folder is not a plain folder, its intent or receipt cannot be parsed or names another folder, save or destination, or the first move's saved plan that Bring in reads as history is malformed. This attempt stops before writing anything; records from earlier attempts are left as they are. |
| `BRING_IN_JOURNAL_MISSING` | player | Bring in needs the first move's saved plan to tell which saves of an old folder were already moved, and that plan, or the migration journal folder that holds it, is missing from the saves folder although the old folder is recorded as moved. Bring in only reads here and writes nothing for that folder. |
| `BRING_IN_LAYOUT_BLOCKED` | player | Bring in needs a ready shared Memory Stick: the saves folder could not be resolved, its layout record could not be read, the layout is not ready (the first move has not finished), or the stick folder is not a plain folder. Nothing was changed. |
| `BRING_IN_PATH_TOO_LONG` | player | A folder or file Bring in would create or publish for this save (in its journal, scratch copy or final place) would have a path longer than this system accepts. Bring in checks path lengths before writing its copy records or publishing the save, so this refusal leaves the original and the active save intact. Keep the original intact. Use a shorter data-folder path if possible (see the copy and verification steps for `MIGRATION_PATH_TOO_LONG` below). Do not rename the save or its contents; the game may depend on those names. |
| `BRING_IN_SOURCE_CHANGING` | player | The old save folder, or the offer shown for it, changed between the offer and the copy, so Bring in stopped before it published anything to the stick, and nothing of the attempt stays. Look at the new offer and confirm again. |
| `BRING_IN_SOURCE_UNREADABLE` | player | Bring in could not read the old save folder, or could not walk it to fingerprint it and check its path lengths. Nothing was added to the stick, also when the folder goes away in the middle of the copy. |
| `BRING_IN_STOPPED` | player | You chose **Cancel** while Bring in copied an old save, or closed Nakagawa. Nothing was brought in and nothing of the copy stays. If the computer stops in the middle instead, a hidden folder of the unfinished copy can stay in the saves folder; it is never used as a save. |
| `DISPLAY_PROGRESS_UNVERIFIED` | report | The runtime's telemetry did not show whether the game set up its display. |
| `ENTRY_NOT_COMPILED` | report | The executable's entry has no generated function. |
| `EXITED_ZERO_BEFORE_FRAMEBUFFER_SETUP` | report | The runtime exited cleanly before the game set up its display. |
| `EXITED_ZERO_BEFORE_HLE` | report | The runtime exited cleanly before the game's first system call. |
| `EXPERIMENTAL_LAUNCH_UNAVAILABLE` | player | Launch now was asked for an experimental title; it is refused and the title is not added. Add and build it from its page, then start it with `--launch-title=<disc ID>` ([Experimental titles from the command line](TITLE_TESTING.md#experimental-titles-from-the-command-line)). |
| `GAME_STOP_FAILED` | player | The game was asked to stop, but its process was not seen to end within ten seconds. It still counts as running, so its saves and files stay closed to changes. |
| `GUEST_ACTIVITY_UNVERIFIED` | report | The runtime's telemetry did not show a system call. |
| `GUEST_EXIT_REQUESTED` | report | After presenting frames, the game asked to exit (`sceKernelExitGame`) and the runtime ended with status 0. The launch log holds what the game printed first. |
| `GUEST_THREADS_ASLEEP` | report | After presenting frames, every remaining game thread went to sleep (`sceKernelSleepThread`) and nothing was left to wake one, so the runtime ended with status 0 (`GUEST_THREADS_ASLEEP` in its output). |
| `GUEST_THREADS_ENDED` | report | After presenting frames, every game thread ended, so nothing was left to run and the runtime ended with status 0 (`GUEST_THREADS_ENDED` in its output). |
| `HEADLESS_UNAVAILABLE` | report | The run needs video output, and none is available. |
| `HOMEBREW_FOLDER_TAKEN` | player | The homebrew program was not started: the shared Memory Stick already has a `PSP/GAME` folder of its name that another program owns, or one that could not be read. The details name the folder and, when its `EBOOT.PBP` gives one, that program's title. A new version picked from the same place as the one before it is not another program. Nakagawa did not seed over that folder. The first shared-stick save copy, if needed, runs earlier and may already have written its own copies and records. Keep the occupied folder intact; don't delete another program's files. |
| `LAUNCH_DETAILS_UNAVAILABLE` | player | The player could not create the boot-event file it follows the launch with, so the game was not started. |
| `LAUNCH_FAILED` | report | The runtime exited with an error its output does not name, or could not be started. |
| `LAUNCH_TIMEOUT` | report | The launch did not finish within its time limit. |
| `LAUNCH_TIMEOUT_NO_NEW_FRAMES` | report | The launch's time limit stopped the game after it had presented no new frame for the last 10 seconds of the launch (or the last half of a shorter limit), or none at all. The report's `time_limit` record names what the runtime said since the last frame: the last operation it refused, and its no-new-frame watchdog record of what each thread was waiting on. |
| `LAUNCH_TIMEOUT_PRESENTING` | report | The launch's time limit stopped the game while it was still presenting new frames: one arrived in the last 10 seconds of the launch (or the last half of a shorter limit). Nothing had stopped the game. |
| `LOOSE_CONTENT_ROOTS_UNAVAILABLE` | report | The manifest's loose-content folders could not be resolved against the title's data folder for the launch. |
| `MANIFEST_MISMATCH` | player | Launch preparation failed with an error about the title's manifest, profile or catalogue entry. |
| `MEMSTICK_ROOT_REFUSED` | player | The game could not start because Nakagawa refused the Memory Stick folder. Use a separate folder on an internal drive, such as a folder inside Documents. If you set `SR_MEMSTICK`, change it to that folder or remove the setting to use the default. |
| `MIGRATION_COPY_INCOMPLETE` | player | Named with `SAVES_NOT_MOVED`: the first save move could not complete a copy or verification step, and no more specific code was reported. The old save folders are unchanged. The next launch on the same shared stick can resume from a verified checkpoint or replan if the old saves changed. |
| `MIGRATION_COPY_MISMATCH` | player | Nakagawa could not set up the staging folder or match its contents to the plan. The old saves are unchanged. Back up the whole `saves` folder. Choose **Settings > Saves > Restart the copy** if offered. This sets the unfinished copy and its record aside together. If that fails, keep everything in place and use **Copy details**. |
| `MIGRATION_DESTINATION_CONFLICT` | player | On its own or with `SAVES_NOT_MOVED`, the move stopped because Nakagawa could not verify the destination: a file already copied may be missing or different, or a folder may be there without a record that the move created it. Back up the entire `saves` folder. Try **Settings > Saves > Restart the copy** if offered. If the stick is already in place, use the manual steps below. The old per-game folders in `saves` are only read, and they are still your saves; leave them as they are. The steps below delete nothing: they move Nakagawa's own unfinished copies and its record of the move out of the way, so that the next start copies the saves again from the old folders. **To clear it by hand:** (1) Close every Nakagawa window. (2) Copy the whole `saves` folder into a new, empty folder somewhere else, and keep that copy until your saves load in the game. The `saves` folder is `%LOCALAPPDATA%\Nakagawa\saves` on Windows and `~/.local/share/Nakagawa/saves` on Linux (`~/.local/share/nakagawa-recomp/saves` on an [earlier Linux layout](SETUP.md#switching-to-the-new-data-folder)); in portable mode or with `--user-data-root` it is the `saves` folder inside that folder ([what is in it](SETUP.md#your-saves-the-shared-memory-stick)). (3) Open `saves/nakagawa-saves.json` in a text editor, change nothing and close it. Go on only if it says `"state": "moving"`; if the file is missing or says anything else, stop here and choose Copy details when you ask for help. (4) In `saves/.nakagawa-migration` (on Linux, show hidden files to see it), make a new, empty folder named `moved-by-hand`. If that name is taken, use `moved-by-hand-2`, then `moved-by-hand-3`: never use a folder that already exists. (5) With the copy from step 2 kept, move each of these that exists into the new folder, each as one whole folder, not what is inside it: `saves/Memory Stick.moving`, `saves/Memory Stick`, `saves/Kept copies`, `saves/.nakagawa-migration/psp-savedata`. Move nothing else, and rename nothing. (6) Start the game: the move starts again from the old folders. Keep the new folder and the copy from step 2 until you have checked that your saves load. |
| `MIGRATION_JOURNAL_DAMAGED` | player | Nakagawa could not verify the plan or progress of a save move. For example, the record may disagree with the shared Memory Stick layout, or the marker for files set aside may name a missing folder. Back up the entire `saves` folder. For an unfinished move, **Settings > Saves > Restart the copy** can set the record and copies aside together. If unavailable or unsuccessful, keep everything in place and use **Copy details**. |
| `MIGRATION_JOURNAL_MISSING` | player | The shared Memory Stick is ready, but the plan or the record that the move finished is missing. The stick can still open. If the plan is missing, checking which saves belong to each game returns `MIGRATION_PLAN_UNREADABLE` without writing anything. Actions that need that information stop. Keep the entire saves folder intact. |
| `MIGRATION_NO_SPACE` | player | There is too little space on the saves drive for the copies still needed. This code can appear on its own in the details of a `SAVES_NOT_MOVED` card. Nakagawa has not written a new plan or made fresh copies, though it may have finished setting earlier copies aside. Keep the saves folder intact. Free up space elsewhere on that drive and start again. |
| `MIGRATION_PATH_TOO_LONG` | player | Named with `SAVES_NOT_MOVED`: the saves folder is so deep that a path the first move would create, in its own records or in the copy of a save, is longer than the player or the system allows. The old save folders are unchanged, and a fresh move is checked before its records and copies are written. A long save or migration path can exceed the limit even in a default profile; [portable mode](SETUP.md#portable-mode-portabletxt) or `--user-data-root` in a deep place makes it more likely. To fix it, close Nakagawa and **copy** its whole folder to a shorter path, such as one near the top of a drive: in portable mode the program folder with the `data` folder inside it; with `--user-data-root` that folder, then change the option to match. With the default folders, copy the contents of the active data folder into a new, empty folder with a short path, and make sure the active `saves` and `config` folders are directly inside it (on an [older Linux layout](SETUP.md#switching-to-the-new-data-folder), `saves` may already be included in the data copy); then start Nakagawa with `--user-data-root=<that folder>`. Start the game from the new place. Games can still use absolute paths into the old folder, so before removing it, add any affected game again from the image you intend to keep, and if its staged copy still points to the old folder, [stage it again under the new data root](SETUP.md#portable-mode-portabletxt). Check **About** in the new player to confirm it names the new data folder. In the new data folder's `library.json`, check each affected game's `iso_path`, `prepared_root`, and any `source_image_path` for references to the old folders. Keep a separate copy of any original disc image or package you want to be able to add again. A game starting while the old folder is available does not prove the move worked. Make a separate backup outside both locations and close every Nakagawa window. If the old location is separate from the new one, temporarily rename only the old portable installation or the old Nakagawa profile folder you copied; do not rename a parent folder or delete anything. Start the new portable installation, or start Nakagawa again with the same `--user-data-root` option pointing at the short folder. Verify that each affected game can start without the old folder and, if it has a save, load a checkpoint you recognize before saving new progress. If anything is missing, close the player, restore the old folder's name and keep both copies. If you can't do this check, keep the old folder. Starting with a new, empty data folder instead gives an empty library without your saves. |
| `MIGRATION_PLAN_IO` | player | Named with `SAVES_NOT_MOVED`: reading or writing the first move's saved plan or its progress record failed. The old save folders are unchanged, but the move's own records may be partly written, and the next start reads them again. Under `MIGRATION_PLAN_UNREADABLE` it means the plan could not be read for a reason other than missing or damaged, and that check only reads. |
| `MIGRATION_PLAN_UNREADABLE` | player | The Saves page could not read the first move plan or a Bring in journal to match saves to their games. This check writes nothing. Actions that depend on the match stop. The details name `MIGRATION_JOURNAL_MISSING`, `MIGRATION_JOURNAL_DAMAGED`, `MIGRATION_PLAN_IO` or the affected Bring in journal. |
| `MIGRATION_PROMOTION_IO` | player | Named with `SAVES_NOT_MOVED`: the first move verified its copied output, but sealing the move, renaming the staging folder into place, or syncing the saves folder failed. The old save folders are unchanged, the stick may or may not already be in place, and the next launch on that shared stick checks it before proceeding. |
| `MIGRATION_SOURCE_CHANGING` | player | Old save folders changed during the move. If you need those saves, choose **Back to library**. If you choose **Start without these saves**, Nakagawa retries the copy and keeps the originals in place. It tries to skip the listed folders, but a folder that becomes readable or no longer blocks the copy can still be copied. For long lists the card shows a count. **Copy details** includes the list; review it before sharing. Once the stick is ready and the folder is readable, use **Bring in** if the matching game's Saves page offers it. |
| `MIGRATION_SOURCE_RECORD_IO` | player | Named with `SAVES_NOT_MOVED`: the stick is already in place, but recording that an old save folder was moved (its per folder record, or its entry in the layout record) failed or left a folder unrecorded. The layout is not yet ready, so no game starts; the old save folders are unchanged and the next start finishes the records. |
| `MIGRATION_SOURCE_UNREADABLE` | player | Nakagawa could not read old save folders. If you need those saves, choose **Back to library**. If you choose **Start without these saves**, Nakagawa retries the copy and keeps the originals in place. It tries to skip the listed folders, but a folder that becomes readable or no longer blocks the copy can still be copied. For long lists the card shows a count. **Copy details** includes the list; review it before sharing. Once the stick is ready and the folder is readable, use **Bring in** if the matching game's Saves page offers it. |
| `MIGRATION_SPACE_UNREADABLE` | player | Nakagawa could not check free space on the saves drive. This code can appear on its own in the details of a `SAVES_NOT_MOVED` card. Nakagawa has not written a new plan or made fresh copies, though it may have finished setting earlier copies aside. Leave the saves folder intact. |
| `MODULE_SELF_UNLOAD_BEFORE_FRAMEBUFFER_SETUP` | report | The game module unloaded itself before it set up its display. |
| `NATIVE_RUNTIME_CRASH` | report | The native runtime reported a crash. |
| `NO_FRAME_SUBMISSIONS` | report | No checked frame reached the presenter. |
| `OLDER_SAVE_FOUND` | player | The game was not started, because an older Nakagawa saved to its old folder after the saves moved to the shared Memory Stick, and **Play** was pressed before the launcher had said so. Open the game's Saves page and choose **Bring in**, or choose **Play anyway** to start without that save. |
| `PROCESS_SPAWN_FAILED` | player | The game could not be started: a last check before start refused it, or the operating system did not start the process. |
| `RECORDING_FOLDER_UNAVAILABLE` | player | **Record the next session** is on and its folder, `logs/recordings`, could not be created or used, so the game was not started. Free some space or fix the folder's permissions, or turn the switch off to play without a recording. |
| `RECORDING_NEEDS_REBUILD` | player | **Record the next session** is on and the game's package was built before Nakagawa could record a session, so the game was not started. Rebuild the package, or turn the switch off. |
| `RUNTIME_ARGUMENT_FAILURE` | report | The runtime refused its launch arguments. |
| `RUNTIME_ELF_REJECTED` | report | The runtime refused the executable's load layout. |
| `RUNTIME_ERROR_EXIT` | player | The game's process exited with a non-zero code at or after 500 ms, without naming a stop boundary. On Android, exit 126 or 127 without a boot event is `RUNTIME_PREMATURE_EXIT` instead. |
| `RUNTIME_INPUT_UNAVAILABLE` | report | The runtime could not read a packaged input. |
| `RUNTIME_NOT_FOUND` | player | Preparing the launch failed. The game program or its settings may be unavailable, or the recorded source image or staged files may no longer be at their saved paths. Read the card and **Copy details** before rebuilding. If this followed a move, keep the old folder and check the saved paths. |
| `RUNTIME_NO_NEW_FRAMES` | player | The game presented no new frame for a long stretch, and it was stopped from the stall notice. |
| `RUNTIME_NO_PICTURE` | player | The game kept presenting frames, but every one was dark for a long stretch, and it was stopped from the stall notice. |
| `RUNTIME_PREMATURE_EXIT` | player | The game's process exited under 500 ms after starting, with a non-zero exit code or before the game presented its first frame, without a named stop boundary. A clean exit 0 after the first frame is a short successful run, not this code. On Android, also exit 126 (the title's files were refused) or 127 (the title did not start: its library could not be loaded, or its process ID could not be recorded) at any time, when the game wrote no boot event. |
| `RUNTIME_SEMANTIC_BOUNDARY` | report, player | The game reached a feature Nakagawa does not run; the [stop boundary](#stop-boundaries) names it. |
| `RUNTIME_START_TIMEOUT` | player | The game's process wrote no boot event within the start time limit, so the player stopped it. |
| `RUNTIME_TRACE_UNAVAILABLE` | report | The runtime could not read a usable reference trace. |
| `RUN_BUDGET_ENDED_BEFORE_FRAMEBUFFER_SETUP` | report | The run's time budget ended while the game was still running, before it set up its display. |
| `SAVES_CLAIMS_ABSENT` | player | There is no claims record for the game (`.nakagawa-claims/<disc ID>.json` under the saves folder, beside the stick): no claims were found at that path. This does not prove the game has never run. By itself this is not damage, and reading it changed nothing. |
| `SAVES_CLAIMS_DAMAGED` | player | The claims record was read whole but is not a valid version 1 record for its game (empty, not JSON, a name or path the record refuses, duplicates, too large, or naming another game than its file). It is kept and never replaced. A record from a newer version has its own code, `SAVES_CLAIMS_NEWER`. |
| `SAVES_CLAIMS_FULL` | player | Adding a game name or stick path to the claims record was refused because that list already holds as many entries as a record may. Nothing was written to the record for this request. |
| `SAVES_CLAIMS_IO` | player | The claims record could not be read or written, or memory ran out while handling it. A write goes through a temporary file and a rename, so the record is never left half written: it is as it was or fully replaced. A failed write may still have created the claims folder. |
| `SAVES_CLAIMS_NAME_REFUSED` | player | A game name, disc ID, stick path or record file name was refused because the claims record cannot hold it (not printable ASCII, containing `/`, `\` or `:`, too long, a path with an empty, `.` or `..` part, or a file not named `<disc ID>.json` for its own disc ID). Nothing was written to the record for this request. |
| `SAVES_CLAIMS_NEWER` | player | A later version of Nakagawa wrote the claims record (its schema version is above this build's), so it is left as it is and never replaced. Use that newer version, or update this one. |
| `SAVES_FOLDER_NOT_WRITABLE` | player | The game was not started, or the Saves page refused, because this account may not use the files in the `saves` folder: it can't read the layout record there, or can't open or make the lock file. This can happen when the folder, or what is in it, belongs to another user, for example after a restore from a backup. The `SAVES_NOT_MOVED` card names the `saves` folder and opens it with **Open save folder**. Make sure you can change files in it, then try again. No save was changed. |
| `SAVES_LAYOUT_ABSENT` | player | The saves folder has no layout record (`nakagawa-saves.json`), no shared `Memory Stick` folder and no journal of a finished first move: no first move has finished there. If a migration staging folder already exists, leave it in place. By itself this is not damage, and reading it changed nothing. |
| `SAVES_LAYOUT_DAMAGED` | player | The shared Memory Stick record is a folder or is invalid (empty, malformed, too large, out of range or inconsistent). The same code applies if the record says the stick is ready but something that is not a plain folder is in its place. Nakagawa keeps the record and does not start the game. Keep the entire saves folder intact and choose **Copy details** when asking for help. A newer record has its own code, `SAVES_LAYOUT_NEWER`, and so has a missing folder, `SAVES_LAYOUT_STICK_MISSING`. |
| `SAVES_LAYOUT_INVALID` | player | A layout operation was refused for the input or state it was given, not for what is on the disk: no saves folder, a folder name or text the record cannot hold, or an action not allowed now (for example leaving a folder out after the plan is frozen or the stick is ready). The refusal itself writes nothing, but a call that leaves out several folders may already have written the records of the folders listed before the refused one. |
| `SAVES_LAYOUT_IO` | player | The saves folder's layout record (`nakagawa-saves.json`) is there but cannot be opened or read, for example because another program holds it, or the saves folder's paths, lock or layout record cannot be used. When that is because the account may not use them, the code is `SAVES_FOLDER_NOT_WRITABLE`. Actions that require the shared stick stop. A read refusal leaves the record intact; a write or sync failure can occur after it has changed. Keep the entire saves folder, record and any copies in place. |
| `SAVES_LAYOUT_NEWER` | player | A later version of Nakagawa wrote the layout record (its schema version is above this build's), so it is left as it is and never replaced, and no game starts on the shared stick. Use that newer version, or update this one. |
| `SAVES_LAYOUT_RECORD_MISSING` | player | The saves folder holds a shared `Memory Stick` folder but not its record, `nakagawa-saves.json`, for example because only `Memory Stick` was copied from another computer. The same code applies when both are gone but the first move's journal says that there was a stick. No game starts, and every action of the **Saves** page that would use the game's old folder refuses, because that folder may hold older saves. The card and the **Saves** page name the folder the file belongs in. Put the file back, or copy the whole `saves` folder again. Nakagawa changes nothing and does not make a new record. |
| `SAVES_LAYOUT_STICK_MISSING` | player | The layout record says the shared Memory Stick is ready, but the `Memory Stick` folder is not beside it, for example because it was moved or renamed. No game starts, every action of the **Saves** page refuses, and Nakagawa makes no empty folder in its place, since the next game would then start without its saves. The `SAVES_NOT_MOVED` card and the **Saves** page name the folder it belongs in. Put `Memory Stick` back, or copy the whole `saves` folder again. |
| `SAVES_MOVE_CANCELLED` | player | **Cancel** was chosen while the saves were being moved to the shared Memory Stick. The game does not start and the player returns to the library without an error card. The next launch using the same shared Memory Stick can resume from a verified checkpoint; if the old saves changed, the player can set the unfinished copy aside and plan it again. |
| `SAVES_NOT_MOVED` | player | The game could not start because its saves were not ready. The details give the `MIGRATION_*` or `SAVES_LAYOUT_*` code. The card gives steps for `SAVES_LAYOUT_NEWER`, `SAVES_LAYOUT_DAMAGED`, `SAVES_LAYOUT_RECORD_MISSING`, `SAVES_STICK_NOT_WRITABLE`, `MIGRATION_NO_SPACE`, `MIGRATION_JOURNAL_DAMAGED`, `MIGRATION_COPY_MISMATCH`, `MIGRATION_DESTINATION_CONFLICT`, `MIGRATION_PATH_TOO_LONG` and any old folders it names. A stopped move may have written copies and records. Restore, Add a save and Remove with saves refuse with this code while the move is under way. |
| `SAVES_OWNERSHIP_INVALID` | player | The Saves page asked which saves belong to a game with input the check refuses: no saves folder, no game list or too many games, an unknown game index, or an invalid library game entry. The details say which. Nothing was read or changed. |
| `SAVES_OWNERSHIP_IO` | player | Memory ran out while working out which saves on the ready stick belong to a game. It is a read only check: nothing was changed, and the Saves page refuses its actions until it can run. |
| `SAVES_STICK_NOT_READY` | player | Working out which saves belong to a game needs a ready shared Memory Stick: the saves folder could not be resolved, the layout record is not readable or not ready (the details name its `SAVES_LAYOUT_*` code when it is not readable), or the stick folder is not a plain folder. Nothing was changed. |
| `SAVES_STICK_NOT_WRITABLE` | player | The game was not started because Nakagawa could not make a file in the shared `Memory Stick` folder or in its `PSP/SAVEDATA`, so the game could not have saved. This can happen when the folder was restored from a backup and belongs to another user. The card names the folder. Make sure you can change files in it, then start the game again. No save was changed. |
| `SAVES_STICK_UNREADABLE` | player | The ready stick could not be walked safely, so none of its saves are classified: a folder could not be listed, `PSP`, `PSP/SAVEDATA` or `PSP/GAME` is a link or is there under two spellings, or the stick holds too many units. The log names the folder. Any other odd entry (a link, a name such as `notes.`, two names that differ only in ASCII case, a path too long to record) is only left out, by name. Nothing was changed. |
| `STAGED_EXECUTABLE_INVALID` | player | Launch preparation refused the staged executable or the information needed to validate it; read the card for the specific reason. A missing staged EBOOT can instead stop preparation with `RUNTIME_NOT_FOUND`. Check the saved source and prepared paths before staging the disc again. |
| `STICK_IN_USE` | player | Another game, or another copy of Nakagawa, has the shared Memory Stick, so this game was not started or the Saves page change was refused. The card names the running game when it can; close it and try again. |
| `TITLE_DATA_MISSING` | player | The data folder the title manifest names was not found when the game was launched. |
| `TITLE_PROFILE_INVALID` | player | The title settings or the manifest-based data-folder check could not be verified. Check **Copy details** before editing or replacing any files. |
| `UNRESOLVED_DISPATCH_TARGET` | report | The failed run logged a jump with no compiled target. The interpreter can run code in a registered executable span, so the jump alone does not tell you why the run failed. |
| `UNSUPPORTED_IMPORT` | report | The game called a system function Nakagawa does not provide. |
| `UNSUPPORTED_INSTRUCTION` | report | The game ran an instruction the generated code and the interpreter do not cover. |
| `WINDOWS_BLOCKED_START` | player | Windows blocked the runtime from starting. |
| `WINDOWS_DEFENDER_THREAT` | player | Windows Security flagged the runtime and stopped it. |
| `WINDOWS_POLICY_BLOCKED` | player | A Windows policy blocked the runtime. |

## host

| Code | Where | Meaning |
| --- | --- | --- |
| `ANDROID_APK_PICKER_FAILED` | player | Build for Android: the file picker for the Nakagawa APK could not open, or returned a file too deep to read. |
| `ANDROID_FILE_FAILED` | player | An Android game's page: the exported file could not be picked, copied or unpacked into the package inbox. Nothing was added. |
| `ANDROID_IMPORT_COPY` | player | Import and play or Replace and play, in the details of a `RUNTIME_PACKAGE_NOT_READY` card. The build or its disc record could not be copied into the app's private staging folder: a listed file is missing, or the device is full. |
| `ANDROID_IMPORT_INSTALLED` | player | Import and play, in the details of a `RUNTIME_PACKAGE_NOT_READY` card. The game already has an installed build, which Import does not replace. |
| `ANDROID_IMPORT_NO_BUILD` | player | Import and play or Replace and play, in the details of a `RUNTIME_PACKAGE_NOT_READY` card. The inbox no longer has a build for the game, or the library entry has no disc image to check it against. |
| `ANDROID_IMPORT_PROFILE` | player | Import and play or Replace and play, in the details of a `RUNTIME_PACKAGE_NOT_READY` card. An Experimental game's profile could not be copied beside the build for the check. |
| `ANDROID_IMPORT_RECORD` | player | Import and play, in the details of a `RUNTIME_PACKAGE_NOT_READY` card. The build's record of the disc differs from the one the app keeps for the game. |
| `ANDROID_IMPORT_SAVE` | player | Import and play or Replace and play, in the details of a `RUNTIME_PACKAGE_NOT_READY` card. The staging folder could not be made, or the checked build could not be moved into place. |
| `ANDROID_IMPORT_UNUSABLE` | player | Import and play, in the details of a `RUNTIME_PACKAGE_NOT_READY` card. The build failed the package check: damaged, cut short, or made for another disc, device or app version. The rest of the line is the check's own reason. |
| `ANDROID_APK_REQUIRED` | player | Build for Android: no Nakagawa APK was named, so there is no SDL3 to link the game against. |
| `ANDROID_APK_UNREADABLE` | player | Build for Android: the file chosen as the Nakagawa APK could not be read as an APK. |
| `ANDROID_APK_UNUSABLE` | player | Build for Android: the APK holds no whole arm64 `libSDL3.so`, so it is not a Nakagawa APK the game can be built for. |
| `ANDROID_NDK_MISSING` | player | Build for Android: Google's Android NDK, at the version the app is built with, is not installed. Nakagawa does not download it; the dialog says how to install it. |
| `ANDROID_NDK_UNUSABLE` | player | Build for Android: the NDK named for the build has no Clang for the app's arm64 target. |
| `ANDROID_SDL3_HEADERS_MISSING` | player | Build for Android: SDL3's headers were not found beside the build tools. |
| `BUILD_LIBRARIES_MISSING` | route | A Linux package build was asked for on a system without SDL3's or Vulkan's development files (headers and link libraries), which a game is compiled and linked against. The message names each missing piece and the package that provides it, or the [container route](SETUP.md#build-games-on-a-read-only-system) on a system whose own files are read-only. When Vulkan's files could not be checked (no Make or compiler, a build folder that cannot be written, a Makefile or `LIBS` that Make or the shell cannot read, or a compiler or linker that stops for another reason), that is not this code: the planner prints `BUILD_LIBRARIES_UNCHECKED:` with the reason on a line of its own, and the build goes on and names the fault itself. Nothing was generated or compiled. `nk_cli.py build-package` reports it as a failed `preflight`, which the player shows as "Build not started". |
| `BUILD_TOOLCHAIN_MISSING` | player | “Data folder path not usable for building” means a semicolon in the Windows data folder path keeps downloaded tools off PATH and Nakagawa could not find another usable toolchain. “A build tool is missing” names the first missing system tool (Python, GCC or Make) and, on Linux, the package that provides it. The details say where Nakagawa looked. On a Linux system whose own files are read-only (SteamOS, Fedora Silverblue), it names the [container route](SETUP.md#build-games-on-a-read-only-system) instead. |
| `BUILD_TOOLS_BLOCKED` | player | Build, or Settings > Third-party notices, found something in the downloaded build tools folder that downloading the tools again cannot replace: a folder where a tool's file belongs, a file where a folder belongs, or a link or junction inside the folder (the whole folder may be moved and replaced by a link or junction; a link to a folder that cannot be found is reported here too). No download was offered and nothing was changed. The card names the folder and the path; moving that item away, or Remove build tools in Settings, clears it. For a link to a folder that cannot be found, the card leads with connecting the drive the folder is on, then Try again where the card offers it (a build for this device), and names Remove build tools for a folder that is gone (#4562). |
| `BUILD_TOOLS_UNCHECKED` | player | Build, or Settings > Third-party notices, could not finish checking the downloaded build tools: a file or folder in the build tools folder could not be read (access denied, a disconnected drive), or `installed.json` lists more files than the player checks or a GCC version it cannot read. Nothing was downloaded or changed. The card names the folder and what stopped the check, and Build offers Try again; for a record past the player's limits, which every check finds again, the card points to Remove build tools instead and offers no Try again (#4562). |
| `CACHE_CLEAR_FAILED` | player | Some files in the shared-library cache could not be removed. |
| `CANCELLED` | decrypt, disc, player | The operation was cancelled; nothing was kept. |
| `CHEAT_DB_BAD_ARGUMENT` | player | A cheat database step was given no pinned source, file or transport. |
| `CHEAT_DB_CANCELLED` | player | The cheat database download was cancelled; nothing was written. |
| `CHEAT_DB_EXISTS` | player | A `cheat.db` is already there and replacing it was not confirmed. |
| `CHEAT_DB_HASH_MISMATCH` | player | The downloaded cheat database is not the file its source pins (SHA-256); nothing was written. |
| `CHEAT_DB_HTTP_STATUS` | player | The cheat database host answered with an HTTP status other than 200. |
| `CHEAT_DB_IO_ERROR` | player | The cheat database could not be read or written in the user data folder. |
| `CHEAT_DB_LIST_INVALID` | player | The list of cheat database sources is not valid, or names a source that is not pinned. |
| `CHEAT_DB_LIST_VERSION` | player | The list of cheat database sources is a newer version than this player reads. |
| `CHEAT_DB_NOT_A_DATABASE` | player | The file is not a usable cheat database: it is not a CWCheat file, it has a cheat outside every game's `_S` line, or no game in it has a cheat. A cheat's state character is not a reason: `_C1` and a typo such as `_CO` are imported off. Nothing is changed. |
| `CHEAT_DB_NOT_REACHED` | player | The cheat database host did not answer. |
| `CHEAT_DB_OUT_OF_MEMORY` | player | There was not enough memory to hold the cheat database. |
| `CHEAT_DB_REDIRECT_REFUSED` | player | The cheat database answer came from a host other than `raw.githubusercontent.com`. |
| `CHEAT_DB_SIZE_MISMATCH` | player | The downloaded cheat database is not the size its source pins; nothing was written. |
| `CHEAT_DB_TOO_LARGE` | player | The cheat database or its list of sources is larger than allowed. |
| `CHEAT_DB_TRUNCATED` | player | The cheat database download broke off before its end. |
| `CLI_NOT_FOUND` | player | The player couldn't find the project's build script. For the Windows release, check that the complete ZIP was extracted and that `source` is beside `bin`. Installing a compiler alone does not replace the script. |
| `DATA_DIR_UNAVAILABLE` | route, player | Nakagawa's data folder is not available, or its logs folder could not be made; the code does not say why. |
| `DESTINATION_WRITE_FAILED` | player | A verified download could not be moved into place, or its downloads folder could not be prepared. |
| `DISC_IMPORT_FAILED` | player | The launcher could not copy the picked Android document into its library. The message names the cause. |
| `DISC_PATH_TOO_LONG` | player | The disc image picked in the file picker, or dropped alone on the window, is in a folder too deep to read, so it was not added. |
| `DISC_PICKER_FAILED` | player | The file picker for a disc image, or on Android for a game's own decrypted files, could not open, whichever button or key opened it (such as **Choose a disc image** or **Choose files**). The card's details give the system's reason. Nothing was added. |
| `DISK_FULL` | player | The system reported that the disk is full while a file or folder was being saved, or the drive has too little room for the build tools the ZIP unpacks ([#4266](https://github.com/Jstar269/nakagawa-recomp/issues/4266)). |
| `DISK_WRITE_FAILED` | player | A folder or file for the build tools could not be made or written, or the Python runtime could not be prepared or moved into app data. When the system gave a reason, the message includes it. |
| `ERROR_UNKNOWN` | player | The player raised an error without a code. This is a defect in the player. |
| `FACTORY_RESET_BUSY` | player | Factory reset has to wait for a running operation. |
| `FACTORY_RESET_FAILED` | player | Factory reset did not finish. |
| `FACTORY_RESET_UNVERIFIED_ROOT` | player | Factory reset could not establish that it can move the data folders safely. Nothing was moved. The card names the folders in use and, except on Android, offers **Open data folder**. |
| `FONT_PICKER_FAILED` | player | The file picker for **Choose font files** could not open. The card's details give the system's reason. No fonts were imported. |
| `FOLDER_OPEN_FAILED` | player | A folder could not be opened. |
| `HASH_MISMATCH` | player | A download did not match its pinned SHA-256. |
| `HOMEBREW_KEPT_COPY_NOT_DELETED` | player | **Delete kept copy** could not remove a homebrew program's kept copy; the message says why. |
| `INSTALL_CANCELLED` | player | The prerequisite install was cancelled. |
| `INTERNAL_ERROR` | decrypt, disc, player | A C engine returned a result it has no name for. This is a defect in Nakagawa. |
| `LIBRARY_TITLE_NOT_FOUND` | player | A disc's add to the library reported success, but its title could not be found there afterward, so the game was not started. Also shown when **Try again** or **Restart game** on an error card is chosen after the game has left the library. |
| `LIBRARY_WRITE_FAILED` | player | The library could not be saved. |
| `LINK_OPEN_FAILED` | player | A web link could not be opened in the browser. |
| `MANIFEST_INVALID` | player | A prerequisite's pinned download entry (URL, size or SHA-256) is invalid. |
| `N3DS_DEVKITPRO_INCOMPLETE` | route | Build for 3DS: devkitPro is there, but files of its 3DS Development package are missing. The message names them. |
| `N3DS_DEVKITPRO_MISSING` | route | Build for 3DS: devkitPro, which compiles the game for the console, was found neither in the folder `DEVKITPRO` names nor where its installer puts it. Nakagawa does not download it. |
| `N3DS_SDL3_MISSING` | route | Build for 3DS: no SDL3 built for the 3DS was named, or the named folder lacks its header or library. |
| `NEWS_HTTP_STATUS` | player | The news host answered with an HTTP status other than 200. |
| `NEWS_INVALID` | player | The news feed is not a valid project news file; nothing was changed. |
| `NEWS_NOT_REACHED` | player | The news host did not answer. |
| `NEWS_REDIRECT_REFUSED` | player | The news answer came from a host other than the news host. |
| `NEWS_TOO_LARGE` | player | The news feed is larger than allowed. |
| `NEWS_TRUNCATED` | player | The news feed download broke off before its declared length. |
| `NEWS_VERSION` | player | The news feed is a version this player does not read. |
| `OFFLINE_OR_NETWORK_ERROR` | player | A download failed because the network is unavailable. |
| `PATH_TOO_LONG` | player | A path is longer than the system allows. |
| `PLATFORM_UNSUPPORTED` | player | Prerequisite downloads and their checks run on Windows only. |
| `PREREQUISITE_BUNDLE_INVALID` | player | The bundled build tools are damaged. |
| `PREREQUISITE_FETCH_START_FAILED` | player | The prerequisite download could not start. |
| `PREREQUISITE_INSTALL_FAILED` | player | The prerequisite install failed. |
| `PREREQUISITE_MANIFEST_INVALID` | player | The prerequisite manifest is invalid. |
| `PREREQUISITE_TITLE_GONE` | player | The build tools finished installing, but the game they were downloaded for has left the library, so no build started. |
| `PYTHON_ARCHIVE_EXTRACT_FAILED` | player | The verified Python archive could not be extracted. |
| `PYTHON_ARCHIVE_INVALID` | player | The verified Python archive does not contain Python. |
| `PYTHON_BOOTSTRAP_FAILED` | player | The verified Python runtime could not be installed. |
| `PYTHON_BOOTSTRAP_START_FAILED` | player | The Python bootstrap could not start. |
| `PYTHON_NOT_FOUND` | player | The verified Python runtime is not in app data. |
| `REDIRECT_REJECTED` | player | A download was redirected to a host it does not use. |
| `REMOVE_FAILED` | player | The game could not be removed from the library. The card says whether anything was removed, and names any saves left outside their folder. |
| `SAVES_ADD_FAILED` | player | A save folder could not be added to a title's saves. An encrypted PSP save, or one whose `PARAM.SFO` can't be read, is refused before anything is copied. |
| `SAVES_BACKUP_FAILED` | player | A title's saves could not be backed up. |
| `SAVES_PICKER_FAILED` | player | The folder picker for adding a save could not open. |
| `SAVES_RESTORE_FAILED` | player | Nakagawa refused the backup or could not finish restoring it. Read the card before retrying: if the swap could not be undone, the old saves are in the folder it names. On a shared stick the message can report a partial restore. Keep the backup and any copies left aside, and don't save new progress until you have found the expected save. |
| `SAVES_SET_ASIDE_FAILED` | player | A save the game could not use was not set aside. It is where it was, unless the card says that Nakagawa puts it back the next time it opens your saves. |
| `SIZE_MISMATCH` | player | A download is not the size its manifest lists. |
| `SPAWN_FAILED` | player | A tool process could not be started. |
| `SWEEP_REPORT_INVALID` | library | A sweep run's report has no failure class. |
| `SWEEP_ROUTE_FAILED` | library | A sweep run wrote no report. |
| `SWEEP_TIME_BUDGET` | library | A sweep run ended at its time budget. |
| `TEXTURE_PACK_PICKER_FAILED` | player | The folder or file picker for choosing a game's texture pack could not open, or returned a path too deep to read. |
| `TITLE_SETTINGS_FULL` | player | A game's play setting was not saved: the list of per-game settings is full, even after the settings of discs no longer in the library were dropped. Nothing was changed. |
| `TITLE_TIME_BUDGET` | library | A library build ended at the title's time budget; `failed_stage` names the stage that was running. |
| `TOOLS_IN_USE` | player | The build tools are in use and cannot be removed now. |
| `TOOLS_REMOVE_FAILED` | player | The downloaded build tools could not be removed. |
| `TRUNCATED_BODY` | player | A download ended early. |
| `UPDATE_ANSWER_TOO_LARGE` | player | GitHub's answer to the update check was much larger than expected. |
| `UPDATE_ANSWER_UNEXPECTED` | player | GitHub's release list named a page or file outside this repository. |
| `UPDATE_ANSWER_UNREADABLE` | player | GitHub's answer was not a release. |
| `UPDATE_CHECKSUM_CONFLICT` | player | The release's checksum file and GitHub's checksum disagree. |
| `UPDATE_CHECKSUM_INVALID` | player | The release's checksum file is not in the expected form. |
| `UPDATE_CHECKSUM_MISSING` | player | The release publishes no checksum for this system's download. |
| `UPDATE_CHECKSUM_WRONG_FILE` | player | The release's checksum file is for another file than this system's download. |
| `UPDATE_DOWNLOAD_CANCELLED` | player | The update download was cancelled. |
| `UPDATE_DOWNLOAD_FAILED` | player | Nakagawa could not check the download details, such as the file size or address. |
| `UPDATE_DOWNLOAD_REMOVED` | player | The checked download is no longer on this device. |
| `UPDATE_GITHUB_REFUSED` | player | GitHub answered with an error, such as HTTP 403 or 429 after too many requests from one address, or a server error. Try again later. |
| `UPDATE_HASH_MISMATCH` | player | The download did not match the release's SHA-256, when it arrived or when it was checked again at Install. Nakagawa deletes it; when it cannot, the message does not say so. Nothing is installed. |
| `UPDATE_INCOMPLETE_DOWNLOAD` | player | The download is not the size the release lists. |
| `UPDATE_INSTALLED_BY_SETUP` | player | This copy was installed with Setup, so it updates by running the new release's Setup. |
| `UPDATE_INSTALL_ARCHIVE_UNVERIFIED` | player | The downloaded file could not be read again before unpacking, for example because another program was writing it, or on Linux no sealed copy of it could be made. Nothing is installed. Download the new version again. |
| `UPDATE_INSTALL_EXISTS` | player | The new version is already unpacked. |
| `UPDATE_INSTALL_INCOMPLETE` | player | What was unpacked is not a whole release, so Nakagawa removed it: a file the release's `SHA256SUMS.txt` lists, or the player itself, is missing, or there is no `SHA256SUMS.txt`. On Linux also a link, a special file or an entry outside the archive's one folder, or a player that is not marked as a program. The download was checked before, so on Windows a missing file means unpacking lost it, often to Windows Security. |
| `UPDATE_INSTALL_LEFTOVER` | player | A folder Nakagawa did not make is where the new version unpacks. (Nakagawa's own unpack left by an interrupted install is removed on the next try.) |
| `UPDATE_INSTALL_LEFTOVER_IN_USE` | player | An interrupted install's unpack folder could not be removed; something has it open. |
| `UPDATE_INSTALL_MOVE_FAILED` | player | The new version could not be moved into place. |
| `UPDATE_INSTALL_NOT_WRITABLE` | player | The install folder is not writable. |
| `UPDATE_INSTALL_PATH` | player | The path of the new version's folder, or of a file in it, is too long. |
| `UPDATE_INSTALL_PERMISSION` | player | Android: the player was sent to the setting that lets Nakagawa install its update; Install works once it is on. |
| `UPDATE_INSTALL_CANCELLED` | player | Android: the player declined the update on Android's prompt. Nothing was changed. |
| `UPDATE_INSTALL_NOT_THIS_APP` | player | Android: the downloaded APK is not this app, or another certificate signed it (a debug or self-built copy is), so Android would not install it over this copy. |
| `UPDATE_INSTALL_REFUSED` | player | Android did not install the update, or Nakagawa's window was not open to ask from. Nothing was changed. |
| `UPDATE_NO_RELEASES` | player | GitHub lists no release. |
| `UPDATE_NO_SIGNING_KEY` | player | This build does not carry both update signing keys, so it fetches no update. |
| `UPDATE_NO_WINDOWS_ZIP` | player | The release has no download for this system (the Windows ZIP, the Linux archive or the Android APK; the code keeps its first name). |
| `UPDATE_OFFLINE` | player | GitHub could not be reached. |
| `UPDATE_PLATFORM_UNSUPPORTED` | player | This step of updating is not built for this system: the check and the download work on Windows, Linux and Android, Install on Windows, Linux x86-64 and Android. |
| `UPDATE_PROXY_SIGN_IN` | player | The network's proxy asks for a sign-in (HTTP 407), which Nakagawa cannot give. |
| `UPDATE_REDIRECT_REJECTED` | player | GitHub redirected to a host the updater does not use. |
| `UPDATE_SAVE_FAILED` | player | The download could not be saved. |
| `UPDATE_SIGNATURE_INVALID` | player | The release's signature does not match its checksum file. |
| `UPDATE_SIGNATURE_MISSING` | player | The release lacks one or both signatures of its checksum file (`.minisig`, post-quantum `.minisig2`). |
| `UPDATE_SIGNATURE_UNKNOWN_KEY` | player | The release is signed with a key this build does not know. |
| `UPDATE_SIGNATURE_UNREADABLE` | player | The release's signature file is not in the expected form. |
| `UPDATE_START_FAILED` | player | An update step could not start. |
| `UPDATE_TRANSPORT_MISSING` | player | The Linux player cannot use libcurl. The system library is missing, older than 7.66 or incomplete, or a libcurl file was found beside the executable. |
| `UPDATE_UNPACK_FAILED` | player | The archive tool (Windows' `tar.exe`, or on Linux the system's tar) did not start, or stopped with an error while unpacking. The message names its output file only when the player kept one. The download is left in place, and **Open folder** shows it, to unpack by hand. |
| `UPDATE_UNPACK_UNAVAILABLE` | player | The archive tool was not found: Windows' `tar.exe`, or on Linux the system's tar in `/usr/bin` or `/bin`. |
| `UPDATE_VERSION_UNKNOWN` | player | This build carries no version to compare. |
| `ARCHIVE_INVALID` | player | A verified build-tool archive has a file entry with no readable payload. Keep the archive unchanged and report the tool name and reviewed error; retrying the same pinned archive may repeat the failure. |
| `ARCHIVE_LINK_REJECTED` | player | A link in the tool archive is not safe to install. Leave the archive unchanged and report the reviewed error. |
| `ARCHIVE_PATH_REJECTED` | player | The installer refused a build-tool archive member with an unsafe name or location. Keep the archive unchanged and report the tool name and reviewed error. Do not unpack it by hand or bypass the check. |
| `ARCHIVE_SPECIAL_FILE_REJECTED` | player | The tool archive contains a device entry or named pipe the installer does not accept. Do not extract it by hand. |
| `ARCHIVE_UNSUPPORTED` | player | The installer could not open the tool archive. For a zstd archive, check that the Python used by the installer has zstd support. If it does, report the tool name and reviewed error; this code can also mean the archive is unreadable. |
| `INSTALL_PATH_CONFLICT` | player | A file and folder need the same path during tool installation. Keep your existing data and report the reviewed details before moving anything. |
| `INSTALL_ROOT_REJECTED` | player | The tool installer refused a destination inside the source tree. Choose the normal per-user location or a separate writable folder. |
| `LINUX_BUNDLED_SDL3_UNUSABLE` | player | The SDL3 library for the Linux package is missing or unsuitable. Check the documented Linux prerequisites, then rebuild. |
| `ARCHIVE_LINK_UNRESOLVED` | player | The installer could not resolve a link target in the verified tool archive. Keep the archive unchanged and report the tool name and reviewed error. Do not edit or replace archive members. |
| `INSTALL_WRITE_FAILED` | player | The installer could not read its list of build tools or could not write verified tool data. **Copy details** names the file that failed. If it is in the active data folder, check that the folder is writable, then retry. If it is one of Nakagawa's own files, check that the Nakagawa folder is complete and readable. Leave your saves and library intact. |
| `PACKAGE_METADATA_MISMATCH` | player | A tool package's unpacked name or version did not match the pinned entry. Keep the archive unchanged and report the expected and actual values from the reviewed details. Do not override the pin. |
| `PREREQUISITE_MANIFEST_NOT_FOUND` | player | Nakagawa could not locate or read the pinned build-tools manifest. Check that the whole release was extracted and is readable. Extract into a separate folder if needed; keep the old installation and its data. |
| `REMOVE_PLAN_FAILED` | player | The player could not prepare a safe removal plan. No removal was run from this card. Keep the game, disc and saves in place; read the reason before trying again. |

## Stop boundaries

When a running game reaches something Nakagawa does not run, the runtime stops it at a
named boundary and the player's problem report says `RUNTIME_SEMANTIC_BOUNDARY`. The boundary
name is written as `BOOT_EVENT phase=stop reason=semantic-boundary boundary=<name>`. That spelling is
the stop's name everywhere in the player. The log line of an `aot-return-` or `resume-` stop spells it
in capitals (`SEMANTIC_BOUNDARY: AOT_RETURN_TARGET_MISMATCH`); the player reads both as one name.

| Boundary | Issue | Meaning |
| --- | --- | --- |
| `aot-return-scope-corrupt` | — | A guest callback or interrupt handler returned with the calls of the code it interrupted changed. This is a defect in Nakagawa. |
| `aot-return-scope-pop` | — | A guest callback or interrupt handler ended a call that belongs to the code it interrupted. This is a defect in Nakagawa. |
| `aot-return-target-mismatch` | — | A translated function returned to an address that is neither its caller's resume point nor the resume point of an enclosing call. |
| `aot-return-tracking-corrupt` | — | A translated call ended and the runtime's record of it was gone. This is a defect in Nakagawa. |
| `aot-return-tracking-unavailable` | — | The host had no memory for the record of another nested call. |
| `display-unsupported` | — | The game window cannot use the display: it offers no picture mode the window can show the game, its pause menu and its HUD in (a display set to HDR only, for example), its picture modes lack a use the window draws with, or their list kept changing while it was read. At the start no window opens and the game does not start; while the game runs, the display changed or the window moved to such a display. The runtime prints `DISPLAY_UNSUPPORTED`; the launcher's card says the game can't be shown on this display and to try HDR off or another display. |
| `graphics-device-lost` | — | The graphics device was lost (the driver may have reset) and ten tries to start the graphics again failed, or presenting could not recover, so no more frames can be shown. The runtime prints `RENDERER_LOST` and stops as a closed window does; the launcher's card says the graphics device was lost. |
| `guest-deadlock` | — | A game thread waits on a kernel object, another thread's end, the pad or the VBLANK, and nothing the runtime runs can wake one. While a VBLANK handler of the game is enabled, the run ends only after the handler ran on 64 VBLANKs with nothing else ahead and no thread became ready, and the line says that it ran. The runtime prints `GUEST_DEADLOCK` with each thread's wait and ends with status 12; a bring-up report names it `RUNTIME_SEMANTIC_BOUNDARY` with the runtime boundary `GUEST_DEADLOCK`. |
| `host-fiber-stack-bounds-unavailable` | — | The dispatcher could not measure the host fiber stack before a nested guest call. |
| `host-fiber-stack-exhausted` | — | A nested guest call would leave less than the 128 KiB safety margin on the host fiber stack. |
| `incomplete-executable-span` | — | An instruction fetch ran past the end of an executable span. |
| `interpreter-rejection` | — | The interpreter refused a transfer with no more specific name, or the boundary name was empty or invalid. |
| `invalid-control-flow` | — | The game made a control transfer the interpreter cannot follow. |
| `invalid-guest-memory-access` | — | The game accessed memory outside guest memory. |
| `libfont-startup-unavailable` | — | The game's libfont `module_start` could not run, so its font library never becomes ready. |
| `misaligned-control-target` | — | The game jumped to a misaligned address. |
| `misaligned-guest-memory-access` | — | The game made a misaligned memory access. |
| `null-code-pointer` | — | The game jumped to address 0, a null code pointer. |
| `null-data-pointer` | — | The game read or wrote through a null pointer. |
| `resume-fault` | 2172 | A thread restored from a direct save state (a developer switch) could not go on where it was saved. |
| `target-not-executable` | — | The game jumped to an address outside executable code. |
| `unsupported-import-<name>` | — | The game called the system function `<name>`, which Nakagawa does not provide. Only infrastructure imports cite #4323 (sceNet except sceNetAdhoc, sceHttp and sceSsl). |
| `unsupported-interpreter-form` | — | The interpreter met an instruction form it does not run. |
| `window-unavailable` | — | No presenter could open the game window: the Vulkan window did not start (no display, or no Vulkan driver or loader, for example) and no GDI window could take its place, or a frame copy could not be allocated. The player sets `SR_WINDOW_REQUIRED=1` for the games it starts, and `0` for a headless acceptance launch. A launch with `1` stops before the game starts, with status 2, and the runtime prints `WINDOW_UNAVAILABLE` after the line that says what failed. The launcher's card says the game window couldn't open (on Android, that the game's graphics couldn't start), what to check and where the log is. A window launch without `SR_WINDOW_REQUIRED` keeps running with no window, as before. |

## Adding a code

1. Add it to [`assets/failure_codes.json`](../assets/failure_codes.json) with its stage and
   where it appears.
2. Add a row to the stage's table here.
3. For a bring-up report code, add it to the `failure_class` enum in
   [`assets/bringup_report.schema.json`](../assets/bringup_report.schema.json).
4. Run `python -m unittest tools.test_failure_codes`.
