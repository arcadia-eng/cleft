# Why Source

Ten agents can share one Git object database. They still need ten places to edit files and ten indexes to stage changes. The cost depends on which work each agent repeats.

## Writing the same files ten times

A Git blob stores file content. A working directory needs that content as a file the editor can change. A normal checkout reads objects, decompresses data and writes files, even when the checkout next door has identical bytes.

For a tree of N files, creating the names and index entries still takes O(N) work. File size adds another cost. Writing a 100 MiB file ten times moves much more data than writing ten small files.

`src add` looks for a clean file with the target blob ID. APFS, XFS with reflinks and Btrfs can give the new file its own identity while sharing the original disk blocks. A write to one file changes its own blocks. Hard links would let one agent overwrite another agent's work.

A new blob still needs bytes. A renamed file can reuse the old bytes because the name does not enter the blob ID. [Worktrees](worktrees.md) explains how Source checks a candidate.

## Paying for a cold SSH connection

An unchanged remote branch still takes a network request to confirm. Starting a new SSH connection also takes a handshake, authentication and a remote Git process. A local comparison alone cannot tell you whether another contributor pushed.

`src fetch origin refs/heads/main` asks for the branch tip with Protocol v2. The first call still pays for a connection. Later calls can reuse the transport while the helper remains active.

If the remote ID matches the local tracking ref and the commit exists, Source can finish without a pack transfer. A changed tip goes through Git. [Fast fetch](fast-fetch.md) describes the difference between an unchanged result and delegation.

## Ten checkouts updating one ref

Suppose ten agents fetch `origin/main` at the same time after a push. They have separate `FETCH_HEAD` files, but all ten target one `refs/remotes/origin/main`. Duplicate fetches can compete for the same ref lock.

Source coordinates matching requests in the common Git directory. One caller checks the branch and runs Git if necessary. Overlapping callers can use that result after checking the local object. Each caller writes its own `FETCH_HEAD` by default.

A later call checks the remote again. A different branch, authentication context or request option can require a separate fetch. The [sharing rules](shared-multi-agent-sync.md#what-makes-two-requests-equal) explain why two requests may run separately.

## Scanning a tree after a one-line edit

A status check without a file monitor can visit every tracked path and search directories for untracked files. Repeating that O(tree) scan after every edit costs time even when only one file changes.

At the worktree root, `src status` combines a Git status snapshot with filesystem events. The initial scan still costs time. A later call can check the changed paths instead. A change to ignore rules can require a new snapshot.

`src diff` can write small text patches to a pipe or file without starting Git again. Otherwise it can pass just the modified paths to Git. See [Live status and diff](live-status-and-diff.md).

## Unpacking content during a branch switch

Git already leaves many unchanged files alone. Consider a branch that renames a large file without changing its contents. The destination path is new, but the current checkout already contains the target blob.

`src switch` skips equal Git subtrees and looks up target blobs in the current index. It can clone the old file under a temporary name and check the bytes before it replaces paths. It reads a blob when no suitable file exists.

The switch still needs to check local edits and update the index. Use a [branch switch](cow-switch.md) for one checkout at a time. Use separate worktrees when agents need to edit both branches at once.

## What the checkout numbers measure

The recorded Source 0.2.1 run used `facebook/react` at `d1a08db8453d` with 7,312 tracked files. It ran on an Apple M5 with APFS, macOS 27.3 and Apple Git 2.54.0.

| Metric at HEAD | Git | Source |
| --- | ---: | ---: |
| Median time for one checkout | 1.104 s | 0.182 s |
| Disk use for one checkout | 66.00 MiB | 2.92 MiB |
| Median time for eight concurrent checkouts | 26.954 s | 1.730 s |

These figures measure checkout creation, not fetch, live status or switch. The [benchmark guide](benchmarks.md#worktree-setup) gives the volume setup and comparison method.
