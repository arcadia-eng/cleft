# Includes and overlays

Use `.cleftinclude` to populate a checkout with selected files that Git ignores. A dependency tree can share blocks with the source checkout. Each worktree can then update its own files.

An overlay is a one-time copy. It does not mount a shared directory, synchronize later changes or add files to Git's index.

## Choose what to copy

Put `.cleftinclude` at the root of the **source worktree**. Inspect both `.cleftinclude` and `.worktreeinclude` in an unfamiliar repository before running `add` or `include`. An ignored path can contain credentials or executable code.

For a project that ignores its installed packages, Python environment and build cache, start with these rules:

```text
/node_modules/
!/node_modules/.cache/
/.venv/
/build/cache/
!/build/cache/private/
```

Include only directories that you can reuse on the target branch. Check that the lockfile, runtime and build settings match. A cloned Python environment may contain scripts with absolute paths to the original interpreter. Recreate it if those paths still name the source checkout.

A narrow rule such as `/build/cache/` avoids copying unrelated build output. Leave local credentials, signing keys and environment files out of the rules.

## Read the rules in order

Cleft uses the first readable rule file. It tries `.cleftinclude` first and `.worktreeinclude` second. It never merges them. An empty `.cleftinclude` therefore selects nothing.

| Rule | Meaning |
| --- | --- |
| `node_modules/` | Match a directory with this name at any depth. |
| `/node_modules/` | Match only the directory at the root. |
| `build/cache/` | Match this directory path relative to the root. |
| `*.cache` | Match names with the suffix at any depth. |
| `!/build/cache/private/` | Exclude this subtree after a broader inclusion. |

Blank lines and lines that start with `#` do nothing. Use `\#` or `\!` for a name that begins with the literal character. A directory passes its selection to its children. Later matching rules can change that selection. A file with only exclusions selects nothing.

A positive rule does not make a file ignored. Git must also ignore it in the source checkout.

## Preview with Git

`cleft include` has no `--dry-run` or `--list` mode. Use Git to list ignored, untracked paths before you copy anything. Run this example at the source root:

```sh
git ls-files --others --ignored --exclude-standard -- \
  node_modules/ .venv/ build/cache/ \
  ':(exclude)node_modules/.cache/' ':(exclude)build/cache/private/'
```

This command approximates the example rules. It does not read `.cleftinclude` or inspect the destination. To find the ignore rule for a specific file, ask Git:

```sh
git check-ignore -v -- build/cache/parser.bin
```

Git prints the matching rule and its source. If Git does not ignore the file, the include pass will skip it.

## Apply the overlay during checkout

Cleft applies the source rules by default after it writes the new index and before it runs the checkout hook.

```sh
cleft add --json --include -b feature/cache ../wt-cache HEAD
```

Look at `backend` and `included_entries`. A checkout that delegates to `git worktree add` does not run the overlay. Use `--require-cow` to refuse that delegation. This does not require every ignored file to clone successfully.

To disable automatic includes for the repository, run:

```sh
git config cleft.autoInclude false
```

`--include` overrides that setting for one addition. `--no-include` skips the overlay even when automatic includes are on. See [Configuration](configuration.md) for other checkout settings.

## Apply the overlay later

Create the checkout without ignored files. Review the rules in the source, then name the existing destination:

```sh
cleft add --no-include -b feature/review ../wt-review HEAD
cleft include --json -- ../wt-review
```

If Cleft adds two files, the report looks like this:

```json
{"ok":true,"path":"/work/wt-review","included_entries":2}
```

The path is absolute. The count covers successful regular files and symlinks, not directories. A second run adds missing entries but skips existing paths. It does not refresh stale dependencies.

Use `cleft -C` to make the source explicit when you run the command elsewhere:

```sh
cleft -C /work/project include -- /work/wt-review
```

## How Cleft filters each path

1. Cleft reads a regular rule file. If the file is a symlink, its resolved path must stay inside the source worktree.
2. The directory walk skips `.git` and does not descend through directory symlinks. It selects regular files and eligible symlinks.
3. Cleft checks available source and destination indexes for tracked paths. It skips existing destination entries.
4. Cleft sends candidate names to `git check-ignore -z --stdin` in the source worktree. Only names Git returns proceed.
5. Cleft creates parent directories and attempts a file clone or recreates the symlink. It checks symlink targets against the source root and preserves the link text.

Use a trusted destination. Check its ignore rules too. A branch with a different `.gitignore` can show an included file as untracked. An absolute symlink can still point into the source checkout.

On APFS, the file operation uses a clone. On Linux, Cleft tries `FICLONE` and can copy bytes if the request fails. The entry count does not measure block sharing.

## Diagnose an empty result

A successful command with `"included_entries":0` means Cleft added nothing. Check which worktree supplied the rules, whether Git ignores the files and whether the destination already contains them.

```sh
git rev-parse --show-toplevel
git check-ignore -v -- build/cache/parser.bin
git -C ../wt-review status --short --ignored -- build/cache/
```

Verify the files your build needs before you skip dependency setup. [Attic snapshots](dedupe-and-gc.md#what-a-snapshot-contains) exclude ignored files, including entries that came from an overlay.
