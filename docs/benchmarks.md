# Benchmarks

Source 0.2.1 created a detached worktree at `facebook/react` commit `d1a08db8453d` in 0.182 seconds at the median. Git took 1.104 seconds. The [live GitHub fetch](benchmarks.md#live-github-fetch) used a different repository and a later build.

## Worktree setup

The published run in `bench/README.md` used 7,312 tracked files. The host had an Apple M5 with 10 CPUs and 16 GiB of RAM. It ran macOS 27.3 arm64 and Apple Git 2.54.0. The stripped Source binary measured 139,384 bytes.

The runner used a dedicated APFS sparse volume with Spotlight off. Each tool had one warmup. The runner interleaved ten timed rounds per single checkout and three rounds per batch of eight. It used seed `0`.

- Add measures wall time until the command exits. For a batch, it ends when the last worker finishes.
- Status measures the first `git status --porcelain` after creation. The runner checks for a clean linked worktree with a detached `HEAD` at the requested commit.
- Total adds the first status time to each creation time before the runner takes the median. A batch uses the median worker status time. Adding the displayed medians can give a different result.
- Disk measures the change in volume usage before the first status check. It includes all eight worktrees for a batch. Index size measures the Git index file separately.

The tables report medians except for the interquartile range and the 95th percentile of creation time. The speed ratio divides Git's median creation time by the tool's median. Each single-checkout comparison against default Source gave a two-sided Mann-Whitney p-value of `1.083e-05`.

## One worktree at HEAD

| Tool | Add in s | IQR in s | p95 in s | vs Git | Status in ms | Total in s | Index in MiB | Disk in MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `src` | 0.182 | 0.032 | 0.209 | 6.05x | 32.2 | 0.215 | 0.58 | 2.92 |
| `git-cow` | 0.358 | 0.024 | 0.377 | 3.08x | 29.4 | 0.390 | 1.13 | 3.46 |
| `src --verify=hash` | 0.962 | 0.092 | 1.243 | 1.15x | 31.6 | 0.992 | 0.58 | 2.93 |
| `git-coworktree` | 1.081 | 0.121 | 1.128 | 1.02x | 33.2 | 1.116 | 1.13 | 3.45 |
| `git` | 1.104 | 0.038 | 1.484 | 1.00x | 168.9 | 1.306 | 1.13 | 66.00 |
| `git-twig` | 1.977 | 0.273 | 4.314 | 0.56x | 32.4 | 2.009 | 1.13 | 3.50 |

## One worktree 200 commits earlier

The source stayed at `d1a08db8453d`. The target `HEAD~200` differed at 810 paths. Source could reuse unchanged files while it wrote files that differed.

| Tool | Add in s | IQR in s | p95 in s | vs Git | Status in ms | Total in s | Index in MiB | Disk in MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `src` | 0.346 | 0.029 | 0.357 | 3.12x | 100.0 | 0.436 | 0.57 | 20.63 |
| `git-cow` | 0.623 | 0.048 | 0.705 | 1.73x | 94.8 | 0.717 | 1.12 | 21.22 |
| `src --verify=hash` | 0.988 | 0.017 | 1.049 | 1.09x | 98.6 | 1.077 | 0.57 | 20.59 |
| `git` | 1.080 | 0.088 | 1.130 | 1.00x | 152.4 | 1.212 | 1.12 | 64.18 |
| `git-coworktree` | 1.195 | 0.058 | 1.255 | 0.90x | 97.2 | 1.288 | 1.12 | 21.56 |
| `git-twig` | 2.047 | 0.056 | 2.134 | 0.53x | 30.1 | 2.077 | 1.12 | 21.69 |

## Eight concurrent worktrees

All tools completed 24 of 24 checkouts at `HEAD`. Each sample covers a batch of eight worktrees. A batch time does not measure a single worker's latency.

| Tool | Batch in s | IQR in s | p95 in s | vs Git | Status in ms | Total in s | Disk in MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `src` | 1.730 | 0.203 | 1.775 | 15.58x | 29.4 | 1.759 | 23.43 |
| `git-cow` | 3.100 | 2.177 | 6.093 | 8.70x | 25.5 | 3.125 | 27.81 |
| `src --verify=hash` | 7.029 | 0.383 | 7.511 | 3.83x | 30.6 | 7.059 | 23.40 |
| `git-coworktree` | 7.306 | 3.481 | 13.059 | 3.69x | 29.3 | 7.335 | 27.71 |
| `git-twig` | 12.872 | 2.239 | 15.168 | 2.09x | 30.7 | 12.903 | 27.80 |
| `git` | 26.954 | 10.093 | 32.980 | 1.00x | 48.6 | 27.017 | 531.31 |

## Reproduce the worktree run

Use a disposable checkout on a quiet, dedicated volume. Choose APFS, XFS with `reflink=1` or Btrfs. Check free space before you clone. Keep the donor and all destinations on that volume. Do not use ext4 results as evidence of reflinks.

On APFS, `statvfs` reports space across the container. Use a separate sparse image with Spotlight off. Keep sibling volumes and background indexers quiet. Do not flush caches between rounds. Discard disk deltas if other writers used the volume.

Build the historical version at `v0.2.1`. Copy the resulting executable to `tools/src` in the benchmark checkout. Run `bench/bench.py` from the checkout that contains the published protocol, not the tagged copy. Put these binaries in `tools` and keep Git wrappers off `PATH`:

| Binary | Source | Build command in that checkout |
| --- | --- | --- |
| `src` | `arcadia-eng/source@v0.2.1` | `make` |
| `git-cow` | `Roasbeef/git-cow@800ed76` | `go build -o git-cow ./cmd/git-cow` |
| `git-twig` | `leostera/git-twig@379bfd2` | `cargo build --release --locked -p git-twig` |
| `git-coworktree` | `dwisiswant0/git-coworktree@4f5e181` | `go build -o git-coworktree .` |

Compare default Source with `git-cow`. Compare `--verify=hash` with `git-twig` and `git-coworktree`. Include Git in both groups. Report the first status and total because `git-cow` runs status checks during creation.

Set `scratch` to an empty directory on the test volume. Run these commands at the root of the Arcadia Source repository:

```sh
scratch=/path/to/benchmark-volume
df -k "$scratch"
./tools/src -C "$scratch" doctor --json
repo="$scratch/react"
commit=d1a08db8453db70462bb43f156b2b34203d45ca3
git init -q "$repo"
git -C "$repo" fetch --no-tags --depth=230 https://github.com/facebook/react.git "$commit"
git -C "$repo" checkout -q --detach "$commit"

measure() {
  python3 -B bench/bench.py --repo "$repo" --in-place --scratch "$scratch" \
    --src "$PWD/tools/src" --src-hash --git-cow "$PWD/tools/git-cow" \
    --git-twig "$PWD/tools/git-twig" --git-coworktree "$PWD/tools/git-coworktree" \
    --seed 0 "$@"
}

measure --revs HEAD --runs 10 --json-out head.json
measure --revs HEAD~200 --runs 10 --json-out earlier.json
measure --revs HEAD --runs 3 --swarm 8 --json-out swarm.json
```

Read the `swarm` section of `swarm.json` for batch results. The last command also runs three single checkouts per tool. Keep them out of the ten-round sample. The older `vercel/next.js` run used `f9e8eefcd32d` and Source 0.1.0.

## Live GitHub fetch

A macOS arm64 benchmark measured fresh checks of `main` against `https://github.com/arcadia-eng/source.git`. The run used Source revision `f8cc9f7aa86f`. The change landed as `b756eb54899d`. The tip check and request sharing logic remained the same at `8a7a9e8f57db`.

The tests used HTTPS for both tools. The global `~/.gitconfig` had `fetch.prune=true`. The run included `git fsck --full --strict` to verify the repository.

| Check | Trials | `src fetch` median | `git fetch` median | Git time divided by Source time |
| --- | ---: | ---: | ---: | ---: |
| One fresh tip check | 5 interleaved | 213.1 ms | 554.5 ms | 2.60x |
| Ten concurrent worktrees | 3 | 203.0 ms | 622.4 ms | 3.07x |

In the shared case, one network request served all ten worktrees. Source reported a shared result for 9/10 callers. The measurement covers a tip check, not a pack download or a React checkout. See [how to share a branch check](multi-agent-workflows.md#share-a-branch-check).
