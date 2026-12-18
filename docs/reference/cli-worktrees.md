# Worktree commands

Use `cleft add` to create a linked Git worktree. Run `cleft doctor --json` in the source checkout to check clone support first.
Put [global options](cli-sync-and-storage.md#global-options) before the command.

## Add

```text
cleft add [options] [--] path [commit-ish]
```

Choose a new path on the same filesystem as a donor worktree.
Without a revision or a branch option, Cleft uses the last part of the path as the branch name.
It checks out that branch if it exists. Otherwise it normally creates the branch at `HEAD`.
An explicit local branch name selects that branch. A commit ID or tag selects a detached `HEAD`.

```sh
cleft add -b feature/parser ../wt-parser
cleft add -qd --verify=hash ../wt-review HEAD~2
cleft add --require-cow --no-include --json -b test/parser ../wt-test HEAD
```

Use only one of `-b`, `-B` and `--detach`. Combine short flags such as `-qd` or attach a branch name as in `-btopic`.
For `--reason`, `--verify` and `--index-version`, separate the value with a space or `=`.

| Option | Effect |
| --- | --- |
| `-b branch` | Create a branch at the revision or at `HEAD`. Fail if the branch exists. |
| `-B branch` | Create the branch or reset its tip. This can move an existing branch away from its commits. |
| `-d`, `--detach` | Check out the revision or `HEAD` without attaching a branch. |
| `-f`, `--force` | Allow reuse of a checked out branch or a missing registered path. Repeat for a locked missing path. |
| `-q`, `--quiet` | Suppress the normal preparation and commit summary on stderr. |
| `--checkout`, `--no-checkout` | Populate files by default. Git handles an empty checkout. |
| `--lock`, `--reason text` | Keep the registration locked after creation. A reason requires `--lock`. The default leaves no lock. |
| `--orphan` | Ask Git to start an unborn branch. |
| `--track`, `--no-track` | Ask Git to set or suppress upstream tracking. Otherwise branch setup follows `branch.autoSetupMerge`. |
| `--guess-remote`, `--no-guess-remote` | Ask Git to enable or disable remote branch guessing. Otherwise `worktree.guessRemote` controls guessing for an omitted revision. |
| `--relative-paths`, `--no-relative-paths` | Write relative or absolute administrative links. The default follows `worktree.useRelativePaths`, normally false. |
| `--verify=stat`, `--verify=hash` | Check donor metadata against the index by default. Select `hash` to check file contents too. |
| `--index-version=N` | Write index version 2, 3 or 4. Cleft uses `index.version` if set and 4 otherwise. Extended entry flags require at least version 3. |
| `--include`, `--no-include` | Override `cleft.autoInclude` for this checkout. The default applies [include rules](#include) before the post-checkout hook. |
| `--require-cow` | Refuse a full handoff to Git. Cleft can still write individual blobs that have no usable donor. |
| `--json` | Print a result object instead of the normal summary. |
| `--` | Treat the remaining arguments as operands. |

Cleft normally hands existing destinations, unsupported filesystems and some Git configurations to `git worktree add`.
Explicit tracking and guessing options also select Git, even in their negative forms.
Cleft strips its own options on a planned handoff. Git does not apply the include file.
Unknown flags, extra operands and a missing path can instead send the original arguments straight to Git.
This includes Git options such as `--no-force`, `--no-orphan`, `--no-detach`, `--no-lock`, `--no-reason` and `--no-quiet`.
Avoid mixing those forms with Cleft options. Use `--require-cow` to reject delegation.

### Add results

Check the exit status before parsing stdout. A successful `--json` result has these fields:

| Fields | Meaning |
| --- | --- |
| `ok`, `backend` | Success sets `ok` to true. The backend is `cleft` or `git`. |
| `path`, `commit` | Destination path and full hexadecimal commit ID. A Git checkout with no resolvable tip can report zeros. |
| `checkout.head`, `checkout.algorithm` | Final commit ID in lowercase hexadecimal. The algorithm is `sha1` for 40 digits or `sha256` for 64 digits. |
| `branch`, `detached` | Short branch name or null, and whether `HEAD` points directly to a commit. |
| `cloned_files`, `dir_cloned_subtrees` | File clones and whole directory clones. |
| `oid_donor_matches`, `dedup_cloned_files` | Matches by object ID and clones of repeated content in the new checkout. |
| `materialized_files`, `zero_byte_files` | Files written from objects and empty files. |
| `symlink_files`, `gitlink_entries` | Symbolic links and submodule entries. |
| `attr_fallback_files`, `skipped_sparse_files` | Paths that need Git attribute handling and paths outside the sparse checkout. |
| `included_entries` | Ignored entries that Cleft added. |
| `fallback_reason` | Reason for the handoff or null. |
| `timings_ms` | Milliseconds for `preflight`, `plan`, `register`, `materialize`, `index` and `total`. |

Cleft verifies `HEAD` in the new worktree after the post-checkout hook runs, even when Git creates the worktree.
Cleft omits `checkout` if verification fails or the branch has no commits, as with `--orphan`.

For a full Git checkout, Cleft reports zero file counts and only measures `total`.
Structured errors contain `ok: false`, `backend`, `exit_code`, `fallback_reason` and `error`.
Some argument and repository errors only print to stderr.
A failing `post-checkout` hook returns its status and leaves the worktree in place.

## List

```text
cleft list [-v | --porcelain [-z]] [--expire time]
```

Git lists the main worktree first, then linked worktrees. The default shows the path, abbreviated commit and branch or checkout state.
Use `-v` or `--verbose` for annotations and lock reasons. Use `--porcelain` instead for scripts.
Add `-z` to terminate fields with NUL bytes instead of newlines.
`--expire` limits the prunable annotation to missing worktrees older than the cutoff. It does not remove them.
Git also accepts `--no-verbose`, `--no-porcelain` and `--no-expire` to clear those options.

## Lock

```text
cleft lock [--reason text] worktree
```

Protect a linked worktree against pruning and ordinary moves or removal. Git records no explanation by default.
`--no-reason` clears an earlier reason argument. Avoid the exact reason `initializing` for offline worktrees. See [prune](#prune).

## Unlock

```text
cleft unlock worktree
```

Remove the registration lock and its reason. This command takes no other worktree options.

## Move

```text
cleft move [-f] [--relative-paths | --no-relative-paths] worktree new-path
```

Git moves the linked checkout and updates its registration. An existing destination directory receives the checkout as a child.
Use `-f` or `--force` for a missing registered destination. Repeat to override a lock. `--no-force` cancels force.
The link options override `worktree.useRelativePaths`. Git excludes the main worktree and worktrees with submodules.

## Remove

```text
cleft remove [-f] worktree
```

Git removes a clean linked checkout and its registration. It keeps the branch.
`-f` or `--force` permits deletion of local changes, untracked files and worktrees with submodules.
Repeat to override a lock. `--no-force` cancels force. Save ignored files elsewhere before removal.

## Repair

```text
cleft repair [--relative-paths | --no-relative-paths] [paths]
```

Run this after a manual move. Without paths, Git repairs links using the current checkout and known registrations.
Pass the new paths of moved linked worktrees so Git can find them.
Select relative or absolute links to override `worktree.useRelativePaths`.

## Prune

```text
cleft prune [-n] [-v] [--expire time]
```

Preview with `-n` or `--dry-run`. Use `-v` or `--verbose` to report removals. You can combine them as `-nv`.
By default the command removes stale registrations without a preview.
Cleft runs Git's prune first. It then checks missing worktrees and incomplete registrations that contain only a lock.
The lock must contain exactly `initializing` with at most one final newline.
The extra check requires a lock older than one hour by default. Other locks stay in place.

Use `--expire time` or `--expire=time` to set a Git date for both checks.
`now` includes new initialization locks. `never` or `false` disables the extra check.
If another registration operation holds the lock, Cleft skips pruning and returns success.
Dry runs and verbose runs report the skip on stderr. Other options go straight to Git.

## Include

```text
cleft include [--json] [--] path
```

Run this in the source worktree. Give the path of an existing destination.
Cleft reads `.cleftinclude` at the source root. If it cannot read that file, it tries `.worktreeinclude`.
Write one path or pattern per line. Blank lines and lines that start with `#` have no effect.
Cleft checks matches with `git check-ignore`. It skips tracked paths and rejects symlinks that lead outside the source.

The default report gives the count and destination. `--json` prints `ok`, the resolved `path` and `included_entries`.
A missing rule file or no eligible matches can yield zero and still succeed.
Check the count rather than assuming that Cleft cloned every match.

## Doctor

```text
cleft doctor [--json]
```

Probe the worktree root, or the current directory in a bare repository or outside Git.
Read `cow_supported` rather than using the exit code to detect support. The probe tests one location, not a second destination volume.

| JSON fields | Meaning |
| --- | --- |
| `version`, `filesystem` | Cleft version and filesystem name. |
| `cow_supported`, `extent_shared_verified` | Whether cloning works and whether the probe verified shared extents. |
| `case_sensitive`, `rlimit_nofile` | Filename case behavior and the open file limit. |
| `in_git_repo`, `index_version_default` | Repository detection and the index version for a new checkout. |
| `object_format`, `detail` | `sha1` or `sha256` and a probe explanation. |

The doctor result has no `ok` field. Outside a repository, the defaults are index version 4 and `sha1`.

## Exit codes

List, lock, unlock, move, remove and repair use the installed Git's options, output and exit status.
These commands have no Cleft JSON mode. Their options here match Git 2.54. Use `git worktree list -h` or the corresponding command for local option support.
`include` and `doctor` accept `-h` or `--help` for Cleft usage.

| Code | Meaning |
| --- | --- |
| `0` | Success, including an unsupported filesystem in `doctor`. |
| `1` | Missing include path, setup failure or some prune errors. |
| `127` | Cleft could not execute Git. |
| `128` | Fatal repository or path error, incompatible options, lock failure or refusal under `--require-cow`. |
| `129` | Missing or invalid add option value, or a usage error from Git. |
| `255` | Ambiguous start point for a new branch. |

Git and hooks can return other codes. A signal can end an add with status `128` plus the signal number.
