# Configuration

Source reads Git configuration. Its own key, `source.autoInclude`, defaults to true. To start new worktrees without ignored files, set it in the repository:

```sh
git config --local source.autoInclude false
git config --show-origin --get source.autoInclude
```

`src add --include` overrides this setting for one addition. `--no-include` disables it for one addition. Neither flag changes what Git tracks.

## Where settings come from

`source_config_load_target` in `src/config.c` starts with defaults and reads these sources in order:

1. `/etc/gitconfig` or `GIT_CONFIG_SYSTEM`, unless `GIT_CONFIG_NOSYSTEM` is true.
2. `$XDG_CONFIG_HOME/git/config` or `$HOME/.config/git/config`, then `$HOME/.gitconfig`. If you set `GIT_CONFIG_GLOBAL`, it replaces both user files.
3. `config` in the common Git directory.
4. `config.worktree` in the worktree Git directory when `extensions.worktreeConfig` is true.
5. `GIT_CONFIG_COUNT` pairs of `GIT_CONFIG_KEY_n` and `GIT_CONFIG_VALUE_n`, then `GIT_CONFIG_PARAMETERS`. Number the pairs starting at zero. The native reader accepts up to 4096 pairs.

`include.path` reads another config file at that point. Relative paths start at the including file's directory. The reader follows at most ten levels of includes.

`includeIf.<condition>.path` supports `gitdir:`, case-insensitive `gitdir/i:` and `onbranch:` checks. Source can match the target Git directory or branch during add. It also checks `PWD` for a logical path to the same current directory. Complex conditions can require Git's config listing or a delegated checkout.

## Repository and index settings

| Git key | How Source uses it |
| --- | --- |
| `core.bare` | Distinguishes a bare repository when checking branches and creating reflogs. Native switch needs a worktree. |
| `core.worktree` | Identifies a separate worktree path. Native switch declines this override. Dedupe queries it when locating worktrees. |
| `extensions.worktreeConfig` | Enables worktree config. Native add copies it without `core.worktree` or a true `core.bare`. |
| `extensions.objectFormat` | Selects `sha1` by default or `sha256` for [object IDs](git-interoperability.md#object-identity). |
| `extensions.refStorage` | Source detects `reftable` and leaves file-ref operations to Git. Fast fetch requires `files` or no setting. |
| `extensions.partialClone`, `remote.<name>.promisor` | Mark a repository that can lack objects. Add and switch leave these checkouts to Git. |
| `core.sharedRepository` | Native add accepts the normal umask behavior. Shared permission settings can require Git. |
| `core.logAllRefUpdates` | Controls reflog creation during add. Source recognizes `always` and boolean values. |
| `index.version` | Sets the new index format to 2, 3 or 4. Native add defaults to 4. `--index-version` takes precedence. |
| `core.sparseCheckout`, `core.sparseCheckoutCone` | Select sparse rules and cone matching for add. Active sparse checkout disables native switch and live status. |
| `core.fsmonitor` | An active Git monitor disables live status and native switch. |
| `core.ignoreStat` | A true value sends add to Git. |
| `core.trustCtime` | Controls change-time checks for donor files. The default is true. |
| `core.fileMode` | Controls executable-bit comparisons for donor checks and live status. The default is true. |
| `core.ignoreCase` | Affects sparse matching and case collision checks. Native switch always checks collisions on macOS. |
| `core.symlinks` | Defaults to true. A false value makes add write link text as a file and sends switch to Git. |

## Branch and worktree settings

| Git key | Effect |
| --- | --- |
| `worktree.useRelativePaths` | Selects relative registration links. `--relative-paths` and `--no-relative-paths` override it. Git registers relative links. |
| `worktree.guessRemote` | Lets Git choose a matching remote branch for an implicit branch name. |
| `checkout.defaultRemote` | Helps identify a remote branch when several remotes share a branch name. |
| `branch.autoSetupMerge` | Chooses upstream tracking for a new branch. Source asks Git to set the upstream when needed. |
| `remote.<name>.fetch` | Identifies configured remote branches. Custom mappings can send branch creation to Git. |
| `source.autoInclude` | Controls automatic application of the source worktree's include file. |

For `branch.autoSetupMerge`, `true` tracks a remote branch and `false` skips tracking. `always` also allows a local upstream. `simple` requires a matching remote branch name. Source delegates `inherit` and explicit tracking options to Git.

## Attributes, hooks and status

| Git key | Effect |
| --- | --- |
| `core.attributesFile` | Selects user attribute rules. A custom file disables live status and native switch. |
| `core.autocrlf`, `core.eol` | Affect checkout conversion. Source distinguishes `input` from automatic CRLF output and checks for `core.eol=crlf`. |
| `attr.tree` | A nonempty attribute tree sends add and switch to Git. |
| `filter.<name>.clean`, `filter.<name>.smudge`, `filter.<name>.process` | Nonempty commands affect donor verification and disable live status and native switch. |
| `core.hooksPath` | Selects the hooks directory. Add checks executable hooks there. A custom path sends switch to Git. |
| `hook.<name>.*` | Source detects configured hooks and delegates add and switch. |
| `core.excludesFile` | Live status monitors this file for changes to ignore rules. |
| `status.showUntrackedFiles` | Selects `no`, `normal` or `all`. The default is `normal`. |
| `gc.auto`, `maintenance.auto` | Live status permits these keys in numbered environment overrides. It does not schedule Git maintenance. |

[Live status](live-status-and-diff.md#how-source-reconciles-changes) accepts up to 64 numbered pairs with only those two maintenance keys. It bypasses the monitor for `GIT_CONFIG_GLOBAL`, `GIT_CONFIG_SYSTEM` or `GIT_CONFIG_PARAMETERS` overrides.

## Fetch settings

`src/sync.c` uses a separate `git config --null --list` snapshot. These settings determine whether Source can check one remote branch itself.

| Git key | Fast fetch rule |
| --- | --- |
| `remote.<name>.url` | Supply an HTTP, HTTPS or supported SSH URL. Source sends HTTP URLs containing `@` to Git. |
| `remote.<name>.fetch` | Map `refs/heads/*` to `refs/remotes/<name>/*`. A leading `+` is optional. |
| `remote.<name>.tagOpt` | `--tags` sends the request to Git unless you pass `--no-tags`. |
| `url.<base>.insteadOf`, `remote.<name>.insteadOf` | Source leaves URL rewriting to Git. |
| `fetch.recurseSubmodules`, `submodule.recurse` | Source delegates recursive requests to Git. |
| `protocol.ssh.allow`, `protocol.allow` | The SSH setting takes precedence. If a policy applies, Source requires `always` for its own SSH command. |
| `core.sshCommand`, `ssh.variant` | Source delegates SSH requests with custom commands or variants. |
| `protocol.version` | Source passes `-c protocol.version=2` to Git's HTTP helper. It checks the server advertisement before sending `ls-refs`. |

The snapshot also supplies `extensions.objectFormat` and `extensions.refStorage`. Git and OpenSSH read their own transport settings. For example, Git handles `http.version` and credential helpers.

## Repository environment

| Variable | Effect |
| --- | --- |
| `PATH` | Locates Git and SSH. The optional Git wrapper also looks for `src` here. |
| `HOME`, `XDG_CONFIG_HOME` | Locate Git config, ignore and attribute files. `HOME` also supplies home directory expansion. |
| `GIT_CEILING_DIRECTORIES`, `GIT_DISCOVERY_ACROSS_FILESYSTEM` | Limit the parent directory search and control whether discovery crosses filesystems. |
| `GIT_DIR`, `GIT_WORK_TREE`, `GIT_COMMON_DIR` | Override repository paths. These overrides can send add, status, diff, fetch and switch to Git. |
| `GIT_INDEX_FILE` | An alternate index bypasses native add, status, diff and switch. |
| `GIT_OBJECT_DIRECTORY` | The native object reader requires an absolute path. Fetch and switch delegate when you set it. |
| `GIT_ALTERNATE_OBJECT_DIRECTORIES` | Supplies additional absolute object directories. Source also reads `objects/info/alternates`. |
| `GIT_NO_REPLACE_OBJECTS`, `GIT_REPLACE_REF_BASE` | The first disables replacement lookup. Otherwise a custom base or replacement refs prevent native object access. |
| `GIT_NO_LAZY_FETCH` | Set it to `1` to ask Git subprocesses to skip lazy downloads of missing objects. Source reads local stores directly. This setting does not disable explicit fetches. |
| `GIT_ATTR_SOURCE`, `GIT_ATTR_NOSYSTEM` | An alternate attribute source can send checkout to Git. The second setting controls system attribute lookup during add. |
| `GIT_GLOB_PATHSPECS` | Sends diff to Git instead of passing a list of literal names. |
| `SOURCE_ALLOW_COPY_FALLBACK` | Set to `1` for copy tests without reflinks. Do not use it to measure copy-on-write. `--require-cow` still rejects an unsupported probe. |
| `SOURCE_GIT_WRAPPER_ACTIVE` | Set to `1` to [bypass the Git wrapper](hooks-and-wrappers.md#route-worktree-add-through-source). |

## Fetch environment

`GIT_CONFIG` sends fetch to Git. A custom `GIT_SSH`, `GIT_SSH_COMMAND` or `GIT_SSH_VARIANT` sends SSH fetches to Git. If you set `GIT_ALLOW_PROTOCOL`, include `ssh` in its colon-separated list for native SSH lookup. Source sets `GIT_PROTOCOL=version=2` in the SSH child.

Source hashes the config snapshot and each of the following inputs for [connection sharing](shared-multi-agent-sync.md#what-makes-two-requests-equal). A hash input distinguishes callers. It does not mean Source implements the setting itself.

| Group | Variables |
| --- | --- |
| Config | `GIT_CONFIG_PARAMETERS`, `GIT_CONFIG_COUNT`, `GIT_CONFIG_GLOBAL`, `GIT_CONFIG_NOSYSTEM`, `GIT_CONFIG_SYSTEM`, `HOME`, `XDG_CONFIG_HOME` |
| SSH and prompts | `SSH_AUTH_SOCK`, `GIT_SSH`, `GIT_SSH_COMMAND`, `GIT_ASKPASS`, `SSH_ASKPASS`, `GIT_TERMINAL_PROMPT` |
| Protocol | `GIT_ALLOW_PROTOCOL`, `GIT_PROTOCOL_FROM_USER` |
| TLS | `GIT_SSL_CERT`, `GIT_SSL_KEY`, `GIT_SSL_NO_VERIFY`, `GIT_SSL_CAINFO`, `GIT_SSL_CAPATH` |
| Headers and tokens | `GIT_HTTP_EXTRAHEADER`, `GH_TOKEN`, `GITHUB_TOKEN` |
| Proxy | `GIT_PROXY_COMMAND`, `HTTPS_PROXY`, `https_proxy`, `http_proxy` |

## Include file format

Source reads `.sourceinclude` at the root of the original worktree. If it cannot read that file, it tries `.worktreeinclude`. It does not combine them.

```text
/build-cache/
!/build-cache/private/
*.local.db
```

Write one pattern per line. Blank lines and lines starting with `#` have no effect. Use `\#` or `\!` for a literal first character.

A leading slash anchors a pattern at the root. A trailing slash selects directories. A name without a slash can match at any depth. Children inherit a directory match. A later `!` rule can exclude a match.

The example selects the root build cache except its private directory. It also selects matching database files. Source asks `git check-ignore` to confirm that Git ignores each candidate. It skips tracked paths, existing destinations and links that leave the worktree.

Review both files before you copy ignored data into an agent checkout. Plain `git worktree add` does not apply these rules. To apply them separately, run `src include ../topic` in the source checkout.

## Runtime files

Use `git rev-parse --git-common-dir` for the common directory and `git rev-parse --absolute-git-dir` for the current worktree's Git directory.

| Path | Purpose |
| --- | --- |
| `<common-dir>/source-worktree.lock` | Add and prune coordinate through this file. The owner records the process ID, start time and target. |
| `<common-dir>/source/fetch/<request>.lock` | A stable inode for the fetch request lock. |
| `<common-dir>/source/fetch/<request>.result` | The last fetch generation and result. |
| `<git-dir>/index.lock`, `<git-dir>/HEAD.lock`, `<common-dir>/refs/heads/<branch>.lock` | Native switch locks the index, checkout and target branch. |
| `<common-dir>/worktrees/<id>/locked` | Git's worktree lock, including the temporary `initializing` state. |
| `<git-dir>/FETCH_HEAD` | The most recent fetch result for this worktree unless you skipped the write. |
| `<base>/source-<uid>/<key>` | Fetch socket with the first 24 hex digits of the connection key. |
| `<base>/source-<uid>/ssh-<key>` | OpenSSH control socket with the first 32 hex digits. |
| `/tmp/source-status-<uid>/<key>` | Status socket with the first 32 hex digits of the worktree key. |

Fetch uses `XDG_RUNTIME_DIR` or, if empty, `TMPDIR`. A missing, relative or overly long base becomes `/tmp`. Status always uses `/tmp`. Both services require private socket directories and create them with mode `0700`.

The status key covers the root path, device, inode, `HOME`, `XDG_CONFIG_HOME` and `GIT_CONFIG_NOSYSTEM`. On macOS, the monitor also creates temporary files with the prefix `barrier.` in the status socket directory.
