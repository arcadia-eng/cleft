# Switch branches with copy-on-write

Use `src switch` to move an existing worktree to another local branch. Source replaces only paths that differ between the commits. You do not need a second worktree.

```sh
git status --short
git diff --name-status HEAD topic
src switch topic
git branch --show-current
git status --short
```

The example assumes `topic` exists and no other worktree has it checked out. The first diff compares commits. Compare that list with your staged, unstaged and untracked paths before you switch.

`-q` or `--quiet` suppresses the native success message. `--json` prints a `branch` field on native success. When Source delegates, it removes `--json` and Git controls the output. Check the exit status before you read the branch.

## How local changes survive

Suppose `topic` changes `src/parser.c` but leaves `notes.txt` alone.

| Local state | What Source does |
| --- | --- |
| You staged or edited `notes.txt` | Source keeps its index entry and leaves the working file alone. |
| You created an unrelated untracked file | Source leaves it in place. |
| You staged or edited `src/parser.c` | Source leaves the checkout decision to Git if the index or working file fails its comparison. |
| You have a file where `topic` adds one | Source refuses a native overwrite. Git applies its checkout rules. |

A delegated switch can succeed or fail. Source does not add `--force`. If Git refuses the switch, save the conflicting work and retry. A target branch already in use in another worktree returns 128 when Source detects it.

## Compare the two trees

`native_switch` in `src/switch.c` creates `index.lock` first, then `HEAD.lock` in the worktree's Git directory. It writes the proposed symbolic ref to `HEAD.lock` and calls `fsync`. The visible `HEAD` still names the old checkout.

Source resolves both commits and their root trees. It checks other worktrees and verifies the index checksum before it builds a change list.

`diff_walk` in `src/tree.c` stops immediately when two tree object IDs match. Otherwise it compares entries in name order. It skips equal modes and object IDs, descends into changed directories and records additions, deletions, edits, mode changes and type changes.

The file operations scale with the changed paths. Source still reads the index, builds a lookup table by blob ID for a nonempty diff and writes a complete replacement index.

## Check the destination paths

For each edit or deletion, `prepare` requires the old tree and index to agree on mode and object ID. It checks the working file against that entry. It hashes regular file bytes or the link target for a symlink.

For an addition, the path must be absent on disk and in the index. Source checks parent directories without following symlinks. It rejects a file that would also need to be a directory.

On macOS, Source checks for case collisions even on case-sensitive volumes. It leaves changed paths with non-ASCII bytes to Git. On Linux, `core.ignoreCase` enables the collision check. `distinct_targets` sorts the changed destinations without regard to case. It rejects pairs such as `Readme` and `README`, or `Doc` and `doc/api.txt`.

## Stage the replacements

1. Source creates a lock beside the target ref, such as `refs/heads/topic.lock`. It resolves the ref again under that lock. A symbolic ref or a different commit stops the native plan.
2. Source prepares a temporary file beside each destination. For a regular file, it looks for the same blob in the current index. A matching donor with the right permissions can supply a copy-on-write clone.
3. Source checks the clone against the target entry. If it cannot use the clone, it writes the object from the [Git object store](git-interoperability.md#object-identity) and checks that result.
4. Source writes the next index into `index.lock`. It keeps the old index version when the entries allow it.

A file can change within the same timestamp interval as the old index. Git calls this the racy Git problem. Source compares each entry's modification time with the old index time in whole seconds. For equal or newer entries, it clears the cached size before it records replacement metadata. This size change, called smudging, makes Git recheck nonempty files. It does not truncate the working files.

## Publish the switch

Source uses a no-replace rename for additions. Before each replacement or deletion, it compares the file's device, inode, size, mode and change time with the original values. It prunes empty parents after a deletion without removing your current directory.

Source installs the files first, renames `index.lock` to `index`, appends to `logs/HEAD` if present and renames `HEAD.lock` to `HEAD`. It then releases the target ref lock.

The renames do not form one transaction across all paths. After installation starts, Source reports an error instead of repeating the switch through Git. If you see `cannot install`, inspect the worktree before you retry:

```sh
git rev-parse HEAD
git status --short
git diff --cached
git diff
```

## When Git switches branches

Use Git's normal switch options for branch creation, detaching or merging. Source passes these requests to Git. It also delegates for sparse checkouts, unmerged indexes, tracked `.gitattributes` or `.gitmodules`, checkout hooks, content filters and active merge or rebase state.

See [repository settings](configuration.md#repository-and-index-settings) for the other inputs that affect the native path.
