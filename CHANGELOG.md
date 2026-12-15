# Changelog

## 0.2.2

- Reduce registration scans and `realpath` calls in repositories with hundreds of worktrees.
- Record lock holder details in `cleft-worktree.lock`. On timeout, report the holder PID, status, and lock path.
- Prune expired `initializing` locks only when the worktree directory is missing. Keep user locks.

## 0.2.1

Cleft 0.2.1 improves worktree creation on APFS and protects concurrent changes.

- Limit concurrent APFS clones and read file names and metadata in one pass.
- Check source files again before use and remove clones that fail verification.
- Protect branch updates and worktree registration when other processes change the repository.
- Preserve concurrent changes if checkout fails, report the first worker error, and honor cancellation during checkout.
- Use hardware SHA-1 instructions on supported Arm processors while keeping collision detection enabled.
- Leave unrelated worktrees intact when benchmarks run in an existing checkout.

## 0.2.0

Cleft 0.2.0 adds tools to reclaim space and recover work from old checkouts.

- Run `cleft dedupe` to find identical tracked files that can share disk blocks. Add `--apply` to deduplicate them.
- Preview cleanup with `cleft gc --dry-run`. Cleft keeps dirty and unmerged worktrees by default.
- Use `cleft gc --attic` to save eligible changes before removal. List snapshots with `cleft attic list` and recover one with `cleft attic restore <id>`. Ignored files are not included.
- Protect nested checkouts, branches without a first commit and active branches on case-insensitive disks.
- Preserve file contents when a donor has local Git filters. Avoid a second branch reset when checkout fails.
- Verify large snapshots without rescanning the file list for each entry.

Source builds now use C23. Prebuilt archives cover macOS and Linux on Arm64 and x86-64. Verify downloads against `SHA256SUMS`.

## 0.1.0

Initial release.

- Create linked worktrees with APFS clones or Linux XFS and Btrfs reflinks. Fall back to Git when needed, or require CoW with `--require-cow`.
- Verify donor files with index stat metadata or content hashing. Write a Git index with cache-tree data on the native path.
- Reuse ignored caches from `.cleftinclude` or `.worktreeinclude` with configuration and per-command opt-outs.
- Inspect filesystem support with `cleft doctor` and use standard Git worktree commands for listing, locking, moving and removal.
- Install through Homebrew, Nix or a verified release tarball, or build from source. Optional worktree lifecycle hook scripts and a Git PATH wrapper are included in the repository.
