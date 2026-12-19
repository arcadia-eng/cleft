# Git interoperability

A worktree that Source creates is a Git worktree. You can open it in a Git client, stage files with `git add` and commit with `git commit`. Git can list, move and remove it without Source.

## Inspect the registration

Run these commands inside a linked checkout:

```sh
git worktree list --porcelain
git rev-parse --absolute-git-dir
git rev-parse --git-common-dir
git rev-parse --git-path index
git rev-parse --git-path objects
```

The checkout has a `.git` file. Its `gitdir:` line points to a directory under `<common-dir>/worktrees/<id>`. Do not derive the ID from the directory name. Two worktrees can have the same last path component.

| Location | Contents |
| --- | --- |
| Worktree root | Working files and the `.git` pointer |
| Worktree Git directory | `HEAD`, `index`, `logs/HEAD` when present, `FETCH_HEAD` after a normal fetch and optional `config.worktree` |
| Common Git directory | Objects, ordinary branch and tag refs, `packed-refs`, repository config and worktree registrations |

The registration's `gitdir` points back to the checkout's `.git` file. Its `commondir` points to the common directory. For absolute links, `register_worktree_native` in `src/worktree.c` writes these files and sets `locked` to `initializing` during setup.

On success Source removes that temporary lock or keeps a worktree lock if you requested one. For relative links, Git registers the worktree without checking out files. Source can still populate it.

Use `git worktree move` to move a checkout. If a move broke the links, use `git worktree repair`. Deleting the directory by hand leaves a registration behind.

## Object identity

Source uses the repository's object format. Inspect it with `git rev-parse --show-object-format`.

| Format | Raw ID | Hexadecimal ID |
| --- | --- | --- |
| SHA-1 | 20 bytes | 40 characters |
| SHA-256 | 32 bytes | 64 characters |

`src/hash.c` hashes Git's object header followed by the payload. For a three-byte blob, the header contains `blob 3` and a NUL byte. The path, timestamps and disk blocks do not enter the blob ID. The tree entry records the name and mode separately.

The SHA-1 collision detector, SHA-1CD, runs when a caller requests collision detection. For example, native switch requests it when it checks a file against a target blob. A detected collision returns `SOURCE_ERR_FORMAT`. SHA-256 repositories use SHA-256 throughout object lookup and index checksums.

`src/odb.c` looks up packed objects through a multi-pack index or individual pack indexes. It reads loose objects and alternates too. It can reconstruct deltas for a full read or answer a header query for type and size. Source leaves pack negotiation and compression to Git.

## Refs and the index

`src/refs.c` resolves symbolic refs and checks loose and packed refs. It reads `HEAD` in the worktree's Git directory. The `refs/bisect/`, `refs/worktree/` and `refs/rewritten/` namespaces also belong to individual worktrees. A change to `refs/remotes/origin/main` affects every linked checkout.

`src/index.c` reads and writes Git index versions 2, 3 and 4. Version 4 compresses path prefixes. An entry with extended flags can require version 3 even when you request version 2. Source writes a checksum in the repository's hash format.

The index records each path's staged blob and file metadata. A copy-on-write clone can share storage while each worktree has a different inode and index entry. Editing a clone does not stage a change in the other checkout.

## Which program does the work

| Request | Division of work |
| --- | --- |
| `src add` | Source can clone clean files or read Git objects. Git can check out individual paths that require attribute conversion. |
| `src add --require-cow` | Source refuses a fallback to plain `git worktree add`. The option does not require every file to have a donor. |
| `src list`, `lock`, `unlock`, `move`, `remove` or `repair` | Git runs the corresponding worktree command. |
| `src prune` | Source runs Git's prune and checks for stale `initializing` registrations with missing directories. |
| [Fetch](fast-fetch.md#check-the-reply-against-local-objects) | Source can verify an unchanged tip. Git transfers new objects and updates refs. |
| [Status and diff](live-status-and-diff.md#where-the-work-scales-with-changes) | Source tracks dirty paths. Git seeds the snapshot and formats patches outside the native limits. |
| [Switch](cow-switch.md#compare-the-two-trees) | Source compares two commit trees. Git handles other switch modes and checkout conflicts. |

Use Git for merge semantics, conflict resolution, rebases, commits, pushes and pack maintenance. `src gc` manages worktrees. It does not replace `git gc`.

## Verify a worktree with Git

```sh
git rev-parse --verify HEAD
git ls-files --stage
git status --porcelain=v1 -uall
git fsck --full --strict
```

The first command resolves the current commit. The next two show the index and local edits. `git fsck --full --strict` checks Git objects and their links. It includes packed objects and alternate stores. It does not compare the working files with the index or measure shared blocks.

For a detached checkout, create a branch before removal if you want to keep its commits. Run `git branch saved-review HEAD` in that checkout, then remove it from another worktree.
