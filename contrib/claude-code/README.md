# Claude Code worktree hooks

These adapters implement the [WorktreeCreate and WorktreeRemove hooks](https://code.claude.com/docs/en/hooks#worktreecreate). They require `cleft`, `git` and `jq` on PATH and a POSIX shell. None of these hooks is required for cleft itself.

1. From the cleft source checkout, install the scripts:
   ```sh
   mkdir -p "$HOME/.local/lib/cleft-hooks"
   install -m 0755 contrib/claude-code/*.sh "$HOME/.local/lib/cleft-hooks/"
   ```
2. Merge the hook entries in [settings.example.json](settings.example.json) into your user settings (`~/.claude/settings.json`), or into the project settings (`.claude/settings.local.json`) if you only want them for one repository. Replace any existing handlers for the same events rather than adding a second handler that creates or removes a worktree.
3. Add `.cleft-worktrees/` to the repository's Git exclude file or `.gitignore` so its managed worktrees are not reported as untracked. Start a worktree session from the target repository and use `git worktree list` to confirm the new path.

`worktree-create.sh` reads `cwd` and `name` from the hook JSON and creates a detached worktree at `HEAD` in `.cleft-worktrees/<name>` under the source root. It prints only the absolute path to stdout. The name must start with an ASCII letter or digit and may also contain dots, underscores or hyphens.

`worktree-remove.sh` reads the absolute `worktree_path` and runs `git worktree remove` without `--force`. If Git refuses removal, inspect the worktree rather than deleting it by hand. Keep any commits from the detached worktree by creating a branch before removal.

`worktree-cleanup.sh` is manual, not a lifecycle hook. Run it from the repository to prune stale Git registrations using Git's normal expiry rules. Preview with:

```sh
"$HOME/.local/lib/cleft-hooks/worktree-cleanup.sh" --dry-run --verbose
```
