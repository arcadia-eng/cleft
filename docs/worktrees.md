# Worktrees

Use `cleft add` to check out a commit into a new directory. Each linked checkout has a private index and HEAD. A clean file can share blocks with another checkout even when the branches differ.

## Choose a branch and destination

Run these examples from a repository with at least one commit. Each row describes a separate checkout.

| Goal | Command |
| --- | --- |
| Start a branch at HEAD | `cleft add -b feature/parser ../wt-parser HEAD` |
| Check out an unused local branch | `cleft add ../wt-review review` |
| Inspect a commit without a branch | `cleft add --detach ../wt-inspect HEAD` |
| Keep a checkout on a removable volume | `cleft add --lock --reason "offline volume" -b travel ../wt-travel` |

With only a path, Cleft uses its last component as the branch name. It selects a matching local branch or normally creates one at HEAD. Remote branch guessing can send the request to Git.

Use `-b` when you need a new branch. `-B` can reset an existing branch to the start commit. Do not use it to resolve a name collision between agents. Give each agent a distinct path and branch.

## Require a copy-on-write checkout

Choose a destination that does not exist. Keep it on the same clone-capable filesystem as the donor checkout.

```sh
cleft doctor --json
cleft add --json --require-cow --no-include -b feature/lexer ../wt-lexer HEAD
git -C ../wt-lexer status --short
```

`doctor` probes the current filesystem. Only `add` checks the actual destination. An existing directory, even an empty one, sends the checkout to Git by default. Other reasons include a promisor repository, reftable storage and `--no-checkout`.

`--require-cow` refuses full delegation to `git worktree add` with exit status 128. It does not require every file to share blocks. Cleft can still write new blobs or ask Git to apply checkout attributes to individual paths.

If ordinary Git checkout is acceptable, omit `--require-cow`. A delegated checkout does not apply [include rules](include-and-overlays.md).

## How Cleft selects a donor

A donor is a working file that can supply the bytes of a target blob. The target commit determines the contents, even if the source checkout has staged or unstaged edits.

1. Cleft considers the current checkout, the main checkout and then registered linked checkouts. It skips duplicate roots and other devices. It keeps at most 16 donors.
2. Cleft reads donor indexes. For a bare repository, it needs a usable linked checkout. Without one it asks Git to create the worktree.
3. For each regular target file, Cleft first tries the same path in the first donor index. The entry must have the target blob ID.
4. If that fails, Cleft builds a lookup table by blob ID across the loaded indexes. It keeps the first eligible entry for each ID. The path can differ.
5. Cleft compares the indexed size with the target blob size and checks the working file before reuse. If reuse fails, Cleft can write the target blob instead.

For example, a branch moves `lib/parse.c` to `src/parse.c` without editing it. The path lookup misses. The blob lookup can still find `lib/parse.c`. If the donor file has local edits, Cleft must not substitute those edits for the committed bytes.

On APFS, Cleft can clone eligible directory trees. On Linux, it requests a file reflink with `FICLONE`. Symlinks and submodule entries take separate paths. Sparse checkout rules can leave files out of the working directory.

## Choose how to verify files

| Option | Checks |
| --- | --- |
| `--verify=stat` | Uses the index entry and filesystem metadata. This is the default. |
| `--verify=hash` | Also hashes cloned content as a Git blob and compares the object ID. |

The initial check rejects conflict stages, assume-unchanged entries, skip-worktree entries and intent-to-add entries. Both cached change time and modification time must precede the index timestamp. This excludes files that Git may have indexed in the same clock tick as an edit.

The metadata check compares file type, size, device, inode, owner, group and modification time. Git settings affect the executable bit and change-time checks. Donor filters or checkout attributes can require hashing even in stat mode.

Use hash mode when file metadata alone does not give enough assurance. It reads file contents even when the filesystem can clone them without reading the data blocks.

```sh
cleft add --verify=hash --json --detach ../wt-audit HEAD
```

## Select the new index format

Cleft writes a new Git index with the destination paths and file metadata. It does not share the donor's staging area.

| Version | Encoding |
| --- | --- |
| 2 | Stores each full path and pads entries to an eight-byte boundary. |
| 3 | Supports extended entry flags, including skip-worktree. |
| 4 | Compresses paths against the preceding path and omits the alignment padding. |

The default is version 4. `index.version` sets the repository preference. `--index-version` overrides it for one addition. If entries need extended flags, the writer raises a version 2 request to version 3.

```sh
cleft add --index-version=3 --detach ../wt-v3 HEAD
git -C ../wt-v3 ls-files --stage
```

`ls-files --stage` shows modes, object IDs and stages. To read the actual format number, inspect the first eight bytes inside the linked checkout:

```sh
(cd ../wt-v3 && od -An -t x1 -N 8 "$(git rev-parse --git-path index)")
```

For version 3, expect `44 49 52 43 00 00 00 03`. The first four bytes spell `DIRC`.

## Read the checkout report

With `--json`, check `ok` and `backend` before comparing file counts. A successful native checkout reports `"backend":"cleft"`. A Git checkout can report `"backend":"git"` with a `fallback_reason`.

| Field | What to look for |
| --- | --- |
| `cloned_files`, `dir_cloned_subtrees` | File clones and directory clones use different units. |
| `oid_donor_matches` | A clone used the blob lookup rather than the first path match. |
| `materialized_files` | Cleft had to write file contents. |
| `attr_fallback_files` | Git handled checkout attributes for selected files. |
| `included_entries` | The include pass added ignored entries after checkout. |
| `timings_ms` | Compare `preflight`, `plan`, `register`, `materialize`, `index` and `total`. |

If `register` takes most of the time, check for [lock contention](troubleshooting.md#resolve-a-registration-timeout) or upstream setup. If `materialize` dominates, compare the clone and blob counts. The counters overlap. Do not add them to estimate the number of tracked files.

## How concurrent registration works

Cleft checks for branch and destination conflicts before it builds the checkout plan. Native registration repeats the check under an exclusive `flock` on `cleft-worktree.lock` in the common Git directory. Each check examines branch use and destination conflicts in one pass over registrations.

The lock holder records its process ID, start time and target. It creates the administrative directory, marks it `initializing`, writes the Git links and sets HEAD. It releases the shared registration lock before it creates tracked files or writes the index. Other agents can register while this checkout fills.

The lock file can remain after the process closes it. Its presence does not mean an agent holds the lock. After about five seconds of contention, `add` reports a timeout and any holder details it can read. Inspect the reported process rather than deleting the file.

Relative administrative links use a different registration step. Git runs `worktree add --no-checkout` to write the links. Cleft can still populate the files.

## Prune an interrupted registration

The per-worktree `locked` file differs from the shared registration lock. After checkout, Cleft removes `initializing` or replaces it with the requested lock reason. An interrupted addition can leave the temporary marker behind.

```sh
cleft list --porcelain
cleft prune --dry-run --verbose
cleft prune --verbose
```

Prune runs Git's prune first. Cleft then checks for missing destinations whose lock contains exactly `initializing` with an optional final newline. It also checks incomplete registrations that contain only that marker. By default the marker must be older than one hour.

Use `cleft prune --dry-run --expire=7.days.ago` to preview a longer cutoff. If registration is busy, prune skips the run. Use a distinct lock reason for offline checkouts. If you moved a checkout and still need it, use `cleft repair` before pruning.

## Remove a checkout

Check for local edits and save detached commits on a branch before removal. For example, if you committed work in `wt-inspect`:

```sh
git -C ../wt-inspect status --short
git -C ../wt-inspect branch saved/inspection HEAD
cleft remove ../wt-inspect
```

Use `cleft unlock` first if you intentionally locked the checkout. Do not delete the directory by hand. For several checkouts, preview [garbage collection](dedupe-and-gc.md#preview-worktree-removal) instead.
