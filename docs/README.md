# Arcadia Source documentation

Create Git worktrees that share unchanged disk blocks on macOS and Linux. Give each agent its own files, index and branch. The examples use the standalone command `src`. You can also run `arcadia source`.

## Essentials

* [Getting started](getting-started.md) installs Source and walks through a checkout, fetch, edit and branch switch.
* [Why Source](why-source.md) explains which work Git repeats when several agents use one repository.
* [Architecture](architecture.md) maps the two binaries to the C23 source and shows where Source calls Git.

## Core capabilities

* [Worktrees](worktrees.md) explains how Source selects donor files, checks their contents and registers a checkout.
* [Includes and overlays](include-and-overlays.md) copies selected ignored files into a new or existing worktree.
* [Deduplication and cleanup](dedupe-and-gc.md) shares blocks across existing checkouts and restores work from the attic.
* [Fast fetch](fast-fetch.md) checks a remote branch tip before Git downloads objects.
* [Shared fetches](shared-multi-agent-sync.md) explains when concurrent requests can use one result.
* [Live status and diff](live-status-and-diff.md) tracks edits between commands and limits which paths Git compares.
* [Copy-on-write switch](cow-switch.md) describes how Source replaces files when you change branches.

## Guides and operations

* [Git interoperability](git-interoperability.md) explains which files Git shares and when Git takes over a command.
* [Configuration](configuration.md) covers Git settings, environment variables and command overrides.
* [Hooks and wrappers](hooks-and-wrappers.md) connects tools that create worktrees to Source.
* [Multi-agent workflows](multi-agent-workflows.md) assigns branches, coordinates fetches and retires checkouts.
* [Benchmarks](benchmarks.md) explains how to compare checkout time and disk use on the same revision.
* [Troubleshooting](troubleshooting.md) helps diagnose fallback, locks and missing worktrees.

## Platforms

* [macOS](platforms/macos.md) covers APFS clones and file events.
* [Linux](platforms/linux.md) covers XFS and Btrfs reflinks and file watches.
* [Compatibility and scope](platforms/compatibility-and-scope.md) lists filesystem and repository requirements.

## Reference

* [Worktree commands](reference/cli-worktrees.md) lists checkout options and output fields.
* [Sync and storage commands](reference/cli-sync-and-storage.md) describes fetch, status, diff, switch and cleanup options.
* [C23 core API](reference/c23-core-api.md) covers common types, buffers and hashing.
* [C23 Git and copy-on-write API](reference/c23-git-and-cow-api.md) covers objects, refs, indexes, trees and file clones.
* [C23 command and sync API](reference/c23-commands-and-sync-api.md) maps command entry points to their inputs and results.
* [Text index for agents](llms.txt) lists the documentation in plain text.
