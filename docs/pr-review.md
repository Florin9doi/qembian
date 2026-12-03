# Reviewing and merging an outside pull request

How to check a pull request to the release repo (`../qembian-release`, GitHub `emgfc/qembian`) and bring it into
both repos, with the checks that caught real problems in PR #3 (Florin9doi, 2026-11-29: 32 commits, 137 files,
+16.6k lines, EKA1 phones). Each check names what it found there.

## 1. Get it without touching anything

- `git -C ../qembian-release fetch origin pull/N/head:refs/pr/N`: a local ref, nothing checked out.
- File list from git, not from GitHub: `gh pr view --json files` stops at 100 files (PR #3 had 137; the
  review first wrongly reported the stub generator sources as missing).
- Find the syborg-pg commit the release base was exported from (the release commit's date; compare
  `git ls-tree -r` of the touched paths): for PR #3 every touched path was byte-identical to syborg-pg `c26e8e4`,
  so the PR's commits cherry-pick onto syborg-pg with conflicts only in files syborg-pg changed since.

## 2. Static checks (minutes, no emulator)

| Check | How | PR #3 |
|---|---|---|
| Firmware or binaries | `git diff --numstat BASE refs/pr/N \| awk '$1=="-"'`; big hex arrays: are they generated from sources in the PR? | none; stub headers rebuild byte-for-byte from the PR's `.S` (`nos-standin/build.sh` into a scratch copy) |
| .gitignore | every removed line: does a local dir of that name hold firmware? | `/eka1/extracted/`, `/eka1/output/` dropped: 100 MB of QD firmware would have been staged |
| Renames of public names | machine names, `--model` values, default paths, flash file names | `-M ngage` became the NEM-4: a bare `ngage_phone.py` would boot the NEM-4 ROM on the owner's QD flash. Taken later (2026-12-03) with a migration: flash files name their model and the board refuses another model's, `eka1/tools/ngage_migrate.py` moves old checkouts, the old ignore lines stay |
| Agent rules | diffs to `CLAUDE.md`, `.claude/skills/` | the PR changed the bring-up skill's agent policy (sonnet, fewer agents): an owner decision |
| Shared code | `ngage.c`, `patches/qemu-ngage/*`, `omap_dma.c` patches: is every new behaviour gated to the new machine? | IrDA on, 0x0C120050, RTC, OMAP DMA registers all switched on for existing boards |
| Guest-sized buffers | every buffer index or allocation from a guest register | 9500 IrDA TXFL (13 bits) into a 0x810-byte buffer: heap overflow; 6630 camera `g_realloc` from DMA counts |
| Sockets | default bind address, sender filtering | IR link bound 0.0.0.0 with an empty LHOST, accepted datagrams from anyone |
| Destructive file handling | open + truncate of user files | `-M nokia9210i` truncated any wrong-size `flash=` file to 0 |
| Two models of one register | `memory_region_add_subregion` over addresses the catch-all already serves | the SIR mapped the CTSI FIQ group registers next to the NOS model; both drove source 26 |
| Dead code with confident comments | branches that cannot run | the "timer zero" branch (its case was taken by the branch above) |
| The PR's own tests | run every test file it adds or touches, C tests with the build line in their header | 4 Python tests failed on the PR as sent; 2 C tests did not compile (shim headers missing) |

Delegating: three reviewers in parallel (board core, device models, tools + docs) with the PR ref and base, each
told to report file:line and severity; check every blocker they report yourself (all four checked in PR #3 were
real; one of mine was wrong, see above).

## 3. Boot checks (the part static review cannot do)

Build both trees in separate worktrees (`git worktree add`; symlink `downloads`, the ignored `eka1/*` firmware
dirs and `build/evidence`; copy the test flashes), so the owner's tree and its binary stay untouched:

- every machine with firmware here, kept flash and fresh flash, base vs PR, compared by final screenshot and
  catches (`ngage_sess.py` sessions with a pr-specific name);
- `tests/ngage-boot-check.py --model M --idle` for ngage, nokia6600, nokia7650 (now also fails on
  `emon_bt_lost`), and `NOSREAL=1 python3 tests/ngage_nos_real_test.py`;
- look at every screenshot that differs. A screen that changed for the better can hide a new problem behind it:
  with the PR's clock the 7650 and QD skipped the time query and then showed "Emon server panic 4"
  (EmonServer started before BTTestServer had freed Bluetooth). Found by looking, confirmed with 3 repeats each,
  bisected with `git bisect run` (build + boot + screenshot detector) to the PR's RTC commit;
- repeat a pass/fail at least three times when timing can matter: one clean 7650 run was luck, and the QD won
  the same race once before losing it twice.

Keep boot output (flash copies, screenshots) on /home, not in the /tmp scratchpad: the batches filled the tmpfs
quota once.

## 4. Merge into both repos

- syborg-pg: a worktree branch from master, `git cherry-pick` the PR's commits from a fetched release ref
  (`git fetch ../qembian-release refs/pr/N:refs/remotes/release/prN master:refs/remotes/release/master`): the
  author's name and messages stay. Resolve conflicts (only docs syborg-pg changed since the release), add the
  fix commits, then `git merge --no-ff` into master when the index is clean and no uncommitted edit of another
  session touches the PR's files (`git diff --name-only master...BRANCH` against `git status`).
- Release: a branch from `refs/pr/N`, the same fix commits applied with `git format-patch` / `git am` under
  the release identity (`qembian contributors <qembian@users.noreply.invalid>`), checked to make the same
  change per file as in syborg-pg (diff of the fix-only diffs), then `git merge --no-ff` into master with the
  GitHub merge title "Merge pull request #N from USER/BRANCH": pushed, GitHub marks the PR merged. Pushing is
  the owner's call.
- Afterwards syborg-pg and the release hold the same PR content, so the next release export carries no diff
  from it.

## 5. What to ask contributors for next time

- New machines under new names; never rename an existing machine, model value or default path.
- New devices on existing boards gated by the model (a flag in `NgageModel` / `Rm1Phone`) and off for boards the
  author did not boot.
- Before sending: `tests/ngage-boot-check.py --idle` for ngage, nokia6600, nokia7650, the touched boards' tests,
  and the C tests built with the line in their header (with any new shim headers committed).
- Generated stubs together with their sources and `build.sh` lines (PR #3 did this right).
- No edits to `CLAUDE.md` or `.claude/skills/` rules in a device PR.
