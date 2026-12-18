# Shared fetches across worktrees

Ten agents in ten linked worktrees can issue the same fetch at once. One caller checks the server and runs Git if the tip changed. Other callers can use its result while keeping separate `FETCH_HEAD` files.

## Start the same request

Run this example from a directory with ten existing linked worktrees named `agent-1` through `agent-10`. Each command prints its own result.

```sh
for n in 1 2 3 4 5 6 7 8 9 10; do
    src -C "agent-$n" fetch --json origin refs/heads/main &
done
wait
```

Look for `"shared":true`. A value of `false` means that caller did its own check. The number of shared results depends on timing. If a caller starts after the others finish, it must check the remote again.

## What makes two requests equal

`coordinate` in `src/sync.c` computes two SHA-256 keys. Each key answers a different question.

| Key | Inputs | What callers can share |
| --- | --- | --- |
| Connection | Common Git directory, remote name, URL, object format and authentication context | The [transport for a tip lookup](fast-fetch.md#ask-for-the-tip-over-protocol-v2) |
| Request | Connection key, branch, short name flag, `--no-tags` and `--no-write-fetch-head` | The lock and one fetch result |

`main` and `refs/heads/main` use different request keys. The short form must also check for a tag or another ref with the same name. `--quiet` and `--json` do not split requests.

The authentication context covers the complete Git config snapshot and [selected environment variables](configuration.md#fetch-environment). The hash distinguishes an unset variable from an empty one. Different worktree settings can separate two requests even when their URLs match.

The socket directory must belong to the caller and deny group and other access. The service checks each client's effective user ID with `getpeereid` on macOS or `SO_PEERCRED` on Linux. It rejects a different user before reading the query.

## When requests overlap

Source uses single-flight coordination for each request. It stores two files under `<common-dir>/source/fetch/`. The filenames use the full request digest.

- `<request>.lock` stays on the same inode. Callers use `flock` on an open descriptor. File existence alone does not mean a fetch is running.
- `<request>.result` holds a binary record with a generation number, monotonic start and finish times, exit status, outcome and object ID. Source replaces this file atomically.

Replacing the lock itself would let new callers lock a different inode while earlier callers still hold the old one. Leave the lock file in place.

1. Each caller records its start time and reads the previous generation before it tries a nonblocking exclusive lock.
2. A caller that finds the lock busy waits for a shared lock. Several waiting callers can then read the result together.
3. A caller accepts a result only if the generation advanced and the finish time is at least its own start time.
4. Without a qualifying result, the caller releases its shared lock and takes the exclusive lock. It checks the generation again in case another caller finished first.
5. The exclusive owner does the lookup, increments the generation and publishes the result before it releases the lock.

A process exit releases its lock when the last descriptor closes. If no new result appeared, a waiting caller can take over. A previous success never answers a later request on age alone.

## What each worktree writes

Git shares the object store and ordinary remote tracking refs. Each worktree has its own Git directory. Compare two callers:

```sh
git -C agent-1 rev-parse --git-common-dir
git -C agent-1 rev-parse --git-path FETCH_HEAD
git -C agent-2 rev-parse --git-path FETCH_HEAD
git -C agent-1 rev-parse FETCH_HEAD
git -C agent-2 rev-parse FETCH_HEAD
```

For `unchanged`, a waiting caller checks the tracking ref and commit again. For `fetched`, it checks that the returned commit exists locally. Git already wrote the owner's `FETCH_HEAD` during a full fetch.

Source writes the other successful results atomically in each caller's Git directory. The line contains the object ID, two tabs and a branch description. Source removes the SSH username, trailing slashes and final `.git` suffix from the displayed URL.

A shared failure stays a failure. On an error, Source attempts to empty that caller's `FETCH_HEAD`. With `--no-write-fetch-head`, Source leaves the file alone. For a `delegated` outcome, each caller runs Git itself.
