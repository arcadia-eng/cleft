# Compatibility and scope

Source supports macOS and Linux. It needs Git on `PATH`. Native worktree creation also needs a donor and a destination on the same writable filesystem with clone support.

## System and Git versions

The project tests specific configurations. It does not set one minimum OS, kernel or Git version for every command.

| Component | What the source and tests require |
| --- | --- |
| macOS | CI tests arm64 on `macos-15`. The [React run](../benchmarks.md#worktree-setup) used macOS 27.3 arm64. The [size records](macos.md#stripped-binary-sizes) also cover x86_64 builds. |
| Linux | CI runs GCC and Clang on `ubuntu-latest`. The Linux launcher reads `/proc/self/exe` to find `src-sync`. Native checkout needs a mount that accepts `FICLONE`. |
| Git | Use Git 2.48 or later for the full parity tests, including relative worktree paths and reftable repositories. The React run used Apple Git 2.54.0. |
| Source build | Use Make and a C23 compiler. The Makefile tries `-std=c23` first and then `-std=c2x`. |

Linux introduced the generic [FICLONE operation](https://man7.org/linux/man-pages/man2/ioctl_ficlone.2.html) in kernel 4.5. The Linux fetch broker calls [close_range](https://man7.org/linux/man-pages/man2/close_range.2.html), which Linux added in 5.9 and glibc exposed in 2.34. These versions describe individual interfaces. A kernel version alone cannot establish that the filesystem accepts reflinks.

`src list`, `lock`, `unlock`, `move`, `remove` and `repair` pass their arguments to Git. Check the installed Git help for the options you need:

```sh
git --version
git worktree add -h
src doctor --json
```

Source reads SHA-1 and SHA-256 object IDs. Its single-branch fetch path requires file refs and a direct tracking ref. Git handles other ref storage formats. A checkout can use native clones even when a fetch needs Git.

## Filesystem support

| Location | Native checkout | Existing identical files |
| --- | --- | --- |
| macOS APFS | `clonefileat` can clone files and directories. | Source clones a file and renames it over the destination. Stop writers first. |
| Linux XFS with `reflink=1` | `FICLONE` shares file extents. | Source requests `FIDEDUPERANGE`. |
| Linux Btrfs | `FICLONE` shares file extents. | Source requests `FIDEDUPERANGE`. |
| Linux ext4 or XFS without reflinks | Expect `git worktree add`. | Do not count on shared extents. |
| Different devices with no local donor | Git populates the checkout. | Source skips pairs on different devices. |
| Other mounts | Check the clone probe and the add result. | Check `src dedupe --json` before you plan disk savings. |

Run `src doctor --json` on the intended volume. Check `backend` and `fallback_reason` on `src add --json` for the specific destination. Use `--require-cow` to refuse a Git checkout. See the [macOS probe](macos.md#check-apfs-clone-support) and [Linux probe](linux.md#check-a-mount).

Copy-on-write keeps edits private to each file. It does not isolate users. Linked worktrees share objects, branch refs and repository settings. Give untrusted jobs separate accounts and repositories rather than sibling worktrees.

## Local sockets and credentials

Source starts local helpers on demand. Ordinary worktree creation needs neither the fetch broker nor the status daemon. Both helpers use Unix sockets in private directories.

| Helper | Socket directory | Peer check |
| --- | --- | --- |
| Fetch broker | `source-<uid>` under the selected runtime base | The broker checks the connecting client's effective user ID. |
| Status daemon | `/tmp/source-status-<uid>` | The daemon and client each check the other process. |

The broker selects `XDG_RUNTIME_DIR`, then `TMPDIR` if the first value is empty. It uses `/tmp` if neither variable has a value or the selected path is relative or too long. Both helpers request directory mode `0700`. They check ownership and reject group or other access. This mode applies to the enclosing directory.

The peer checks compare the peer UID with `geteuid()`. Linux uses `SO_PEERCRED`. macOS uses `getpeereid`. These checks do not separate agents that run as the same user.

Use a named remote with a credential helper or SSH agent. Keep passwords and tokens out of URLs, command arguments, include files and logs. The HTTP helper receives the remote URL in `argv`. A shell can record arguments before Source sees them. The native HTTP path rejects URLs with `@`, query strings or fragments and delegates them to Git.

The fetch coordinator hashes Git configuration and selected authentication settings into its request keys. It uses those keys for file names under `<common_dir>/source/fetch`. It requests mode `0600` for lock and result files.

The result ledger stores a generation number, timestamps, status, outcome and object ID. It stores no credential values. The broker redirects standard streams to `/dev/null`. Git and external credential helpers control their own diagnostics. Remove private details before you share logs.

For permission errors, [check the socket directories](../troubleshooting.md#check-socket-permissions) without changing access for other users.

## Why Windows stays out of scope

The Makefile selects a Darwin or Linux monitor. The checkout code uses directory descriptors and platform clone operations. The helpers use `fork`, Unix sockets and platform peer checks. The project has no Windows implementation or CI job for these paths.

On Windows, use `git worktree` directly. Source's Git fallback handles unsupported filesystems on supported systems. It does not provide a Windows executable.
