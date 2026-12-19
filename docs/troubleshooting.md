# Troubleshooting

Run `src doctor --json` in the source worktree. If checkout takes longer than expected, inspect the result of `src add --json` too. The filesystem probe alone cannot tell you which program created the worktree.

## Check the filesystem

```sh
src --version
git --version
src doctor --json
df -k . ..
```

Inside a nonbare repository, `doctor` probes the worktree root. Elsewhere it probes the current directory. For a separate mount, run `src -C /path/to/mount doctor --json` outside any worktree. Compare its device with the source device.

| Field | How to read it |
| --- | --- |
| `filesystem` | Check for APFS, Btrfs or XFS with reflinks. A name alone does not prove clone support. |
| `cow_supported` | The test clone succeeded. A false result does not make `doctor` exit with an error. |
| `extent_shared_verified` | Source found evidence of shared storage for the probe file. A false result alone does not mean the clone failed. |
| `detail` | Check for a failed file creation, an unsupported clone operation or another system error. |
| `rlimit_nofile` | Source reports the process file descriptor limit after it tries to raise it. |
| `in_git_repo` | If false, check your directory before you interpret `object_format` or `index_version_default`. |

Unset `SOURCE_ALLOW_COPY_FALLBACK` during diagnosis. The value `1` allows copies for tests. Use an unused sibling path to test the actual checkout:

```sh
unset SOURCE_ALLOW_COPY_FALLBACK
src add --json --no-include -d ../cow-check HEAD
```

This command creates a detached worktree if it succeeds. Run `src remove ../cow-check` after you inspect it. Use `--require-cow` on the original command to reject delegation with exit status 128.

## Explain a Git fallback

Read `backend` and `fallback_reason` together. A successful `git` result means Git created the worktree. It did not apply Source's include rules.

| Reason or detail | Next step |
| --- | --- |
| `cross-device (EXDEV)` | Put the source and destination on the same filesystem. Two APFS volumes in one container still differ. |
| `FICLONE unsupported` | Check [Linux reflink support](platforms/linux.md#check-a-mount). Expect Git on ext4. |
| `cannot create probe file in donor` | Check write access and free space at the source. |
| `existing_destination` | Check `src list --porcelain` before you choose a new path. |
| `promisor_repo` | Let Git handle missing objects in the partial clone. |
| `target_tree_hook` | Review the checkout hook in the target tree. Keep Git's hook behavior. |

For a `source` result, compare `cloned_files`, `materialized_files` and `attr_fallback_files`. A different target commit or checkout filters can require new file contents. Inspect `timings_ms` to separate registration time from file creation and index writes.

## Resolve a registration timeout

Native registration takes an exclusive `flock` on `source-worktree.lock` in the common Git directory. `add` waits up to 5,000 ms without a change of holder. Each change restarts that timer. The total timeout is 30,000 ms. On timeout, `add` reports the path and elapsed time and exits with status 128.

```sh
common=$(git rev-parse --git-common-dir)
cat "$common/source-worktree.lock"
src list --porcelain
```

The record has `pid`, `started` in Unix seconds and `target`. The timeout reports `alive` or `stale` when it can parse the PID. It adds `age` when the timestamp is valid. An unreadable PID gives `holder unknown`.

- For `alive`, check the reported process with `ps -p PID -o pid,etime,comm`. Replace `PID` with the number in the error. Let that registration or prune finish.
- For `stale` or an unknown holder, check the current registrations and retry one add. The last record can outlive its process.
- For repeated timeouts, [limit simultaneous starts](multi-agent-workflows.md#scale-past-hundreds-of-worktrees). Run prune between batches.

**Do not unlink the lock file.** The kernel locks the open file. Replacing the path can let two processes lock different files. `src unlock` releases a Git worktree lock, not this registration lock.

## Check socket permissions

If `src` reports `cannot execute src-sync`, check the installation first. The launcher tries its own directory and then `../libexec/source/src-sync`. Install both binaries from the same build.

The fetch broker and status daemon use separate private directories. Inspect them as the account that ran Source:

```sh
uid_num=$(id -u)
base=${XDG_RUNTIME_DIR:-${TMPDIR:-/tmp}}
ls -ld "$base/source-$uid_num" "/tmp/source-status-$uid_num"
```

The broker uses `/tmp` if the selected base is relative or too long for the Unix socket path. The status daemon always uses `/tmp`. A missing directory before first use is normal.

Check that each path names a real directory owned by your account. Source requests mode `0700` and rejects group or other access. Correct the mode only on a directory you own and recognize. Ask the administrator to resolve a foreign owner. Do not change permissions on `/tmp`.

A broker error can fail the fetch. Try `git fetch origin main` to distinguish a Git transport error from a local broker problem. If the [status monitor fails](live-status-and-diff.md#when-git-answers-instead), Git answers the request. Compare `src status --short` with `git status --short`. See the [socket and credential rules](platforms/compatibility-and-scope.md#local-sockets-and-credentials).

## Prune a stale initializing lock

An interrupted registration can leave `worktrees/<name>/locked` in the common directory. Check for an offline mount or a moved worktree before you prune.

```sh
src list --porcelain
src prune --dry-run --verbose
```

Source runs Git's prune and checks for missing destinations with a lock older than one hour. The lock must contain exactly `initializing` with an optional final newline. Source also recognizes an incomplete registration with only that lock and no `gitdir` file.

If the directory moved, use `src repair` with the new path. For an offline worktree, use a distinct lock reason such as `offline disk`. After you check the planned removals, run `src prune --verbose` to remove stale registrations.

Use `--expire=7.days.ago` on both prune commands to select a longer cutoff. If prune reports `Skipping prune: worktree registration busy`, rerun it after the active registration finishes.

## Restore an attic snapshot

`src gc --attic` can save dirty or unmerged worktrees before removal. Plain `src remove` does not create a snapshot. **Snapshots exclude ignored files.**

```sh
src attic list --json
```

Choose the snapshot by its ID and original path. Set `id` to the ID you found. Omit the destination to use the original path. The destination must not exist.

```sh
src attic restore --json "$id" ../recovered
git -C ../recovered status --short --branch
git -C ../recovered diff --cached
git -C ../recovered diff
```

Source checks `manifest.sha256` and any Git bundle before it recreates the checkout. It restores staged and unstaged changes separately, then restores untracked files and symlinks. Check `bundle_applied`, `staged_applied`, `unstaged_applied` and `untracked_restored` in the result.

Source can recreate a missing branch. If the branch moved or another checkout uses it, expect a detached `HEAD`. Create a new branch there before you remove the restored worktree.

Restore keeps the snapshot in `source-attic` under the common Git directory. If verification fails, keep the snapshot intact. Use `src attic drop "$id"` only when you no longer need it. That command deletes the snapshot permanently.
