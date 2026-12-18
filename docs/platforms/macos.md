# Cleft on macOS

Put the source checkout and the new worktree on the same writable APFS volume. Two volumes in the same APFS container cannot share files through `clonefileat`.

## Install with Homebrew

```sh
brew tap arcadia-eng/cleft https://github.com/arcadia-eng/cleft.git
brew install arcadia-eng/cleft/cleft
cleft --version
cleft doctor --json
```

Run `doctor` in the repository. Look for `filesystem` set to `apfs` and `cow_supported` set to `true`. The Homebrew formula checks the reported version against `cleft --version`. It accepts either result for clone support because the install location can differ from your worktree volume.

At `8a7a9e8f57db`, `Formula/cleft.rb` pins the 0.2.2 source archive and calls `make install` with the Homebrew prefix. That release predates `cleft-sync`. To use the commands in the source revision, build both binaries in that checkout:

```sh
make -j2
make size
./cleft doctor --json
```

Keep `cleft-sync` beside `cleft` when you move a local build. The helper handles `fetch`, `switch`, `status` and `diff`. The main executable handles `add` without a daemon.

## Check APFS clone support

For `add`, `cleft_cow_probe_fast` in `src/cow_darwin.c` compares device IDs and reads the destination volume capabilities. It accepts `VOL_CAP_INT_CLONE` only if the volume marks the bit valid and sets it. Otherwise Cleft tries the full probe.

`doctor` uses the full probe. It writes 16 KiB to a temporary file and clones it. Clone success sets `cow_supported`. Cleft then asks `F_LOG2PHYS_EXT` for both device offsets. If they match, it sets `extent_shared_verified`. The first result can be true even when the offset check fails.

```sh
cleft add --json --require-cow --no-include -d ../apfs-check HEAD &&
  git -C ../apfs-check status --porcelain
```

Use a fresh destination. Check `backend`, `dir_cloned_subtrees` and `cloned_files` in the add result. A directory clone can supply many files. Do not add the two counts. After a successful checkout, run `cleft remove ../apfs-check`.

## Clone files and read destination metadata

Cleft groups target paths by directory. It can clone an eligible subtree in one call or clone individual files. The `clone_at` function calls `clonefileat` with `CLONE_NOFOLLOW` and `CLONE_NOOWNERCOPY`. It passes directory descriptors for the source and destination.

After a directory clone, Cleft needs metadata for the new index. The source index describes different files, even when both copies share disk blocks.

1. `harvest_dir_entries` calls `bulk_dir_walk` on the destination directory. It reads batches with `getattrlistbulk` into a 64 KiB buffer.
2. `parse_bulk_record` checks the record bounds and returned attributes. These include the name, file type, file ID, permissions and timestamps.
3. `harvest_entry_cb` matches each name and type against the target plan. Cleft checks donor metadata or verifies content when the plan requires it.
4. Cleft records destination stat data for accepted files. It removes extra entries from the clone and writes missing regular files from Git objects.

`--verify=hash` asks Cleft to check content against Git object IDs. For the cost of that check on 7,312 tracked files, see the [React measurements](../benchmarks.md#one-worktree-at-head).

For existing worktrees, `cleft dedupe --apply` can replace an identical file with an APFS clone by rename. Close editors and stop builds first. A writer with an open descriptor can keep writing to the old file after the rename.

## Track changes with FSEvents

The Makefile links `cleft-sync` against CoreServices. In `src/monitor_darwin.c`, `monitor_start` watches the worktree root and the daemon's runtime directory. It requests file events, root change notifications and zero stream latency. A serial dispatch queue processes the callbacks.

Before Cleft answers a monitored request, `monitor_flush` creates and removes a marker in the runtime directory. It flushes the stream and waits up to 500 ms. The callback signals only after it processes the batch that contains the exact marker path.

A changed directory can trigger a new snapshot. A root change, mount change or request to rescan subdirectories invalidates the event history. If the marker never arrives or Cleft loses events, the client uses Git for that request.

## Accelerate SHA-1 collision checks

On arm64 targets with `__ARM_FEATURE_CRYPTO`, `src/hash.c` uses ARMv8 SHA-1 instructions for the SHA-1CD collision checks. `sha1_dc_arm` calls `sha1_rounds_arm` with a trace buffer. The same rounds can compute a plain digest without a trace.

`sha1_dc_check_block` checks the trace for each block. If it detects a collision, `cleft_hash_final` returns `CLEFT_ERR_FORMAT`. The hardware speeds up the rounds. The C code still checks for collisions. SHA-256 uses a separate compression function.

## Fit the Mach-O text segment

The Darwin release build uses link-time optimization, `-dead_strip` and `strip -x`. For arm64 targets, the linker moves the C string section out of `__TEXT`:

```text
-Wl,-rename_section,__TEXT,__cstring,__DATA_CONST,__cstring
```

Mach-O aligns segments to page boundaries. Moving the strings into `__DATA_CONST` leaves room for code before `__TEXT` needs another page. The x86_64 build does not use this flag. Inspect the sections and final byte counts separately:

```sh
otool -l cleft | grep -E 'segname|sectname|filesize'
make size
```

## Stripped binary sizes

Each executable must be smaller than 153,600 bytes. `make size` checks each file separately in the two-binary build. These measurements use different revisions of `arcadia-eng/cleft`.

| Architecture | Revision | `cleft` | `cleft-sync` |
| --- | --- | ---: | ---: |
| arm64 | `8a7a9e8f57db` | 139,848 B | 106,984 B |
| x86_64 | `0d3571399de5`, release `v0.2.2` | 146,552 B | No helper in this release |
| x86_64 | `d6d5389e20ca`, phase 1 | 146,680 B | 45,696 B |

The x86_64 phase 1 measurement predates the status monitor. Do not use it as the size of the helper at `8a7a9e8f57db`.
