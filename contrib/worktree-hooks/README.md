# Worktree lifecycle hook scripts

These POSIX shell adapters connect coding agents that expose `WorktreeCreate` and `WorktreeRemove` command hooks to `cleft`. They require `cleft`, `git`, and `jq` on PATH. None of these scripts is required for `cleft` itself.

1. From a cleft checkout, install the scripts:
   ```sh
   mkdir -p "$HOME/.local/lib/cleft-hooks"
   install -m 0755 contrib/worktree-hooks/*.sh "$HOME/.local/lib/cleft-hooks/"
   ```
2. Register the command hooks in your agent's user or project hook configuration using [settings.example.json](settings.example.json) as a template. Replace any existing handlers for the same events rather than running two handlers that create or remove a worktree.
3. Add `.cleft-worktrees/` to the repository's Git exclude file or `.gitignore` so managed worktrees are not reported as untracked. Start a worktree session from the repository and run `git worktree list` to verify the new path.

`worktree-create.sh` reads JSON with `cwd` and `name` on stdin, creates a detached worktree at `HEAD` in `.cleft-worktrees/<name>` under the repository root, and prints only the absolute path to stdout. The name must start with an ASCII letter or digit and may also contain dots, underscores, or hyphens.

`worktree-remove.sh` reads JSON with the absolute `worktree_path` on stdin and runs `git worktree remove` without `--force`. If Git refuses removal, inspect the worktree rather than deleting it by hand. Keep any commits from a detached worktree by creating a branch before removal.

`worktree-cleanup.sh` is manual, not a lifecycle hook. Run it from the repository to prune stale Git registrations using Git's normal expiry rules. Preview with:

```sh
"$HOME/.local/lib/cleft-hooks/worktree-cleanup.sh" --dry-run --verbose
```
