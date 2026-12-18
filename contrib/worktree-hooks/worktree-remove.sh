#!/bin/sh
set -eu

path=$(jq -er '.worktree_path | strings | select(startswith("/") and (test("[\r\n]") | not))')
parent=${path%/*}
repo=${parent%/*}
name=${path##*/}
LC_ALL=C
export LC_ALL
case $name in
    [!A-Za-z0-9]*|*[!A-Za-z0-9._-]*|'') exit 1 ;;
esac
if [ "${parent##*/}" != .source-worktrees ] ||
    [ -L "$parent" ] || [ -L "$path" ] ||
    [ "$(CDPATH= cd -- "$repo" && pwd -P)" != "$repo" ]; then
    printf '%s\n' "Not a managed worktree path: $path" >&2
    exit 1
fi
if [ ! -e "$path" ]; then
    exit 0
fi
exec git -C "$repo" worktree remove -- "$path"
