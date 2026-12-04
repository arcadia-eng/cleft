# Changelog

## 0.1.0

Initial release.

- Create linked worktrees with APFS clones or Linux XFS and Btrfs reflinks. Fall back to Git when needed, or require CoW with `--require-cow`.
- Verify donor files with index stat metadata or content hashing. Write a Git index with cache-tree data on the native path.
- Reuse ignored caches from `.cleftinclude` or `.worktreeinclude` with configuration and per-command opt-outs.
- Inspect filesystem support with `cleft doctor` and use standard Git worktree commands for listing, locking, moving and removal.
- Install through Homebrew, Nix or a verified release tarball, or build from source. Optional worktree lifecycle hook scripts and a Git PATH wrapper are included in the repository.
