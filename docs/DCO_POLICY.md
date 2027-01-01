# Contribution Rights and Sign-Off Policy (DCO 1.1)

This document defines how contributions to Nakagawa Recomp (`https://github.com/Jstar269/nakagawa-recomp`) record the contributor's right to submit them. A sign-off under the standard **Developer Certificate of Origin (DCO) 1.1** is welcome but optional.

> [!IMPORTANT]
> **How a contribution is licensed**: the project is licensed under GPL-3.0-or-later. Under GitHub's Terms of Service ("inbound = outbound", section D.6), a contribution you submit to this repository is provided under that same licence. In the pull request template, you confirm that you wrote the change or have the right to submit it under that licence. You retain copyright to your original work; neither the confirmation nor a sign-off is a copyright assignment.

---

## 1. What Every Contribution Records

- **Right to submit (required).** Every pull request confirms, in the template, that its author wrote the change or has the right to submit it under GPL-3.0-or-later. A DCO 1.1 sign-off (`Signed-off-by:`) is optional and adds a written, per-commit record of the same certification.
- **Third-party source and assets (required).** The pull request names any third-party source, library or asset data it brings in, with the exact upstream URL, revision and licence, and the area's `PROVENANCE.md` manifest records it with its notices kept ([Importing compatible source](../CONTRIBUTING.md#importing-compatible-source)).
- **AI assistance (required).** AI-assisted generation, translation or reimplementation is disclosed as [`docs/AI_USAGE.md`](AI_USAGE.md) describes.

---

## 2. Developer Certificate of Origin 1.1 Full Text

```text
Developer Certificate of Origin
Version 1.1

Copyright (C) 2004, 2006 The Linux Foundation and its contributors.

Everyone is permitted to copy and distribute verbatim copies of this
license document, but changing it is not allowed.


Developer's Certificate of Origin 1.1

By making a contribution to this project, I certify that:

(a) The contribution was created in whole or in part by me and I
    have the right to submit it under the open source license
    indicated in the file; or

(b) The contribution is based upon previous work that, to the best
    of my knowledge, is covered under an appropriate open source
    license and I have the right under that license to submit that
    work with modifications, whether created in whole or in part
    by me, under the same open source license (unless I am
    permitted to submit under a different license), as indicated
    in the file; or

(c) The contribution was provided directly to me by some other
    person who certified (a), (b) or (c) and I have not modified
    it.

(d) I understand and agree that this project and the contribution
    are public and that a record of the contribution (including all
    personal information I submit with it, including my sign-off) is
    maintained indefinitely and may be redistributed consistent with
    this project or the open source license(s) involved.
```

---

## 3. How to Sign Off Commits (Optional)

If you choose to certify your contribution under DCO 1.1, append a `Signed-off-by:` line with your real name and email address to each commit as you make it (commits already pushed stay as they are):

```text
Signed-off-by: Real Name <email@example.com>
```

You can automatically add this line when committing using Git's `-s` / `--signoff` flag:

```bash
git commit -s -m "feat(component): add new functionality"
```

Only the person who wrote a commit may sign it off.

---

## 4. Pull Requests Without a Sign-Off

A missing `Signed-off-by:` line is **not** a merge blocker and not a defect. The maintainer may merge a pull request without one, on the strength of the right-to-submit confirmation in the template and the repository licence. Third-party and AI-assistance disclosure are still required.

The process is meant to be forgiving. An unticked box, a missing sign-off or an incomplete disclosure is never by itself a reason to close or reject a pull request: the maintainer asks about it in review, or fills in what is known. The only point that cannot be waived is the license itself: code taken from another project must name its source and be under a GPL-compatible license, because GPL-3.0-or-later requires it.

- Nobody, person or agent, adds a sign-off on someone else's behalf.
- History is not rewritten to add sign-offs to commits already merged.
- If you want to sign off your own work, do it before the first push with `git commit -s`. If the
  branch is already pushed, add a new signed-off commit for later work or leave the existing commits
  as they are: a missing sign-off is not a merge blocker. Never rebase or force-push a
  pushed branch (`AGENTS.md` Section 10), and never amend a commit whose exact head has been pushed.
  Only the person does this; an agent never adds a sign-off.

```bash
git commit -s  # before the first push
```

---

## 5. Maintenance & Enforcement

- The pull request template (`.github/PULL_REQUEST_TEMPLATE.md`) asks every contributor to confirm their right to submit and to disclose third-party material and AI assistance.
- **DCO is not a required status check on the public repository.** A sign-off is optional (Section 4), so a required check would block contributions this policy accepts.
- Making sign-off required again is a maintainer policy change to this document, not a repository setting alone.
