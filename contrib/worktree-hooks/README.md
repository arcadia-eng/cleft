# Worktree hooks

The `WorktreeCreate` hook runs `cleft add`. The `WorktreeRemove` hook runs `git worktree remove`. Both hooks require `jq`.

## Setup

Copy `worktree-create.sh` and `worktree-remove.sh` into your hook directory, make them executable, and point your agent settings at them following [settings.example.json](settings.example.json).

## Operational notes

- Add `.cleft-worktrees/` to `.gitignore` or `.git/info/exclude` so worktrees created inside the repository stay untracked.
- Do not mix two `WorktreeCreate` or `WorktreeRemove` hook handlers on the same repository.
- Always remove hook-created worktrees with `cleft remove` or `git worktree remove` rather than deleting directories by hand.
