# Fast fetch

Use `cleft fetch` to check one branch before you start work. If the remote tip matches a local commit at the tracking ref, Cleft skips pack negotiation. It still asks the server for the current tip.

```sh
cleft fetch --json origin main
git rev-parse refs/remotes/origin/main
git rev-parse FETCH_HEAD
```

This example assumes a remote named `origin` and a branch named `main`. Fetch leaves your current branch, index and working files alone. Use the returned `oid` to pin a task to that commit if another worktree may fetch again.

## Choose a branch

Give Cleft a remote name and one short branch name or full `refs/heads/` name. Use the full name if the remote also has a tag called `main`.

```sh
cleft fetch --quiet origin refs/heads/main
cleft fetch --no-tags --no-write-fetch-head origin main
```

`-q` and `--quiet` suppress Git progress. `--no-tags` overrides a remote that requests all tags. `--no-write-fetch-head` leaves the worktree's previous `FETCH_HEAD` alone, even on failure.

Cleft passes other Git options, multiple branches, explicit source and destination pairs, raw commit IDs and `HEAD` to Git. For example, use `cleft fetch --prune origin` to ask Git to prune stale refs.

## Read the remote settings once

`auth_context` in `src/sync.c` runs `git config --null --list` once per candidate request. Cleft hashes the bytes before it parses them. The same snapshot supplies the remote URL, ref mapping, protocol policy and object format.

For `origin`, the mapping must be `refs/heads/*:refs/remotes/origin/*` with an optional leading `+`. Cleft needs file refs. A symbolic tracking ref sends the request to Git. A missing tracking ref requires a fetch. It leaves URL rewrites, custom mappings and recursive submodule fetches to Git. See [fetch settings](configuration.md#fetch-settings).

## Ask for the tip over protocol v2

The local fetch process talks to a per-user service over a Unix socket. The service uses one of two transports.

### HTTP and HTTPS

For HTTPS, the service starts `git -c protocol.version=2 remote-https <remote> <url>`. For HTTP it uses `remote-http`. The service reads the helper's `capabilities` reply and requests `stateless-connect git-upload-pack`. It expects a blank success line before the Git protocol advertisement.

After a successful lookup, the service keeps the helper open for up to 120 idle seconds. Git can reuse the HTTP connection, including HTTP/2 when the client and server negotiate it. `protocol.version=2` selects the Git wire protocol. It does not force HTTP/2.

### SSH

Cleft accepts simple `git@host:path` and `ssh://user@host:port/path` addresses. It starts OpenSSH with `ControlMaster=auto`, `ControlPersist=120` and a private `ControlPath`. It sets `GIT_PROTOCOL=version=2` and requests `SendEnv=GIT_PROTOCOL` for the remote `git-upload-pack` command.

Cleft closes the SSH session after each lookup. OpenSSH can keep the master connection open for the next session. Custom SSH commands and variants go to Git.

## Check the reply against local objects

1. Cleft requires a `version 2` advertisement with `ls-refs` and a matching object format. An omitted object format implies SHA-1.
2. Cleft sends `command=ls-refs` with `symrefs`, `peel` and a branch prefix. For short names it also requests `refs/tags/main` and `refs/main`.
3. Cleft looks for one exact branch match with a nonzero object ID and no extra attributes. A missing, unborn, duplicate or ambiguous match goes to Git.
4. `present` resolves `refs/remotes/origin/main` through `src/refs.c` and compares the full ID. `cleft_odb_read_header` in `src/odb.c` checks that the local object is a commit.

If both checks pass, Cleft updates `FETCH_HEAD` unless you disabled it. It returns `unchanged` without running `git fetch`. The header check does not walk the history or verify every blob.

## Read the result

| JSON outcome | What happened |
| --- | --- |
| `unchanged` | The tracking ref matched and Cleft found the commit locally. |
| `fetched` | The local check missed. Git ran the fetch and Cleft verified the result. |
| `delegated` | Git handled the request without Cleft's result checks. Read `exit_code`. |
| `error` | The lookup, fetch, local check or result write failed. The `oid` field is empty. |

On a miss, Git handles negotiation, pack transfer, object storage and ref updates. Cleft reads the branch entry in Git's `FETCH_HEAD` and checks the commit locally. With `--no-write-fetch-head` it reads the tracking ref instead.

When Cleft handles the result, read `exit_status`, `oid`, `elapsed_ns` and `shared`. A shared result came from an [overlapping fetch](shared-multi-agent-sync.md#when-requests-overlap). Check the process exit status even when you request JSON.

An unsupported protocol goes to Git. A malformed packet is an error. The service retries a broken connection once. Run `git fetch origin main` directly to see Git's transport diagnostics.
