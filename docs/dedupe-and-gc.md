# Deduplication and cleanup

Use `src dedupe` to share disk blocks without removing checkouts. Use `src gc` to remove old linked worktrees. Use `src prune` for registrations whose directories have already disappeared.

The defaults differ. **Deduplication previews changes. Garbage collection removes eligible worktrees unless you pass `--dry-run`.**

```sh
src dedupe --json
src gc --dry-run --json
src prune --dry-run --verbose
```

## Share blocks across existing worktrees

An ordinary Git checkout can contain the same files as a Source checkout without sharing their storage. An extent is a range of file data on disk. Two files can share some extents and store other ranges separately.

`src dedupe` scans tracked regular files across the current repository's worktrees. It groups files by device, size and Git blob ID. Two files need not have the same name. Source checks that each file matches its index entry, inspects extent sharing and compares bytes before sharing new ranges.

It skips dirty or uncertain entries, symlinks, paths under symlinked parents, hard links, empty files and files with no allocated blocks. On macOS, explicit access control lists, BSD flags and custom extended attributes can also exclude a file.

Read the preview before applying it:

| JSON field | Meaning |
| --- | --- |
| `worktrees_scanned`, `files_scanned` | Scope of the scan. |
| `candidate_files`, `reclaimable_bytes` | Files and logical bytes that could share more storage. |
| `skipped_already_shared` | Files that already share the relevant extents. |
| `skipped_dirty`, `skipped_other` | Files that fail the index checks or other eligibility checks. |
| `deduped_files`, `reclaimed_bytes` | Files and logical bytes that the apply run shared. |

On APFS, stop editors, builds and agents that can write to these files before you apply changes. Source creates a clone with `clonefileat`, renames it over the destination and updates index metadata. A writer with an open descriptor can keep writing to the old file after the rename.

On XFS and Btrfs, Source asks the kernel to share equal ranges with `FIDEDUPERANGE`. The destination keeps its file identity.

```sh
src dedupe --apply --json
src dedupe --json
```

The second scan shows what remains eligible. Do not expect free space to increase by exactly `reclaimed_bytes`. Compression, filesystem snapshots and other clones affect the number of blocks the filesystem can release.

## Preview worktree removal

Run the preview in a checkout you intend to keep. It covers the whole repository, not just siblings of the current directory.

```sh
src gc --dry-run --older-than 7d --json
```

Read `main_ref` first. Source treats a checkout as merged when its HEAD is an ancestor of that target, including an exact match. A squash merge can leave the original branch outside this history.

Source tries the target of `origin/HEAD`, then local `main`, local `master`, `origin/main`, `origin/master` and finally the main worktree's HEAD. These are local refs. Fetch first if your decision depends on recent remote changes.

Next, inspect `worktrees`. Each entry reports the path, branch, HEAD, status, proposed action and reason. Compare `dirty_files`, `untracked_files` and `unmerged_commits` before choosing an action.

| Worktree state | Default action | With `--attic` |
| --- | --- | --- |
| Eligible, clean and merged | Remove | Remove without a snapshot |
| Eligible with local edits or unmerged commits | Keep | Verify a snapshot before removal |
| Current, locked, active, too recent or missing | Skip | Skip |
| Conflicts, an unfinished Git operation or a nested checkout | Keep | Keep |

The main worktree never enters the removal list. `src gc` does not repack Git objects or delete branch refs.

## Understand age and activity

The default age is 24 hours. Source checks the latest modification time of the root and entries outside `.git`. A build that writes an ignored cache can make an old branch too recent for cleanup.

Use a number followed by `s`, `m`, `h`, `d` or `w` for seconds, minutes, hours, days or weeks. `--older-than 0` removes the age requirement only.

A Git worktree lock, an active Git lock file or a live session lock prevents cleanup. Examples include `index.lock`, `HEAD.lock`, `.act/lock` and `.agent.lock`. A dead process ID alone does not protect a checkout.

Source also keeps checkouts it cannot inspect safely. Examples include an incomplete directory scan, unresolved index conflicts and entries that hide local changes. If a directory is already missing, see [Prune an interrupted registration](worktrees.md#prune-an-interrupted-registration).

To protect an idle checkout you intend to keep, lock it before cleanup:

```sh
src lock --reason "release review" ../wt-release
src gc --dry-run --older-than 7d
```

When the preview matches your intent, run `src gc --older-than 7d`. Use `src unlock ../wt-release` when the review ends.

## Save local work before removal

**The attic excludes ignored files.** Save any ignored data you need elsewhere before either kind of removal. This includes files that [include rules](include-and-overlays.md#read-the-rules-in-order) brought into the checkout.

Stop work in the candidate checkouts. Preview the same age and attic options that you plan to use:

```sh
src gc --dry-run --older-than 7d --attic --json
```

To run cleanup with the same options, use:

```sh
src gc --older-than 7d --attic --json
src attic list
```

The command scans again. It does not apply a saved preview. Check each `action`, `reason` and `attic_id` in the result. A failed removal can leave both a verified snapshot and the original worktree.

## What a snapshot contains

Source writes a temporary directory under `source-attic/` in the common Git directory. Each completed snapshot has a UTC timestamp and a name derived from the worktree registration.

| File | Purpose |
| --- | --- |
| `meta.json` | Records the original path, branch, commit and snapshot details. |
| `staged.patch` | Captures changes between HEAD and the index. |
| `unstaged.patch` | Captures changes between the index and the working files. |
| `commits.bundle` | Stores unmerged commit history when necessary. |
| `untracked.list`, `untracked/` | Record untracked paths and preserve their files or symlinks. |
| `manifest.sha256` | Records hashes for verification. |

Source omits data files it does not need. It verifies the snapshot and any Git bundle before it renames the temporary directory into place. Only then does it ask Git to remove the archived checkout. If verification fails, Source keeps the checkout.

## Restore a snapshot

`src attic list` prints the newest snapshot first. Each row gives the ID, branch or `-`, abbreviated HEAD and original path. Use the full snapshot ID, not the commit ID.

Replace the example ID below with one from your list:

```sh
src attic list --json
id=20261218T143000Z-wt-parser
src attic restore --json "$id" ../recovered-parser
```

Omit the destination to restore at the original path. Choose a path that does not exist.

Source verifies the snapshot, imports any bundled commits and creates a locked checkout at the saved commit. It reuses the saved branch if it still points there and no checkout uses it. It recreates a missing branch. If the branch moved or another checkout uses it, Source restores a detached HEAD.

Source applies the staged patch first, then the unstaged patch, then restores untracked entries. It releases the temporary lock on success. Restore keeps the snapshot.

```sh
git -C ../recovered-parser status --short --branch
git -C ../recovered-parser diff --cached
git -C ../recovered-parser diff
```

If `detached` is true, give the recovered commit a branch before you continue:

```sh
git -C ../recovered-parser switch -c recovered/parser
```

## Drop a snapshot

`src attic drop` permanently deletes the selected snapshot. Check the recovered files and commits first. If restore failed, keep the snapshot and inspect `src list` before retrying.

```sh
src attic drop "$id"
src attic list
```

Dropping the snapshot leaves the restored worktree in place.
