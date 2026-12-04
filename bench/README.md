# Worktree benchmarks

Run on a quiet, dedicated APFS volume on macOS, or an XFS filesystem with
reflinks enabled on Linux. Check XFS with *xfs_info* on the mount point and
look for *reflink=1*. Btrfs also supports reflinks. Put the scratch directory
on the benchmark volume, including when the binaries live elsewhere. The
runner checks that the source checkout, Git metadata and new worktrees are
on the same filesystem and runs cleft's CoW probe there. APFS volumes can
share space with other volumes in the same container. Keep those quiet too.

Benchmark a clean local clone with the same source HEAD and Git settings on
both hosts. Record the source revision, the binary commits, the Git version,
and the volume format and mount options alongside each report. Disable
worktree hooks, keep Git wrappers out of PATH, and use the same settings
for filters, index format and submodules. For --in-place, use a dedicated clean
checkout without ignored build files or other worktrees. Some competitors
reuse files from other worktrees or carry ignored files into the new one.
By default the runner clones the input and starts with no other worktrees.

    python3 bench/bench.py --cleft ./cleft --repo /path/to/clean/repo \
      --scratch /path/on/benchmark-volume --revs HEAD,HEAD~200 --runs 10 \
      --cleft-hash --auto-competitors --swarm 8 \
      --markdown-out bench-results.md --json-out bench-results.json

For a detached worktree at the Linux v6.12 tag, use --revs HEAD,v6.12, or set
the source checkout to v6.12 before invoking the runner if the two
worktrees should start at the same commit.

## Competitor binaries

Build from the pinned checkouts below. Run the same commands natively on
macOS arm64 or Linux x86_64. Go selects the host architecture. For Twig,
use the native Rust toolchain and a system linker. Twig also needs Git
2.40 or later. These commands create binaries in each checkout. Supply
their paths with the corresponding flag, or put the binaries on PATH and
use --auto-competitors.

| Flag | Project and inspected commit | Native build from checkout | Command from source worktree |
| --- | --- | --- | --- |
| --git-coworktree | [dwisiswant0/git-coworktree at 4f5e181](https://github.com/dwisiswant0/git-coworktree/tree/4f5e181061b3fc560f4df61ce510dbbea0a1c417) | Go 1.27.4+: `go build -o git-coworktree .` | `git-coworktree add --detach PATH REV` |
| --git-twig | [leostera/git-twig at 379bfd2](https://github.com/leostera/git-twig/tree/379bfd23e08285eb70bb13d6d1dcb478099c3b83) | Rust 1.95+: `cargo build --release --locked -p git-twig`. Binary: target/release/git-twig | `git-twig new --detach PATH REV` |
| --git-cow | [Roasbeef/git-cow at 800ed76](https://github.com/Roasbeef/git-cow/tree/800ed765949473044dc4c482456e9f6713fc7b50) | Go 1.26+: `go build -o git-cow ./cmd/git-cow` | `git-cow add --detach PATH REV` |

The git-cow flag expects Roasbeef's binary. [Onni Monni's git-cow](https://github.com/onnimonni/git-cow/tree/0fe8f584675a27d55853d41dfdc34cf0392ac990)
uses a Git wrapper. Its equivalent is git worktree add --detach PATH REV
with that wrapper ahead of Git on PATH. The git-cow binary by itself
populates an already registered worktree. Do not put this wrapper on
PATH during the comparison because it would change the Git baseline.
Other projects also publish binaries named git-cow. Pass an explicit
path if PATH is ambiguous.

## What the runner measures

- **Schedule:** One warmup per tool and scenario, then ten timed rounds
  by default. A seeded shuffle sets the starting order for each
  scenario. Each subsequent round rotates that order by one position.
  Every invocation gets a fresh destination. The source stays at its
  original HEAD. Cleanup removes only the destinations created for
  that invocation. The runner does not flush the page cache.
- **Wall time:** Elapsed monotonic time through the creation command,
  including process startup and completion. Sync, status, verification
  and removal are outside that timer. The table shows median, IQR and
  p95. IQR and p95 use linear interpolation of ordered samples.
- **Disk:** Sync, read statvfs on the destination's filesystem, create
  the worktree, then sync and read statvfs again before status.
  Used bytes are (f_blocks minus f_bfree) times f_frsize. The signed
  after-minus-before delta in MiB includes newly allocated checkout
  data and filesystem and Git metadata, without charging shared
  extents as new file data. This measures the filesystem's accounting
  rather than summing files with du or st_blocks. The filesystem can
  account for metadata, compression, reservations and delayed frees
  differently. In particular, Btrfs space counters depend on its
  allocation profile. Background activity can affect the delta. A
  negative sample is kept, not rounded to zero. Use a dedicated volume.
- **First status and index:** Time the first external git status
  --porcelain after creation and the disk sample. Check that the
  worktree is clean, linked and detached at the requested commit.
  Report the logical size of Git's index file after that status.
- **Swarm:** One scenario per worker count, at the first requested
  revision. Each sample starts that many creation commands against
  the same source at once. Wall time is from releasing the workers to
  the last completion. Disk delta is for the whole batch. The runner
  times the first status in each worktree serially after creation.
  The sample's status and index values are medians across the workers.
  JSON also contains the individual worker timings and index sizes.
- **Significance:** Compare cleft's creation times with each other
  tool's using a two-sided Mann-Whitney U test. At up to 30 pooled
  samples the test enumerates the rank-sum distribution by counting
  permutations, retaining tied ranks. Larger samples use a tie- and
  continuity-corrected normal approximation. The p-values are per
  comparison, without a multiple-testing adjustment. They do not
  control for correlations between rounds. Check the median for the
  direction of the difference. With three runs per tool, even perfect
  separation gives p = 0.1, so a smoke run cannot establish p < 0.01.

JSON retains every sample, the warmups, resolved commit IDs and the
round order. The Markdown table also goes to stdout. CoW support in the
report describes the volume probe, not the path each tool took. Some
tools fall back to Git for unsupported workloads even on a CoW volume.
Do not use smoke results from ext4 as evidence of reflink performance.

## Published reference results

[git-coworktree's README](https://github.com/dwisiswant0/git-coworktree/blob/4f5e181061b3fc560f4df61ce510dbbea0a1c417/README.md#disk-and-time)
compares native Git with git-coworktree. It reports warm-cache creation
medians over ten runs after a warmup. Its disk column comes from free
space lost over two measurements per case. The hosts were an Apple M5
Pro with APFS and a four-vCPU Linux runner with loop-mounted XFS
formatted with reflink=1.

| Workload | APFS wall s, Git to competitor | APFS disk MiB | XFS wall s, Git to competitor | XFS disk MiB |
| --- | ---: | ---: | ---: | ---: |
| next.js, same commit | 4.57 to 3.15 | 298 to 21-22 | 1.05 to 1.24 | 304 to 34 |
| next.js, HEAD~200 | 4.56 to 3.65 | 297-298 to 71-72 | 1.00 to 1.21 | 304 to 83 |
| rust, same commit | 6.90 to 3.57 | 459 to 31-33 | 1.63 to 1.87 | 466 to 48 |
| rust, HEAD~200 | 6.73 to 7.29 | 449 to 149-150 | 1.62 to 2.27 | 456 to 162 |
| Linux v6.12, same commit | 10.59 to 4.73 | 1,655-1,656 to 39 | 4.96 to 3.00 | 1,667 to 63 |

[Twig's reference data](https://github.com/leostera/git-twig/blob/379bfd23e08285eb70bb13d6d1dcb478099c3b83/bench/results/readme-details.md)
uses three paired rounds and fresh filesystem images for allocation.
For its Linux kernel fixture with 97,371 tracked paths, it reports Git
to Twig time through first status of 13.32 to 42.34 s on APFS and
10.92 to 15.60 s on XFS. Disk growth is 1.8 GiB to 43.4 MiB on APFS
and 1.8 GiB to 70.6 MiB on XFS. This is a different fixture and endpoint
from the git-coworktree Linux v6.12 row.

No matching figures were found in the inspected Roasbeef/git-cow docs.
[Onni Monni's README](https://github.com/onnimonni/git-cow/blob/0fe8f584675a27d55853d41dfdc34cf0392ac990/README.md#languages)
reports 2.3 to 1.2 s for a small Cargo project and 4.8 s / 495 MB to
1.2 s / 7 MB for an npm fixture with Next dependencies on APFS. Those
measure setup and build or install as well as worktree creation, not the
rust or next.js repository checkout benchmarks.

## Verified APFS results (vercel/next.js)

Measured on an Apple M5 (10 CPUs, 16 GiB RAM), macOS 27.3 arm64, APFS, with Apple Git 2.54.0 and Cleft 0.1.0 (142,792 bytes stripped). Source repository: `vercel/next.js` at `f9e8eefcd32d2eb40bc377a0bd35ca8899c66761` (35,856 tracked paths) and `HEAD~200` at `254c50c3fd10e377ef315fe89cb6c4b3964fd985` (1,679 changed paths, 962 non-deleted changed files totaling 47.87 MiB logical).

Single-worktree wall times, first `git status`, `Add+Status`, and index sizes are 10 interleaved round-robin runs (`seed=0`, 1 warmup excluded) on the native APFS SSD. Physical disk deltas are 3-round medians measured on a dedicated Spotlight-disabled 4 GiB APFS sparse volume (`hdiutil`) so unrelated macOS background writes do not skew `statvfs`. Two-sided Mann-Whitney U p-values compare creation wall time against `cleft`.

### Revision HEAD (f9e8eefcd32d, 10 runs)

| Tool | Wall median (s) | IQR (s) | p95 (s) | Speedup vs Git | p vs cleft | Status (ms) | Add+Status (s) | Index (MiB) | Isolated Disk (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| git | 4.4519 | 1.4568 | 6.2319 | 1.00x | 1.083e-05 | 777.189 | 5.1835 | 5.2432 | 299.50 |
| cleft | 0.8541 | 0.1809 | 1.1052 | 5.21x | - | 754.175 | 1.6182 | 3.3655 | 16.88 |
| cleft-hash | 1.1203 | 0.1232 | 1.4195 | 3.97x | 0.0007253 | 553.544 | 1.6694 | 3.3655 | 16.92 |
| git-coworktree | 2.9682 | 0.6773 | 3.9405 | 1.50x | 1.083e-05 | 817.155 | 3.8116 | 5.2432 | 18.74 |
| git-twig | 8.4285 | 1.4245 | 10.3280 | 0.53x | 1.083e-05 | 612.303 | 8.9852 | 4.6342 | 17.96 |
| git-cow | 2.3482 | 0.5816 | 3.2266 | 1.90x | 1.083e-05 | 493.757 | 2.8595 | 5.2432 | 18.71 |

### Revision HEAD~200 (254c50c3fd10, 10 runs)

| Tool | Wall median (s) | IQR (s) | p95 (s) | Speedup vs Git | p vs cleft | Status (ms) | Add+Status (s) | Index (MiB) | Isolated Disk (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| git | 3.4564 | 0.7161 | 4.5294 | 1.00x | 1.083e-05 | 706.688 | 4.1645 | 5.1440 | 295.42 |
| cleft | 0.8781 | 0.1074 | 0.9421 | 3.94x | - | 770.893 | 1.6396 | 3.3122 | 65.95 |
| cleft-hash | 1.1908 | 0.2307 | 1.5994 | 2.90x | 1.083e-05 | 714.029 | 1.9011 | 3.3122 | 65.98 |
| git-coworktree | 2.8657 | 0.6246 | 3.6636 | 1.21x | 1.083e-05 | 758.290 | 3.5758 | 5.1440 | 68.93 |
| git-twig | 8.1781 | 1.9107 | 10.3123 | 0.42x | 1.083e-05 | 534.113 | 8.6969 | 4.5432 | 68.47 |
| git-cow | 2.3798 | 0.2014 | 2.7784 | 1.45x | 1.083e-05 | 568.665 | 2.9984 | 5.1440 | 68.98 |

### Swarm of 8 concurrent workers at HEAD (3 rounds x 8 workers)

| Tool | Batch median (s) | All 3 batches (s) | Speedup vs Git | Workers passed |
| --- | ---: | --- | ---: | ---: |
| cleft | 5.685 | 5.635, 5.685, 5.759 | 2.92x | 24/24 |
| cleft-hash | 7.272 | 7.184, 7.272, 7.376 | 2.28x | 24/24 |
| git-cow | 10.338 | 9.538, 10.338, 11.427 | 1.61x | 24/24 |
| git | 16.611 | 16.042, 16.611, 20.128 | 1.00x | 24/24 |
| git-coworktree | 17.509 | 15.835, 17.509, 19.560 | 0.95x | 24/24 |
| git-twig | 28.943 | 24.687, 28.943, 31.230 | 0.57x | 24/24 |

Notes on fairness:

- `cleft` (`--verify=stat`) and `cleft-hash` (`--verify=hash`) are both reported so metadata-verified tools (`git-cow`, `git-coworktree`) and content-hashed tools (`git-twig`) each have a direct apples-to-apples comparison.
- `git-cow add` runs `git status` and `git clean -ffd` before returning, warming directory blocks for the subsequent `git status` at the cost of roughly 0.5 s during creation. Passing `--untracked` to `git-cow` skips `git clean -ffd` and raises its first `git status` into the same range as `cleft` while still remaining slower end to end.
- On `HEAD~200`, `cleft` finishes in under 1 second, so newly materialized files land in the same integer second as the newly written index; Git's racy-git check therefore rehashes those files during the first `git status` (the same behavior stock `git worktree add` shows). `Add+Status` captures the full end-to-end cost through a clean `git status`.
- Under heavier contention or colliding worktree basenames, tools that delegate registration to `git worktree add` can fail on Git's `.git/worktrees/<name>/commondir` race; `bench/bench.py` records swarm pass counts per tool so failures do not abort the run.
