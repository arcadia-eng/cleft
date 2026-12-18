# Multi-agent workflows

Give each coding agent a branch and a linked worktree. Pin one commit for the batch. Limit how many worktrees you create at once, even when hundreds of agents can work in parallel.

The examples use a main checkout with an HTTPS remote named `origin` and a branch named `main`. Run them in the main checkout. Use the same writable volume for the checkout and its siblings.

## Start ten agents at one commit

Check [copy-on-write support](troubleshooting.md#check-the-filesystem) before you allocate space. Use fresh branch names and paths for each run. This example starts ten worktrees in sequence. Agents can start work as soon as their own `add` succeeds.

```sh
(
  set -e
  cleft doctor --json
  cleft fetch origin main
  base=$(git rev-parse --verify 'FETCH_HEAD^{commit}')
  for n in 01 02 03 04 05 06 07 08 09 10; do
    cleft add --json --require-cow --no-include \
      --lock --reason "batch 42 agent $n" \
      -b "batch-42/agent-$n" "../wt-42-$n" "$base"
  done
)
```

Read `commit` and `path` from each [checkout report](worktrees.md#read-the-checkout-report). Keep them with the task ID. A later fetch can change `origin/main` without changing the commit you passed to `add`.

`--require-cow` stops the batch if Cleft must delegate the checkout to Git. It does not require every file to share blocks. `--lock` protects the registration during long jobs, even when an agent reads files for hours without writing.

If the loop stops, run `cleft list --porcelain`. Match the completed paths and branches against the task list. Resume at the first missing pair. Avoid `-B` because it can reset a branch that already contains work.

## Share a branch check

Fetch once before a batch when every agent needs the same base. For independent tasks, let each worktree check the remote when it needs a fresh tip.

```sh
cleft -C ../wt-42-01 fetch --json origin main &
first=$!
cleft -C ../wt-42-02 fetch --json origin main &
second=$!
first_rc=0
second_rc=0
wait "$first" || first_rc=$?
wait "$second" || second_rc=$?
printf 'agent 01: %s\nagent 02: %s\n' "$first_rc" "$second_rc"
```

Check each exit status and JSON result. Cleft can combine overlapping requests when the worktrees share a Git common directory, remote, URL, object format and authentication settings. Use the same branch spelling and the same `--no-tags` and `--no-write-fetch-head` choices.

The first caller checks the server. A waiting caller accepts a newer result only if the check finished after that caller started. It verifies the commit locally. Each worktree gets its own `FETCH_HEAD` unless you suppress the write. A later request still checks the server.

Look for `"shared":true` in the result. If each agent contacts the server, compare the [request keys](shared-multi-agent-sync.md#what-makes-two-requests-equal). A delegated request reports `outcome` and `exit_code` instead. Compare the [ten-worktree fetch measurements](benchmarks.md#live-github-fetch) with your own overlap rate. Do not copy credentials between agents to increase that rate.

## Supply an ignored cache

Start with `--no-include`. Review the [include rules](include-and-overlays.md#read-the-rules-in-order) in `.cleftinclude` before you copy local files. Cleft tries `.worktreeinclude` if it cannot read the first file. List only paths that agents may read.

For example, put this line in `.cleftinclude` if Git ignores your compiler cache:

```text
.cache/compiler/
```

```sh
git check-ignore -v .cache/compiler/
cleft include --json -- ../wt-42-01
```

Check `included_entries` and the expected files before you start the build. Cleft checks candidates with `git check-ignore`. The overlay supplies local files once. It does not keep the copies in sync.

For future worktrees, replace `--no-include` with `--include` to apply the rules at creation. A delegated Git checkout does not apply the overlay. Keep keys, tokens and local environment files out of the rules.

## Scale past hundreds of worktrees

For 500 active agents, keep 500 separate worktrees. You do not need 500 simultaneous `add` processes. The [published worktree run](benchmarks.md#eight-concurrent-worktrees) used eight workers. Start with a small group on your own repository.

1. Measure free space with `df -k .` before and after the group completes a typical build. Include generated files and edited blocks in your estimate.
2. Keep a single queue for new paths and branch names per repository. Let builds run outside that queue.
3. Compare `timings_ms.register` with `timings_ms.materialize` in successive `add --json` results. Reduce simultaneous starts if registration time grows. Stagger builds if disk traffic grows instead.
4. Schedule one cleanup job per repository. Run it between groups of new registrations.

For absolute paths in Git's administrative links, Cleft holds `cleft-worktree.lock` during registration. It releases the lock before it populates files. Relative links use Git for registration. A [registration timeout](troubleshooting.md#resolve-a-registration-timeout) does not mean you need to unlock an agent's worktree.

## Finish a task

Stop the agent and its build processes. Check the branch and save any ignored files you need. Give detached commits a branch before removal.

```sh
git -C ../wt-42-01 status --short --branch
git -C ../wt-42-01 log --oneline origin/main..HEAD
```

Once you save the work on a branch or merge it, release the lock and remove the checkout:

```sh
cleft unlock ../wt-42-01
cleft remove ../wt-42-01
```

Removal leaves the branch in Git. If removal fails, inspect the worktree before you retry. Do not delete the directory by hand.

## Schedule storage cleanup

| When | Command | What to check |
| --- | --- | --- |
| After a large build batch | `cleft dedupe --json` | Compare `candidate_files` and `reclaimable_bytes` with the cost of scanning all worktrees. |
| During a quiet period | `cleft dedupe --apply` | Stop writers first. On APFS, Cleft replaces files by rename. |
| Once a day | `cleft gc --dry-run --older-than 7d --json` | Check `main_ref` and each worktree's `action` and `reason`. |
| After review | `cleft gc --older-than 7d` | Remove eligible clean, merged checkouts. Keep dirty or unmerged worktrees. |

The default [cleanup age](dedupe-and-gc.md#understand-age-and-activity) is 24 hours. Cleft uses the latest modification time across the root and entries outside `.git`. A build can reset that clock. A quiet agent may leave it unchanged.

To archive eligible dirty or unmerged worktrees, preview `cleft gc --attic --dry-run --older-than 7d` first. Remove `--dry-run` only after review. **The attic excludes ignored files.** Use [attic restore](troubleshooting.md#restore-an-attic-snapshot) to recover a saved task.
