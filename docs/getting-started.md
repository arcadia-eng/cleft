# Getting started

Install Git and put `git` on your `PATH`. Choose one installation method below. Use the source build if your package lacks `cleft-sync`.

## Install with Homebrew

```sh
brew tap arcadia-eng/cleft https://github.com/arcadia-eng/cleft.git
brew install arcadia-eng/cleft/cleft
```

## Install a release archive

Download the binary archive and `SHA256SUMS` from the same [GitHub release](https://github.com/arcadia-eng/cleft/releases/latest). Choose the suffix for your machine:

| System | Archive suffix |
| --- | --- |
| Apple silicon | `darwin-arm64.tar.gz` |
| Intel Mac | `darwin-x86_64.tar.gz` |
| Linux on Intel or AMD | `linux-x86_64.tar.gz` |
| Linux on Arm64 | `linux-aarch64.tar.gz` |

Run these commands in a directory with just those two downloads. The checksum command must print the archive name and `OK`.

```sh
archive=$(echo cleft-*.tar.gz)
grep -F "  $archive" SHA256SUMS | shasum -a 256 -c -
```

On Linux, use `sha256sum -c -` in place of `shasum -a 256 -c -`. After the check passes, install both executables together:

```sh
tar -xzf "$archive" cleft cleft-sync
mkdir -p "$HOME/.local/bin"
install -m 755 cleft cleft-sync "$HOME/.local/bin/"
export PATH="$HOME/.local/bin:$PATH"
```

## Build from source

Use a C23 compiler and Make. Run these commands in a directory where you want to keep the source:

```sh
git clone https://github.com/arcadia-eng/cleft.git cleft-src
make -C cleft-src
make -C cleft-src install PREFIX="$HOME/.local"
export PATH="$HOME/.local/bin:$PATH"
```

For either local install, add the `export` line to your shell profile to keep the change.

## Check the filesystem

Use a fresh clone for this example. The example creates two local branches and one local commit. It never pushes.

```sh
cleft --version
git clone https://github.com/arcadia-eng/cleft.git cleft-demo
cd cleft-demo
cleft doctor --json
```

Look for `"in_git_repo":true` and `"cow_supported":true`. The probe can succeed even when the filesystem cannot clone files. Check the value, not just the exit code.

Keep the new checkout on the same volume. Use [APFS on macOS](platforms/macos.md#check-apfs-clone-support) or [Btrfs or XFS with reflinks on Linux](platforms/linux.md#check-a-mount).

## Create a copy-on-write worktree

```sh
cleft add --require-cow --no-include -b demo/edit ../cleft-edit HEAD
git -C ../cleft-edit branch --show-current
git -C ../cleft-edit status --short
```

Cleft prints `Preparing worktree (new branch 'demo/edit')` and a line with the commit ID and subject. Git prints `demo/edit` and then no status lines.

`--require-cow` stops the command if Cleft needs to hand the checkout to Git. Omit it to allow a regular checkout. `--no-include` leaves ignored caches behind.

## Fetch the main branch

Run the same request twice in the linked checkout:

```sh
cd ../cleft-edit
cleft fetch --json origin refs/heads/main
cleft fetch --json origin refs/heads/main
git rev-parse FETCH_HEAD
```

If the remote tip matches `origin/main` and the commit exists locally, expect `"outcome":"unchanged"` on the fast path. The `oid` matches the ID Git prints. A new tip can produce `"outcome":"fetched"`. Neither result moves `demo/edit`.

If you see `{"outcome":"delegated","exit_code":0}`, Git completed the fetch. See [Fast fetch](fast-fetch.md#read-the-remote-settings-once) for transport and configuration requirements.

## Inspect a live edit

Run the first status command at the worktree root. It should print nothing. Append one line to the tracked README:

```sh
cleft status
printf '\nLocal checkout example.\n' >> README.md
cleft status --short
cleft diff --name-only
cleft diff
```

The two short reports print these lines:

```text
 M README.md
README.md
```

The space before `M` means the index has no staged change. Look for `+Local checkout example.` in the patch. Each command prints one result. On supported checkouts, a file monitor tracks changes between calls.

## Switch branches with a file rename

Run this step only in the demo clone. It discards the example edit. Git needs a commit identity for the local commit.

```sh
git restore -- README.md
git branch demo/original HEAD
git mv README.md GUIDE.md
git commit -m "Rename the guide"
cleft switch demo/original
git branch --show-current
git ls-files README.md GUIDE.md
```

Expect `Switched to branch 'demo/original'`. Git prints `demo/original` and `README.md`. The two names refer to the same blob on different branches. Cleft can clone `GUIDE.md` into a temporary file before it removes the old name.

A successful switch alone does not prove a clone occurred. See [Copy-on-write switch](cow-switch.md#when-git-switches-branches) for the cases Git handles.

## Remove the demo worktree

```sh
cd ../cleft-demo
cleft remove ../cleft-edit
cleft list
```

Only the original checkout remains in the list. The local branches remain in the repository. `demo/edit` still names the rename commit.
