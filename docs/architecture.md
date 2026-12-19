# Architecture

Source uses Git's repository, index and worktree formats. A filesystem clone changes how files occupy disk space. Git still sees separate files with their own names, modes and timestamps.

## Two executables

`src` handles worktrees and storage. For `fetch`, `status`, `diff` and `switch`, it replaces its process with `src-sync`. The helper receives the original arguments, including any leading `-C` options.

The launcher resolves its own executable path. It looks for `src-sync` beside the launcher, then checks `../libexec/source/src-sync` relative to the launcher directory. It does not search `PATH` for the helper. If both attempts fail, the command reports `cannot execute src-sync`.

The default build uses pure C23 and system interfaces with no third-party runtime libraries. Git must be on `PATH`. SSH remotes also need an SSH client. The Makefile links the same core object files into `bin/src` and `bin/src-sync`.

```sh
make
make size
```

The Makefile probes `-std=c23` and uses `-std=c2x` for compilers such as GCC 13. It strips both executables by default. The size check requires **less than 153,600 bytes per executable**. The limit applies separately to each file.

## Source map

The header `src/source.h` defines `SOURCE_VERSION`. The command `src --version` prints `src`, a space and that version. All paths in these tables start in `src/`.

| Command code | Responsibility |
| --- | --- |
| `main.c` | Parses worktree and storage arguments, selects the helper and forwards Git worktree commands. |
| `worktree.c` | Discovers repositories, selects donors, registers worktrees, writes indexes and applies include rules. |
| `dedupe.c` | Groups matching files, compares bytes and extents, then shares blocks on request. |
| `gc.c` | Classifies linked checkouts and creates, verifies, restores and drops snapshots. |
| `status.c` | Dispatches helper commands, maintains a worktree snapshot and selects changed paths. |
| `diff.c` | Compares indexed blobs with working files and formats small unified patches. |
| `monitor_darwin.c`, `monitor_linux.c` | Collect file events through FSEvents or inotify. |
| `sync.c` | Checks remote refs, coordinates concurrent callers and runs Git for object transfers. |
| `switch.c` | Checks changed paths, prepares replacement files and updates the index, HEAD and reflog. |

The helper starts in `status.c`. The Makefile compiles the `main` function in `sync.c` as `source_fetch_main`. That function handles `fetch` and routes `switch` to `source_cmd_switch`.

| Shared code | Responsibility |
| --- | --- |
| `util.c` | Manages buffers, arenas, paths, pattern matches, child processes and atomic file writes. |
| `config.c` | Reads Git settings and identifies settings that require Git. |
| `hash.c`, `inflate.c` | Compute hashes and decompress object data without an external Git library. |
| `odb.c` | Reads loose and packed objects, resolves deltas and checks blob sizes. |
| `refs.c` | Resolves HEAD, branch names and packed refs, then checks worktree registrations. |
| `index.c` | Reads and writes Git index versions 2, 3 and 4 and checks cached file metadata. |
| `tree.c` | Compares commit trees, selects donor blobs and applies sparse checkout and attribute rules. |
| `cow_darwin.c`, `cow_linux.c` | Probe filesystem support, clone eligible files and write missing content. |

See the [core API](reference/c23-core-api.md), [Git and file cloning API](reference/c23-git-and-cow-api.md) and [command API](reference/c23-commands-and-sync-api.md) for individual calls.

## Git state on disk

Run these commands in a linked worktree:

```sh
git rev-parse --git-dir
git rev-parse --git-common-dir
git rev-parse --git-path index
git rev-parse --git-path FETCH_HEAD
```

The first path names the checkout's administrative directory. The second names the shared repository directory. The last two name files specific to this checkout.

| Location | Contents |
| --- | --- |
| Worktree root | Files and a `.git` file that points to the administrative directory. |
| Common directory under `worktrees/<id>/` | `HEAD`, `index`, a `gitdir` link back to the checkout and a `commondir` link to shared state. |
| Common directory | Objects, shared branch and remote refs, and repository configuration. |

Source keeps its registration lock in `source-worktree.lock` under the common directory. It stores fetch coordination files in `source/fetch/` and snapshots in `source-attic/` there. Git does not need these files to read a commit or stage an edit.

## How a checkout reaches disk

1. `source_cmd_add` resolves the commit and checks the destination, configuration and filesystem.
2. `source_plan_build` walks the target tree. It matches regular files by path and blob ID, then by blob ID across donor indexes.
3. Native registration checks branch and path conflicts under one lock. It writes the administrative links and HEAD before releasing the lock.
4. `source_cow_materialize` clones eligible files and reads other blobs from the object database. Different worktrees can run this step concurrently.
5. Source writes a new index with destination file metadata. If Git must apply attributes to selected files, Source refreshes the index afterward.
6. Source finalizes the worktree lock, applies optional ignored files and runs the applicable `post-checkout` hook.

A hook can fail after registration. Check `src list` before retrying. [Worktrees](worktrees.md#read-the-checkout-report) explains how to distinguish registration from file creation in the timing report.

## The protocol v2 boundary

`src fetch origin refs/heads/main` asks the remote which commit the branch names. For SSH, the helper requests Git Protocol v2 through `git-upload-pack`. For HTTP or HTTPS, it uses Git's remote helper and `stateless-connect`.

Source checks the protocol version, `ls-refs` capability and object format. It sends a ref prefix and checks the exact response. A short branch name also requires checks for conflicting refs. An ambiguous name or unsupported protocol sends the fetch to Git.

Source accepts an unchanged tip only if the remote-tracking ref matches and the object database identifies a local commit. Otherwise Git fetches the objects. Source does not implement a second pack transfer protocol.

Overlapping requests can share a result. Each caller still needs its own `FETCH_HEAD` unless it requested `--no-write-fetch-head`. See [Shared fetches](shared-multi-agent-sync.md#when-requests-overlap).

## Processes between commands

You do not need to install a service. A fetch helper can keep a connection for 120 seconds of inactivity. A status helper waits up to five minutes for another query. Both start on demand.

The status helper starts with Git porcelain output and monitors the worktree. If it loses events or cannot validate the snapshot, Source can ask Git for a fresh result. The helper formats small text patches or sends the changed paths to Git.

[Git interoperability](git-interoperability.md) covers delegation. [Live status and diff](live-status-and-diff.md) describes the commands that can reuse a snapshot.
