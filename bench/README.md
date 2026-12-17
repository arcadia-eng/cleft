# Cleft benchmarks

Reproducible benchmark protocol and recorded results for [`bench/bench.py`](bench.py).

## Run the comparison on React

This run uses [React at `d1a08db8453d`](https://github.com/facebook/react/commit/d1a08db8453db70462bb43f156b2b34203d45ca3). It has 7,312 tracked files. The earlier checkout differs at 810 paths. Do not compare these times with the older results on a different repository.

Build Cleft from the `v0.2.1` tag. Run these commands from the Cleft checkout. Use this checkout's `bench/bench.py`, not the tagged copy.

```sh
mkdir -p tools
build=$(mktemp -d)
git archive refs/tags/v0.2.1 | tar -x -C "$build"
make -C "$build" cleft
cp "$build/cleft" tools/cleft
```

Put the three pinned competitors in `tools` alongside `cleft`. Keep Git wrappers off `PATH`.

Use an empty directory on a dedicated copy-on-write volume for `scratch`. The source repository and all worktrees must share this volume. Use a disposable clone. The runner removes only the worktrees it creates.

```sh
scratch=/path/to/benchmark-volume
repo="$scratch/react"
commit=d1a08db8453db70462bb43f156b2b34203d45ca3
git init -q "$repo"
git -C "$repo" fetch --no-tags --depth=230 https://github.com/facebook/react.git "$commit"
git -C "$repo" checkout -q --detach "$commit"

measure() {
  python3 -B bench/bench.py --repo "$repo" --in-place --scratch "$scratch" \
    --cleft "$PWD/tools/cleft" --cleft-hash --git-cow "$PWD/tools/git-cow" \
    --git-twig "$PWD/tools/git-twig" --git-coworktree "$PWD/tools/git-coworktree" \
    --seed 0 "$@"
}

measure --revs HEAD --runs 10 --json-out head.json
measure --revs HEAD~200 --runs 10 --json-out earlier.json
measure --revs HEAD --runs 3 --swarm 8 --json-out swarm.json
```

The last command also runs three single checkouts per tool. Each concurrent round counts as one batch of eight checkouts. The eight-worker results are under `swarm` in the JSON file. Do not mix the extra single checkouts into the ten-round results.

## Pinned competitors

| Flag | Repository and pinned commit | Build command | Invocation |
| --- | --- | --- | --- |
| --git-coworktree | [dwisiswant0/git-coworktree at 4f5e181](https://github.com/dwisiswant0/git-coworktree/tree/4f5e181061b3fc560f4df61ce510dbbea0a1c417) | Go 1.27.4+: `go build -o git-coworktree .` | `git-coworktree add --detach PATH REV` |
| --git-twig | [leostera/git-twig at 379bfd2](https://github.com/leostera/git-twig/tree/379bfd23e08285eb70bb13d6d1dcb478099c3b83) | Rust 1.95+: `cargo build --release --locked -p git-twig`. Binary: target/release/git-twig | `git-twig new --detach PATH REV` |
| --git-cow | [Roasbeef/git-cow at 800ed76](https://github.com/Roasbeef/git-cow/tree/800ed765949473044dc4c482456e9f6713fc7b50) | Go 1.26+: `go build -o git-cow ./cmd/git-cow` | `git-cow add --detach PATH REV` |

The `--git-cow` flag expects Roasbeef's binary, not [Onni Monni's git-cow](https://github.com/onnimonni/git-cow/tree/0fe8f584675a27d55853d41dfdc34cf0392ac990) wrapper. Keep all Git wrappers off `PATH` during benchmarks so the Git baseline stays unmodified.

## Volume isolation and fairness rules

- **Dedicated CoW volume:** Measure on a quiet, dedicated APFS, XFS (`reflink=1`), or Btrfs volume. Do not use ext4 timings as reflink evidence.
- **APFS container noise:** On macOS, `statvfs` reports space across the whole APFS container. Measure disk deltas on a dedicated Spotlight-disabled APFS sparse image while sibling volumes and background indexers are quiet.
- **File checks:** Report Cleft with and without `--verify=hash`. Compare the default mode with `git-cow`. Compare hash mode with `git-twig` and `git-coworktree`, which [hashes eligible clones](https://github.com/dwisiswant0/git-coworktree/blob/4f5e181061b3fc560f4df61ce510dbbea0a1c417/seed_index.go#L161-L173). Include Git in both comparisons.
- **First status:** `git-cow` runs status checks during creation. Report creation, first status and their sum. For concurrent batches, the sum uses the median status time, not the time to check every worktree.
- **No synthetic cache flushes:** Do not report disk numbers from a noisy host volume; keep the machine quiet across all interleaved rounds.

## Recorded results (`facebook/react`, `d1a08db8453d`, Cleft 0.2.1)

Measured on Apple M5 (10 CPUs, 16 GiB RAM, macOS 27.3 arm64, APFS), Apple Git 2.54.0, published Cleft 0.2.1 (139,384 bytes stripped), 7,312 tracked files, 1 warmup + 10 interleaved rounds (`seed=0`) for single checkouts and 1 warmup + 3 rounds for 8-worker swarm, on a dedicated Spotlight-disabled APFS sparse volume. All single-checkout creation comparisons against `cleft` have two-sided Mann-Whitney `p = 1.083e-05`.

### Single worktree at HEAD (7,312 files)

| Tool | Wall median (s) | IQR (s) | p95 (s) | vs Git | Status (ms) | Add+Status (s) | Index (MiB) | Disk (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `cleft` | 0.182 | 0.032 | 0.209 | 6.05x | 32.2 | 0.215 | 0.58 | 2.92 |
| `git-cow` | 0.358 | 0.024 | 0.377 | 3.08x | 29.4 | 0.390 | 1.13 | 3.46 |
| `cleft --verify=hash` | 0.962 | 0.092 | 1.243 | 1.15x | 31.6 | 0.992 | 0.58 | 2.93 |
| `git-coworktree` | 1.081 | 0.121 | 1.128 | 1.02x | 33.2 | 1.116 | 1.13 | 3.45 |
| `git` | 1.104 | 0.038 | 1.484 | 1.00x | 168.9 | 1.306 | 1.13 | 66.00 |
| `git-twig` | 1.977 | 0.273 | 4.314 | 0.56x | 32.4 | 2.009 | 1.13 | 3.50 |

### Single worktree at HEAD~200 (810 changed paths)

| Tool | Wall median (s) | IQR (s) | p95 (s) | vs Git | Status (ms) | Add+Status (s) | Index (MiB) | Disk (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `cleft` | 0.346 | 0.029 | 0.357 | 3.12x | 100.0 | 0.436 | 0.57 | 20.63 |
| `git-cow` | 0.623 | 0.048 | 0.705 | 1.73x | 94.8 | 0.717 | 1.12 | 21.22 |
| `cleft --verify=hash` | 0.988 | 0.017 | 1.049 | 1.09x | 98.6 | 1.077 | 0.57 | 20.59 |
| `git` | 1.080 | 0.088 | 1.130 | 1.00x | 152.4 | 1.212 | 1.12 | 64.18 |
| `git-coworktree` | 1.195 | 0.058 | 1.255 | 0.90x | 97.2 | 1.288 | 1.12 | 21.56 |
| `git-twig` | 2.047 | 0.056 | 2.134 | 0.53x | 30.1 | 2.077 | 1.12 | 21.69 |

### Concurrent 8-worker swarm at HEAD (3 rounds x 8 workers)

| Tool | Batch median (s) | IQR (s) | p95 (s) | vs Git | Status (ms) | Add+Status (s) | Disk (MiB) | Workers passed |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `cleft` | 1.730 | 0.203 | 1.775 | 15.58x | 29.4 | 1.759 | 23.43 | 24/24 |
| `git-cow` | 3.100 | 2.177 | 6.093 | 8.70x | 25.5 | 3.125 | 27.81 | 24/24 |
| `cleft --verify=hash` | 7.029 | 0.383 | 7.511 | 3.83x | 30.6 | 7.059 | 23.40 | 24/24 |
| `git-coworktree` | 7.306 | 3.481 | 13.059 | 3.69x | 29.3 | 7.335 | 27.71 | 24/24 |
| `git-twig` | 12.872 | 2.239 | 15.168 | 2.09x | 30.7 | 12.903 | 27.80 | 24/24 |
| `git` | 26.954 | 10.093 | 32.980 | 1.00x | 48.6 | 27.017 | 531.31 | 24/24 |

## Historical results (`vercel/next.js`, `f9e8eefcd32d`, Cleft 0.1.0)

Measured on Apple M5 (10 CPUs, 16 GiB RAM, macOS 27.3 arm64, APFS), Apple Git 2.54.0, Cleft 0.1.0 (142,792 bytes stripped), 35,856 tracked files, 1 warmup + 10 interleaved rounds (`seed=0`), disk deltas from 3 runs on a dedicated Spotlight-disabled APFS sparse volume.

### Single worktree at HEAD (35,856 files)

| Tool | Wall median (s) | IQR (s) | p95 (s) | vs Git | Status (ms) | Add+Status (s) | Index (MiB) | Disk (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `cleft` | 0.854 | 0.181 | 1.105 | 5.21x | 754.2 | 1.618 | 3.37 | 16.88 |
| `cleft --verify=hash` | 1.120 | 0.123 | 1.420 | 3.97x | 553.5 | 1.669 | 3.37 | 16.92 |
| `git-cow` | 2.348 | 0.582 | 3.227 | 1.90x | 493.8 | 2.860 | 5.24 | 18.71 |
| `git-coworktree` | 2.968 | 0.677 | 3.941 | 1.50x | 817.2 | 3.812 | 5.24 | 18.74 |
| `git` | 4.452 | 1.457 | 6.232 | 1.00x | 777.2 | 5.184 | 5.24 | 299.50 |
| `git-twig` | 8.429 | 1.425 | 10.328 | 0.53x | 612.3 | 8.985 | 4.63 | 17.96 |

### Single worktree at HEAD~200 (1,679 changed paths)

| Tool | Wall median (s) | IQR (s) | p95 (s) | vs Git | Status (ms) | Add+Status (s) | Index (MiB) | Disk (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `cleft` | 0.878 | 0.107 | 0.942 | 3.94x | 770.9 | 1.640 | 3.31 | 65.95 |
| `cleft --verify=hash` | 1.191 | 0.231 | 1.599 | 2.90x | 714.0 | 1.901 | 3.31 | 65.98 |
| `git-cow` | 2.380 | 0.201 | 2.778 | 1.45x | 568.7 | 2.998 | 5.14 | 68.98 |
| `git-coworktree` | 2.866 | 0.625 | 3.664 | 1.21x | 758.3 | 3.576 | 5.14 | 68.93 |
| `git` | 3.456 | 0.716 | 4.529 | 1.00x | 706.7 | 4.165 | 5.14 | 295.42 |
| `git-twig` | 8.178 | 1.911 | 10.312 | 0.42x | 534.1 | 8.697 | 4.54 | 68.47 |

### Concurrent 8-worker swarm at HEAD (3 rounds x 8 workers)

| Tool | Batch median (s) | All 3 batches (s) | vs Git | Workers passed |
| --- | ---: | --- | ---: | ---: |
| `cleft` | 5.685 | 5.635, 5.685, 5.759 | 2.92x | 24/24 |
| `cleft --verify=hash` | 7.272 | 7.184, 7.272, 7.376 | 2.28x | 24/24 |
| `git-cow` | 10.338 | 9.538, 10.338, 11.427 | 1.61x | 24/24 |
| `git` | 16.611 | 16.042, 16.611, 20.128 | 1.00x | 24/24 |
| `git-coworktree` | 17.509 | 15.835, 17.509, 19.560 | 0.95x | 24/24 |
| `git-twig` | 28.943 | 24.687, 28.943, 31.230 | 0.57x | 24/24 |
