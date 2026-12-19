# Benchmarks

Source 0.2.1 created a detached worktree at `facebook/react` commit `d1a08db8453d` in 0.182 seconds at the median. Git took 1.104 seconds. The [live GitHub fetch](benchmarks.md#live-github-fetch) used a different repository and a later build.

## Worktree setup

The React run used 7,312 tracked files. The host had an Apple M5 with 10 CPUs and 16 GiB of RAM. It ran macOS 27.3 arm64 and Apple Git 2.54.0. The stripped Source binary measured 139,384 bytes.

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

Follow the [React protocol](../bench/README.md#run-the-comparison-on-react) for the historical binary, volume setup, pinned competitors and commands. The [Next.js results](../bench/README.md) used `vercel/next.js` at `f9e8eefcd32d` and Source 0.1.0.

## Monorepo status, diff, switch and worktrees

A macOS 27.3 arm64 APFS run measured Source revision `b56db15a9b3e` against Apple Git 2.54.0 on a shallow copy of an internal 19,382-file monorepo at commit `39a41d18bcd3`. The stripped binaries measured 139,872 bytes for `bin/src` and 124,248 bytes for `bin/src-sync`.

Each row ran five interleaved trials using `bench/bench_arcadia.py` helpers on the local APFS volume under active workstation load. The four SSH fetch rows checked `git@github.com:arcadia-eng/source.git` at `b56db15a9b3e`. `git fsck --full --strict` passed after the run.

| Operation | Git median in ms | Git p95 in ms | Source median in ms | Source p95 in ms | Git/Source |
| --- | ---: | ---: | ---: | ---: | ---: |
| `add HEAD x1` | 1735.9 | 1904.4 | 574.1 | 800.8 | 3.02x |
| `add HEAD x10` | 11902.3 | 13998.5 | 6440.8 | 7665.7 | 1.85x |
| `status --porcelain` (clean) | 104.1 | 152.4 | 30.5 | 427.3 | 3.41x |
| `status --porcelain` (dirty) | 90.3 | 98.9 | 12.1 | 23.2 | 7.44x |
| `diff` (clean) | 36.0 | 38.8 | 13.6 | 18.4 | 2.65x |
| `diff` (dirty) | 43.0 | 99.7 | 16.1 | 95.7 | 2.68x |
| `diff --name-only` (clean) | 35.8 | 43.1 | 11.9 | 21.1 | 3.00x |
| `diff --name-only` (dirty) | 44.1 | 130.5 | 19.0 | 78.4 | 2.32x |
| `switch` (20 files) | 57.8 | 58.9 | 25.0 | 33.1 | 2.32x |
| `switch` (200 files) | 104.5 | 167.1 | 65.5 | 69.8 | 1.60x |
| `fetch main x1` (cold SSH) | 1908.1 | 1945.4 | 1774.4 | 2053.0 | 1.08x |
| `fetch main x1` (warm SSH) | 1856.8 | 1990.4 | 566.6 | 578.6 | 3.28x |
| `fetch main x10` (cold SSH, 45/50 shared) | 1957.7 | 2036.5 | 1751.2 | 1811.8 | 1.12x |
| `fetch main x10` (warm SSH, 45/50 shared) | 1975.4 | 2033.2 | 527.3 | 560.4 | 3.75x |

## Live GitHub fetch

A macOS 27.3 arm64 run on Source revision `b56db15a9b3e` measured five interleaved trials of fresh `main` tip checks against `arcadia-eng/source` over persistent HTTPS (`https://github.com/arcadia-eng/source.git`), compared against both cold SSH and HTTPS `git fetch`.

| Check | `src fetch` warm HTTPS median | `git fetch` HTTPS median | `git fetch` cold SSH median | vs HTTPS Git | vs cold SSH Git |
| --- | ---: | ---: | ---: | ---: | ---: |
| One fresh tip check | 214.6 ms | 616.9 ms | 2273.0 ms | 2.87x | 10.59x |
| Ten concurrent worktrees (44/50 shared) | 237.5 ms | 745.7 ms | 2411.0 ms | 3.14x | 10.15x |

In the shared case, one network request served all ten worktrees while callers waited on the shared fetch lock. The measurement covers a tip check, not a pack download or a React checkout. See [how to share a branch check](multi-agent-workflows.md#share-a-branch-check).
