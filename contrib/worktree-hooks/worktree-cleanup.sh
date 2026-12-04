#!/bin/sh
set -eu

exec git worktree prune "$@"
