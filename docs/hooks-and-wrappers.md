# Hooks and wrappers

Use the worktree hooks if your editor or agent sends `WorktreeCreate` and `WorktreeRemove` events. Use the Git wrapper if the tool runs `git worktree add` and lets you set its `PATH`. Neither option requires a change to Git itself.

## Install the agent hooks

The scripts need `jq`, Git and Source on the agent's `PATH`.

Run these commands from the Arcadia Source repository root:

```sh
hooks="$HOME/.local/lib/source-hooks"
install -d "$hooks"
install -m 0755 contrib/worktree-hooks/worktree-create.sh "$hooks/"
install -m 0755 contrib/worktree-hooks/worktree-remove.sh "$hooks/"
cat contrib/worktree-hooks/settings.example.json
```

1. Merge the two event entries from the example into your agent settings. Use one handler per event.
2. Add `.source-worktrees/` to the target repository's `.gitignore` or local Git exclude file.
3. Review the [include rules](configuration.md#include-file-format) in the source checkout. The create script uses the repository's normal include setting.

For a local exclusion, run this in the target repository:

```sh
exclude=$(git rev-parse --git-path info/exclude)
mkdir -p "$(dirname "$exclude")"
printf '\n.source-worktrees/\n' >> "$exclude"
git check-ignore -v .source-worktrees/example
```

The exclusion keeps the parent checkout's status clear. Git still registers each child worktree.

## Create and remove a checkout

The scripts read one JSON object on standard input. The create script expects `cwd` and `name`. The remove script expects `worktree_path`. This example sends the same data an editor would send.

Run it in the target repository with an unused name:

```sh
hooks="$HOME/.local/lib/source-hooks"
path_created=$(
    jq -n --arg cwd "$PWD" '{cwd: $cwd, name: "review-42"}' |
        "$hooks/worktree-create.sh"
) && git -C "$path_created" status --short --branch
```

`cwd` must be absolute and contain no carriage return or newline. Start the name with an ASCII letter or digit. The remaining characters can also include periods, underscores and hyphens.

The create script resolves the physical repository root. It rejects a symlink at `.source-worktrees` and any existing destination, including a dangling symlink. It runs `src add --detach -- "$path" HEAD`. Progress goes to standard error. Standard output contains only the new absolute path.

The checkout starts with detached `HEAD`. To keep commits you made there, create a branch before removal. For example, run `git -C "$path_created" branch saved-review-42 HEAD`. Save any local edits and ignored files you need.

To remove the checkout, pass the exact path that the create script returned:

```sh
jq -n --arg worktree_path "$path_created" '{worktree_path: $worktree_path}' |
    "$hooks/worktree-remove.sh"
```

The remove script checks the name, parent directory and physical repository path. It rejects symlinks at the parent or checkout. A missing checkout at a valid path returns success. Otherwise it runs `git worktree remove` without force. If Git refuses removal, inspect the checkout instead of deleting the directory.

## Route worktree add through Source

Install the wrapper in its own directory. Keep a real Git executable later on `PATH`. Run these commands from the Arcadia Source repository root:

```sh
wrapper="$HOME/.local/lib/source-git-wrapper"
install -d "$wrapper"
install -m 0755 contrib/git-wrapper/git "$wrapper/git"
PATH="$wrapper:$PATH" git --version
```

Set `PATH` in the editor or agent process to put that directory first. To try it in one shell, run `export PATH="$wrapper:$PATH"`.

| Command | What the wrapper runs |
| --- | --- |
| `git worktree add -b topic ../topic HEAD` | `src add -b topic ../topic HEAD` if Source is available |
| `git -C repo worktree add ../topic` | Git, because the first argument is `-C` |
| `git worktree remove ../topic` | Git |
| `git status` or `git fetch origin main` | Git |

The wrapper checks the first two arguments only. It passes the remaining arguments unchanged. Before it runs Source, it exports `SOURCE_GIT_WRAPPER_ACTIVE=1`. A Git command that Source starts can then reach Git without starting Source again.

To bypass interception for one addition, use an unused destination:

```sh
SOURCE_GIT_WRAPPER_ACTIVE=1 git worktree add --detach ../git-review HEAD
```

The wrapper skips itself and byte-identical copies when it searches for Git. If it finds no other executable, it prints `no next git executable on PATH` and exits 127. Keep the wrapper directory off `PATH` for Git comparisons and benchmarks.

## How Git checkout hooks differ

Git's `post-checkout` hook runs inside the checkout. It does not create the worktree. Native add runs it after the index and optional ignored files are in place.

`run_post_checkout_hook` in `src/worktree.c` passes an all-zero old object ID, the new commit ID and `1`. It clears Git directory and index overrides. With `--json`, Source directs hook output to standard error.

A failed hook can leave a registered worktree. Check `git worktree list` before retrying. Source delegates add for executable `post-index-change` or `reference-transaction` hooks. Native switch also defers to Git for an executable `post-checkout` hook.

## Install completions and the manual

From the source directory, install into a prefix you own:

```sh
make install PREFIX="$HOME/.local"
export PATH="$HOME/.local/bin:$PATH"
man -M "$HOME/.local/share/man" src
```

The default prefix is `/usr/local`. The install target places `src` and `src-sync` in `bin` and links `git-src` to `src`. Keep both executables together for fetch, switch, status and diff.

| Shell or reader | Path under the prefix | How to load it |
| --- | --- | --- |
| Bash | `share/bash-completion/completions/src` | Use bash-completion or source the file in Bash. |
| Zsh | `share/zsh/site-functions/_src` | Add the directory to `fpath` before you run `compinit`. |
| Fish | `share/fish/vendor_completions.d/src.fish` | Use Fish's vendor completion search path or source the file in Fish. |
| Man | `share/man/man1/src.1` | Run `man src` or `man git-src` when the prefix is on the manual search path. |

Bash and Fish also get `git-src` completion links. The Zsh file registers both names. To load the Bash definition for this session, run `source "$HOME/.local/share/bash-completion/completions/src"` in Bash. Type `src add --` and press Tab to check the available options.
