# Archive-backed read-only VFS

Issue #298 implements the generic archive side of the title data route. A title
configuration supplies the data root; this layer does not know a title name, a
guest address, or a fixed archive filename.

## Contract

`SrArchiveVfs` owns one or more validated `NkXbArchive` mounts. Mount paths are
archive paths supplied by the caller, and the provider derives a numeric XB
variant from a `.xbN` suffix when requested. Every archive is opened through
`nk_xb_open_file` or `nk_xb_open_memory`, so signature, bounds, name, duplicate,
size, compression-header, and path validation remain owned by `nk_xb`.

The provider builds one sorted metadata index from archive members. It never
extracts a member and never performs a recursive walk of an extracted tree.
Lookups use the normalized, ASCII-folded member key. A qualified guest key
selects its exact numeric variant; an unqualified key prefers an unqualified
member and then the lowest numeric variant. Mount order is the deterministic
order supplied by the caller; the first member wins a same-key collision.

The HLE data route checks a loose file at the configured data root before
consulting the archive index. A directory listing merges loose children first,
then archive children, using the existing first-source-wins VFS merge rule.
This makes a user override win for both `sceIoOpen` and `sceIoDread` without
inventing a path alias. Archive lookup is limited to `disc0:`/`umd:` and
unqualified relative keys; it never shadows `ms0:`/`fatms0:` storage. Nor do the
loose and unpacked files: a missing `ms0:` name is not found, in opens, stats and
folder lists, even when the disc has that name. A malformed archive aborts
preparation; a missing member is not an error. The provider never creates,
writes, or repacks files.

### When a loose file is refused

A loose file, and a file of an extracted tree served from the index, is read only if it really lies
in its data root. A link planted in a folder on the way is refused, never followed. The guest gets
`0x80010005`, and `stderr` names the reason:

- `LOOSE_DATA_OUTSIDE_ROOT`: on Linux, a symbolic link stands in the path below the data root. On
  Windows, the final path of the opened file is not inside the data root's, or a link stands in the
  file's own place.
- `LOOSE_DATA_PATH_UNVERIFIED` (Windows only): Windows could not give the final path of the file or
  of its data root. The line says which one, the Windows error and the file system. Over a network
  share Windows asks each folder of the path for its name, so an account that may read the file but
  not list a folder above it gets error 5 (access denied).
- `LOOSE_DATA_NOT_REGULAR`: the name is a device or a pipe, or a folder in a call that takes only a file
  ([Folders](#folders) names the calls that find one).

If the data folder holds no link, move it to a folder on an internal NTFS drive. The Windows rule was
checked on a local NTFS volume; exFAT, ReFS and network shares are not checked yet
([#4483](https://github.com/Jstar269/nakagawa-recomp/issues/4483)).

## Read path and cache

An open descriptor records the mount and member indices. Reads validate the
requested range, decode through the existing `nk_xb_read_entry` boundary, and
copy only the requested range. Uncompressed ranges can be copied directly;
compressed members are decoded on demand. Decoded members use a bounded cache
with a byte budget and entry-count budget. A member larger than the cache is
decoded into a temporary bounded buffer for that read and is not retained.

Seek, partial reads, `sceIoGetstat`, and `sceIoDread` use the same indexed
metadata as reads. A decoder or cache failure returns an I/O failure; it never
returns fabricated bytes or silently falls through to an unrelated source.

## Folders

`sceIoGetstat`, `sceIoDopen`, `sceIoChdir` and a read-only `sceIoOpen` look for a folder in the same
places and in the same order: the disc, then the Memory Stick for a name that can be there, then the
loose files, the index and the archives. `sceIoGetstat` reports what `sceIoDread` lists for that
folder: mode `0x1124`, attribute `0x0010`, and zero for the size, the dates and the start sector.
A loose folder behind a link that leads out of the data root is refused with `0x80010005` and
`LOOSE_DATA_OUTSIDE_ROOT`, in listings and in `sceIoGetstat`.

A PSP opens a folder of the disc with `sceIoOpen` and closes it with 0 (`PSP-UMDIO-001`), so a folder
of the loose files or an archive does the same through `disc0:`. Every other call on that descriptor
is unmeasured and stops at `IO_FOLDER_OPERATION`.

## Names outside ASCII

A host folds or normalizes bytes outside ASCII by its own rules, so two disc
files could become one host file. Setup therefore stores such a file under an
ASCII name made from the disc's bytes, for example `%83%41.DAT` for the bytes
`83 41` and `.DAT`. `sr_vfs_host_name_from_disc` in `src/rt/asset_index.h`
holds the rule, and `stage_host_name` in `tools/nk_core/iso_inspect.py` gives
the same names. The rule can be turned back, so no list is kept: loose files
open, stat and list under the disc's own bytes. Every other ASCII name is
stored as it is, except one that reads as such a stored name (`%C3.DAT`), whose
`%` is stored as `%25`. A name whose stored form is longer than 255 characters
is refused before anything is written (`[STAGE_NAME_TOO_LONG]`). Members of an
unpacked `.xb.d` folder keep the names the archive gave them.

## Startup boundary

`sr_host_data_prepare` discovers archive files in the declared data root before
guest execution. If at least one archive is present, it builds the archive
index and skips the extracted-member walk. Loose files remain available through
bounded on-demand path checks and per-directory enumeration. If no archive is
present, the existing loose-file census and lookup path is used unchanged.

A data root with no archives therefore retains the old behavior. A data root
with an invalid archive is `FAILED`, even if a loose tree exists, so malformed
container data cannot be hidden by an unrelated source.

## Boundaries and follow-up

The provider is read-only. Archive selection, localized roots, title directory
layout, and the relationship between a packed `xbdata` directory and adjacent
loose content belong to the manifest/filesystem configuration coordinated with
issue #289. Private-title acceptance, hardware behavior, archive repacking, and
write-through overlays are outside this issue.
