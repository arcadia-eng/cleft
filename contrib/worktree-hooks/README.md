# Worktree hooks

Hook scripts that wire `cleft add` and `cleft remove` into coding agents supporting `WorktreeCreate` and `WorktreeRemove` lifecycle hooks.

## Setup

Copy `worktree-create.sh` and `worktree-remove.sh` into your hook directory, make them executable, and point your agent settings at them following [settings.example.json](settings.example.json).

## Operational notes

- Add `.cleft-worktrees/` to `.gitignore` or `.git/info/exclude` so worktrees created inside the repository stay untracked.
- Do not mix two `WorktreeCreate` or `WorktreeRemove` hook handlers on the same repository.
- Always remove hook-created worktrees with `cleft remove` or `git worktree remove` rather than deleting directories by hand.
