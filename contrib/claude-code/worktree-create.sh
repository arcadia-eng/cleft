#!/bin/sh
set -eu

request=$(cat)
name=$(printf '%s\n' "$request" | jq -er '.name | strings | select(test("^[A-Za-z0-9][A-Za-z0-9._-]*\\z"))')
cwd=$(printf '%s\n' "$request" | jq -er '.cwd | strings | select(startswith("/") and (test("[\r\n]") | not))')
repo=$(git -C "$cwd" rev-parse --show-toplevel)
repo=$(CDPATH= cd -- "$repo" && pwd -P)
parent=$repo/.cleft-worktrees
if [ -L "$parent" ]; then
    printf '%s\n' "Refusing symlinked worktree directory: $parent" >&2
    exit 1
fi
mkdir -p "$parent"
path=$parent/$name
if [ -e "$path" ] || [ -L "$path" ]; then
    printf '%s\n' "Worktree path already exists: $path" >&2
    exit 1
fi

cd -- "$repo"
cleft add --detach -- "$path" HEAD >&2
printf '%s\n' "$path"
