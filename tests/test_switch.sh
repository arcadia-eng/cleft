#!/usr/bin/env bash
set -eu
if [ "$(uname -s)" = Linux ]; then
    export ASAN_OPTIONS="${ASAN_OPTIONS:+$ASAN_OPTIONS:}detect_leaks=1"
    export LSAN_OPTIONS="${LSAN_OPTIONS:+$LSAN_OPTIONS:}exitcode=23"
fi
bin="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
export GIT_AUTHOR_NAME=Test GIT_AUTHOR_EMAIL=test@example.org
export GIT_COMMITTER_NAME=Test GIT_COMMITTER_EMAIL=test@example.org
git init -qb main "$tmp/repo"
cd "$tmp/repo"
mkdir old
echo old >old/delete
echo base >edit
echo keep >keep
echo changed >donor
echo stage >stage
echo file >type
echo mode >mode
git add .
git commit -qm base
git switch -qc topic
mkdir new
echo added >new/add
echo changed >edit
rm old/delete type
ln -s edit type
chmod +x mode
git add -A
git commit -qm target
git ls-files -s >../expected
git switch -q main
test "$("$bin" -C "$PWD" switch --json topic)" = '{"branch":"topic"}'
test "$(git symbolic-ref HEAD)" = refs/heads/topic
test "$(git reflog -1 --format=%gs)" = 'checkout: moving from main to topic'
git ls-files -s | diff ../expected -
test ! -e old
test -x mode
test "$(readlink type)" = edit
test "$(cat new/add)" = added
test "$(cat edit)" = changed
test -z "$(git status --porcelain)"
git fsck --full --strict
git switch -qc batch
mkdir batch
for i in {1..100}; do echo "base$i" >"batch/$i"; done
touch -t 202001010000 keep
git add batch keep
git commit -qm batch
git switch -qc edited
for i in {1..100}; do echo "edit$i" >"batch/$i"; done
git commit -qam edited
git switch -q batch
git update-index --index-version=4
echo mine >batch/93
if "$bin" switch -q edited 2>/dev/null; then exit 1; fi
test "$(cat batch/93)" = mine
test "$(cat batch/1)" = base1
test "$(git symbolic-ref HEAD)" = refs/heads/batch
git restore batch/93
git config core.trustctime false
echo mine >keep
touch -t 202001010000 keep
touch -r keep .git/index
test "$("$bin" switch --json edited)" = '{"branch":"edited"}'
test "$(git status --porcelain)" = ' M keep'
test "$(cat keep)" = mine
git diff --cached --exit-code HEAD
git fsck --full --strict
git restore keep
git config --unset core.trustctime
git switch -q main
(cd old && "$bin" switch -q topic)
test -d old
test ! -e old/delete
mkdir hooks
printf '#!/bin/sh\ntouch hook-ran\n' >hooks/post-checkout
chmod +x hooks/post-checkout
echo '[core] hooksPath = hooks' >>.git/config
"$bin" switch -q main
test -f hook-ran
git config --unset core.hooksPath
echo '[core] sparseCheckout = true' >>.git/config
echo '/edit' >.git/info/sparse-checkout
"$bin" switch -q topic
test ! -e new/add
git sparse-checkout disable
echo local >keep
echo staged >stage
git add stage
echo extra >loose
git status --porcelain >../dirty
"$bin" switch -q main
git status --porcelain | diff ../dirty -
test "$(cat keep)" = local
test "$(git show :stage)" = staged
test "$(cat loose)" = extra
refused() {
    rc=0
    "$bin" switch topic 2>/dev/null || rc=$?
    test "$rc" = "$1"
    test "$(git symbolic-ref HEAD)" = refs/heads/main
    test ! -e .git/index.lock
    test -f old/delete
}
echo mine >edit
refused 1
test "$(cat edit)" = mine
git add edit
refused 1
test "$(git show :edit)" = mine
git restore --source=HEAD --staged --worktree edit
mkdir new
echo mine >new/add
refused 1
test "$(cat new/add)" = mine
rm new/add
git worktree add -q ../holder topic
refused 128
git init -qb main "$tmp/attrs"
cd "$tmp/attrs"
unset GIT_COMMITTER_NAME GIT_COMMITTER_EMAIL GIT_COMMITTER_DATE
git config user.name 'Switch Test'
git config user.email switch@example.org
mkdir sub other
echo '* merge=union' >sub/.gitattributes
echo '* export-ignore' >other/.gitattributes
echo base >sub/file
git add .
git commit -qm base
git switch -qc topic
echo topic >sub/file
git commit -qam topic
PATH=/nonexistent "$bin" switch -q main
test "$(cat sub/file)" = base
test "$(git reflog -1 --format='%gn <%ge> %gs')" = 'Switch Test <switch@example.org> checkout: moving from topic to main'
echo 'file eol=crlf' >sub/.gitattributes
git add sub/.gitattributes
"$bin" switch -q topic
printf 'topic\r\n' | cmp - sub/file
echo "Switch walls passed"
