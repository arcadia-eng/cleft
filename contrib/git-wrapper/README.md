# Optional Git PATH wrapper

Use this wrapper if a tool can only issue `git worktree add` and you want those calls to go through cleft. It is not required for `cleft` or `git cleft`.

From the cleft source checkout:

```sh
mkdir -p "$HOME/.local/lib/cleft-git"
install -m 0755 contrib/git-wrapper/git "$HOME/.local/lib/cleft-git/git"
```

Prepend that directory to PATH only for the process that needs it:

```sh
PATH="$HOME/.local/lib/cleft-git:$PATH" git worktree add --detach ../wt-test HEAD
```

Run the last command inside the target repository. Keep both `cleft` and the real `git` executable on PATH. The wrapper only intercepts the literal leading arguments `worktree add`. It forwards other Git commands and invocations with global Git options, such as `git -C repo worktree add ...`, unchanged to the next Git executable. If cleft is absent, it forwards `worktree add` too. When an intercepted command invokes Git again, the wrapper forwards that call instead of invoking cleft recursively.

Remove the wrapper directory from PATH to disable it. Leave it disabled when measuring Git as a benchmark baseline.
