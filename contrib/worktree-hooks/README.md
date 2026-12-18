# Worktree hooks

[Install both hooks](../../docs/hooks-and-wrappers.md#install-the-agent-hooks) with `jq`, Git and Source on `PATH`. Use one handler per event in [your settings](settings.example.json). Exclude `.source-worktrees/` from Git.

`WorktreeCreate` runs `src add` with detached HEAD. Save commits on a branch before removal. Use `WorktreeRemove`, `src remove` or `git worktree remove`. Never delete the checkout by hand.
