# Runtime overnight work, archived 2026-12-05

This branch is an archive, not code to merge. It holds every local commit from the
2026-11-25 overnight HLE/runtime session that never existed on GitHub in this exact form,
so nothing is lost when that session's container is reclaimed.

Status of what is here:
- All ten runtime PRs from that night have landed on main (#3060, #3062, #3064, #3066,
  #3068, #3070, #3072, #3074, #3076, #3078). The `fix_*` patch folders are the earlier
  local versions of those commits; the landed versions were revised in review, so use main.
- `fix_msgpipe-send-queues-behind`, `fix_mbx-duplicate-send`, `fix_fpl-alignment`: filed
  separately as draft PRs #3203, #3202, #3204. `fix_mutex-delete-cancel-reschedule`:
  already merged as #3146.
- `wip_mbx-3066-review-partial`: uncommitted, untested review fix for #3066, superseded
  by the merged fix.
- `ge_unset.py`: adds a selftest for sceGeUnsetCallback returning 0x80000100 for an
  out-of-range id (uofw-derived). Test only, no fix written, never run. Not filed.
- `NOTES-2026-11-25.md`: the session's notes as they stood at the stop.

Apply a folder with `git am patches/<folder>/*.patch` on top of the commit it was based on.
