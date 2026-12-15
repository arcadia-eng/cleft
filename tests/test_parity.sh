#!/usr/bin/env bash
set -euo pipefail

CLEFT_BIN="${1:-./cleft}"
CLEFT_BIN="$(cd "$(dirname "$CLEFT_BIN")" && pwd)/$(basename "$CLEFT_BIN")"
SCRIPT_REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

TMP_BASE="${TMPDIR:-/tmp}"
TMP_BASE="${TMP_BASE%/}"
TMP_ROOT="$(mktemp -d "$TMP_BASE/cleft-parity-XXXXXX")"
trap 'rm -rf "$TMP_ROOT"' EXIT

PASSED=0
FAILED=0
SKIPPED=0

pass() {
    PASSED=$((PASSED + 1))
    printf "  PASS: %s\n" "$1"
}

skip() {
    SKIPPED=$((SKIPPED + 1))
    printf "  SKIP: %s\n" "$1"
}

skip_git() {
    if [ "${CLEFT_STRICT_GIT:-0}" = "1" ]; then
        fail "$1 (CLEFT_STRICT_GIT=1)"
    fi
    skip "$1"
}

fail() {
    FAILED=$((FAILED + 1))
    printf "  FAIL: %s\n" "$1" >&2
    exit 1
}

assert_eq() {
    if [ "$1" != "$2" ]; then
        fail "$3 (got '$1', want '$2')"
    fi
}

assert_clean_worktree() {
    local wt="$1"
    local label="$2"
    local st
    st="$(git -C "$wt" status --porcelain)"
    if [ -n "$st" ]; then
        printf "Unexpected git status in %s:\n%s\n" "$wt" "$st" >&2
        fail "$label: dirty git status"
    fi
    local diff_out
    diff_out="$(git -C "$wt" diff)"
    if [ -n "$diff_out" ]; then
        fail "$label: non-empty git diff"
    fi
    git -C "$wt" fsck --no-progress >/dev/null 2>&1 || fail "$label: git fsck failed"
}

assert_trees_equal() {
    local wt_a="$1"
    local wt_b="$2"
    local label="$3"
    python3 - "$wt_a" "$wt_b" "$label" <<'PY'
import os, sys, stat
a, b, label = sys.argv[1], sys.argv[2], sys.argv[3]
def snap(root):
    out = {}
    for cur, dirs, files in os.walk(root):
        dirs[:] = sorted([d for d in dirs if d != '.git'])
        rel_dir = os.path.relpath(cur, root)
        for d in dirs:
            p = os.path.join(cur, d)
            rel = d if rel_dir == '.' else os.path.join(rel_dir, d)
            st = os.lstat(p)
            if stat.S_ISLNK(st.st_mode):
                out[rel] = ('lnk', os.readlink(p))
            else:
                out[rel] = ('dir',)
        for f in sorted(files):
            if rel_dir == '.' and f == '.git':
                continue
            p = os.path.join(cur, f)
            rel = f if rel_dir == '.' else os.path.join(rel_dir, f)
            st = os.lstat(p)
            if stat.S_ISLNK(st.st_mode):
                out[rel] = ('lnk', os.readlink(p))
            else:
                with open(p, 'rb') as fp:
                    data = fp.read()
                out[rel] = ('reg', bool(st.st_mode & 0o100), data)
    return out
sa, sb = snap(a), snap(b)
if sa != sb:
    ka, kb = set(sa.keys()), set(sb.keys())
    if ka != kb:
        print(f"{label}: path mismatch only_a={sorted(ka-kb)[:10]} only_b={sorted(kb-ka)[:10]}", file=sys.stderr)
    for k in sorted(ka & kb):
        if sa[k] != sb[k]:
            print(f"{label}: entry mismatch at {k}: {sa[k][0]} vs {sb[k][0]}", file=sys.stderr)
            break
    sys.exit(1)
PY
}

DOCTOR_JSON="$(cd "$TMP_ROOT" && "$CLEFT_BIN" doctor --json)"
COW_SUPPORTED="$(python3 -c 'import json,sys; print("1" if json.loads(sys.argv[1])["cow_supported"] else "0")' "$DOCTOR_JSON")"
FS_TYPE="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["filesystem"])' "$DOCTOR_JSON")"
printf "Running cleft parity suite on filesystem=%s cow_supported=%s\n" "$FS_TYPE" "$COW_SUPPORTED"

if [ "$COW_SUPPORTED" = "0" ]; then
    export CLEFT_ALLOW_COPY_FALLBACK=1
fi

export GIT_AUTHOR_NAME="Test Author"
export GIT_AUTHOR_EMAIL="test@example.invalid"
export GIT_COMMITTER_NAME="Test Author"
export GIT_COMMITTER_EMAIL="test@example.invalid"

REPO="$TMP_ROOT/repo"
mkdir -p "$REPO"
git -C "$REPO" init -b main -q

mkdir -p "$REPO/src/core" "$REPO/docs/guides" "$REPO/scripts" "$REPO/deep/a/b/c"
printf "hello world\n" > "$REPO/README.md"
printf "int main(void) { return 0; }\n" > "$REPO/src/core/main.c"
printf "guide v1\n" > "$REPO/docs/guides/intro.md"
printf "#!/bin/sh\necho ok\n" > "$REPO/scripts/run.sh"
chmod +x "$REPO/scripts/run.sh"
: > "$REPO/empty.txt"
ln -s "src/core/main.c" "$REPO/main_link.c"
printf "duplicate payload for oid dedup\n" > "$REPO/deep/a/b/c/dup1.txt"
printf "duplicate payload for oid dedup\n" > "$REPO/deep/a/b/c/dup2.txt"
printf "rename me payload 1234567890\n" > "$REPO/old_name.txt"
git -C "$REPO" add -A
git -C "$REPO" commit -q -m "commit 1"

printf "guide v2 changed\n" > "$REPO/docs/guides/intro.md"
printf "unique delta blob payload alpha\n" > "$REPO/delta_dup_a.txt"
printf "unique delta blob payload alpha\n" > "$REPO/delta_dup_b.txt"
git -C "$REPO" mv old_name.txt renamed_name.txt
git -C "$REPO" add -A
git -C "$REPO" commit -q -m "commit 2"

rm -f "$REPO/delta_dup_a.txt" "$REPO/delta_dup_b.txt"
printf "final main v3\n" > "$REPO/src/core/main.c"
printf "added in c3\n" > "$REPO/c3.txt"
printf "node_modules/\n" > "$REPO/.gitignore"
git -C "$REPO" add -A
git -C "$REPO" commit -q -m "commit 3"

OFFLINE="$TMP_ROOT/offline"
git -C "$REPO" worktree add -q --detach "$OFFLINE" HEAD
printf 'staged only\n' > "$OFFLINE/README.md"
git -C "$OFFLINE" add README.md
printf 'unstaged\n' > "$OFFLINE/README.md"
mv "$OFFLINE" "$TMP_ROOT/unmounted"
python3 -B "$SCRIPT_REPO_DIR/bench/bench.py" --repo "$REPO" --in-place --scratch "$TMP_ROOT" --cleft "$CLEFT_BIN" --runs 1 >/dev/null
mv "$TMP_ROOT/unmounted" "$OFFLINE"
assert_eq "$(git -C "$OFFLINE" show :README.md)" "staged only" "offline worktree index"
assert_eq "$(cat "$OFFLINE/README.md")" "unstaged" "offline working file"
FAIL_CREATOR="$TMP_ROOT/fail-creator.sh"
cat > "$FAIL_CREATOR" <<'SH'
#!/bin/sh
set -eu
dest=""
rev=""
for arg in "$@"; do
  case "$arg" in
    add|-q|--detach) ;;
    *)
      if [ -z "$dest" ]; then dest="$arg"; else rev="$arg"; fi
      ;;
  esac
done
git worktree add -q --detach "$dest" "$rev"
rm -f "$dest/.git"
exit 1
SH
chmod +x "$FAIL_CREATOR"
BEFORE_WT="$(git -C "$REPO" worktree list --porcelain)"
mv "$OFFLINE" "$TMP_ROOT/unmounted"
if python3 -B "$SCRIPT_REPO_DIR/bench/bench.py" --repo "$REPO" --in-place --scratch "$TMP_ROOT" --cleft "$FAIL_CREATOR" --runs 1 >/dev/null 2>&1; then
  fail "in-place benchmark should fail when creator exits nonzero"
fi
mv "$TMP_ROOT/unmounted" "$OFFLINE"
AFTER_WT="$(git -C "$REPO" worktree list --porcelain)"
assert_eq "$AFTER_WT" "$BEFORE_WT" "worktree registrations after failed creator"
assert_eq "$(git -C "$OFFLINE" show :README.md)" "staged only" "offline worktree index after failed creator"
assert_eq "$(cat "$OFFLINE/README.md")" "unstaged" "offline working file after failed creator"
git -C "$REPO" worktree remove --force "$OFFLINE"
pass "in-place benchmark preserves offline worktree and cleans interrupted creator"

git -C "$REPO" gc --quiet
git -C "$REPO" multi-pack-index write

sleep 1
touch "$REPO/.git/index"

(cd "$REPO" && "$CLEFT_BIN" add -q "$TMP_ROOT/wt_head")
assert_clean_worktree "$TMP_ROOT/wt_head" "HEAD default"
assert_eq "$(git -C "$TMP_ROOT/wt_head" rev-parse --abbrev-ref HEAD)" "wt_head" "HEAD default branch name"
assert_eq "$(git -C "$TMP_ROOT/wt_head" update-index --show-index-version)" "4" "default index v4"
assert_eq "$(git -C "$TMP_ROOT/wt_head" write-tree)" "$(git -C "$REPO" rev-parse HEAD^{tree})" "HEAD write-tree"
git -C "$REPO" worktree add -q -b ref_head "$TMP_ROOT/ref_head"
assert_trees_equal "$TMP_ROOT/wt_head" "$TMP_ROOT/ref_head" "HEAD tree equality"
pass "01 HEAD default checkout, Index v4, TREE cache-tree, exact parity"

JSON_PREV="$(cd "$REPO" && "$CLEFT_BIN" add --json -d "$TMP_ROOT/wt_prev" HEAD~1)"
python3 - "$JSON_PREV" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True
assert d["backend"] == "cleft", d
assert d["detached"] is True
assert d["dedup_cloned_files"] >= 1, d
PY
assert_clean_worktree "$TMP_ROOT/wt_prev" "HEAD~1"
git -C "$REPO" worktree add -q --detach "$TMP_ROOT/ref_prev" HEAD~1
assert_trees_equal "$TMP_ROOT/wt_prev" "$TMP_ROOT/ref_prev" "HEAD~1 tree equality"
pass "02 HEAD~1 cross-commit tree diff + intra-worktree delta dedup + JSON"

JSON_PREV2="$(cd "$REPO" && "$CLEFT_BIN" add --json -b feat-prev2 "$TMP_ROOT/wt_prev2" HEAD~2)"
python3 - "$JSON_PREV2" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True
assert d["backend"] == "cleft"
assert d["branch"] == "feat-prev2"
assert d["oid_donor_matches"] >= 1, d
PY
assert_clean_worktree "$TMP_ROOT/wt_prev2" "HEAD~2 rename OID match"
assert_eq "$(cat "$TMP_ROOT/wt_prev2/old_name.txt")" "rename me payload 1234567890" "renamed blob content"
pass "03 HEAD~2 -b branch + content-addressed OID donor match on renamed file"

if (cd "$REPO" && "$CLEFT_BIN" add -b feat-prev2 "$TMP_ROOT/wt_dup_branch" HEAD 2>/dev/null); then
    fail "04 duplicate -b should fail"
fi
pass "04 -b refuses existing branch"

(cd "$REPO" && "$CLEFT_BIN" add -q -B feat-reset "$TMP_ROOT/wt_reset1" HEAD~2)
git -C "$REPO" worktree remove --force "$TMP_ROOT/wt_reset1"
(cd "$REPO" && "$CLEFT_BIN" add -q -B feat-reset "$TMP_ROOT/wt_reset2" HEAD)
assert_eq "$(git -C "$TMP_ROOT/wt_reset2" rev-parse HEAD)" "$(git -C "$REPO" rev-parse HEAD)" "-B reset target"
assert_clean_worktree "$TMP_ROOT/wt_reset2" "-B reset"
pass "05 -B force-resets existing branch"

if (cd "$REPO" && "$CLEFT_BIN" add "$TMP_ROOT/wt_main_fail" main 2>/dev/null); then
    fail "06 checking out already-used branch without -f should fail"
fi
(cd "$REPO" && "$CLEFT_BIN" add -q -f "$TMP_ROOT/wt_main_force" main)
assert_clean_worktree "$TMP_ROOT/wt_main_force" "-f checked-out branch"
pass "06 checked-out branch guard and -f override"

printf "DIRTY UNCOMMITTED SECRET\n" > "$REPO/README.md"
printf "untracked leak test\n" > "$REPO/untracked.tmp"
mkdir -p "$REPO/node_modules/pkg"
printf "module.exports = 42;\n" > "$REPO/node_modules/pkg/index.js"
printf "node_modules/\n" > "$REPO/.gitignore"
printf "staged edit\n" > "$REPO/c3.txt"
git -C "$REPO" add c3.txt
(cd "$REPO" && "$CLEFT_BIN" add -q -d "$TMP_ROOT/wt_dirty_iso" HEAD)
assert_clean_worktree "$TMP_ROOT/wt_dirty_iso" "dirty isolation"
assert_eq "$(cat "$TMP_ROOT/wt_dirty_iso/README.md")" "hello world" "dirty tracked file did not leak"
assert_eq "$(cat "$TMP_ROOT/wt_dirty_iso/c3.txt")" "added in c3" "staged edit did not leak"
[ ! -e "$TMP_ROOT/wt_dirty_iso/untracked.tmp" ] || fail "untracked file leaked"
[ ! -e "$TMP_ROOT/wt_dirty_iso/node_modules" ] || fail "ignored dir leaked without --include"
git -C "$REPO" reset -q HEAD c3.txt
git -C "$REPO" checkout -q -- README.md c3.txt
rm -f "$REPO/untracked.tmp"
pass "07 dirty tracked, staged, untracked, and ignored donor isolation"

touch -r "$REPO/.git/index" "$REPO/README.md"
(cd "$REPO" && "$CLEFT_BIN" add -q -d "$TMP_ROOT/wt_racy" HEAD)
assert_clean_worktree "$TMP_ROOT/wt_racy" "racy-clean file"
assert_eq "$(cat "$TMP_ROOT/wt_racy/README.md")" "hello world" "racy-clean content"
pass "08 racy-git entry (mtime == index_mtime) handled fail-closed"

[ -L "$TMP_ROOT/wt_head/main_link.c" ] || fail "symlink missing"
assert_eq "$(readlink "$TMP_ROOT/wt_head/main_link.c")" "src/core/main.c" "symlink target"
[ -x "$TMP_ROOT/wt_head/scripts/run.sh" ] || fail "executable bit lost"
[ -f "$TMP_ROOT/wt_head/empty.txt" ] && [ ! -s "$TMP_ROOT/wt_head/empty.txt" ] || fail "0-byte file mismatch"
pass "09 symlinks, executable mode bits, and 0-byte files"

(cd "$REPO" && "$CLEFT_BIN" add -q -d --verify=hash "$TMP_ROOT/wt_hash_verify" HEAD)
assert_clean_worktree "$TMP_ROOT/wt_hash_verify" "--verify=hash"
pass "10 --verify=hash cryptographic SHA1-DC verification"

printf "node_modules/\n" > "$REPO/.worktreeinclude"
(cd "$REPO" && "$CLEFT_BIN" add -q -d "$TMP_ROOT/wt_inc_auto" HEAD)
assert_clean_worktree "$TMP_ROOT/wt_inc_auto" "default auto-include worktree"
assert_eq "$(cat "$TMP_ROOT/wt_inc_auto/node_modules/pkg/index.js")" "module.exports = 42;" "default auto-include cloned cache"
(cd "$REPO" && "$CLEFT_BIN" add -q -d --no-include "$TMP_ROOT/wt_inc_no" HEAD)
[ ! -e "$TMP_ROOT/wt_inc_no/node_modules" ] || fail "--no-include should disable auto-include"
git -C "$REPO" config cleft.autoInclude false
(cd "$REPO" && "$CLEFT_BIN" add -q -d "$TMP_ROOT/wt_inc_cfg_off" HEAD)
[ ! -e "$TMP_ROOT/wt_inc_cfg_off/node_modules" ] || fail "cleft.autoInclude=false should disable auto-include"
(cd "$REPO" && "$CLEFT_BIN" add -q -d --include "$TMP_ROOT/wt_inc_override" HEAD)
assert_eq "$(cat "$TMP_ROOT/wt_inc_override/node_modules/pkg/index.js")" "module.exports = 42;" "--include overrides cleft.autoInclude=false"
(cd "$REPO" && "$CLEFT_BIN" include "$TMP_ROOT/wt_inc_cfg_off" >/dev/null)
assert_eq "$(cat "$TMP_ROOT/wt_inc_cfg_off/node_modules/pkg/index.js")" "module.exports = 42;" "cleft include subcommand"
git -C "$REPO" config --unset cleft.autoInclude
rm -rf "$REPO/node_modules" "$REPO/.worktreeinclude"
pass "11 default-on .worktreeinclude, --no-include, cleft.autoInclude=false, --include override, cleft include"

(cd "$REPO" && "$CLEFT_BIN" add -q -d --lock --reason "swarm slot 7" "$TMP_ROOT/wt_locked" HEAD)
assert_clean_worktree "$TMP_ROOT/wt_locked" "--lock"
git -C "$REPO" worktree list --porcelain | grep -q "locked swarm slot 7" || fail "lock reason missing"
pass "12 --lock --reason parity"

(cd "$REPO" && "$CLEFT_BIN" add -q -d --no-checkout "$TMP_ROOT/wt_noco" HEAD)
[ ! -e "$TMP_ROOT/wt_noco/README.md" ] || fail "--no-checkout should not checkout files"
(cd "$REPO" && "$CLEFT_BIN" add -q --orphan -b orphan-br "$TMP_ROOT/wt_orphan")
assert_eq "$(git -C "$TMP_ROOT/wt_orphan" symbolic-ref --short HEAD)" "orphan-br" "--orphan branch"
git -C "$REPO" worktree remove --force "$TMP_ROOT/wt_orphan"
pass "13 --no-checkout and --orphan parity"

(cd "$REPO" && "$CLEFT_BIN" add -q -d --index-version=2 "$TMP_ROOT/wt_v2" HEAD)
assert_clean_worktree "$TMP_ROOT/wt_v2" "--index-version=2"
assert_eq "$(git -C "$TMP_ROOT/wt_v2" update-index --show-index-version)" "2" "--index-version=2"
git -C "$REPO" config index.version 2
(cd "$REPO" && "$CLEFT_BIN" add -q -d "$TMP_ROOT/wt_cfg_v2" HEAD)
assert_eq "$(git -C "$TMP_ROOT/wt_cfg_v2" update-index --show-index-version)" "2" "config index.version=2"
git -C "$REPO" config --unset index.version
pass "14 --index-version=2 override and index.version config respect"

WT_ADD_HELP="$(git -C "$REPO" worktree add -h 2>&1 || true)"
if printf '%s\n' "$WT_ADD_HELP" | grep -qE -- "--(\[no-\])?relative-paths"; then
    (cd "$REPO" && "$CLEFT_BIN" add -q -d --relative-paths "$TMP_ROOT/wt_rel" HEAD)
    assert_clean_worktree "$TMP_ROOT/wt_rel" "--relative-paths"
    grep -q "^gitdir: \.\." "$TMP_ROOT/wt_rel/.git" || fail "relative .git pointer expected"
    pass "15 --relative-paths parity"
else
    skip_git "15 --relative-paths (git lacks --relative-paths)"
fi

mkdir -p "$REPO/.custom-hooks"
HOOK_LOG="$TMP_ROOT/hook.log"
cat > "$REPO/.custom-hooks/post-checkout" <<EOF
#!/bin/sh
printf "%s %s %s %s\n" "\$1" "\$2" "\$3" "\$(pwd)" > "$HOOK_LOG"
EOF
chmod +x "$REPO/.custom-hooks/post-checkout"
git -C "$REPO" config core.hooksPath .custom-hooks
(cd "$REPO" && "$CLEFT_BIN" add -q -d "$TMP_ROOT/wt_hook" HEAD)
[ -f "$HOOK_LOG" ] || fail "post-checkout hook did not run"
grep -q "$(git -C "$REPO" rev-parse HEAD) 1" "$HOOK_LOG" || fail "post-checkout hook args mismatch"
git -C "$REPO" config --unset core.hooksPath
rm -rf "$REPO/.custom-hooks"
pass "16 post-checkout hook with relative core.hooksPath"

SUB_REPO="$TMP_ROOT/submod_src"
mkdir -p "$SUB_REPO"
git -C "$SUB_REPO" init -b main -q
printf "sub content\n" > "$SUB_REPO/sub.txt"
git -C "$SUB_REPO" add sub.txt
git -C "$SUB_REPO" commit -q -m "sub init"
REPO_SUB="$TMP_ROOT/repo_sub"
mkdir -p "$REPO_SUB"
git -C "$REPO_SUB" init -b main -q
printf "root file\n" > "$REPO_SUB/root.txt"
git -C "$REPO_SUB" -c protocol.file.allow=always submodule add -q "$SUB_REPO" libs/sub
git -C "$REPO_SUB" commit -q -m "add submodule"
sleep 1
touch "$REPO_SUB/.git/index"
(cd "$REPO_SUB" && "$CLEFT_BIN" add -q -d "$TMP_ROOT/wt_sub" HEAD)
[ -d "$TMP_ROOT/wt_sub/libs/sub" ] || fail "submodule directory not created"
assert_clean_worktree "$TMP_ROOT/wt_sub" "submodule worktree"
git -C "$REPO_SUB" worktree add -q -d "$TMP_ROOT/ref_sub" HEAD
assert_trees_equal "$TMP_ROOT/ref_sub" "$TMP_ROOT/wt_sub" "uninitialized nested gitlink"
assert_eq "$(git -C "$TMP_ROOT/wt_sub" ls-files -s libs/sub)" "$(git -C "$TMP_ROOT/ref_sub" ls-files -s libs/sub)" "gitlink index mode and oid"
pass "17 submodules (160000 gitlink) parity"

REPO_SPARSE="$TMP_ROOT/repo_sparse"
mkdir -p "$REPO_SPARSE/a/sub" "$REPO_SPARSE/b/sub"
git -C "$REPO_SPARSE" init -b main -q
printf "top\n" > "$REPO_SPARSE/top.txt"
printf "a1\n" > "$REPO_SPARSE/a/sub/f1.txt"
printf "b1\n" > "$REPO_SPARSE/b/sub/f2.txt"
git -C "$REPO_SPARSE" add -A
git -C "$REPO_SPARSE" commit -q -m "sparse init"
git -C "$REPO_SPARSE" sparse-checkout init --cone
git -C "$REPO_SPARSE" sparse-checkout set a
sleep 1
touch "$REPO_SPARSE/.git/index"
(cd "$REPO_SPARSE" && "$CLEFT_BIN" add -q -d "$TMP_ROOT/wt_sparse_cone" HEAD)
assert_clean_worktree "$TMP_ROOT/wt_sparse_cone" "sparse cone"
[ -f "$TMP_ROOT/wt_sparse_cone/top.txt" ] || fail "sparse cone missing top.txt"
[ -f "$TMP_ROOT/wt_sparse_cone/a/sub/f1.txt" ] || fail "sparse cone missing a/sub/f1.txt"
[ ! -e "$TMP_ROOT/wt_sparse_cone/b/sub/f2.txt" ] || fail "sparse cone leaked b/sub/f2.txt"
git -C "$TMP_ROOT/wt_sparse_cone" ls-files -v | grep -q "^S b/sub/f2.txt$" || fail "sparse skip-worktree flag missing"
pass "18 sparse-checkout cone mode parity"

REPO_SPARSE_NC="$TMP_ROOT/repo_sparse_nc"
mkdir -p "$REPO_SPARSE_NC/dir1" "$REPO_SPARSE_NC/dir2"
git -C "$REPO_SPARSE_NC" init -b main -q
printf "keep\n" > "$REPO_SPARSE_NC/dir1/keep.c"
printf "drop\n" > "$REPO_SPARSE_NC/dir1/drop.txt"
printf "keep2\n" > "$REPO_SPARSE_NC/dir2/keep2.c"
git -C "$REPO_SPARSE_NC" add -A
git -C "$REPO_SPARSE_NC" commit -q -m "sparse nc init"
git -C "$REPO_SPARSE_NC" sparse-checkout init --no-cone
git -C "$REPO_SPARSE_NC" sparse-checkout set "*.c"
sleep 1
touch "$REPO_SPARSE_NC/.git/index"
(cd "$REPO_SPARSE_NC" && "$CLEFT_BIN" add -q -d "$TMP_ROOT/wt_sparse_nc" HEAD)
assert_clean_worktree "$TMP_ROOT/wt_sparse_nc" "sparse non-cone"
[ -f "$TMP_ROOT/wt_sparse_nc/dir1/keep.c" ] || fail "sparse non-cone missing keep.c"
[ -f "$TMP_ROOT/wt_sparse_nc/dir2/keep2.c" ] || fail "sparse non-cone missing keep2.c"
[ ! -e "$TMP_ROOT/wt_sparse_nc/dir1/drop.txt" ] || fail "sparse non-cone leaked drop.txt"
pass "18b sparse-checkout non-cone mode parity"

REPO_ATTR="$TMP_ROOT/repo_attr"
mkdir -p "$REPO_ATTR"
git -C "$REPO_ATTR" init -b main -q
git -C "$REPO_ATTR" config filter.upper.smudge "tr a-z A-Z"
git -C "$REPO_ATTR" config filter.upper.clean "tr A-Z a-z"
printf "*.up filter=upper\n*.crlf text eol=crlf\n" > "$REPO_ATTR/.gitattributes"
printf "hello filter\n" > "$REPO_ATTR/msg.up"
printf "line1\nline2\n" > "$REPO_ATTR/win.crlf"
printf "plain untouched\n" > "$REPO_ATTR/plain.txt"
git -C "$REPO_ATTR" add -A
git -C "$REPO_ATTR" commit -q -m "attr init"
sleep 1
touch "$REPO_ATTR/.git/index"
(cd "$REPO_ATTR" && "$CLEFT_BIN" add -q -d "$TMP_ROOT/wt_attr" HEAD)
assert_clean_worktree "$TMP_ROOT/wt_attr" "gitattributes filter/crlf"
assert_eq "$(cat "$TMP_ROOT/wt_attr/msg.up")" "HELLO FILTER" "smudge filter applied"
python3 -c 'import sys; d=open(sys.argv[1],"rb").read(); assert b"line1\r\nline2\r\n" == d, repr(d)' "$TMP_ROOT/wt_attr/win.crlf"
REPO_LOCAL="$TMP_ROOT/local-filters"
git init -q -b main "$REPO_LOCAL"
git -C "$REPO_LOCAL" config filter.lower.clean 'tr A-Z a-z'
mkdir -p "$REPO_LOCAL/sub/deep"
printf 'file filter=lower\n' > "$REPO_LOCAL/sub/.gitattributes"
printf 'HELLO\n' > "$REPO_LOCAL/sub/deep/file"
touch -t 202001010000 "$REPO_LOCAL/sub/deep/file"
git -C "$REPO_LOCAL" add sub/deep/file
git -C "$REPO_LOCAL" commit -qm clean
"$CLEFT_BIN" -C "$REPO_LOCAL" add -q -d "$TMP_ROOT/local-copy" HEAD
assert_eq "$(cat "$TMP_ROOT/local-copy/sub/deep/file")" hello "untracked filter copied donor bytes instead of the committed blob"
rm "$REPO_LOCAL/sub/.gitattributes"
git -C "$REPO_LOCAL" config core.autocrlf input
"$CLEFT_BIN" -C "$REPO_LOCAL" add -q -d "$TMP_ROOT/removed-rule" HEAD
assert_eq "$(cat "$TMP_ROOT/removed-rule/sub/deep/file")" hello "removed filter copied stale donor bytes"
REPO_SMUDGE="$TMP_ROOT/checkout-filter"
git init -q -b main "$REPO_SMUDGE"
git -C "$REPO_SMUDGE" config filter.local.smudge 'sed s/prod/test/'
printf 'prod\n' > "$REPO_SMUDGE/env"
git -C "$REPO_SMUDGE" add env
git -C "$REPO_SMUDGE" commit -qm base
printf 'env filter=local\n' > "$REPO_SMUDGE/.gitattributes"
rm "$REPO_SMUDGE/env"
git -C "$REPO_SMUDGE" checkout-index -u env
rm "$REPO_SMUDGE/.gitattributes"
assert_eq "$(cat "$REPO_SMUDGE/env")" test "local checkout rule did not run"
python3 -c 'import os,sys,time; t=time.time()+2; os.utime(sys.argv[1],(t,t))' "$REPO_SMUDGE/.git/index"
"$CLEFT_BIN" -C "$REPO_SMUDGE" add -q -d "$TMP_ROOT/smudge-result" HEAD
assert_eq "$(cat "$TMP_ROOT/smudge-result/env")" prod "checkout reused previously filtered bytes"
RETRY="$TMP_ROOT/reset-failure"
git init -q -b main "$RETRY"
git -C "$RETRY" commit --allow-empty -qm base
printf '*.dat filter=required\n' > "$RETRY/.gitattributes"
printf 'data\n' > "$RETRY/f.dat"
git -C "$RETRY" add .
git -C "$RETRY" commit -qm target
git -C "$RETRY" commit -q --allow-empty -m tip
git -C "$RETRY" branch retry
git -C "$RETRY" config filter.required.smudge false
git -C "$RETRY" config filter.required.required true
if "$CLEFT_BIN" -C "$RETRY" add -q -B retry "$TMP_ROOT/retried" retry~1 2>/dev/null; then
    fail "required filter failure checked out another revision"
fi
assert_eq "$(git -C "$RETRY" rev-parse retry)" "$(git -C "$RETRY" rev-parse main~1)" "branch reset twice"
[ ! -e "$TMP_ROOT/retried" ] || fail "required filter left a partial worktree"
git -C "$RETRY" config filter.required.smudge 'if mkdir "$ONCE"; then git update-ref refs/heads/raced main; exit 1; fi; cat'
if ONCE="$TMP_ROOT/advanced" "$CLEFT_BIN" -C "$RETRY" add -q -B raced "$TMP_ROOT/raced" main~1 2>/dev/null; then
    fail "retried -B after concurrent branch update"
fi
assert_eq "$(git -C "$RETRY" rev-parse raced)" "$(git -C "$RETRY" rev-parse main)" "fallback reset a concurrent branch update"
for branch in moved unchanged; do
    filter='kill -TERM "$ADD_PID" && cat'
    if [ "$branch" = moved ]; then
        filter='git update-ref -m advanced refs/heads/moved main && '"$filter"
    fi
    git -C "$RETRY" config filter.required.smudge "$filter"
    rc=0
    sh -c 'export ADD_PID=$$; exec "$@"' sh "$CLEFT_BIN" -C "$RETRY" add -q -b "$branch" "$TMP_ROOT/cancelled" main~1 || rc=$?
    assert_eq "$rc" 143 "SIGTERM during attribute checkout"
    [ ! -e "$TMP_ROOT/cancelled" ] && [ ! -e "$RETRY/.git/worktrees/cancelled" ] || fail "partial checkout after SIGTERM"
done
assert_eq "$(git -C "$RETRY" rev-parse moved)" "$(git -C "$RETRY" rev-parse main)" "rollback lost branch update"
assert_eq "$(git -C "$RETRY" reflog show -1 --format=%gs moved)" advanced "rollback lost reflog"
if git -C "$RETRY" show-ref --verify --quiet refs/heads/unchanged; then
    fail "rollback left the new branch"
fi
pass "19 .gitattributes smudge filter + eol=crlf per-file hybrid parity"

REPO_WTCFG="$TMP_ROOT/repo_wtcfg"
mkdir -p "$REPO_WTCFG"
git -C "$REPO_WTCFG" init -b main -q
git -C "$REPO_WTCFG" config extensions.worktreeConfig true
printf "[custom]\n\tflag = yes\n" > "$REPO_WTCFG/.git/config.worktree"
printf "cfg\n" > "$REPO_WTCFG/f.txt"
git -C "$REPO_WTCFG" add f.txt
git -C "$REPO_WTCFG" commit -q -m "wtcfg"
sleep 1
touch "$REPO_WTCFG/.git/index"
(cd "$REPO_WTCFG" && "$CLEFT_BIN" add -q -d "$TMP_ROOT/wt_wtcfg" HEAD)
assert_clean_worktree "$TMP_ROOT/wt_wtcfg" "extensions.worktreeConfig"
assert_eq "$(git -C "$TMP_ROOT/wt_wtcfg" config custom.flag)" "yes" "config.worktree copied"
pass "20 extensions.worktreeConfig parity"

REPO_SHA256="$TMP_ROOT/repo_sha256"
mkdir -p "$REPO_SHA256"
git -C "$REPO_SHA256" init --object-format=sha256 -b main -q
printf "sha256 content\n" > "$REPO_SHA256/s.txt"
git -C "$REPO_SHA256" add s.txt
git -C "$REPO_SHA256" commit -q -m "sha256 init"
sleep 1
touch "$REPO_SHA256/.git/index"
(cd "$REPO_SHA256" && "$CLEFT_BIN" add -q -d "$TMP_ROOT/wt_sha256" HEAD)
assert_clean_worktree "$TMP_ROOT/wt_sha256" "SHA-256 repo"
assert_eq "$(cat "$TMP_ROOT/wt_sha256/s.txt")" "sha256 content" "SHA-256 file content"
pass "21 SHA-256 object format repository parity"

(cd "$REPO" && "$CLEFT_BIN" list >/dev/null)
(cd "$REPO" && "$CLEFT_BIN" unlock "$TMP_ROOT/wt_locked")
(cd "$REPO" && "$CLEFT_BIN" lock "$TMP_ROOT/wt_locked")
(cd "$REPO" && "$CLEFT_BIN" unlock "$TMP_ROOT/wt_locked")
(cd "$REPO" && "$CLEFT_BIN" move "$TMP_ROOT/wt_locked" "$TMP_ROOT/wt_moved")
[ -d "$TMP_ROOT/wt_moved" ] || fail "cleft move failed"
(cd "$REPO" && "$CLEFT_BIN" remove --force "$TMP_ROOT/wt_moved")
(cd "$REPO" && "$CLEFT_BIN" prune)
pass "22 worktree subcommands (list, lock, unlock, move, remove, prune)"

python3 - "$CLEFT_BIN" "$TMP_ROOT" <<'PY'
import fcntl, os, pathlib, subprocess, sys

binary, root = sys.argv[1:]
repo = pathlib.Path(root) / "prune"
subprocess.run(["git", "init", "-q", repo], check=True)
common = repo / ".git"
admins = common / "worktrees"

def prune(*args):
    return subprocess.run([binary, "-C", repo, "prune", *args], check=True, capture_output=True).stderr

for name, reason in {"empty": b"", "user": b"on removable drive", "prefix": b"initializing build",
                     "nul": b"initializing\0extra", "existing": b"initializing",
                     "spaces": b" initializing ", "incomplete": b"initializing\n",
                     "fresh": b"initializing", "old": b"initializing\n"}.items():
    admin = admins / name
    admin.mkdir(parents=True)
    if name != "incomplete":
        (admin / "gitdir").write_text(str(repo / name / ".git") + "\n")
    lock = admin / "locked"
    lock.write_bytes(reason)
    if name not in {"fresh", "incomplete"}:
        os.utime(lock, (1, 1))
(repo / "existing").mkdir()
for name in ("linked", "damaged"):
    admin = admins / name
    admin.mkdir()
    (admin / "locked").write_bytes(b"initializing\n")
(admins / "linked" / "gitdir").symlink_to("missing")
(admins / "damaged" / "index").write_bytes(b"staged")
(admins / "linklock").mkdir()
(admins / "linklock" / "locked").symlink_to("../damaged/locked")
with (common / "cleft-worktree.lock").open("w") as guard:
    fcntl.flock(guard, fcntl.LOCK_EX)
    prune("--expire=now")
    assert (admins / "old").exists()
prune("-n", "-v")
for expiry in ("never", "false"):
    prune("--expire=" + expiry)
    assert (admins / "old" / "locked").exists(), expiry
incomplete = admins / "incomplete"
prune()
assert (incomplete / "locked").read_bytes() == b"initializing\n"
assert not (admins / "old").exists()
os.utime(incomplete / "locked", (1, 1))
assert b"worktrees/incomplete" in prune("-n", "-v")
assert incomplete.exists()
assert b"worktrees/incomplete" in prune("-v")
assert not incomplete.exists()
assert (admins / "fresh" / "locked").exists()
prune("--expire=now")
assert {p.name for p in admins.iterdir()} == {"empty", "user", "prefix", "nul", "spaces", "existing", "linked", "damaged", "linklock"}
assert all((p / "locked").exists() for p in admins.iterdir())
PY
pass "22a prune preserves user locks, live registrations and existing directories"

if [ "$COW_SUPPORTED" = "0" ]; then
    JSON_FALLBACK="$(cd "$REPO" && env -u CLEFT_ALLOW_COPY_FALLBACK "$CLEFT_BIN" add --json -d "$TMP_ROOT/wt_ext4_fb" HEAD)"
    python3 - "$JSON_FALLBACK" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True, d
assert d["backend"] == "git", d
assert d["fallback_reason"] is not None, d
PY
    assert_clean_worktree "$TMP_ROOT/wt_ext4_fb" "ext4 non-CoW fallback"
    pass "23 non-CoW ext4 transparent fallback to native git worktree add"
else
    pass "23 native CoW filesystem active (no fallback required)"
fi

EDGE="$TMP_ROOT/edge"
git clone -q --no-local "$REPO" "$EDGE"
(
    cd "$EDGE"
    printf '*.bin %1050s filter=upper\n' '' > .gitattributes
    git config filter.upper.clean 'tr A-Z a-z'
    git config filter.upper.smudge 'tr a-z A-Z'
    echo lower > file.bin
    git add .gitattributes file.bin
    git commit -qm filter
    "$CLEFT_BIN" add -q -d ../filtered HEAD
    assert_eq "$(cat ../filtered/file.bin)" LOWER "filter after long whitespace"
    assert_clean_worktree ../filtered filter
)
pass "24 long target attribute rule"

(
    cd "$EDGE"
    export GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL=/dev/null
    printf '*.lfs filter=lfs\n' > .gitattributes
    printf 'version https://git-lfs.github.com/spec/v1\noid sha256:%064d\nsize 0\n' 0 > bare.lfs
    git add .gitattributes bare.lfs
    git commit -qm pointer
    "$CLEFT_BIN" add -q -d ../no-driver HEAD
    cmp bare.lfs ../no-driver/bare.lfs
    assert_clean_worktree ../no-driver no-driver
    git rm -q bare.lfs
    git commit -qm remove-pointer
)
pass "25a LFS pointer without any filter driver"

if git lfs version >/dev/null 2>&1; then
    (
        cd "$EDGE"
        git lfs install --local >/dev/null
        git lfs track '*.lfs' >/dev/null
        echo 'offline lfs payload' > asset.lfs
        git add .gitattributes asset.lfs
        git commit -qm lfs
        git branch filtered-tip
        git rm -q .gitattributes
        git commit -qm unfiltered
        git checkout -q filtered-tip
        git show HEAD:asset.lfs > ../expected-pointer
        "$CLEFT_BIN" add -q -d ../unfiltered main
        cmp ../expected-pointer ../unfiltered/asset.lfs
        for donor in smudged pointer dirty; do
            case "$donor" in
                pointer) git show HEAD:asset.lfs > asset.lfs ;;
                dirty) echo modified > asset.lfs ;;
            esac
            "$CLEFT_BIN" add -q -d "../lfs-$donor" HEAD
            assert_eq "$(cat "../lfs-$donor/asset.lfs")" 'offline lfs payload' "LFS $donor donor"
            assert_clean_worktree "../lfs-$donor" "LFS $donor donor"
        done
        GIT_LFS_SKIP_SMUDGE=1 "$CLEFT_BIN" add -q -d ../skip-smudge HEAD
        git show HEAD:asset.lfs | cmp - ../skip-smudge/asset.lfs
        assert_clean_worktree ../skip-smudge skip-smudge
    )
    pass "25 real local git-lfs process filter and skip-smudge"
else
    skip "25 real LFS process filter (git-lfs not installed)"
fi

PART="$TMP_ROOT/partial"
git -C "$REPO" config uploadpack.allowFilter true
git clone -q --filter=blob:none --no-checkout "file://$REPO" "$PART"
(
    cd "$PART"
    missing=$(git rev-list --objects --missing=print HEAD)
    grep -q '^?' <<< "$missing" || fail "expected promised blobs"
    assert_promisor() {
        "$CLEFT_BIN" add --json -d "../promised-$1" HEAD |
            python3 -c 'import json,sys; d=json.load(sys.stdin); assert d["backend"]=="git" and d["fallback_reason"]=="promisor_repo", d'
        assert_clean_worktree "../promised-$1" "promisor $1"
    }
    assert_promisor lazy
    git rev-list --objects --all --no-object-names | git cat-file --batch >/dev/null
    git config --remove-section remote.origin
    git config --unset-all extensions.partialclone || :
    assert_promisor pack
    rm .git/objects/pack/*.promisor
    git config remote.local.promisor true
    assert_promisor remote
    git config --remove-section remote.local
    git config extensions.partialclone origin
    assert_promisor extension
)
pass "26 promisor config, pack marker and lazy blob fetch"

(
    if [ -d "$TMP_ROOT/wt_rel/src" ]; then
        cd "$TMP_ROOT/wt_rel/src"
        git checkout -q --detach HEAD~1
        assert_eq "$(git config --bool extensions.relativeWorktrees)" true "relative registration extension"
    else
        (cd "$REPO" && "$CLEFT_BIN" add -q -d "$TMP_ROOT/wt_linked" HEAD)
        cd "$TMP_ROOT/wt_linked/src"
        git checkout -q --detach HEAD~1
    fi
    mkdir -p "$TMP_ROOT/physical/child" "$TMP_ROOT/empty-dir"
    ln -s "$TMP_ROOT/physical/child" "$TMP_ROOT/alias"
    ln -s "$TMP_ROOT/empty-dir" "$TMP_ROOT/leaf"
    for dest in ../../alias/../physical-wt ../../alias/child-wt ../../leaf; do
        git worktree add -q -d "$dest" HEAD~1
        git worktree list --porcelain > "$TMP_ROOT/expected-list"
        git worktree remove "$dest"
        mkdir -p "$TMP_ROOT/empty-dir"
        "$CLEFT_BIN" add -q -d "$dest" HEAD~1
        git worktree list --porcelain | cmp - "$TMP_ROOT/expected-list"
        assert_eq "$(git -C "$dest" rev-parse --path-format=absolute --git-common-dir)" "$(git -C "$REPO" rev-parse --path-format=absolute --git-common-dir)" "linked common directory"
        assert_clean_worktree "$dest" "linked caller $dest"
        git worktree remove "$dest"
    done
)
pass "27 relative linked caller, symlink parent, symlink/.. and leaf"

(
    cd "$TMP_ROOT"
    git clone -q "$REPO" swarm
    cd swarm
    for i in {1..16}; do
        git worktree add -qb "branch-$i" "../worker-$i/shared" HEAD
    done
    git worktree list --porcelain > ../native-list
    for i in {1..16}; do
        git worktree remove "../worker-$i/shared"
        git branch -D "branch-$i" >/dev/null
    done
    pids=()
    for i in {1..16}; do
        "$CLEFT_BIN" add -q -b "branch-$i" "../worker-$i/shared" HEAD &
        pids+=("$!")
    done
    for pid in "${pids[@]}"; do wait "$pid"; done
    git worktree list --porcelain | cmp - ../native-list
    for i in {1..16}; do
        assert_clean_worktree "../worker-$i/shared" "worker $i"
    done
)
pass "28 sixteen branch adds with colliding admin basenames"

# 29. Standalone -C <dir> (repeatable, -C<dir>, passthrough, invalid dir)
JSON_C1="$("$CLEFT_BIN" -C "$REPO" add --json -d ../wt_cap_c1 HEAD)"
python3 - "$JSON_C1" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["backend"] == "cleft", d
PY
assert_clean_worktree "$TMP_ROOT/wt_cap_c1" "-C add relative dest"
"$CLEFT_BIN" -C"$TMP_ROOT" -C repo add -q -d ../wt_cap_c2 HEAD
assert_clean_worktree "$TMP_ROOT/wt_cap_c2" "repeatable -C<dir> -C <dir>"
"$CLEFT_BIN" -C "$REPO" list | grep -q "wt_cap_c2" || fail "-C list passthrough missing wt_cap_c2"
"$CLEFT_BIN" -C "$REPO" move ../wt_cap_c2 ../wt_cap_c2_moved
[ -d "$TMP_ROOT/wt_cap_c2_moved" ] || fail "-C move passthrough failed"
"$CLEFT_BIN" -C "$REPO" remove --force ../wt_cap_c2_moved
[ ! -e "$TMP_ROOT/wt_cap_c2_moved" ] || fail "-C remove passthrough failed"
DOC_C="$("$CLEFT_BIN" -C "$REPO" doctor --json)"
python3 - "$DOC_C" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["in_git_repo"] is True, d
PY
set +e
"$CLEFT_BIN" -C "$TMP_ROOT/does-not-exist-dir" list >/dev/null 2>&1
RC_BAD_C=$?
set -e
assert_eq "$RC_BAD_C" "128" "invalid -C directory exit 128"
pass "29 standalone repeatable -C <dir> / -C<dir> and invalid dir exit 128"

# 30. Combined short flags in add without bypassing CoW
for pair in "-qd:wt_cf_qd" "-dq:wt_cf_dq" "-fd:wt_cf_fd" "-qdf:wt_cf_qdf"; do
    flags="${pair%%:*}"
    name="${pair#*:}"
    J_CF="$("$CLEFT_BIN" -C "$REPO" add --json "$flags" "$TMP_ROOT/$name" HEAD)"
    python3 - "$J_CF" "$flags" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["backend"] == "cleft" and d["detached"] is True, (sys.argv[2], d)
PY
    assert_clean_worktree "$TMP_ROOT/$name" "combined $flags"
done
J_FQ="$("$CLEFT_BIN" -C "$REPO" add --json -fq "$TMP_ROOT/wt_cf_fq" main)"
python3 - "$J_FQ" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["backend"] == "cleft" and d["branch"] == "main", d
PY
assert_clean_worktree "$TMP_ROOT/wt_cf_fq" "combined -fq"
"$CLEFT_BIN" -C "$REPO" remove --force "$TMP_ROOT/wt_cf_fq"

J_QB="$("$CLEFT_BIN" -C "$REPO" add --json -qb cf-br1 "$TMP_ROOT/wt_cf_qb" HEAD~1)"
python3 - "$J_QB" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["backend"] == "cleft" and d["branch"] == "cf-br1", d
PY
assert_clean_worktree "$TMP_ROOT/wt_cf_qb" "combined -qb <branch>"
"$CLEFT_BIN" -C "$REPO" remove --force "$TMP_ROOT/wt_cf_qb"

J_QBF="$("$CLEFT_BIN" -C "$REPO" add --json -qB cf-br1 "$TMP_ROOT/wt_cf_qB" HEAD)"
python3 - "$J_QBF" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["backend"] == "cleft" and d["branch"] == "cf-br1", d
PY
assert_eq "$(git -C "$TMP_ROOT/wt_cf_qB" rev-parse HEAD)" "$(git -C "$REPO" rev-parse HEAD)" "-qB reset"
assert_clean_worktree "$TMP_ROOT/wt_cf_qB" "combined -qB <branch>"

J_ATT="$("$CLEFT_BIN" -C "$REPO" add --json -battached-br "$TMP_ROOT/wt_cf_b_att" HEAD)"
python3 - "$J_ATT" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["backend"] == "cleft" and d["branch"] == "attached-br", d
PY
assert_clean_worktree "$TMP_ROOT/wt_cf_b_att" "-b<name>"
"$CLEFT_BIN" -C "$REPO" remove --force "$TMP_ROOT/wt_cf_b_att"

J_BATT="$("$CLEFT_BIN" -C "$REPO" add --json -Battached-br "$TMP_ROOT/wt_cf_B_att" HEAD~1)"
python3 - "$J_BATT" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["backend"] == "cleft" and d["branch"] == "attached-br", d
PY
assert_clean_worktree "$TMP_ROOT/wt_cf_B_att" "-B<name>"

mkdir -p "$TMP_ROOT/dash_parent"
J_DASH="$(cd "$TMP_ROOT/dash_parent" && "$CLEFT_BIN" -C "$REPO" add --json -qd -- "$TMP_ROOT/dash_parent/-dash-wt" HEAD)"
python3 - "$J_DASH" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["backend"] == "cleft" and d["detached"] is True, d
PY
assert_clean_worktree "$TMP_ROOT/dash_parent/-dash-wt" "-- end-of-options with leading dash path"
pass "30 combined short flags (-qd, -dq, -fq, -qb, -qB, -fd, -qdf, -b<n>, -B<n>, --) stay on cleft backend"

# 31. Git environment variable guard
J_ENV_GD="$(cd "$TMP_ROOT" && GIT_DIR="$REPO/.git" "$CLEFT_BIN" add --json -d "$TMP_ROOT/wt_env_gd" HEAD)"
python3 - "$J_ENV_GD" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["backend"] == "git" and d["fallback_reason"] == "git_env_override", d
PY
assert_clean_worktree "$TMP_ROOT/wt_env_gd" "GIT_DIR override"

J_ENV_WT="$(cd "$REPO" && GIT_DIR="$REPO/.git" GIT_WORK_TREE="$REPO" "$CLEFT_BIN" add --json -d "$TMP_ROOT/wt_env_wt" HEAD)"
python3 - "$J_ENV_WT" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["backend"] == "git" and d["fallback_reason"] == "git_env_override", d
PY

J_ENV_IDX="$(cd "$REPO" && GIT_INDEX_FILE="$REPO/.git/index" "$CLEFT_BIN" add --json -d "$TMP_ROOT/wt_env_idx" HEAD)"
python3 - "$J_ENV_IDX" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["backend"] == "git" and d["fallback_reason"] == "git_env_override", d
PY

J_ENV_CD="$(cd "$REPO" && GIT_DIR="$REPO/.git" GIT_COMMON_DIR="$REPO/.git" "$CLEFT_BIN" add --json -d "$TMP_ROOT/wt_env_cd" HEAD)"
python3 - "$J_ENV_CD" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["backend"] == "git" and d["fallback_reason"] == "git_env_override", d
PY

J_ENV_EMPTY="$(cd "$REPO" && GIT_DIR="" "$CLEFT_BIN" add --json -d "$TMP_ROOT/wt_env_empty" HEAD)"
python3 - "$J_ENV_EMPTY" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["backend"] == "cleft", d
PY
pass "31 GIT_DIR / GIT_WORK_TREE / GIT_INDEX_FILE / GIT_COMMON_DIR env guard"

# 32. --require-cow refuses fallback cleanly with zero partial worktrees
set +e
REQ_FLAG_JSON="$("$CLEFT_BIN" -C "$REPO" add --require-cow --json --no-checkout -d "$TMP_ROOT/req_no_parent/wt_flag" HEAD)"
RC_REQ_FLAG=$?
set -e
[ "$RC_REQ_FLAG" -ne 0 ] || fail "--require-cow --no-checkout must exit non-zero"
[ ! -e "$TMP_ROOT/req_no_parent" ] || fail "--require-cow left parent dir behind"
python3 - "$REQ_FLAG_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is False and d["backend"] == "cleft" and d["fallback_reason"] == "flag_delegated", d
assert "--require-cow" in d["error"], d
PY

set +e
REQ_ENV_ERR="$(cd "$REPO" && GIT_DIR="$REPO/.git" "$CLEFT_BIN" add --require-cow -d "$TMP_ROOT/wt_req_env" HEAD 2>&1)"
RC_REQ_ENV=$?
set -e
[ "$RC_REQ_ENV" -ne 0 ] || fail "--require-cow with GIT_DIR must exit non-zero"
[ ! -e "$TMP_ROOT/wt_req_env" ] || fail "--require-cow with GIT_DIR left worktree behind"
printf "%s" "$REQ_ENV_ERR" | grep -q -- "--require-cow" || fail "--require-cow stderr missing reason"

if [ "$COW_SUPPORTED" = "0" ]; then
    set +e
    REQ_EXT4_JSON="$("$CLEFT_BIN" -C "$REPO" add --require-cow --json -d "$TMP_ROOT/req_ext4_parent/wt_ext4" HEAD)"
    RC_REQ_EXT4=$?
    set -e
    [ "$RC_REQ_EXT4" -ne 0 ] || fail "--require-cow on non-CoW ext4 must exit non-zero even with CLEFT_ALLOW_COPY_FALLBACK=1"
    [ ! -e "$TMP_ROOT/req_ext4_parent" ] || fail "--require-cow on ext4 left directory behind"
    python3 - "$REQ_EXT4_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is False and d["backend"] == "cleft" and d["fallback_reason"], d
PY
    set +e
    REQ_EXT4_ERR="$(env -u CLEFT_ALLOW_COPY_FALLBACK "$CLEFT_BIN" -C "$REPO" add --require-cow -d "$TMP_ROOT/wt_req_ext4_txt" HEAD 2>&1)"
    RC_REQ_EXT4_TXT=$?
    set -e
    [ "$RC_REQ_EXT4_TXT" -ne 0 ] || fail "--require-cow text mode on ext4 must exit non-zero"
    [ ! -e "$TMP_ROOT/wt_req_ext4_txt" ] || fail "--require-cow text mode left worktree behind"
    printf "%s" "$REQ_EXT4_ERR" | grep -q -- "--require-cow" || fail "--require-cow text stderr missing message"
fi
pass "32 --require-cow refuses fallback (stderr and JSON) with zero partial worktrees"

# 33. Bare-repo donor selection
BARE="$TMP_ROOT/bare.git"
git clone -q --bare "$REPO" "$BARE"

set +e
BARE_REQ_JSON="$("$CLEFT_BIN" -C "$BARE" add --require-cow --json -d "$TMP_ROOT/wt_bare_req" HEAD)"
RC_BARE_REQ=$?
set -e
[ "$RC_BARE_REQ" -ne 0 ] || fail "bare repo without donor + --require-cow must exit non-zero"
[ ! -e "$TMP_ROOT/wt_bare_req" ] || fail "bare repo --require-cow left partial worktree"
python3 - "$BARE_REQ_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is False and d["fallback_reason"] == "bare_repo_no_donor", d
PY

J_BARE_ND="$("$CLEFT_BIN" -C "$BARE" add --json -d "$TMP_ROOT/wt_bare_nodonor" HEAD)"
python3 - "$J_BARE_ND" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["backend"] == "git" and d["fallback_reason"] == "bare_repo_no_donor", d
PY
assert_clean_worktree "$TMP_ROOT/wt_bare_nodonor" "bare no-donor fallback"

# Now wt_bare_nodonor exists as a clean linked worktree on the same filesystem!
# Also verify bare repo does NOT read .worktreeinclude from the linked donor.
printf "node_modules/\n" > "$TMP_ROOT/wt_bare_nodonor/.worktreeinclude"
mkdir -p "$TMP_ROOT/wt_bare_nodonor/node_modules/pkg"
printf "donor-only\n" > "$TMP_ROOT/wt_bare_nodonor/node_modules/pkg/a.js"
sleep 1
touch "$BARE/worktrees/wt_bare_nodonor/index"

J_BARE_COW="$("$CLEFT_BIN" -C "$BARE" add --json -d "$TMP_ROOT/wt_bare_cow" HEAD)"
python3 - "$J_BARE_COW" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["backend"] == "cleft", d
assert d["fallback_reason"] is None, d
assert d["cloned_files"] >= 1, d
assert d["included_entries"] == 0, d
PY
assert_clean_worktree "$TMP_ROOT/wt_bare_cow" "bare CoW from linked donor"
[ ! -e "$TMP_ROOT/wt_bare_cow/node_modules" ] || fail "bare repo must never read .worktreeinclude from linked donor"
assert_trees_equal "$TMP_ROOT/wt_head" "$TMP_ROOT/wt_bare_cow" "bare CoW tree equality"

J_BARE_MAIN="$("$CLEFT_BIN" -C "$BARE" add --json "$TMP_ROOT/wt_bare_main" main)"
python3 - "$J_BARE_MAIN" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["backend"] == "cleft" and d["branch"] == "main", d
PY
assert_clean_worktree "$TMP_ROOT/wt_bare_main" "bare repo checkout main"

if "$CLEFT_BIN" -C "$BARE" add "$TMP_ROOT/wt_bare_main_dup" main 2>/dev/null; then
    fail "bare repo must refuse checking out branch already used by linked worktree"
fi
pass "33 bare-repo donor selection (bare_repo_no_donor fallback + CoW from linked worktree + branch guard)"

# 34. Hardened recursive .worktreeinclude / .cleftinclude
REPO_INC="$TMP_ROOT/repo_inc"
mkdir -p "$REPO_INC/packages/web" "$REPO_INC/packages/secret" "$REPO_INC/packages/deep/sub"
git -C "$REPO_INC" init -b main -q
cat > "$REPO_INC/.gitignore" <<'EOF'
node_modules/
**/.env.local
cache/
EOF
printf "tracked in c1\n" > "$REPO_INC/tracked_only_c1.env.local"
printf "tracked everywhere\n" > "$REPO_INC/README.md"
printf "tracked in pkg\n" > "$REPO_INC/packages/web/index.ts"
git -C "$REPO_INC" add -f .gitignore tracked_only_c1.env.local README.md packages/web/index.ts
git -C "$REPO_INC" commit -q -m "inc c1"

git -C "$REPO_INC" rm -q tracked_only_c1.env.local
printf "tracked_only_c1.env.local\n" >> "$REPO_INC/.gitignore"
cat > "$REPO_INC/.worktreeinclude" <<'EOF'
# comments and negation
node_modules/
packages/*/node_modules
**/.env.local
!packages/secret/.env.local
!node_modules/skip.txt
cache/
tracked_only_c1.env.local
README.md
untracked_not_ignored.txt
.git
EOF
git -C "$REPO_INC" add .gitignore .worktreeinclude
git -C "$REPO_INC" commit -q -m "inc c2"

mkdir -p "$REPO_INC/node_modules/pkg" "$REPO_INC/packages/web/node_modules/dep" "$REPO_INC/packages/a/b/node_modules/deepdep"
mkdir -p "$REPO_INC/cache/nested_repo/.git" "$REPO_INC/cache/nested_wt"
printf "root nm\n" > "$REPO_INC/node_modules/pkg/a.js"
printf "skip me\n" > "$REPO_INC/node_modules/skip.txt"
printf "web nm\n" > "$REPO_INC/packages/web/node_modules/dep/b.js"
printf "too deep nm\n" > "$REPO_INC/packages/a/b/node_modules/deepdep/c.js"
printf "root env\n" > "$REPO_INC/.env.local"
printf "deep env\n" > "$REPO_INC/packages/deep/sub/.env.local"
printf "secret env\n" > "$REPO_INC/packages/secret/.env.local"
printf "ignored in c2\n" > "$REPO_INC/tracked_only_c1.env.local"
printf "not ignored\n" > "$REPO_INC/untracked_not_ignored.txt"
printf "nested git content\n" > "$REPO_INC/cache/nested_repo/inside.txt"
printf "gitdir: /tmp/fake\n" > "$REPO_INC/cache/nested_wt/.git"
printf "nested wt content\n" > "$REPO_INC/cache/nested_wt/inside.txt"
printf "cache ok\n" > "$REPO_INC/cache/ok.txt"
ln -s "../pkg/a.js" "$REPO_INC/node_modules/pkg/good_link"
ln -s "/etc/passwd" "$REPO_INC/cache/bad_abs_link"
ln -s "../../../etc/passwd" "$REPO_INC/cache/bad_rel_link"
mkfifo "$REPO_INC/cache/test_fifo"
python3 - "$REPO_INC/cache/test_sock" <<'PY'
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.bind(sys.argv[1])
s.close()
PY

sleep 1
touch "$REPO_INC/.git/index"

J_INC_H="$("$CLEFT_BIN" -C "$REPO_INC" add --json -d "$TMP_ROOT/wt_inc_hard" HEAD)"
python3 - "$J_INC_H" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["backend"] == "cleft" and d["included_entries"] >= 5, d
PY
assert_clean_worktree "$TMP_ROOT/wt_inc_hard" "hardened recursive include"
assert_eq "$(cat "$TMP_ROOT/wt_inc_hard/node_modules/pkg/a.js")" "root nm" "root node_modules cloned"
assert_eq "$(cat "$TMP_ROOT/wt_inc_hard/packages/web/node_modules/dep/b.js")" "web nm" "packages/*/node_modules cloned"
assert_eq "$(cat "$TMP_ROOT/wt_inc_hard/packages/a/b/node_modules/deepdep/c.js")" "too deep nm" "recursive node_modules/ cloned"
assert_eq "$(cat "$TMP_ROOT/wt_inc_hard/.env.local")" "root env" "root **/.env.local cloned"
assert_eq "$(cat "$TMP_ROOT/wt_inc_hard/packages/deep/sub/.env.local")" "deep env" "nested **/.env.local with missing parent dirs cloned"
assert_eq "$(cat "$TMP_ROOT/wt_inc_hard/cache/ok.txt")" "cache ok" "cache/ normal file cloned"
[ -L "$TMP_ROOT/wt_inc_hard/node_modules/pkg/good_link" ] || fail "safe in-tree symlink should be cloned"
[ ! -e "$TMP_ROOT/wt_inc_hard/node_modules/skip.txt" ] || fail "!node_modules/skip.txt negation violated"
[ ! -e "$TMP_ROOT/wt_inc_hard/packages/secret/.env.local" ] || fail "!packages/secret/.env.local negation violated"
[ ! -e "$TMP_ROOT/wt_inc_hard/untracked_not_ignored.txt" ] || fail "non-ignored untracked file must not be cloned"
[ ! -e "$TMP_ROOT/wt_inc_hard/cache/nested_repo" ] || fail "nested git repo must be skipped"
[ ! -e "$TMP_ROOT/wt_inc_hard/cache/nested_wt" ] || fail "nested worktree must be skipped"
[ ! -L "$TMP_ROOT/wt_inc_hard/cache/bad_abs_link" ] && [ ! -e "$TMP_ROOT/wt_inc_hard/cache/bad_abs_link" ] || fail "absolute escaping symlink must be blocked"
[ ! -L "$TMP_ROOT/wt_inc_hard/cache/bad_rel_link" ] && [ ! -e "$TMP_ROOT/wt_inc_hard/cache/bad_rel_link" ] || fail "relative escaping symlink must be blocked"
[ ! -e "$TMP_ROOT/wt_inc_hard/cache/test_fifo" ] || fail "FIFO must be skipped"
[ ! -e "$TMP_ROOT/wt_inc_hard/cache/test_sock" ] || fail "socket must be skipped"

# Verify destination-tracked file is never overwritten when checking out older commit
"$CLEFT_BIN" -C "$REPO_INC" add -q -d "$TMP_ROOT/wt_inc_c1" HEAD~1
assert_clean_worktree "$TMP_ROOT/wt_inc_c1" "include does not overwrite dest-tracked file"
assert_eq "$(cat "$TMP_ROOT/wt_inc_c1/tracked_only_c1.env.local")" "tracked in c1" "dest tracked file preserved"
pass "34 hardened recursive .worktreeinclude (globs, negation, missing parents, tracked/untracked/nested-git/symlink/fifo/socket guards)"

# 35. -f -B refuses active branch, implicit existing local branch checkout, ambiguous tag vs branch
REPO_BR="$TMP_ROOT/repo_br"
mkdir -p "$REPO_BR"
git -C "$REPO_BR" init -b main -q
printf "v1\n" > "$REPO_BR/a.txt"
git -C "$REPO_BR" add a.txt
git -C "$REPO_BR" commit -q -m "c1"
printf "v2\n" > "$REPO_BR/a.txt"
git -C "$REPO_BR" add a.txt
git -C "$REPO_BR" commit -q -m "c2"
MAIN_BEFORE="$(git -C "$REPO_BR" rev-parse main)"
if "$CLEFT_BIN" -C "$REPO_BR" add -q -f -B main "$TMP_ROOT/wt_fb_active" HEAD~1 2>/dev/null; then
    fail "-f -B must refuse resetting a branch checked out in another worktree"
fi
assert_eq "$(git -C "$REPO_BR" rev-parse main)" "$MAIN_BEFORE" "main ref unchanged after refused -f -B"

if [ "$REPO_BR/.git/refs/heads/main" -ef "$REPO_BR/.git/refs/heads/Main" ]; then
    for storage in loose packed; do
        if [ "$storage" = packed ]; then
            git -C "$REPO_BR" pack-refs --all --prune
        fi
        if "$CLEFT_BIN" -C "$REPO_BR" add -q -B Main "$TMP_ROOT/wt_case_alias" HEAD~1 2>/dev/null; then
            fail "reset through an alias of the active $storage branch"
        fi
        assert_eq "$(git -C "$REPO_BR" rev-parse HEAD)" "$MAIN_BEFORE" "active branch moved through alias"
    done
fi
git -C "$REPO_BR" branch topic HEAD~1
"$CLEFT_BIN" -C "$REPO_BR" add -q "$TMP_ROOT/topic"
assert_clean_worktree "$TMP_ROOT/topic" "implicit existing local branch checkout"
assert_eq "$(git -C "$TMP_ROOT/topic" rev-parse HEAD)" "$(git -C "$REPO_BR" rev-parse HEAD~1)" "implicit topic commit"
assert_eq "$(git -C "$TMP_ROOT/topic" symbolic-ref --short HEAD)" "topic" "implicit topic branch"

git -C "$REPO_BR" branch amb HEAD
git -C "$REPO_BR" tag amb HEAD~1
"$CLEFT_BIN" -C "$REPO_BR" add -q -d "$TMP_ROOT/wt_amb_det" amb
assert_clean_worktree "$TMP_ROOT/wt_amb_det" "ambiguous detached prefers tag"
assert_eq "$(git -C "$TMP_ROOT/wt_amb_det" rev-parse HEAD)" "$(git -C "$REPO_BR" rev-parse refs/tags/amb)" "detached amb uses tag"
"$CLEFT_BIN" -C "$REPO_BR" add -q "$TMP_ROOT/wt_amb_branch" amb
assert_clean_worktree "$TMP_ROOT/wt_amb_branch" "ambiguous non-detached checks out local branch"
assert_eq "$(git -C "$TMP_ROOT/wt_amb_branch" rev-parse HEAD)" "$(git -C "$REPO_BR" rev-parse refs/heads/amb)" "non-detached amb uses branch"
assert_eq "$(git -C "$TMP_ROOT/wt_amb_branch" symbolic-ref HEAD)" "refs/heads/amb" "non-detached amb branch symref"
pass "35 -f -B active branch refusal, implicit local branch checkout, and tag vs branch precedence"

# 36. Hidden worktree + active rebase ownership, parallel same-branch race, missing-locked worktree guard
git -C "$REPO_BR" branch hid HEAD
"$CLEFT_BIN" -C "$REPO_BR" add -q "$TMP_ROOT/.hidden_wt" hid
if "$CLEFT_BIN" -C "$REPO_BR" add -q "$TMP_ROOT/wt_hid_dup" hid 2>/dev/null; then
    fail "must refuse checking out branch already used by hidden dot-prefixed worktree"
fi
git -C "$REPO_BR" branch rebb HEAD
mkdir -p "$REPO_BR/.git/rebase-merge"
printf "refs/heads/rebb\n" > "$REPO_BR/.git/rebase-merge/head-name"
if "$CLEFT_BIN" -C "$REPO_BR" add -q "$TMP_ROOT/wt_rebb_dup" rebb 2>/dev/null; then
    fail "must refuse checking out branch under active rebase"
fi
rm -rf "$REPO_BR/.git/rebase-merge"

git -C "$REPO_BR" branch race_b HEAD
"$CLEFT_BIN" -C "$REPO_BR" add -q "$TMP_ROOT/wt_race_1" race_b >/dev/null 2>&1 &
PID_R1=$!
"$CLEFT_BIN" -C "$REPO_BR" add -q "$TMP_ROOT/wt_race_2" race_b >/dev/null 2>&1 &
PID_R2=$!
RC_R1=0; wait "$PID_R1" || RC_R1=$?
RC_R2=0; wait "$PID_R2" || RC_R2=$?
if [ "$RC_R1" -eq 0 ] && [ "$RC_R2" -eq 0 ]; then
    fail "parallel cleft add for the same branch must not both succeed"
fi
if [ "$RC_R1" -ne 0 ] && [ "$RC_R2" -ne 0 ]; then
    fail "one of the parallel cleft add calls must succeed (rc1=$RC_R1 rc2=$RC_R2)"
fi

"$CLEFT_BIN" -C "$REPO_BR" add -q --lock --reason "keep-slot" -d "$TMP_ROOT/wt_miss_lock" HEAD
rm -rf "$TMP_ROOT/wt_miss_lock"
if "$CLEFT_BIN" -C "$REPO_BR" add -q -d "$TMP_ROOT/wt_miss_lock" HEAD 2>/dev/null; then
    fail "must refuse re-registering missing-but-locked worktree"
fi
if "$CLEFT_BIN" -C "$REPO_BR" add -q -f -d "$TMP_ROOT/wt_miss_lock" HEAD 2>/dev/null; then
    fail "single -f must refuse re-registering missing-but-locked worktree"
fi
pass "36 hidden worktree and rebase ownership, parallel branch lock, and missing-locked guard"

# 37. Invalid branch names, packed-ref D/F conflicts, and delegated registration failure cleanup
if "$CLEFT_BIN" -C "$REPO_BR" add -q -b "fix docs" "$TMP_ROOT/wt_bad_name" HEAD 2>/dev/null; then
    fail "must reject branch name containing spaces"
fi
if "$CLEFT_BIN" -C "$REPO_BR" add -q -b "bad..name" "$TMP_ROOT/wt_bad_dots" HEAD 2>/dev/null; then
    fail "must reject branch name containing .."
fi
git -C "$REPO_BR" branch df_feat/review HEAD
git -C "$REPO_BR" pack-refs --all --prune
if "$CLEFT_BIN" -C "$REPO_BR" add -q -b df_feat "$TMP_ROOT/wt_df_conflict" HEAD 2>/dev/null; then
    fail "must reject branch colliding D/F with packed ref"
fi

REPO_DEL="$TMP_ROOT/repo_del_fail"
mkdir -p "$REPO_DEL"
git -C "$REPO_DEL" init -b main -q
printf "ok\n" > "$REPO_DEL/ok.txt"
git -C "$REPO_DEL" add ok.txt
git -C "$REPO_DEL" commit -q -m "c1"
printf "missing-blob\n" > "$REPO_DEL/bad.txt"
git -C "$REPO_DEL" add bad.txt
git -C "$REPO_DEL" commit -q -m "c2"
BAD_BLOB="$(git -C "$REPO_DEL" rev-parse HEAD:bad.txt)"
rm -f "$REPO_DEL/bad.txt"
rm -f "$REPO_DEL/.git/objects/${BAD_BLOB:0:2}/${BAD_BLOB:2}"
git -C "$REPO_DEL" config worktree.useRelativePaths true
if "$CLEFT_BIN" -C "$REPO_DEL" add -q -b orphan_branch "$TMP_ROOT/wt_del_fail" HEAD 2>/dev/null; then
    fail "materialization with missing ODB blob must fail"
fi
if git -C "$REPO_DEL" show-ref --verify --quiet refs/heads/orphan_branch; then
    fail "failed materialization after delegated registration leaked branch orphan_branch"
fi
if [ -d "$REPO_DEL/.git/worktrees" ] && [ -n "$(ls -A "$REPO_DEL/.git/worktrees" 2>/dev/null)" ]; then
    fail "failed materialization after delegated registration leaked worktree admin dir"
fi
[ ! -e "$TMP_ROOT/wt_del_fail" ] || fail "failed materialization leaked destination dir"
pass "37 invalid branch names, packed-ref D/F conflicts, and delegated registration failure cleanup"

# 38. extensions.worktreeConfig strips core.worktree/core.bare, long --reason, failing post-checkout
REPO_WC2="$TMP_ROOT/repo_wc2"
mkdir -p "$REPO_WC2"
git -C "$REPO_WC2" init -b main -q
printf "wc2\n" > "$REPO_WC2/f.txt"
git -C "$REPO_WC2" add f.txt
git -C "$REPO_WC2" commit -q -m "init"
git -C "$REPO_WC2" config extensions.worktreeConfig true
git -C "$REPO_WC2" config --worktree core.worktree "$REPO_WC2"
git -C "$REPO_WC2" config --worktree core.bare false
git -C "$REPO_WC2" config --worktree custom.keep yes
LONG_REASON="$(python3 -c 'print("R"*1200)')"
"$CLEFT_BIN" -C "$REPO_WC2" add -q --lock --reason "$LONG_REASON" -d "$TMP_ROOT/wt_wc2" HEAD
assert_clean_worktree "$TMP_ROOT/wt_wc2" "filtered worktreeConfig + long lock reason"
if git -C "$TMP_ROOT/wt_wc2" config --worktree --get core.worktree >/dev/null 2>&1; then
    fail "core.worktree must be stripped when copying config.worktree"
fi
assert_eq "$(git -C "$TMP_ROOT/wt_wc2" config --worktree --get core.bare)" "false" "core.bare=false must be preserved when copying config.worktree"
assert_eq "$(git -C "$TMP_ROOT/wt_wc2" config --worktree --get custom.keep)" "yes" "custom worktree config preserved"
LOCK_FILE_LONG="$(find "$REPO_WC2/.git/worktrees" -name locked | head -n1)"
python3 - "$LOCK_FILE_LONG" <<'PY'
import sys
data = open(sys.argv[1], "rb").read()
assert data == b"R" * 1200 + b"\n", (len(data), data[:16], data[-16:])
PY

printf '#!/bin/sh\nexit 7\n' > "$REPO_WC2/.git/hooks/post-checkout"
chmod +x "$REPO_WC2/.git/hooks/post-checkout"
HOOK_RC=0
"$CLEFT_BIN" -C "$REPO_WC2" add -q -d "$TMP_ROOT/wt_hook_fail" HEAD || HOOK_RC=$?
assert_eq "$HOOK_RC" "7" "failing post-checkout exit code propagated"
rm -f "$REPO_WC2/.git/hooks/post-checkout"
pass "38 filtered config.worktree, long --reason without over-read, and post-checkout exit propagation"

# 39. -b upstream tracking, -B branch reflog, and delegated --json metadata
REPO_TRK="$TMP_ROOT/repo_trk"
mkdir -p "$REPO_TRK"
git -C "$REPO_TRK" init -b main -q
printf "t1\n" > "$REPO_TRK/a.txt"
git -C "$REPO_TRK" add a.txt
git -C "$REPO_TRK" commit -q -m "c1"
printf "t2\n" > "$REPO_TRK/a.txt"
git -C "$REPO_TRK" add a.txt
git -C "$REPO_TRK" commit -q -m "c2"
git -C "$REPO_TRK" update-ref refs/remotes/origin/feat HEAD
git -C "$REPO_TRK" config remote.origin.url /tmp/fake-origin
git -C "$REPO_TRK" config remote.origin.fetch "+refs/heads/*:refs/remotes/origin/*"
"$CLEFT_BIN" -C "$REPO_TRK" add -q -b feat "$TMP_ROOT/wt_trk" origin/feat
assert_clean_worktree "$TMP_ROOT/wt_trk" "-b upstream tracking"
assert_eq "$(git -C "$REPO_TRK" config --get branch.feat.remote)" "origin" "upstream remote configured"
assert_eq "$(git -C "$REPO_TRK" config --get branch.feat.merge)" "refs/heads/feat" "upstream merge configured"

git -C "$REPO_TRK" config core.logAllRefUpdates true
git -C "$REPO_TRK" branch resetlog HEAD~1
"$CLEFT_BIN" -C "$REPO_TRK" add -q -B resetlog "$TMP_ROOT/wt_resetlog" HEAD
REFLOG_CNT="$(git -C "$REPO_TRK" reflog show resetlog | wc -l | tr -d ' ')"
[ "$REFLOG_CNT" -ge 2 ] || fail "-B must append branch reflog entry (got $REFLOG_CNT lines)"

J_DEL="$("$CLEFT_BIN" -C "$REPO_TRK" add --json --no-checkout -b del_json "$TMP_ROOT/wt_del_json" HEAD)"
python3 - "$J_DEL" "$(git -C "$REPO_TRK" rev-parse HEAD)" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["backend"] == "git", d
assert d["commit"] == sys.argv[2], d
assert d["branch"] == "del_json" and d["detached"] is False, d
PY
pass "39 -b upstream tracking, -B branch reflog, and delegated --json metadata"

# 40. core.symlinks=false, GIT_CONFIG_COUNT, GIT_CONFIG_PARAMETERS, and includeIf.onbranch
REPO_SYM="$TMP_ROOT/repo_sym"
mkdir -p "$REPO_SYM"
git -C "$REPO_SYM" init -b main -q
printf "target-content\n" > "$REPO_SYM/a.txt"
ln -s a.txt "$REPO_SYM/link.txt"
git -C "$REPO_SYM" add a.txt link.txt
git -C "$REPO_SYM" commit -q -m "sym"
sleep 1
touch "$REPO_SYM/.git/index"

GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=core.symlinks GIT_CONFIG_VALUE_0=false \
    "$CLEFT_BIN" -C "$REPO_SYM" add -q -d "$TMP_ROOT/wt_sym_cnt" HEAD
[ ! -L "$TMP_ROOT/wt_sym_cnt/link.txt" ] && [ -f "$TMP_ROOT/wt_sym_cnt/link.txt" ] || fail "GIT_CONFIG_COUNT core.symlinks=false failed"
assert_eq "$(cat "$TMP_ROOT/wt_sym_cnt/link.txt")" "a.txt" "symlink materialized as file via GIT_CONFIG_COUNT"

GIT_CONFIG_PARAMETERS="'core.symlinks=false'" \
    "$CLEFT_BIN" -C "$REPO_SYM" add -q -d "$TMP_ROOT/wt_sym_prm" HEAD
[ ! -L "$TMP_ROOT/wt_sym_prm/link.txt" ] && [ -f "$TMP_ROOT/wt_sym_prm/link.txt" ] || fail "GIT_CONFIG_PARAMETERS core.symlinks=false failed"

printf '[core]\n\tsymlinks = false\n' > "$TMP_ROOT/onbranch_sym.cfg"
git -C "$REPO_SYM" config includeIf.onbranch:nosym.path "$TMP_ROOT/onbranch_sym.cfg"
git -C "$REPO_SYM" branch nosym HEAD
git -C "$REPO_SYM" branch yessym HEAD
"$CLEFT_BIN" -C "$REPO_SYM" add -q "$TMP_ROOT/wt_onbranch_no" nosym
"$CLEFT_BIN" -C "$REPO_SYM" add -q "$TMP_ROOT/wt_onbranch_yes" yessym
[ ! -L "$TMP_ROOT/wt_onbranch_no/link.txt" ] && [ -f "$TMP_ROOT/wt_onbranch_no/link.txt" ] || fail "includeIf.onbranch:nosym not applied"
[ -L "$TMP_ROOT/wt_onbranch_yes/link.txt" ] || fail "includeIf.onbranch:nosym leaked to yessym"
pass "40 core.symlinks=false, GIT_CONFIG_COUNT, GIT_CONFIG_PARAMETERS, and includeIf.onbranch"

# 41. Hybrid APFS 0555 directory extra-file cleanup, restrictive umask 077, and FIFO donor guard
REPO_APFS="$TMP_ROOT/repo_apfs_edge"
mkdir -p "$REPO_APFS/sub/ro"
git -C "$REPO_APFS" init -b main -q
for i in $(seq 1 32); do
    printf "keep %d\n" "$i" > "$REPO_APFS/sub/ro/k${i}.txt"
done
printf "extra-to-remove\n" > "$REPO_APFS/sub/ro/extra.txt"
git -C "$REPO_APFS" add sub
git -C "$REPO_APFS" commit -q -m "c1"
git -C "$REPO_APFS" branch with_extra HEAD
git -C "$REPO_APFS" rm -q sub/ro/extra.txt
git -C "$REPO_APFS" commit -q -m "c2"
git -C "$REPO_APFS" checkout -q with_extra
chmod 0555 "$REPO_APFS/sub/ro"
sleep 1
touch "$REPO_APFS/.git/index"

"$CLEFT_BIN" -C "$REPO_APFS" add -q -d "$TMP_ROOT/wt_ro_hybrid" main
[ ! -e "$TMP_ROOT/wt_ro_hybrid/sub/ro/extra.txt" ] || fail "extra file retained inside 0555 hybrid-cloned dir"
assert_clean_worktree "$TMP_ROOT/wt_ro_hybrid" "hybrid 0555 dir cleanup"
chmod 0755 "$REPO_APFS/sub/ro"

(umask 077 && "$CLEFT_BIN" -C "$REPO_APFS" add -q -d "$TMP_ROOT/wt_umask077" main)
assert_clean_worktree "$TMP_ROOT/wt_umask077" "restrictive umask 077"
if [ "$(uname -s)" = "Darwin" ]; then
    assert_eq "$(stat -f %Lp "$TMP_ROOT/wt_umask077/sub/ro")" "700" "umask 077 dir mode"
    assert_eq "$(stat -f %Lp "$TMP_ROOT/wt_umask077/sub/ro/k1.txt")" "600" "umask 077 file mode"
fi

rm -f "$REPO_APFS/sub/ro/k1.txt"
mkfifo "$REPO_APFS/sub/ro/k1.txt"
"$CLEFT_BIN" -C "$REPO_APFS" add -q --verify=hash -d "$TMP_ROOT/wt_fifo_donor" main
assert_clean_worktree "$TMP_ROOT/wt_fifo_donor" "FIFO donor replacement"
assert_eq "$(cat "$TMP_ROOT/wt_fifo_donor/sub/ro/k1.txt")" "keep 1" "FIFO donor replaced with blob"
rm -f "$REPO_APFS/sub/ro/k1.txt"
pass "41 hybrid 0555 dir cleanup, restrictive umask 077, and FIFO donor non-blocking guard"

# 42. Nested bare repo skipped in .worktreeinclude
REPO_BAREINC="$TMP_ROOT/repo_bareinc"
mkdir -p "$REPO_BAREINC"
git -C "$REPO_BAREINC" init -b main -q
printf "cache/\n" > "$REPO_BAREINC/.gitignore"
printf "cache/\n" > "$REPO_BAREINC/.worktreeinclude"
git -C "$REPO_BAREINC" add .gitignore .worktreeinclude
git -C "$REPO_BAREINC" commit -q -m "inc"
git init --bare -q "$REPO_BAREINC/cache/nested.git"
printf "ok\n" > "$REPO_BAREINC/cache/keep.txt"
sleep 1
touch "$REPO_BAREINC/.git/index"
"$CLEFT_BIN" -C "$REPO_BAREINC" add -q -d "$TMP_ROOT/wt_bareinc" HEAD
assert_clean_worktree "$TMP_ROOT/wt_bareinc" "nested bare repo skip"
[ ! -e "$TMP_ROOT/wt_bareinc/cache/nested.git" ] || fail "nested bare repo must be skipped by .worktreeinclude"
assert_eq "$(cat "$TMP_ROOT/wt_bareinc/cache/keep.txt")" "ok" "normal cache file included"
pass "42 nested bare repo skipped in .worktreeinclude"

# 43. Reftable repository implicit checkout parity
REPO_RT="$TMP_ROOT/repo_rt"
mkdir -p "$REPO_RT"
if git -C "$REPO_RT" init --ref-format=reftable -b main -q 2>/dev/null; then
    printf "v1\n" > "$REPO_RT/a.txt"
    git -C "$REPO_RT" add a.txt
    git -C "$REPO_RT" commit -q -m "c1"
    git -C "$REPO_RT" branch rt_old HEAD
    printf "v2\n" > "$REPO_RT/a.txt"
    git -C "$REPO_RT" add a.txt
    git -C "$REPO_RT" commit -q -m "c2"
    J_RT="$("$CLEFT_BIN" -C "$REPO_RT" add --json "$TMP_ROOT/rt_old")"
    assert_clean_worktree "$TMP_ROOT/rt_old" "reftable implicit branch checkout"
    assert_eq "$(cat "$TMP_ROOT/rt_old/a.txt")" "v1" "reftable checked out rt_old content"
    python3 - "$J_RT" "$(git -C "$REPO_RT" rev-parse rt_old)" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["commit"] == sys.argv[2] and d["branch"] == "rt_old" and d["detached"] is False, d
PY
    pass "43 reftable repository implicit branch checkout and JSON metadata"
else
    skip_git "43 reftable (git lacks --ref-format=reftable)"
fi

# 44. worktree.guessRemote=true with delegated registration and implicit remote DWIM
REPO_GR_REM="$TMP_ROOT/repo_gr_rem"
mkdir -p "$REPO_GR_REM"
git -C "$REPO_GR_REM" init -b main -q
printf "v1\n" > "$REPO_GR_REM/f"
git -C "$REPO_GR_REM" add f
git -C "$REPO_GR_REM" commit -q -m "c1"
git -C "$REPO_GR_REM" checkout -q -b topic
git -C "$REPO_GR_REM" commit -q --allow-empty -m "topic-v1"
git -C "$REPO_GR_REM" checkout -q main
printf "v2\n" > "$REPO_GR_REM/f"
git -C "$REPO_GR_REM" add f
git -C "$REPO_GR_REM" commit -q -m "main-v2"

REPO_GR_LOC="$TMP_ROOT/repo_gr_loc"
git clone -q "$REPO_GR_REM" "$REPO_GR_LOC"
git -C "$REPO_GR_LOC" config worktree.guessRemote true
GR_REL_FLAG=""
if (git worktree add -h 2>&1 || true) | grep -q -- "--relative-paths"; then
    GR_REL_FLAG="--relative-paths"
fi
mkdir -p "$TMP_ROOT/gr_out"
"$CLEFT_BIN" -C "$REPO_GR_LOC" add -q $GR_REL_FLAG "$TMP_ROOT/gr_out/topic"
assert_eq "$(git -C "$TMP_ROOT/gr_out/topic" show HEAD:f)" "v1" "guessRemote HEAD:f"
assert_eq "$(cat "$TMP_ROOT/gr_out/topic/f")" "v1" "guessRemote disk f"
assert_clean_worktree "$TMP_ROOT/gr_out/topic" "guessRemote with delegated registration"

REPO_GR_LOC2="$TMP_ROOT/repo_gr_loc2"
git clone -q "$REPO_GR_REM" "$REPO_GR_LOC2"
"$CLEFT_BIN" -C "$REPO_GR_LOC2" add -q "$TMP_ROOT/wt_dwim_topic" topic
assert_eq "$(git -C "$TMP_ROOT/wt_dwim_topic" show HEAD:f)" "v1" "implicit remote DWIM HEAD:f"
assert_eq "$(cat "$TMP_ROOT/wt_dwim_topic/f")" "v1" "implicit remote DWIM disk f"
assert_eq "$(git -C "$TMP_ROOT/wt_dwim_topic" symbolic-ref --short HEAD)" "topic" "implicit remote DWIM branch"
assert_clean_worktree "$TMP_ROOT/wt_dwim_topic" "implicit remote DWIM"
pass "44 worktree.guessRemote=true with delegated registration and implicit remote DWIM"

# 45. Modern GIT_CONFIG_PARAMETERS 'key'='value' quoting via git -c
REPO_GCP="$TMP_ROOT/repo_gcp"
mkdir -p "$REPO_GCP"
git -C "$REPO_GCP" init -b main -q
printf "hi\n" > "$REPO_GCP/target"
ln -s target "$REPO_GCP/link"
git -C "$REPO_GCP" add target link
git -C "$REPO_GCP" commit -q -m "init"
mkdir -p "$REPO_GCP/.git/hooks"
printf '#!/bin/sh\nexit 42\n' > "$REPO_GCP/.git/hooks/post-checkout"
chmod +x "$REPO_GCP/.git/hooks/post-checkout"
GCP_BIN="$TMP_ROOT/gcp_bin"
mkdir -p "$GCP_BIN"
ln -sf "$CLEFT_BIN" "$GCP_BIN/git-cleft"
GIT_CONFIG_GLOBAL=/dev/null PATH="$GCP_BIN:$PATH"     git -C "$REPO_GCP" -c core.symlinks=false -c core.hooksPath=/dev/null cleft add -q -d "$TMP_ROOT/wt_gcp" HEAD
[ ! -L "$TMP_ROOT/wt_gcp/link" ] && [ -f "$TMP_ROOT/wt_gcp/link" ] || fail "git -c core.symlinks=false must materialize regular file"
assert_eq "$(cat "$TMP_ROOT/wt_gcp/link")" "target" "git -c symlink file content"
pass "45 GIT_CONFIG_PARAMETERS 'key'='value' quoting via git -c"

# 46. Branch-in-use guard from .git/ cwd, active git bisect, and git rebase --update-refs
REPO_BIU="$TMP_ROOT/repo_biu"
mkdir -p "$REPO_BIU"
git -C "$REPO_BIU" init -b main -q
printf "1\n" > "$REPO_BIU/x"
git -C "$REPO_BIU" add x && git -C "$REPO_BIU" commit -q -m "c1"
printf "2\n" > "$REPO_BIU/x"
git -C "$REPO_BIU" add x && git -C "$REPO_BIU" commit -q -m "c2"
git -C "$REPO_BIU" branch sub HEAD
printf "3\n" > "$REPO_BIU/x"
git -C "$REPO_BIU" add x && git -C "$REPO_BIU" commit -q -m "c3"
git -C "$REPO_BIU" worktree add -q -d "$TMP_ROOT/wt_biu_donor" HEAD

BIU_RC=0
(cd "$REPO_BIU/.git" && "$CLEFT_BIN" add -B main "$TMP_ROOT/wt_biu_gitdir" HEAD 2>/dev/null) || BIU_RC=$?
assert_eq "$BIU_RC" "128" "branch-in-use from .git/ cwd must refuse -B main"

git -C "$REPO_BIU" bisect start HEAD HEAD~2 >/dev/null 2>&1
BIU_RC=0
"$CLEFT_BIN" -C "$REPO_BIU" add "$TMP_ROOT/wt_biu_bisect" main 2>/dev/null || BIU_RC=$?
assert_eq "$BIU_RC" "128" "branch-in-use during git bisect must refuse main"
git -C "$REPO_BIU" bisect reset >/dev/null 2>&1

if (git rebase -h 2>&1 || true) | grep -q -- "--update-refs"; then
    GIT_SEQUENCE_EDITOR='sed -i.bak "1s/^pick/edit/"' git -C "$REPO_BIU" rebase -i --update-refs HEAD~2 >/dev/null 2>&1
    BIU_RC=0
    "$CLEFT_BIN" -C "$REPO_BIU" add -B sub "$TMP_ROOT/wt_biu_ur" HEAD 2>/dev/null || BIU_RC=$?
    assert_eq "$BIU_RC" "128" "branch-in-use during git rebase --update-refs must refuse -B sub"
    git -C "$REPO_BIU" rebase --abort >/dev/null 2>&1
fi
if [ "$EUID" -ne 0 ]; then
    git -C "$REPO_BIU" worktree add -q "$TMP_ROOT/wt_biu_sub" sub
    for target in wt_biu_sub wt_biu_sub/HEAD; do
        (
            admin="$REPO_BIU/.git/worktrees/$target"
            trap 'chmod u+rwX "$admin"' EXIT
            chmod 000 "$admin"
            BIU_RC=0
            "$CLEFT_BIN" -C "$REPO_BIU" add -B sub "$TMP_ROOT/wt_biu_duplicate" HEAD 2>/dev/null || BIU_RC=$?
            assert_eq "$BIU_RC" "128" "add -B with unreadable $target"
            assert_eq "$(git -C "$REPO_BIU" rev-parse sub)" "$(git -C "$REPO_BIU" rev-parse HEAD~1)" "sub must not move"
            [ ! -e "$TMP_ROOT/wt_biu_duplicate" ] && [ ! -e "$REPO_BIU/.git/worktrees/wt_biu_duplicate" ] || fail "duplicate worktree for sub"
        )
    done
fi
pass "46 branch-in-use guard from .git/ cwd, git bisect, and git rebase --update-refs"

# 47. Mutually exclusive --detach and -b/-B rejected with exit 128
for flag_pair in "-d -b mx1" "-b mx2 -d" "-d -B mx3" "-b mx4 -B mx5" "-db mx6"; do
    MX_RC=0
    # shellcheck disable=SC2086
    "$CLEFT_BIN" -C "$REPO_BIU" add $flag_pair "$TMP_ROOT/wt_mx" HEAD 2>/dev/null || MX_RC=$?
    assert_eq "$MX_RC" "128" "mutually exclusive flags ($flag_pair) must exit 128"
done
pass "47 mutually exclusive --detach and -b/-B flags rejected with exit 128"

# 48. post-checkout hook env isolation, --json safety, and delegated --json with GIT_DIR
REPO_HK="$TMP_ROOT/repo_hk"
REPO_HK_OTHER="$TMP_ROOT/repo_hk_other"
mkdir -p "$REPO_HK" "$REPO_HK_OTHER"
git -C "$REPO_HK" init -b main -q
printf "1\n" > "$REPO_HK/a"
git -C "$REPO_HK" add a && git -C "$REPO_HK" commit -q -m "c1"
printf "2\n" > "$REPO_HK/a"
git -C "$REPO_HK" add a && git -C "$REPO_HK" commit -q -m "c2"
git -C "$REPO_HK_OTHER" init -b otherbr -q
printf "o\n" > "$REPO_HK_OTHER/o"
git -C "$REPO_HK_OTHER" add o && git -C "$REPO_HK_OTHER" commit -q -m "o1"

mkdir -p "$REPO_HK/.git/hooks"
cat > "$REPO_HK/.git/hooks/post-checkout" <<EOF
#!/bin/sh
echo "HOOK_OUT GIT_DIR=${GIT_DIR:-unset} GIT_WORK_TREE=${GIT_WORK_TREE:-unset} OTHER=$(git -C "$REPO_HK_OTHER" symbolic-ref --short HEAD)"
exit 0
EOF
chmod +x "$REPO_HK/.git/hooks/post-checkout"
J_HK_OK="$("$CLEFT_BIN" -C "$REPO_HK" add --json -d "$TMP_ROOT/wt_hk_ok" HEAD 2>"$TMP_ROOT/hk_ok.err")"
python3 - "$J_HK_OK" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["backend"] == "cleft", d
PY
grep -q "GIT_DIR=unset GIT_WORK_TREE=unset OTHER=otherbr" "$TMP_ROOT/hk_ok.err" || fail "post-checkout hook leaked GIT_DIR/GIT_WORK_TREE or stdout"

printf '#!/bin/sh\necho "HOOK_FAIL_OUT"\nexit 7\n' > "$REPO_HK/.git/hooks/post-checkout"
chmod +x "$REPO_HK/.git/hooks/post-checkout"
HK_FAIL_RC=0
J_HK_FAIL="$("$CLEFT_BIN" -C "$REPO_HK" add --json -d "$TMP_ROOT/wt_hk_fail" HEAD 2>"$TMP_ROOT/hk_fail.err")" || HK_FAIL_RC=$?
assert_eq "$HK_FAIL_RC" "7" "failing post-checkout under --json must exit 7"
python3 - "$J_HK_FAIL" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is False and d["exit_code"] == 7, d
PY
grep -q "HOOK_FAIL_OUT" "$TMP_ROOT/hk_fail.err" || fail "failing hook stdout must go to stderr under --json"
printf '#!/bin/sh\nkill -TERM "$ADD_PID"\n' > "$REPO_HK/.git/hooks/post-checkout"
HK_CANCEL_RC=0
sh -c 'export ADD_PID=$$; exec "$@"' sh "$CLEFT_BIN" -C "$REPO_HK" add -q -d "$TMP_ROOT/wt_hk_cancel" HEAD || HK_CANCEL_RC=$?
assert_eq "$HK_CANCEL_RC" 143 "SIGTERM during post-checkout"
rm -f "$REPO_HK/.git/hooks/post-checkout"

HK_C1="$(git -C "$REPO_HK" rev-parse HEAD~1)"
J_GITDIR="$(GIT_DIR="$REPO_HK/.git" "$CLEFT_BIN" add --json -d "$TMP_ROOT/wt_hk_gitdir" HEAD~1)"
python3 - "$J_GITDIR" "$HK_C1" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["commit"] == sys.argv[2] and d["branch"] is None and d["detached"] is True, d
PY
pass "48 post-checkout env isolation, --json hook contract, and delegated --json with GIT_DIR"

# 49. Per-worktree ORIG_HEAD, refs/heads/ detach, @ in branch name, and includeIf.gitdir+onbranch
REPO_RF="$TMP_ROOT/repo_rf"
mkdir -p "$REPO_RF"
git -C "$REPO_RF" init -b main -q
printf "1\n" > "$REPO_RF/target"
ln -s target "$REPO_RF/link"
git -C "$REPO_RF" add target link && git -C "$REPO_RF" commit -q -m "c1"
printf "2\n" > "$REPO_RF/target"
git -C "$REPO_RF" add target && git -C "$REPO_RF" commit -q -m "c2"
printf "3\n" > "$REPO_RF/target"
git -C "$REPO_RF" add target && git -C "$REPO_RF" commit -q -m "c3"

git -C "$REPO_RF" worktree add -q -b wt_orig "$TMP_ROOT/wt_rf_orig" HEAD~1
git -C "$REPO_RF" reset --hard HEAD~1 >/dev/null
git -C "$TMP_ROOT/wt_rf_orig" reset --hard HEAD~1 >/dev/null
WT_ORIG_OID="$(git -C "$TMP_ROOT/wt_rf_orig" rev-parse ORIG_HEAD)"
"$CLEFT_BIN" -C "$TMP_ROOT/wt_rf_orig" add -q -d "$TMP_ROOT/wt_rf_from_orig" ORIG_HEAD
assert_eq "$(git -C "$TMP_ROOT/wt_rf_from_orig" rev-parse HEAD)" "$WT_ORIG_OID" "per-worktree ORIG_HEAD must resolve from worktree git_dir"

"$CLEFT_BIN" -C "$REPO_RF" add -q "$TMP_ROOT/wt_rf_fullref" refs/heads/main
if git -C "$TMP_ROOT/wt_rf_fullref" symbolic-ref -q HEAD >/dev/null 2>&1; then
    fail "refs/heads/main must detach HEAD"
fi
assert_eq "$(git -C "$TMP_ROOT/wt_rf_fullref" rev-parse HEAD)" "$(git -C "$REPO_RF" rev-parse main)" "refs/heads/main commit"

git -C "$REPO_RF" branch "user@company" HEAD
"$CLEFT_BIN" -C "$REPO_RF" add -q "$TMP_ROOT/wt_rf_at" "user@company"
assert_eq "$(git -C "$TMP_ROOT/wt_rf_at" symbolic-ref --short HEAD)" "user@company" "@ in branch name must check out branch"

REAL_RF="$(cd "$REPO_RF" && pwd -P)"
printf '[cleft]\n\tautoInclude = false\n' > "$TMP_ROOT/rf_gitdir.cfg"
printf '[core]\n\tsymlinks = false\n' > "$TMP_ROOT/rf_nosym.cfg"
cat > "$TMP_ROOT/rf_global.cfg" <<EOF
[includeIf "gitdir:$REAL_RF/"]
	path = $TMP_ROOT/rf_gitdir.cfg
[includeIf "onbranch:main"]
	path = $TMP_ROOT/rf_nosym.cfg
[includeIf "onbranch:feat_nosym"]
	path = $TMP_ROOT/rf_nosym.cfg
EOF
GIT_CONFIG_GLOBAL="$TMP_ROOT/rf_global.cfg" "$CLEFT_BIN" -C "$REPO_RF" add -q -b feat_sym "$TMP_ROOT/wt_rf_sym" HEAD
[ -L "$TMP_ROOT/wt_rf_sym/link" ] || fail "includeIf.onbranch:main leaked into feat_sym alongside gitdir:"
GIT_CONFIG_GLOBAL="$TMP_ROOT/rf_global.cfg" "$CLEFT_BIN" -C "$REPO_RF" add -q -b feat_nosym "$TMP_ROOT/wt_rf_nosym" HEAD
[ ! -L "$TMP_ROOT/wt_rf_nosym/link" ] && [ -f "$TMP_ROOT/wt_rf_nosym/link" ] || fail "includeIf.onbranch:feat_nosym did not apply alongside gitdir:"
pass "49 per-worktree ORIG_HEAD, refs/heads/ detach, @ branch name, and includeIf.gitdir+onbranch"

# 50. Concurrent branch update, ambiguous -b/-B start point, missing linked ORIG_HEAD, --reason without --lock
REPO_R50="$TMP_ROOT/repo_r50"
mkdir -p "$REPO_R50"
git -C "$REPO_R50" init -b main -q
printf "one\n" > "$REPO_R50/marker.txt"
git -C "$REPO_R50" add marker.txt && git -C "$REPO_R50" commit -q -m "one"
git -C "$REPO_R50" branch topic HEAD
printf "two\n" > "$REPO_R50/marker.txt"
git -C "$REPO_R50" add marker.txt && git -C "$REPO_R50" commit -q -m "two"
printf "three\n" > "$REPO_R50/marker.txt"
git -C "$REPO_R50" add marker.txt && git -C "$REPO_R50" commit -q -m "three"

python3 - "$CLEFT_BIN" "$REPO_R50" "$TMP_ROOT/wt_r50_race" <<'PY'
import fcntl, json, os, subprocess, sys, time
cleft, repo, dest = sys.argv[1:]
path = os.path.realpath(repo) + "/.git/cleft-worktree.lock"
with open(path, "w") as lock:
    fcntl.flock(lock, fcntl.LOCK_EX)
    print(f"pid={os.getpid()} started={int(time.time())}", file=lock, flush=True)
    blocked = subprocess.run([cleft, "-C", repo, "add", "--json", dest, "topic"],
                             capture_output=True, text=True, timeout=15)
    assert blocked.returncode == 128 and not os.path.exists(dest), blocked
    error = json.loads(blocked.stdout)["error"]
    assert path in error and f"pid={os.getpid()}" in error and "alive" in error, error
    lock.seek(0)
    lock.truncate()
    stale = subprocess.Popen(["true"])
    stale.wait()
    print(stale.pid, file=lock, flush=True)
    add = subprocess.Popen([cleft, "-C", repo, "add", "-q", dest, "topic"])
    try:
        add.wait(timeout=0.25)
        raise AssertionError("add completed under the registration lock")
    except subprocess.TimeoutExpired:
        assert not os.path.exists(dest)
    subprocess.check_call(["git", "-C", repo, "branch", "-f", "topic", "main"])
    fcntl.flock(lock, fcntl.LOCK_UN)
    assert add.wait(timeout=10) == 0
    assert os.path.samestat(os.fstat(lock.fileno()), os.stat(path))
PY
assert_clean_worktree "$TMP_ROOT/wt_r50_race" "concurrent branch update must yield clean worktree"
assert_eq "$(git -C "$TMP_ROOT/wt_r50_race" log -1 --format=%s HEAD)" "three" "concurrent branch update HEAD"
assert_eq "$(cat "$TMP_ROOT/wt_r50_race/marker.txt")" "three" "concurrent branch update working tree"

git -C "$REPO_R50" branch release HEAD
git -C "$REPO_R50" tag release HEAD~1
git -C "$REPO_R50" branch hotfix HEAD~1
HOTFIX_OID="$(git -C "$REPO_R50" rev-parse hotfix)"
set +e
"$CLEFT_BIN" -C "$REPO_R50" add -q -B hotfix "$TMP_ROOT/wt_r50_amb_B" release 2>/dev/null
RC_AMB_B=$?
"$CLEFT_BIN" -C "$REPO_R50" add -q -b newamb "$TMP_ROOT/wt_r50_amb_b" release 2>/dev/null
RC_AMB_b=$?
set -e
[ "$RC_AMB_B" -ne 0 ] || fail "ambiguous -B start point must fail"
[ "$RC_AMB_b" -ne 0 ] || fail "ambiguous -b start point must fail"
assert_eq "$(git -C "$REPO_R50" rev-parse hotfix)" "$HOTFIX_OID" "ambiguous -B must not reset existing branch"
[ ! -e "$TMP_ROOT/wt_r50_amb_B" ] || fail "ambiguous -B left worktree behind"

git -C "$REPO_R50" reset --hard HEAD~1 >/dev/null
git -C "$REPO_R50" worktree add -q -b wt50 "$TMP_ROOT/wt_r50_linked" HEAD
rm -f "$REPO_R50/.git/worktrees/wt_r50_linked/ORIG_HEAD"
set +e
"$CLEFT_BIN" -C "$TMP_ROOT/wt_r50_linked" add -q -d "$TMP_ROOT/wt_r50_orig" ORIG_HEAD 2>/dev/null
RC_ORIG_MISS=$?
set -e
assert_eq "$RC_ORIG_MISS" "128" "missing linked ORIG_HEAD must exit 128"
[ ! -e "$TMP_ROOT/wt_r50_orig" ] || fail "missing linked ORIG_HEAD created worktree"

set +e
"$CLEFT_BIN" -C "$REPO_R50" add --reason lonely "$TMP_ROOT/wt_r50_reason" -b r50_r HEAD 2>/dev/null
RC_REASON=$?
set -e
assert_eq "$RC_REASON" "128" "--reason without --lock must exit 128"
[ ! -e "$TMP_ROOT/wt_r50_reason" ] || fail "--reason without --lock created worktree"
pass "50 concurrent branch update, ambiguous -b/-B, missing linked ORIG_HEAD, and --reason guard"

# 51. Source includeIf.onbranch, checkout.defaultRemote, autoSetupMerge simple/inherit, full remote tracking, and -/@{-1}
REPO_R51_O="$TMP_ROOT/repo_r51_o"
REPO_R51_U="$TMP_ROOT/repo_r51_u"
REPO_R51="$TMP_ROOT/repo_r51"
mkdir -p "$REPO_R51_O"
git -C "$REPO_R51_O" init -b main -q
printf "base\n" > "$REPO_R51_O/f.txt"
git -C "$REPO_R51_O" add f.txt && git -C "$REPO_R51_O" commit -q -m "base"
git -C "$REPO_R51_O" checkout -q -b topic
printf "origin-val\n" > "$REPO_R51_O/f.txt"
git -C "$REPO_R51_O" add f.txt && git -C "$REPO_R51_O" commit -q -m "orig"
git -C "$REPO_R51_O" checkout -q main
git clone -q "$REPO_R51_O" "$REPO_R51_U"
git -C "$REPO_R51_U" checkout -q -b topic origin/topic
printf "upstream-val\n" > "$REPO_R51_U/f.txt"
git -C "$REPO_R51_U" add f.txt && git -C "$REPO_R51_U" commit -q -m "up"
git -C "$REPO_R51_U" checkout -q main
git clone -q "$REPO_R51_O" "$REPO_R51"
git -C "$REPO_R51" remote add upstream "$REPO_R51_U"
git -C "$REPO_R51" fetch -q --all

mkdir -p "$TMP_ROOT/r51_hooks_main" "$TMP_ROOT/r51_hooks_topic"
printf '#!/bin/sh\necho MAIN >> "%s"\n' "$TMP_ROOT/r51_hook.log" > "$TMP_ROOT/r51_hooks_main/post-checkout"
printf '#!/bin/sh\necho TOPIC >> "%s"\n' "$TMP_ROOT/r51_hook.log" > "$TMP_ROOT/r51_hooks_topic/post-checkout"
chmod +x "$TMP_ROOT/r51_hooks_main/post-checkout" "$TMP_ROOT/r51_hooks_topic/post-checkout"
cat > "$TMP_ROOT/r51_onmain.cfg" <<EOF
[core]
	hooksPath = $TMP_ROOT/r51_hooks_main
[worktree]
	guessRemote = true
[checkout]
	defaultRemote = upstream
EOF
printf '[core]\n\thooksPath = %s\n' "$TMP_ROOT/r51_hooks_topic" > "$TMP_ROOT/r51_ontopic.cfg"
cat > "$TMP_ROOT/r51_global.cfg" <<EOF
[includeIf "onbranch:main"]
	path = $TMP_ROOT/r51_onmain.cfg
[includeIf "onbranch:topic"]
	path = $TMP_ROOT/r51_ontopic.cfg
EOF
rm -f "$TMP_ROOT/r51_hook.log"
mkdir -p "$TMP_ROOT/r51_wt"
GIT_CONFIG_GLOBAL="$TMP_ROOT/r51_global.cfg" "$CLEFT_BIN" -C "$REPO_R51" add -q "$TMP_ROOT/r51_wt/topic"
assert_eq "$(cat "$TMP_ROOT/r51_wt/topic/f.txt")" "upstream-val" "onbranch:main guessRemote+defaultRemote"
assert_eq "$(git -C "$TMP_ROOT/r51_wt/topic" rev-parse --abbrev-ref '@{u}')" "upstream/topic" "onbranch:main upstream"
assert_eq "$(cat "$TMP_ROOT/r51_hook.log")" "MAIN" "post-checkout uses source branch hooksPath"
git -C "$REPO_R51" worktree remove -f "$TMP_ROOT/r51_wt/topic"
git -C "$REPO_R51" branch -D topic >/dev/null

git -C "$REPO_R51" config checkout.defaultRemote upstream
"$CLEFT_BIN" -C "$REPO_R51" add -q "$TMP_ROOT/wt_r51_def" topic
assert_eq "$(cat "$TMP_ROOT/wt_r51_def/f.txt")" "upstream-val" "two-remote DWIM uses checkout.defaultRemote"
assert_eq "$(git -C "$TMP_ROOT/wt_r51_def" rev-parse --abbrev-ref '@{u}')" "upstream/topic" "two-remote DWIM upstream"
git -C "$REPO_R51" worktree remove -f "$TMP_ROOT/wt_r51_def"
git -C "$REPO_R51" branch -D topic >/dev/null

git -C "$REPO_R51" config branch.autoSetupMerge simple
"$CLEFT_BIN" -C "$REPO_R51" add -q -b other "$TMP_ROOT/wt_r51_s1" origin/topic
if git -C "$TMP_ROOT/wt_r51_s1" rev-parse --abbrev-ref '@{u}' >/dev/null 2>&1; then
    fail "autoSetupMerge=simple must not track mismatched branch name"
fi
"$CLEFT_BIN" -C "$REPO_R51" add -q -b topic "$TMP_ROOT/wt_r51_s2" origin/topic
assert_eq "$(git -C "$TMP_ROOT/wt_r51_s2" rev-parse --abbrev-ref '@{u}')" "origin/topic" "autoSetupMerge=simple tracks matching name"

git -C "$REPO_R51" config branch.autoSetupMerge inherit
"$CLEFT_BIN" -C "$REPO_R51" add -q -b inh1 "$TMP_ROOT/wt_r51_i1" main
assert_eq "$(git -C "$TMP_ROOT/wt_r51_i1" rev-parse --abbrev-ref '@{u}')" "origin/main" "autoSetupMerge=inherit copies upstream"
"$CLEFT_BIN" -C "$REPO_R51" add -q -b inh2 "$TMP_ROOT/wt_r51_i2" origin/topic 2>/dev/null
if git -C "$TMP_ROOT/wt_r51_i2" rev-parse --abbrev-ref '@{u}' >/dev/null 2>&1; then
    fail "autoSetupMerge=inherit from remote ref must not track"
fi

git -C "$REPO_R51" config branch.autoSetupMerge true
"$CLEFT_BIN" -C "$REPO_R51" add -q -b fullref "$TMP_ROOT/wt_r51_full" refs/remotes/origin/main
assert_eq "$(git -C "$TMP_ROOT/wt_r51_full" rev-parse --abbrev-ref '@{u}')" "origin/main" "refs/remotes/ start point keeps tracking"

git -C "$REPO_R51" checkout -q -b prevbr
git -C "$REPO_R51" checkout -q main
"$CLEFT_BIN" -C "$REPO_R51" add -q "$TMP_ROOT/wt_r51_dash" -
assert_eq "$(git -C "$TMP_ROOT/wt_r51_dash" symbolic-ref HEAD)" "refs/heads/prevbr" "'-' attaches previous branch"
git -C "$REPO_R51" worktree remove -f "$TMP_ROOT/wt_r51_dash"
"$CLEFT_BIN" -C "$REPO_R51" add -q "$TMP_ROOT/wt_r51_atprev" '@{-1}'
assert_eq "$(git -C "$TMP_ROOT/wt_r51_atprev" symbolic-ref HEAD)" "refs/heads/prevbr" "'@{-1}' attaches previous branch"
pass "51 source onbranch config, defaultRemote, autoSetupMerge simple/inherit, refs/remotes tracking, and -/@{-1}"

# 52. post-index-change hook, dest includeIf.gitdir, env precedence, GIT_CONFIG_SYSTEM, and core.autocrlf=yes
REPO_R52="$TMP_ROOT/repo_r52"
mkdir -p "$REPO_R52"
git -C "$REPO_R52" init -b main -q
printf "hello\nworld\n" > "$REPO_R52/t.txt"
ln -s t.txt "$REPO_R52/link"
git -C "$REPO_R52" add t.txt link && git -C "$REPO_R52" commit -q -m "c1"

printf '#!/bin/sh\necho "PIC:$1:$2" >> "%s"\n' "$TMP_ROOT/r52_pic.log" > "$REPO_R52/.git/hooks/post-index-change"
chmod +x "$REPO_R52/.git/hooks/post-index-change"
"$CLEFT_BIN" -C "$REPO_R52" add -q -b picbr "$TMP_ROOT/wt_r52_pic" HEAD
assert_eq "$(cat "$TMP_ROOT/r52_pic.log")" "PIC:1:0" "post-index-change hook must run with 1 0"
rm -f "$REPO_R52/.git/hooks/post-index-change"

printf '[core]\n\tsymlinks = false\n' > "$TMP_ROOT/r52_nosym.cfg"
printf '[includeIf "gitdir:**/.git/worktrees/"]\n\tpath = %s\n' "$TMP_ROOT/r52_nosym.cfg" > "$TMP_ROOT/r52_gd.cfg"
GIT_CONFIG_GLOBAL="$TMP_ROOT/r52_gd.cfg" "$CLEFT_BIN" -C "$REPO_R52" add -q -b gdbr "$TMP_ROOT/wt_r52_gd" HEAD
[ ! -L "$TMP_ROOT/wt_r52_gd/link" ] && [ -f "$TMP_ROOT/wt_r52_gd/link" ] || fail "destination includeIf.gitdir did not apply"

GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=core.symlinks GIT_CONFIG_VALUE_0=true \
    GIT_CONFIG_PARAMETERS="'core.symlinks=false'" \
    "$CLEFT_BIN" -C "$REPO_R52" add -q -b envbr "$TMP_ROOT/wt_r52_env" HEAD
[ ! -L "$TMP_ROOT/wt_r52_env/link" ] && [ -f "$TMP_ROOT/wt_r52_env/link" ] || fail "GIT_CONFIG_PARAMETERS must override GIT_CONFIG_COUNT"

GIT_CONFIG_SYSTEM="$TMP_ROOT/r52_nosym.cfg" "$CLEFT_BIN" -C "$REPO_R52" add -q -b sys1 "$TMP_ROOT/wt_r52_sys1" HEAD
[ ! -L "$TMP_ROOT/wt_r52_sys1/link" ] && [ -f "$TMP_ROOT/wt_r52_sys1/link" ] || fail "GIT_CONFIG_SYSTEM did not apply"
GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_SYSTEM="$TMP_ROOT/r52_nosym.cfg" "$CLEFT_BIN" -C "$REPO_R52" add -q -b sys2 "$TMP_ROOT/wt_r52_sys2" HEAD
[ -L "$TMP_ROOT/wt_r52_sys2/link" ] || fail "GIT_CONFIG_NOSYSTEM=1 did not suppress GIT_CONFIG_SYSTEM"

git -C "$REPO_R52" config core.autocrlf yes
"$CLEFT_BIN" -C "$REPO_R52" add -q -b crlfbr "$TMP_ROOT/wt_r52_crlf" HEAD
python3 - "$TMP_ROOT/wt_r52_crlf/t.txt" <<'PY'
import sys
data = open(sys.argv[1], "rb").read()
assert data == b"hello\r\nworld\r\n", repr(data)
PY
pass "52 post-index-change hook, dest includeIf.gitdir, env precedence, GIT_CONFIG_SYSTEM, and core.autocrlf=yes"

# 53. core.sharedRepository=group, unborn HEAD empty repo, and attr.tree / GIT_ATTR_SOURCE
REPO_R53_SH="$TMP_ROOT/repo_r53_sh"
mkdir -p "$REPO_R53_SH"
(umask 022 && git -C "$REPO_R53_SH" init --shared=group -b main -q)
printf "1\n" > "$REPO_R53_SH/f.txt"
git -C "$REPO_R53_SH" add f.txt && git -C "$REPO_R53_SH" commit -q -m "c1"
(umask 022 && "$CLEFT_BIN" -C "$REPO_R53_SH" add -q -b grp/sub "$TMP_ROOT/wt_r53_sh" HEAD)
python3 - "$REPO_R53_SH/.git/refs/heads/grp" "$REPO_R53_SH/.git/refs/heads/grp/sub" <<'PY'
import os, sys
dmode = os.stat(sys.argv[1]).st_mode & 0o777
fmode = os.stat(sys.argv[2]).st_mode & 0o777
assert dmode & 0o020, oct(dmode)
assert fmode & 0o020, oct(fmode)
PY

REPO_R53_EMPTY="$TMP_ROOT/repo_r53_empty"
mkdir -p "$REPO_R53_EMPTY"
git -C "$REPO_R53_EMPTY" init -b main -q
"$CLEFT_BIN" -C "$REPO_R53_EMPTY" add -q "$TMP_ROOT/wt_r53_first"
assert_eq "$(git -C "$TMP_ROOT/wt_r53_first" symbolic-ref HEAD)" "refs/heads/wt_r53_first" "unborn HEAD creates implicit orphan worktree"
set +e
"$CLEFT_BIN" -C "$REPO_R53_EMPTY" add -q -d "$TMP_ROOT/wt_r53_det" 2>/dev/null
RC_EMPTY_DET=$?
set -e
assert_eq "$RC_EMPTY_DET" "128" "unborn HEAD with -d must fail 128"

REPO_R53_AT="$TMP_ROOT/repo_r53_at"
mkdir -p "$REPO_R53_AT"
git -C "$REPO_R53_AT" init -b main -q
printf "a\nb\n" > "$REPO_R53_AT/t.txt"
git -C "$REPO_R53_AT" add t.txt && git -C "$REPO_R53_AT" commit -q -m "c1"
git -C "$REPO_R53_AT" checkout -q -b policy
printf "*.txt eol=crlf\n" > "$REPO_R53_AT/.gitattributes"
git -C "$REPO_R53_AT" add .gitattributes && git -C "$REPO_R53_AT" commit -q -m "policy"
git -C "$REPO_R53_AT" checkout -q main
git -C "$REPO_R53_AT" config attr.tree policy
"$CLEFT_BIN" -C "$REPO_R53_AT" add -q -b at1 "$TMP_ROOT/wt_r53_at1" HEAD
git -C "$REPO_R53_AT" config --unset attr.tree
GIT_ATTR_SOURCE=policy "$CLEFT_BIN" -C "$REPO_R53_AT" add -q -b at2 "$TMP_ROOT/wt_r53_at2" HEAD
python3 - "$TMP_ROOT/wt_r53_at1/t.txt" "$TMP_ROOT/wt_r53_at2/t.txt" <<'PY'
import sys
for p in sys.argv[1:]:
    data = open(p, "rb").read()
    assert data == b"a\r\nb\r\n", (p, repr(data))
PY
pass "53 core.sharedRepository=group, unborn HEAD empty repo, and attr.tree/GIT_ATTR_SOURCE"

# 54. symref alias holder/reset, symlinked .git discovery, @ ambiguity, selectors, shallow, HEAD/-B @{-1}
REPO_R54="$TMP_ROOT/repo_r54"
mkdir -p "$REPO_R54"
git -C "$REPO_R54" init -b main -q
printf "1\n" > "$REPO_R54/a.txt"
git -C "$REPO_R54" add a.txt && git -C "$REPO_R54" commit -q -m "c1"
printf "2\n" > "$REPO_R54/b.txt"
git -C "$REPO_R54" add b.txt && git -C "$REPO_R54" commit -q -m "c2"

git -C "$REPO_R54" branch release HEAD~1
git -C "$REPO_R54" symbolic-ref refs/heads/stable refs/heads/release
git -C "$REPO_R54" worktree add -q "$TMP_ROOT/wt_r54_hold" stable
set +e
"$CLEFT_BIN" -C "$REPO_R54" add -q -B release "$TMP_ROOT/wt_r54_fail" HEAD 2>/dev/null
RC_R54_HOLD=$?
set -e
assert_eq "$RC_R54_HOLD" "128" "alias-holder must refuse -B release when stable->release is checked out"
git -C "$REPO_R54" worktree remove --force "$TMP_ROOT/wt_r54_hold"

"$CLEFT_BIN" -C "$REPO_R54" add -q -B stable "$TMP_ROOT/wt_r54_reset" HEAD
assert_eq "$(git -C "$REPO_R54" symbolic-ref refs/heads/stable)" "refs/heads/release" "alias-reset preserves symref"
assert_eq "$(git -C "$REPO_R54" rev-parse refs/heads/release)" "$(git -C "$REPO_R54" rev-parse HEAD)" "alias-reset updates target"
assert_eq "$(git -C "$TMP_ROOT/wt_r54_reset" symbolic-ref HEAD)" "refs/heads/release" "alias-reset attaches target"
git -C "$REPO_R54" worktree remove --force "$TMP_ROOT/wt_r54_reset"

git -C "$REPO_R54" branch "release@2" HEAD
git -C "$REPO_R54" tag "release@2" HEAD~1
set +e
"$CLEFT_BIN" -C "$REPO_R54" add -q -B hotfix "$TMP_ROOT/wt_r54_amb" "release@2" 2>/dev/null
RC_R54_AMB=$?
set -e
assert_eq "$RC_R54_AMB" "255" "ambiguous @ branch/tag must exit 255"

set +e
"$CLEFT_BIN" -C "$REPO_R54" add -q -b HEAD "$TMP_ROOT/wt_r54_head" 2>/dev/null
RC_R54_HEAD=$?
set -e
assert_eq "$RC_R54_HEAD" "128" "-b HEAD must fail 128"

git -C "$REPO_R54" checkout -q -b prev54
git -C "$REPO_R54" checkout -q main
"$CLEFT_BIN" -C "$REPO_R54" add -q -B "@{-1}" "$TMP_ROOT/wt_r54_prev" HEAD
assert_eq "$(git -C "$TMP_ROOT/wt_r54_prev" symbolic-ref HEAD)" "refs/heads/prev54" "-B @{-1} resets previous branch"
git -C "$REPO_R54" worktree remove --force "$TMP_ROOT/wt_r54_prev"

git -C "$REPO_R54" branch topic54 HEAD~1
git -C "$REPO_R54" config branch.main.remote .
git -C "$REPO_R54" config branch.main.merge refs/heads/topic54
"$CLEFT_BIN" -C "$REPO_R54" add -q "$TMP_ROOT/wt_r54_up" "main@{u}"
assert_eq "$(git -C "$TMP_ROOT/wt_r54_up" symbolic-ref HEAD)" "refs/heads/topic54" "main@{u} attaches upstream branch"
git -C "$REPO_R54" worktree remove --force "$TMP_ROOT/wt_r54_up"

"$CLEFT_BIN" -C "$REPO_R54" add -q "$TMP_ROOT/wt_r54_heads" "heads/topic54"
set +e
git -C "$TMP_ROOT/wt_r54_heads" symbolic-ref HEAD >/dev/null 2>&1
RC_R54_HEADS=$?
set -e
[ "$RC_R54_HEADS" -ne 0 ] || fail "heads/topic54 must detach HEAD"
git -C "$REPO_R54" worktree remove --force "$TMP_ROOT/wt_r54_heads"

mkdir -p "$REPO_R54/nested_child"
git init --bare -q "$TMP_ROOT/r54_child.git"
ln -s "$TMP_ROOT/r54_child.git" "$REPO_R54/nested_child/.git"
git -C "$REPO_R54/nested_child" config core.bare false
printf "child\n" > "$REPO_R54/nested_child/c.txt"
git -C "$REPO_R54/nested_child" add c.txt && git -C "$REPO_R54/nested_child" commit -q -m "child1"
"$CLEFT_BIN" -C "$REPO_R54/nested_child" add -q -b cb "$TMP_ROOT/wt_r54_nested" HEAD
assert_eq "$(git -C "$TMP_ROOT/wt_r54_nested" log -1 --format=%s)" "child1" "symlinked .git dir discovers nested repo"

git -C "$REPO_R54" rev-parse HEAD > "$REPO_R54/.git/shallow"
set +e
"$CLEFT_BIN" -C "$REPO_R54" add -q --detach "$TMP_ROOT/wt_r54_sh" HEAD~1 2>/dev/null
RC_R54_SH=$?
set -e
assert_eq "$RC_R54_SH" "128" "shallow repo must reject HEAD~1"
rm -f "$REPO_R54/.git/shallow"
pass "54 alias holder/reset, symlinked .git, @ ambiguity, HEAD/-B @{-1}, selectors, and shallow"

# 55. worktree core.bare=false, relative worktree include, onbranch/gitdir globs, admin-id, booleans, ceiling
REPO_R55="$TMP_ROOT/repo_r55"
mkdir -p "$REPO_R55"
git -C "$REPO_R55" init -b main -q
printf "a\n" > "$REPO_R55/a.txt"
git -C "$REPO_R55" add a.txt && git -C "$REPO_R55" commit -q -m "c1"

git -C "$REPO_R55" config extensions.worktreeConfig true
git -C "$REPO_R55" config core.bare true
git -C "$REPO_R55" config --worktree core.bare false
"$CLEFT_BIN" -C "$REPO_R55" add -q -b bareok "$TMP_ROOT/wt_r55_bare" HEAD
git -C "$TMP_ROOT/wt_r55_bare" status -s >/dev/null || fail "worktree-bare must keep core.bare=false"
git -C "$REPO_R55" config core.bare false
git -C "$REPO_R55" worktree remove --force "$TMP_ROOT/wt_r55_bare"
git -C "$REPO_R55" config --worktree core.bare true
"$CLEFT_BIN" -C "$REPO_R55" add -q -b barestrip "$TMP_ROOT/wt_r55_barestrip" HEAD
if git -C "$TMP_ROOT/wt_r55_barestrip" config --worktree --get core.bare >/dev/null 2>&1; then
    fail "core.bare=true must be stripped when copying config.worktree"
fi
git -C "$REPO_R55" worktree remove --force "$TMP_ROOT/wt_r55_barestrip"

printf '[index]\n\tversion = 3\n' > "$REPO_R55/.git/extra55.cfg"
printf '[include]\n\tpath = extra55.cfg\n' > "$REPO_R55/.git/config.worktree"
"$CLEFT_BIN" -C "$REPO_R55" add -q -b incok "$TMP_ROOT/wt_r55_inc" HEAD
python3 - "$REPO_R55/.git/worktrees/wt_r55_inc/index" <<'PY'
import struct, sys
ver = struct.unpack(">I", open(sys.argv[1], "rb").read(8)[4:8])[0]
assert ver != 3, ver
PY
rm -f "$REPO_R55/.git/config.worktree" "$REPO_R55/.git/extra55.cfg"
git -C "$REPO_R55" config --unset extensions.worktreeConfig

printf '[index]\n\tversion = 2\n' > "$TMP_ROOT/r55_v2.cfg"
printf '[index]\n\tversion = 3\n' > "$TMP_ROOT/r55_v3.cfg"
git -C "$REPO_R55" config "includeIf.onbranch:release-*/.path" "$TMP_ROOT/r55_v2.cfg"
git -C "$REPO_R55" config "includeIf.gitdir:wt_r55_exact/.path" "$TMP_ROOT/r55_v3.cfg"
git -C "$REPO_R55" config "includeIf.gitdir:worktrees/QA-Team.path" "$TMP_ROOT/r55_v3.cfg"
"$CLEFT_BIN" -C "$REPO_R55" add -q -b "release-1/x" "$TMP_ROOT/wt_r55_ob" HEAD
"$CLEFT_BIN" -C "$REPO_R55" add -q -b gdexact "$TMP_ROOT/wt_r55_exact" HEAD
"$CLEFT_BIN" -C "$REPO_R55" add -q --detach "$TMP_ROOT/r55_sp/QA Team" HEAD
python3 - "$REPO_R55/.git/worktrees/wt_r55_ob/index" "$REPO_R55/.git/worktrees/wt_r55_exact/index" "$REPO_R55/.git/worktrees/QA-Team/index" <<'PY'
import struct, sys
v = [struct.unpack(">I", open(p, "rb").read(8)[4:8])[0] for p in sys.argv[1:]]
assert v == [2, 4, 3], v
PY

REPO_R55_BOOL="$TMP_ROOT/repo_r55_bool"
git init -q -b main "$REPO_R55_BOOL"
printf 'hello\n' > "$REPO_R55_BOOL/f.txt"
ln -s f.txt "$REPO_R55_BOOL/link.txt"
git -C "$REPO_R55_BOOL" add f.txt link.txt
git -C "$REPO_R55_BOOL" commit -q -m init
printf '[core]\n\tsymlinks =\n' >> "$REPO_R55_BOOL/.git/config"
B1_JSON="$("$CLEFT_BIN" -C "$REPO_R55_BOOL" add --json -b bool1 "$TMP_ROOT/wt_r55_b1" HEAD)"
printf '%s' "$B1_JSON" | grep -q '"backend":"cleft"' || fail "bool1 must run on cleft backend: $B1_JSON"
test ! -L "$TMP_ROOT/wt_r55_b1/link.txt" && test -f "$TMP_ROOT/wt_r55_b1/link.txt" || fail "empty = must be false"
printf '[core]\n\tsymlinks = 2\n' >> "$REPO_R55_BOOL/.git/config"
B2_JSON="$("$CLEFT_BIN" -C "$REPO_R55_BOOL" add --json -b bool2 "$TMP_ROOT/wt_r55_b2" HEAD)"
printf '%s' "$B2_JSON" | grep -q '"backend":"cleft"' || fail "bool2 must run on cleft backend: $B2_JSON"
test -L "$TMP_ROOT/wt_r55_b2/link.txt" || fail "non-zero int must be true"

mkdir -p "$REPO_R55/sub/deep"
set +e
GIT_CEILING_DIRECTORIES="$REPO_R55/sub" "$CLEFT_BIN" -C "$REPO_R55/sub/deep" add -q -b ceil1 "$TMP_ROOT/wt_r55_ceil" HEAD 2>/dev/null
RC_R55_CEIL=$?
set -e
assert_eq "$RC_R55_CEIL" "128" "GIT_CEILING_DIRECTORIES must stop upward discovery"
pass "55 worktree-bare, worktree-include, onbranch/gitdir, admin-id, booleans, and ceiling"

# 56. target-index-hook, ref-transactions, ORIG_HEAD, shebangless hook+stdin, custom fetch, parallel gitdir
REPO_R56="$TMP_ROOT/repo_r56"
mkdir -p "$REPO_R56"
git -C "$REPO_R56" init -b main -q
printf "hello\nworld\n" > "$REPO_R56/a.txt"
git -C "$REPO_R56" add a.txt && git -C "$REPO_R56" commit -q -m "c1"

git -C "$REPO_R56" checkout -q -b withhook
mkdir -p "$REPO_R56/.hooks"
printf '#!/bin/sh\necho "T:$1:$2" > "%s"\n' "$TMP_ROOT/r56_pic.log" > "$REPO_R56/.hooks/post-index-change"
chmod +x "$REPO_R56/.hooks/post-index-change"
git -C "$REPO_R56" add .hooks/post-index-change && git -C "$REPO_R56" commit -q -m "hook"
git -C "$REPO_R56" checkout -q main
git -C "$REPO_R56" config core.hooksPath .hooks
"$CLEFT_BIN" -C "$REPO_R56" add -q "$TMP_ROOT/wt_r56_thook" withhook
assert_eq "$(cat "$TMP_ROOT/r56_pic.log")" "T:1:0" "target-index-hook must run from target commit"
git -C "$REPO_R56" config --unset core.hooksPath

printf 'd=$(cat)\necho "ok:$d" > "%s"\n' "$TMP_ROOT/r56_pc.log" > "$REPO_R56/.git/hooks/post-checkout"
chmod +x "$REPO_R56/.git/hooks/post-checkout"
printf "leaked" | "$CLEFT_BIN" -C "$REPO_R56" add -q -b pc56 "$TMP_ROOT/wt_r56_pc" HEAD
assert_eq "$(cat "$TMP_ROOT/r56_pc.log")" "ok:" "shebangless post-checkout runs via /bin/sh with /dev/null stdin"
rm -f "$REPO_R56/.git/hooks/post-checkout"

assert_eq "$(cat "$REPO_R56/.git/worktrees/wt_r56_pc/ORIG_HEAD")" "$(git -C "$REPO_R56" rev-parse HEAD)" "ORIG_HEAD initialized on checkout"

printf '#!/bin/sh\nwhile read -r l; do echo "$1 $l" >> "%s"; done\n' "$TMP_ROOT/r56_rt.log" > "$REPO_R56/.git/hooks/reference-transaction"
chmod +x "$REPO_R56/.git/hooks/reference-transaction"
"$CLEFT_BIN" -C "$REPO_R56" add -q -b rt56 "$TMP_ROOT/wt_r56_rt" HEAD
grep -q 'ORIG_HEAD' "$TMP_ROOT/r56_rt.log" || fail "reference-transaction must fire checkout-time transactions"
rm -f "$REPO_R56/.git/hooks/reference-transaction"

REPO_R56_UP="$TMP_ROOT/repo_r56_up"
mkdir -p "$REPO_R56_UP"
git -C "$REPO_R56_UP" init -b main -q
printf "u\n" > "$REPO_R56_UP/u.txt"
git -C "$REPO_R56_UP" add u.txt && git -C "$REPO_R56_UP" commit -q -m "u1"
git -C "$REPO_R56_UP" branch rtopic HEAD
git -C "$REPO_R56" remote add upstream "$REPO_R56_UP"
git -C "$REPO_R56" config --replace-all remote.upstream.fetch "+refs/heads/*:refs/remotes/upstream/review/*"
git -C "$REPO_R56" fetch -q upstream
"$CLEFT_BIN" -C "$REPO_R56" add -q "$TMP_ROOT/wt_r56_guess" rtopic
assert_eq "$(git -C "$REPO_R56" config --get branch.rtopic.merge)" "refs/heads/rtopic" "custom fetch refspec DWIM guess"
git -C "$REPO_R56" worktree remove --force "$TMP_ROOT/wt_r56_guess"
git -C "$REPO_R56" branch -D -q rtopic
git -C "$REPO_R56" config branch.autoSetupMerge simple
"$CLEFT_BIN" -C "$REPO_R56" add -q -b rtopic "$TMP_ROOT/wt_r56_simple" upstream/review/rtopic
assert_eq "$(git -C "$REPO_R56" config --get branch.rtopic.merge)" "refs/heads/rtopic" "custom fetch refspec autoSetupMerge=simple"

REPO_R56_PAR="$TMP_ROOT/repo_r56_par"
mkdir -p "$REPO_R56_PAR" "$TMP_ROOT/r56_p1" "$TMP_ROOT/r56_p2"
git -C "$REPO_R56_PAR" init -b main -q
printf "hi\nthere\n" > "$REPO_R56_PAR/a.txt"
git -C "$REPO_R56_PAR" add a.txt && git -C "$REPO_R56_PAR" commit -q -m "c1"
printf '[core]\n\tautocrlf = true\n' > "$TMP_ROOT/r56_slot1.cfg"
git -C "$REPO_R56_PAR" config "includeIf.gitdir:worktrees/slot1.path" "$TMP_ROOT/r56_slot1.cfg"
"$CLEFT_BIN" -C "$REPO_R56_PAR" add -q -b pa "$TMP_ROOT/r56_p1/slot" HEAD &
PID_A=$!
"$CLEFT_BIN" -C "$REPO_R56_PAR" add -q -b pb "$TMP_ROOT/r56_p2/slot" HEAD &
PID_B=$!
wait "$PID_A" && wait "$PID_B"
python3 - "$TMP_ROOT/r56_p1/slot" "$TMP_ROOT/r56_p2/slot" <<'PY'
import os, sys
for wt in sys.argv[1:]:
    gd = open(os.path.join(wt, ".git")).read().strip().split("gitdir:", 1)[1].strip()
    base = os.path.basename(gd)
    data = open(os.path.join(wt, "a.txt"), "rb").read()
    if base == "slot1":
        assert b"\r\n" in data, (wt, base, data)
    else:
        assert b"\r\n" not in data, (wt, base, data)
PY
pass "56 target-index-hook, ref-transactions, ORIG_HEAD, script-hook+stdin, custom fetch, and parallel-gitdir"

# 57. ignoreStat, reset-reflog, HEAD-reflog, :/msg, UTF-8 BOM, POSIX includeIf, symlink hooksPath, remote HEAD simple, custom-fetch refs/
REPO_R57="$TMP_ROOT/repo_r57"
mkdir -p "$REPO_R57"
git -C "$REPO_R57" init -b main -q
printf 'one\n' > "$REPO_R57/a.txt"
printf '* text=auto\n' > "$REPO_R57/.gitattributes"
git -C "$REPO_R57" add a.txt .gitattributes && git -C "$REPO_R57" commit -q -m "baseline"
BASE_R57="$(git -C "$REPO_R57" rev-parse HEAD)"
printf 'two\n' > "$REPO_R57/b.txt"
git -C "$REPO_R57" add b.txt && git -C "$REPO_R57" commit -q -m "second"

git -C "$REPO_R57" config core.ignoreStat true
"$CLEFT_BIN" -C "$REPO_R57" add -q -b igstat "$TMP_ROOT/wt_r57_ig" HEAD
git -C "$TMP_ROOT/wt_r57_ig" ls-files -v | grep -q '^h a\.txt$' || fail "core.ignoreStat must set assume-unchanged bit"
git -C "$REPO_R57" config --unset core.ignoreStat

git -C "$REPO_R57" branch reset57 HEAD~1
git -C "$REPO_R57" config core.logAllRefUpdates false
"$CLEFT_BIN" -C "$REPO_R57" add -q -B reset57 "$TMP_ROOT/wt_r57_reset" HEAD
R57_RL="$(wc -l < "$REPO_R57/.git/logs/refs/heads/reset57" | tr -d ' ')"
assert_eq "$R57_RL" "2" "-B with logAllRefUpdates=false must append to existing branch reflog"
"$CLEFT_BIN" -C "$REPO_R57" add -q -b fresh57 "$TMP_ROOT/wt_r57_fresh" HEAD
[ ! -e "$REPO_R57/.git/logs/refs/heads/fresh57" ] || fail "-b with logAllRefUpdates=false must not create new reflog"
git -C "$REPO_R57" config --unset core.logAllRefUpdates

"$CLEFT_BIN" -C "$REPO_R57" add -q -b prev57 "$TMP_ROOT/wt_r57_prev" HEAD
set +e
git -C "$TMP_ROOT/wt_r57_prev" checkout - >/dev/null 2>&1
RC_R57_PREV=$?
set -e
assert_eq "$RC_R57_PREV" "1" "first git checkout - in fresh worktree must fail"
assert_eq "$(git -C "$TMP_ROOT/wt_r57_prev" symbolic-ref --short HEAD)" "prev57" "fresh worktree branch must stay attached after checkout -"

"$CLEFT_BIN" -C "$REPO_R57" add -q -b msg57 "$TMP_ROOT/wt_r57_msg" ':/baseline'
assert_eq "$(git -C "$TMP_ROOT/wt_r57_msg" rev-parse HEAD)" "$BASE_R57" ":/baseline must resolve commit by message"

REPO_R57_BOM="$TMP_ROOT/repo_r57_bom"
mkdir -p "$REPO_R57_BOM"
git -C "$REPO_R57_BOM" init -b main -q
printf 'one\n' > "$REPO_R57_BOM/a.txt"
printf '* text=auto\n' > "$REPO_R57_BOM/.gitattributes"
git -C "$REPO_R57_BOM" add a.txt .gitattributes && git -C "$REPO_R57_BOM" commit -q -m "init"
python3 - "$REPO_R57_BOM/.git/config" <<'PY'
import sys
p = sys.argv[1]
open(p, "wb").write(b"\xef\xbb\xbf[core]\n\teol = crlf\n" + open(p, "rb").read())
PY
"$CLEFT_BIN" -C "$REPO_R57_BOM" add -q -b bom57 "$TMP_ROOT/wt_r57_bom" HEAD
python3 - "$TMP_ROOT/wt_r57_bom/a.txt" <<'PY'
import sys
assert open(sys.argv[1], "rb").read() == b"one\r\n"
PY

git -C "$REPO_R57" checkout -q -b symhook57
mkdir -p "$REPO_R57/tools/hooks"
printf '#!/bin/sh\necho "S:$1:$2" > "%s"\n' "$TMP_ROOT/r57_shook.log" > "$REPO_R57/tools/hooks/post-index-change"
chmod +x "$REPO_R57/tools/hooks/post-index-change"
ln -s tools/hooks "$REPO_R57/.hooks"
git -C "$REPO_R57" add tools/hooks/post-index-change .hooks && git -C "$REPO_R57" commit -q -m "symhook"
git -C "$REPO_R57" checkout -q main
git -C "$REPO_R57" config core.hooksPath .hooks
"$CLEFT_BIN" -C "$REPO_R57" add -q -b sh57 "$TMP_ROOT/wt_r57_shook" symhook57
assert_eq "$(cat "$TMP_ROOT/r57_shook.log")" "S:1:0" "symlinked .hooks dir in target tree must run hook"
git -C "$REPO_R57" config --unset core.hooksPath

REPO_R57_UP="$TMP_ROOT/repo_r57_up"
mkdir -p "$REPO_R57_UP"
git -C "$REPO_R57_UP" init -b trunk -q
printf 'up\n' > "$REPO_R57_UP/u.txt"
git -C "$REPO_R57_UP" add u.txt && git -C "$REPO_R57_UP" commit -q -m "u1"
REPO_R57_CL="$TMP_ROOT/repo_r57_cl"
git clone -q "$REPO_R57_UP" "$REPO_R57_CL"
git -C "$REPO_R57_CL" checkout -q -b other
git -C "$REPO_R57_CL" branch -D -q trunk
git -C "$REPO_R57_CL" config branch.autoSetupMerge simple
"$CLEFT_BIN" -C "$REPO_R57_CL" add -q -b trunk "$TMP_ROOT/wt_r57_simple" origin
assert_eq "$(git -C "$REPO_R57_CL" config --get branch.trunk.remote)" "origin" "autoSetupMerge=simple must deref remote HEAD symref (remote)"
assert_eq "$(git -C "$REPO_R57_CL" config --get branch.trunk.merge)" "refs/heads/trunk" "autoSetupMerge=simple must deref remote HEAD symref (merge)"

git -C "$REPO_R57" remote add revup "$REPO_R57_UP"
git -C "$REPO_R57" config --replace-all remote.revup.fetch "+refs/heads/*:refs/review/*"
git -C "$REPO_R57" fetch -q revup
"$CLEFT_BIN" -C "$REPO_R57" add -q -b rev57 "$TMP_ROOT/wt_r57_rev" refs/review/trunk
assert_eq "$(git -C "$REPO_R57" config --get branch.rev57.remote)" "revup" "custom fetch to refs/review/ must track remote"
assert_eq "$(git -C "$REPO_R57" config --get branch.rev57.merge)" "refs/heads/trunk" "custom fetch to refs/review/ must track merge"

printf '[core]\n\teol = crlf\n' > "$TMP_ROOT/r57_posix.cfg"
printf '[includeIf "onbranch:release-[[:digit:]]*/"]\n\tpath = %s\n' "$TMP_ROOT/r57_posix.cfg" >> "$REPO_R57/.git/config"
"$CLEFT_BIN" -C "$REPO_R57" add -q -b "release-7/x" "$TMP_ROOT/wt_r57_posix" HEAD
python3 - "$TMP_ROOT/wt_r57_posix/a.txt" <<'PY'
import sys
assert open(sys.argv[1], "rb").read() == b"one\r\n"
PY
pass "57 ignoreStat, reset-reflog, HEAD-reflog, :/msg, UTF-8 BOM, POSIX includeIf, symlink hooks, remote HEAD simple, custom-fetch refs/"

# 58. invalid config bool/autocrlf, bare linked-wt -B reflog, idempotent -B reflog, logAllRefUpdates=false HEAD log, mirror clone tracking, unwritable reflog, config.lock upstream
REPO_R58="$TMP_ROOT/repo_r58"
mkdir -p "$REPO_R58"
git -C "$REPO_R58" init -b main -q
printf 'one\n' > "$REPO_R58/a.txt"
git -C "$REPO_R58" add a.txt && git -C "$REPO_R58" commit -q -m "c1"
git -C "$REPO_R58" branch repeat58 HEAD
printf 'two\n' > "$REPO_R58/a.txt"
git -C "$REPO_R58" commit -q -am "c2"

git -C "$REPO_R58" config core.autocrlf auto
set +e
"$CLEFT_BIN" -C "$REPO_R58" add -q -b bad_ac58 "$TMP_ROOT/wt_r58_ac" HEAD 2>/dev/null
RC_R58_AC=$?
set -e
git -C "$REPO_R58" config --unset core.autocrlf
assert_eq "$RC_R58_AC" "128" "invalid core.autocrlf=auto must fail with exit 128"
! git -C "$REPO_R58" rev-parse --verify -q refs/heads/bad_ac58 >/dev/null || fail "invalid core.autocrlf must not create branch"

git -C "$REPO_R58" config core.filemode bogusbool
set +e
"$CLEFT_BIN" -C "$REPO_R58" add -q -b bad_fm58 "$TMP_ROOT/wt_r58_fm" HEAD 2>/dev/null
RC_R58_FM=$?
set -e
git -C "$REPO_R58" config --unset core.filemode
assert_eq "$RC_R58_FM" "128" "invalid boolean config must fail with exit 128"
! git -C "$REPO_R58" rev-parse --verify -q refs/heads/bad_fm58 >/dev/null || fail "invalid boolean config must not create branch"

"$CLEFT_BIN" -C "$REPO_R58" add -q -B repeat58 "$TMP_ROOT/wt_r58_rep1" main
git -C "$REPO_R58" worktree remove -f "$TMP_ROOT/wt_r58_rep1"
"$CLEFT_BIN" -C "$REPO_R58" add -q -B repeat58 "$TMP_ROOT/wt_r58_rep2" main
R58_REP_LINES="$(wc -l < "$REPO_R58/.git/logs/refs/heads/repeat58" | tr -d ' ')"
assert_eq "$R58_REP_LINES" "2" "repeated -B with unchanged OID must not append duplicate reflog entry"

git -C "$REPO_R58" config core.logAllRefUpdates false
"$CLEFT_BIN" -C "$REPO_R58" add -q -b noheadlog58 "$TMP_ROOT/wt_r58_nhl" HEAD
[ ! -e "$REPO_R58/.git/worktrees/wt_r58_nhl/logs/HEAD" ] || fail "core.logAllRefUpdates=false must not create worktree logs/HEAD"
git -C "$REPO_R58" config --unset core.logAllRefUpdates

BARE_R58="$TMP_ROOT/bare_r58.git"
git clone -q --bare "$REPO_R58" "$BARE_R58"
git -C "$BARE_R58" worktree add -q "$TMP_ROOT/wt_r58_b0" main
"$CLEFT_BIN" -C "$TMP_ROOT/wt_r58_b0" add -q -B bfeat58 "$TMP_ROOT/wt_r58_b1" HEAD~1
[ -f "$BARE_R58/logs/refs/heads/bfeat58" ] || fail "bare-clone linked worktree -B must create branch reflog"

MIRROR_R58="$TMP_ROOT/mirror_r58.git"
git clone -q --mirror "$REPO_R58" "$MIRROR_R58"
git -C "$MIRROR_R58" worktree add -q "$TMP_ROOT/wt_r58_m0" main
"$CLEFT_BIN" -C "$TMP_ROOT/wt_r58_m0" add -q -b task58 "$TMP_ROOT/wt_r58_m1" main
assert_eq "$(git -C "$MIRROR_R58" config --get branch.task58.remote)" "origin" "mirror clone -b task wt main must set remote"
assert_eq "$(git -C "$MIRROR_R58" config --get branch.task58.merge)" "refs/heads/main" "mirror clone -b task wt main must set merge"

if [ "$(id -u)" -ne 0 ]; then
    git -C "$REPO_R58" branch locklog58 HEAD~1
    OLD_R58_LL="$(git -C "$REPO_R58" rev-parse locklog58)"
    chmod 444 "$REPO_R58/.git/logs/refs/heads/locklog58"
    set +e
    "$CLEFT_BIN" -C "$REPO_R58" add -q -B locklog58 "$TMP_ROOT/wt_r58_ll" main 2>/dev/null
    RC_R58_LL=$?
    set -e
    chmod 644 "$REPO_R58/.git/logs/refs/heads/locklog58"
    [ "$RC_R58_LL" -ne 0 ] || fail "unwritable branch reflog must fail -B"
    assert_eq "$(git -C "$REPO_R58" rev-parse locklog58)" "$OLD_R58_LL" "unwritable reflog must not move branch"
    [ ! -e "$TMP_ROOT/wt_r58_ll" ] || fail "unwritable reflog must not leave worktree behind"
fi

CLONE_R58="$TMP_ROOT/clone_r58"
git clone -q "$REPO_R58" "$CLONE_R58"
touch "$CLONE_R58/.git/config.lock"
set +e
"$CLEFT_BIN" -C "$CLONE_R58" add -q -b locked58 "$TMP_ROOT/wt_r58_cfglock" origin/main 2>/dev/null
RC_R58_CL=$?
set -e
rm -f "$CLONE_R58/.git/config.lock"
[ "$RC_R58_CL" -ne 0 ] || fail "config.lock during upstream setup must fail"
[ ! -e "$TMP_ROOT/wt_r58_cfglock" ] || fail "config.lock failure must not leave worktree behind"
pass "58 invalid config, bare linked-wt reflog, idempotent -B, logAllRefUpdates=false HEAD log, mirror tracking, unwritable reflog, config.lock"

# 59. symlinked PWD includeIf.gitdir, one-off refs/remotes/* without configured remote, and slash-named remotes
SEED_R59="$TMP_ROOT/seed_r59"
git init -q -b main "$SEED_R59"
printf 'one\n' > "$SEED_R59/file"
git -C "$SEED_R59" add file
git -C "$SEED_R59" commit -q -m one
printf 'two\n' > "$SEED_R59/file"
git -C "$SEED_R59" add file
git -C "$SEED_R59" commit -q -m two
git -C "$SEED_R59" branch topic HEAD~1

mkdir -p "$TMP_ROOT/r59_real"
ln -s "$TMP_ROOT/r59_real" "$TMP_ROOT/r59_work"
git clone -q "$SEED_R59" "$TMP_ROOT/r59_work/repo"
git config --file "$TMP_ROOT/r59_guess.cfg" worktree.guessRemote true
git config --file "$TMP_ROOT/r59_global.cfg" "includeIf.gitdir:$TMP_ROOT/r59_work/.path" "$TMP_ROOT/r59_guess.cfg"
mkdir -p "$TMP_ROOT/r59_out"
(
    cd "$TMP_ROOT/r59_work/repo"
    GIT_CONFIG_GLOBAL="$TMP_ROOT/r59_global.cfg" "$CLEFT_BIN" add -q "$TMP_ROOT/r59_out/topic"
)
assert_eq "$(cat "$TMP_ROOT/r59_out/topic/file")" "one" "symlinked PWD gitdir include must apply guessRemote"
assert_eq "$(git -C "$TMP_ROOT/r59_work/repo" for-each-ref --format='%(upstream:short)' refs/heads/topic)" "origin/topic" "symlinked PWD gitdir include must set upstream"
git -C "$TMP_ROOT/r59_work/repo" worktree remove "$TMP_ROOT/r59_out/topic"
git -C "$TMP_ROOT/r59_work/repo" branch -D topic >/dev/null

git -C "$TMP_ROOT/r59_work/repo" fetch -q "$SEED_R59" main:refs/remotes/review/42
git -C "$TMP_ROOT/r59_work/repo" branch trial59 HEAD~1
"$CLEFT_BIN" -C "$TMP_ROOT/r59_work/repo" add -q -B trial59 "$TMP_ROOT/r59_trial" review/42
assert_eq "$(cat "$TMP_ROOT/r59_trial/file")" "two" "one-off refs/remotes/ ref must reset and create worktree"

git -C "$TMP_ROOT/r59_work/repo" remote rename origin forks/alice
git -C "$TMP_ROOT/r59_work/repo" config branch.autoSetupMerge simple
"$CLEFT_BIN" -C "$TMP_ROOT/r59_work/repo" add -q -b alice/topic "$TMP_ROOT/r59_named" forks/alice/topic
assert_eq "$(git -C "$TMP_ROOT/r59_work/repo" for-each-ref --format='%(upstream:short)' refs/heads/alice/topic)" "" "slash remote simple mode must not track mismatched branch"
"$CLEFT_BIN" -C "$TMP_ROOT/r59_work/repo" add -q "$TMP_ROOT/r59_auto" topic
assert_eq "$(git -C "$TMP_ROOT/r59_work/repo" for-each-ref --format='%(upstream:short)' refs/heads/topic)" "forks/alice/topic" "slash remote unique DWIM must track forks/alice/topic"
mkdir -p "$TMP_ROOT/r59_work/repo/sub" "$TMP_ROOT/r59_subout"
git config --file "$TMP_ROOT/r59_noguess.cfg" worktree.guessRemote false
git config --file "$TMP_ROOT/r59_subglobal.cfg" worktree.guessRemote true
git config --file "$TMP_ROOT/r59_subglobal.cfg" "includeIf.gitdir:$TMP_ROOT/r59_work/.path" "$TMP_ROOT/r59_noguess.cfg"
git -C "$TMP_ROOT/r59_work/repo" remote rename forks/alice origin
git -C "$TMP_ROOT/r59_work/repo" worktree remove "$TMP_ROOT/r59_auto"
git -C "$TMP_ROOT/r59_work/repo" branch -D topic >/dev/null
(
    cd "$TMP_ROOT/r59_work/repo/sub"
    GIT_CONFIG_GLOBAL="$TMP_ROOT/r59_subglobal.cfg" "$CLEFT_BIN" add -q "$TMP_ROOT/r59_subout/topic"
)
assert_eq "$(cat "$TMP_ROOT/r59_subout/topic/file")" "one" "symlinked subdir must not match logical gitdir include"

git clone -q --bare "$SEED_R59" "$TMP_ROOT/r59_bare.git"
git -C "$TMP_ROOT/r59_bare.git" worktree add -q -d "$TMP_ROOT/r59_bare_wt" main
git -C "$TMP_ROOT/r59_bare_wt" fetch -q "$SEED_R59" topic:refs/remotes/origin/topic
git -C "$TMP_ROOT/r59_bare_wt" branch trial59b main
"$CLEFT_BIN" -C "$TMP_ROOT/r59_bare_wt" add -q -B trial59b "$TMP_ROOT/r59_bare_trial" origin/topic
assert_eq "$(cat "$TMP_ROOT/r59_bare_trial/file")" "one" "bare clone without remote.origin.fetch must reset and create worktree"
assert_eq "$(git -C "$TMP_ROOT/r59_bare_wt" for-each-ref --format='%(upstream:short)' refs/heads/trial59b)" "" "bare clone without fetch refspec must not set upstream"
pass "59 symlinked PWD root/subdir gitdir includes, bare/one-off refs/remotes/ reset, and slash-named remote tracking"

# 60. cleft dedupe dry-run, JSON schema, guards, and CoW apply/idempotency
REPO_DD="$TMP_ROOT/repo_dedupe"
git init -q -b main "$REPO_DD"
python3 - "$REPO_DD" <<'PY'
import os, sys
root = sys.argv[1]
open(os.path.join(root, "dup1.bin"), "wb").write(b"A" * 16384)
open(os.path.join(root, "dup1_copy.bin"), "wb").write(b"A" * 16384)
open(os.path.join(root, "dirty.bin"), "wb").write(b"B" * 8192)
open(os.path.join(root, "hard.bin"), "wb").write(b"C" * 4096)
open(os.path.join(root, "empty.txt"), "wb").write(b"")
open(os.path.join(root, "unique.txt"), "wb").write(b"main-only\n")
PY
ln -s dup1.bin "$REPO_DD/sym.lnk"
git -C "$REPO_DD" add -A
git -C "$REPO_DD" commit -q -m init

WT_DD2="$TMP_ROOT/wt_dedupe2"
git -C "$REPO_DD" worktree add -q -b wt-dd2 "$WT_DD2" main
printf "wt2-only\n" > "$WT_DD2/unique.txt"
git -C "$WT_DD2" add unique.txt
git -C "$WT_DD2" commit -q -m wt2

ln "$WT_DD2/hard.bin" "$TMP_ROOT/dd_hard_extra"
printf "X" >> "$WT_DD2/dirty.bin"

sleep 1
touch "$REPO_DD/.git/index" "$REPO_DD/.git/worktrees/wt_dedupe2/index"

DD_JSON="$("$CLEFT_BIN" -C "$REPO_DD" dedupe --json)"
python3 - "$DD_JSON" "$COW_SUPPORTED" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
cow = sys.argv[2] == "1"
want_keys = {
    "ok", "dry_run", "worktrees_scanned", "files_scanned",
    "candidate_files", "deduped_files", "skipped_already_shared",
    "skipped_dirty", "skipped_other", "reclaimable_bytes",
    "reclaimed_bytes", "filesystem", "cow_supported", "elapsed_ms",
}
assert set(d.keys()) == want_keys, d
assert d["ok"] is True, d
assert d["dry_run"] is True, d
assert d["worktrees_scanned"] == 2, d
assert d["files_scanned"] == 14, d
assert d["candidate_files"] == 3, d
assert d["deduped_files"] == 0, d
assert d["skipped_already_shared"] == 0, d
assert d["skipped_dirty"] == 1, d
assert d["skipped_other"] == 5, d
assert d["reclaimable_bytes"] == 49152, d
assert d["reclaimed_bytes"] == 0, d
assert isinstance(d["filesystem"], str) and len(d["filesystem"]) > 0, d
assert d["cow_supported"] is cow, d
assert isinstance(d["elapsed_ms"], (int, float)) and d["elapsed_ms"] >= 0, d
PY

DD_HUMAN="$("$CLEFT_BIN" -C "$REPO_DD" dedupe)"
printf "%s\n" "$DD_HUMAN" | grep -q "3 candidate files" || fail "dedupe human summary missing candidate count"
printf "%s\n" "$DD_HUMAN" | grep -q "re-run with --apply to reclaim" || fail "dedupe dry-run missing --apply hint"

DD_QUIET="$("$CLEFT_BIN" -C "$REPO_DD" dedupe -q)"
assert_eq "$DD_QUIET" "" "dedupe -q must produce no stdout"

set +e
"$CLEFT_BIN" -C "$REPO_DD" dedupe --unknown-opt >/dev/null 2>&1
RC_DD_OPT=$?
"$CLEFT_BIN" -C "$TMP_ROOT" dedupe >/dev/null 2>&1
RC_DD_NOREPO=$?
set -e
assert_eq "$RC_DD_OPT" "128" "dedupe unknown option must exit 128"
assert_eq "$RC_DD_NOREPO" "128" "dedupe outside git repo must exit 128"

if [ "$COW_SUPPORTED" = "0" ]; then
    set +e
    CLEFT_ALLOW_COPY_FALLBACK=1 "$CLEFT_BIN" -C "$REPO_DD" dedupe --apply >/dev/null 2>&1
    RC_DD_APPLY=$?
    DD_APPLY_JSON="$(CLEFT_ALLOW_COPY_FALLBACK=1 "$CLEFT_BIN" -C "$REPO_DD" dedupe --apply --json)"
    RC_DD_APPLY_JSON=$?
    set -e
    assert_eq "$RC_DD_APPLY" "128" "dedupe --apply on unsupported fs must exit 128"
    assert_eq "$RC_DD_APPLY_JSON" "128" "dedupe --apply --json on unsupported fs must exit 128"
    python3 - "$DD_APPLY_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is False and "not supported" in d["error"], d
PY
else
    DD_APPLY_JSON="$("$CLEFT_BIN" -C "$REPO_DD" dedupe --apply --json)"
    python3 - "$DD_APPLY_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["dry_run"] is False, d
assert d["candidate_files"] == 3 and d["deduped_files"] == 3, d
assert d["reclaimed_bytes"] == 49152, d
PY
    assert_clean_worktree "$REPO_DD" "dedupe main worktree after apply"
    assert_eq "$(git -C "$WT_DD2" status --porcelain)" " M dirty.bin" "dedupe wt2 status after apply"
    cmp -s "$REPO_DD/dup1.bin" "$WT_DD2/dup1.bin" || fail "deduped file bytes must match"
    cmp -s "$REPO_DD/dup1.bin" "$REPO_DD/dup1_copy.bin" || fail "intra-wt deduped file bytes must match"

    DD_SECOND_JSON="$("$CLEFT_BIN" -C "$REPO_DD" dedupe --json)"
    python3 - "$DD_SECOND_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["dry_run"] is True, d
assert d["candidate_files"] == 0 and d["reclaimable_bytes"] == 0, d
assert d["skipped_already_shared"] == 3, d
PY

    DD_SECOND_APPLY="$("$CLEFT_BIN" -C "$REPO_DD" dedupe --apply --json)"
    python3 - "$DD_SECOND_APPLY" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["dry_run"] is False, d
assert d["candidate_files"] == 0 and d["deduped_files"] == 0 and d["reclaimed_bytes"] == 0, d
assert d["skipped_already_shared"] == 3, d
PY
fi
pass "60 cleft dedupe dry-run, JSON schema, guards, and CoW apply/idempotency"

# 61. cleft dedupe hardened edge cases (symlink parent, env overrides, conflicts, sparse, split/unreadable index, separate gitdir, multi-donor, 3-copy accounting, JSON arg errors, macOS xattr/ACL)
DD_EDGE="$TMP_ROOT/repo_dedupe_edge"
git init -q -b main "$DD_EDGE"
mkdir -p "$DD_EDGE/nested"
python3 - "$DD_EDGE" <<'PY'
import os, sys
root = sys.argv[1]
open(os.path.join(root, "a.bin"), "wb").write(b"E" * 16384)
open(os.path.join(root, "nested", "b.bin"), "wb").write(b"E" * 16384)
with open(os.path.join(root, "sparse1.bin"), "wb") as f:
    f.truncate(16384)
with open(os.path.join(root, "sparse2.bin"), "wb") as f:
    f.truncate(16384)
PY
git -C "$DD_EDGE" add -A
git -C "$DD_EDGE" commit -q -m init

# Move nested/ outside the worktree and replace with symlink
mv "$DD_EDGE/nested" "$TMP_ROOT/dd_outside_nested"
ln -s "$TMP_ROOT/dd_outside_nested" "$DD_EDGE/nested"
sleep 1
touch "$DD_EDGE/.git/index"

DD_E1="$("$CLEFT_BIN" -C "$DD_EDGE" dedupe --json)"
python3 - "$DD_E1" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True, d
assert d["candidate_files"] == 0, d
assert d["reclaimable_bytes"] == 0, d
assert d["skipped_dirty"] == 1, d
PY
rm "$DD_EDGE/nested"
mv "$TMP_ROOT/dd_outside_nested" "$DD_EDGE/nested"

# JSON error on bad dedupe arg / positional arg
set +e
DD_BAD_JSON="$("$CLEFT_BIN" -C "$DD_EDGE" dedupe --json --bad-flag 2>/dev/null)"
RC_BAD_JSON=$?
DD_EXTRA_JSON="$("$CLEFT_BIN" -C "$DD_EDGE" dedupe --json extra-arg 2>/dev/null)"
RC_EXTRA_JSON=$?
set -e
assert_eq "$RC_BAD_JSON" "128" "dedupe --json --bad-flag must exit 128"
assert_eq "$RC_EXTRA_JSON" "128" "dedupe --json extra-arg must exit 128"
python3 - "$DD_BAD_JSON" "$DD_EXTRA_JSON" <<'PY'
import json, sys
for raw in sys.argv[1:]:
    d = json.loads(raw)
    assert d["ok"] is False and "unknown option" in d["error"], d
PY

# GIT_DIR + GIT_WORK_TREE and GIT_INDEX_FILE override isolation
DD_OTHER="$TMP_ROOT/repo_dedupe_other"
git init -q -b main "$DD_OTHER"
printf "only-one
" > "$DD_OTHER/one.txt"
git -C "$DD_OTHER" add one.txt
git -C "$DD_OTHER" commit -q -m init
sleep 1
touch "$DD_OTHER/.git/index"

DD_ENV_JSON="$(cd "$DD_EDGE" && GIT_DIR="$DD_OTHER/.git" GIT_WORK_TREE="$DD_OTHER" "$CLEFT_BIN" dedupe --json)"
python3 - "$DD_ENV_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["files_scanned"] == 1 and d["candidate_files"] == 0, d
PY

DD_EMPTY_IDX="$TMP_ROOT/dd_empty.idx"
GIT_INDEX_FILE="$DD_EMPTY_IDX" git -C "$DD_EDGE" read-tree --empty
DD_IDX_JSON="$(GIT_INDEX_FILE="$DD_EMPTY_IDX" "$CLEFT_BIN" -C "$DD_EDGE" dedupe --json)"
python3 - "$DD_IDX_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["files_scanned"] == 0 and d["candidate_files"] == 0, d
PY

# Separate git-dir + core.worktree discovery from linked worktree
DD_SEP_GD="$TMP_ROOT/dd_sep.git"
DD_SEP_MAIN="$TMP_ROOT/dd_sep_main"
DD_SEP_LINK="$TMP_ROOT/dd_sep_link"
git init -q -b main --separate-git-dir "$DD_SEP_GD" "$DD_SEP_MAIN"
git -C "$DD_SEP_MAIN" config core.worktree "$DD_SEP_MAIN"
python3 - "$DD_SEP_MAIN" <<'PY'
import os, sys
open(os.path.join(sys.argv[1], "sep.bin"), "wb").write(b"S" * 16384)
PY
git -C "$DD_SEP_MAIN" add sep.bin
git -C "$DD_SEP_MAIN" commit -q -m init
git -C "$DD_SEP_MAIN" worktree add -q -b sep-link "$DD_SEP_LINK" main
sleep 1
touch "$DD_SEP_GD/index" "$DD_SEP_GD/worktrees/dd_sep_link/index"
DD_SEP_JSON="$("$CLEFT_BIN" -C "$DD_SEP_LINK" dedupe --json)"
python3 - "$DD_SEP_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["worktrees_scanned"] == 2 and d["candidate_files"] == 1, d
PY

# Split index returns exit 128 error JSON instead of silent ok:true empty scan
git -C "$DD_SEP_MAIN" update-index --split-index
set +e
DD_SPLIT_JSON="$("$CLEFT_BIN" -C "$DD_SEP_MAIN" dedupe --json 2>/dev/null)"
RC_SPLIT=$?
set -e
assert_eq "$RC_SPLIT" "128" "dedupe must refuse split index with exit 128"
python3 - "$DD_SPLIT_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is False and "split" in d["error"], d
PY
git -C "$DD_SEP_MAIN" update-index --no-split-index

# Unreadable index returns exit 128 error JSON (when non-root)
if [ "$(id -u)" != "0" ]; then
    chmod 000 "$DD_SEP_GD/index"
    set +e
    DD_UNREAD_JSON="$("$CLEFT_BIN" -C "$DD_SEP_MAIN" dedupe --json 2>/dev/null)"
    RC_UNREAD=$?
    set -e
    chmod 644 "$DD_SEP_GD/index"
    assert_eq "$RC_UNREAD" "128" "dedupe must fail on unreadable index"
    python3 - "$DD_UNREAD_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is False and "index" in d["error"], d
PY
fi

# Merge conflict single counting + clean --json output on APFS apply
DD_CONF="$TMP_ROOT/repo_dedupe_conf"
git init -q -b main "$DD_CONF"
python3 - "$DD_CONF" <<'PY'
import os, sys
r = sys.argv[1]
open(os.path.join(r, "conflict.txt"), "w").write("base\n")
open(os.path.join(r, "c1.bin"), "wb").write(b"M" * 16384)
open(os.path.join(r, "c2.bin"), "wb").write(b"M" * 16384)
PY
git -C "$DD_CONF" add -A
git -C "$DD_CONF" commit -q -m base
git -C "$DD_CONF" checkout -q -b side
printf "side\n" > "$DD_CONF/conflict.txt"
git -C "$DD_CONF" commit -q -am side
git -C "$DD_CONF" checkout -q main
printf "main\n" > "$DD_CONF/conflict.txt"
git -C "$DD_CONF" commit -q -am main
set +e
git -C "$DD_CONF" merge -q side >/dev/null 2>&1
set -e
sleep 1
touch "$DD_CONF/.git/index"
DD_CONF_DRY="$("$CLEFT_BIN" -C "$DD_CONF" dedupe --json)"
python3 - "$DD_CONF_DRY" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["files_scanned"] == 3 and d["skipped_dirty"] == 1 and d["candidate_files"] == 1, d
PY
if [ "$COW_SUPPORTED" = "1" ]; then
    DD_CONF_APP="$("$CLEFT_BIN" -C "$DD_CONF" dedupe --apply --json)"
    python3 - "$DD_CONF_APP" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["deduped_files"] == 1 and d["skipped_dirty"] == 1, d
PY
fi

# Multi-donor cluster (same OID, working bytes A / a / a via clean filter)
DD_FILT="$TMP_ROOT/repo_dedupe_filt"
git init -q -b main "$DD_FILT"
git -C "$DD_FILT" config filter.up.clean "tr a-z A-Z"
git -C "$DD_FILT" config filter.up.smudge "cat"
printf "*.dat filter=up\n" > "$DD_FILT/.gitattributes"
python3 - "$DD_FILT" <<'PY'
import os, sys
r = sys.argv[1]
open(os.path.join(r, "f1.dat"), "wb").write(b"A" * 8192)
open(os.path.join(r, "f2.dat"), "wb").write(b"a" * 8192)
open(os.path.join(r, "f3.dat"), "wb").write(b"a" * 8192)
PY
git -C "$DD_FILT" add -A
git -C "$DD_FILT" commit -q -m init
sleep 1
touch "$DD_FILT/.git/index"
DD_FILT_JSON="$("$CLEFT_BIN" -C "$DD_FILT" dedupe --json)"
python3 - "$DD_FILT_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["candidate_files"] == 1 and d["reclaimable_bytes"] == 8192 and d["skipped_dirty"] == 0, d
PY

# macOS APFS 3-copy pre-shared accounting + user xattr preservation
if [ "$COW_SUPPORTED" = "1" ] && [ "$(uname -s)" = "Darwin" ]; then
    DD_3C="$TMP_ROOT/repo_dedupe_3copy"
    git init -q -b main "$DD_3C"
    python3 - "$DD_3C" <<'PY'
import os, sys
r = sys.argv[1]
open(os.path.join(r, "p1.bin"), "wb").write(b"P" * 16384)
open(os.path.join(r, "p2.bin"), "wb").write(b"P" * 16384)
open(os.path.join(r, "xattr.bin"), "wb").write(b"P" * 16384)
PY
    cp -c "$DD_3C/p2.bin" "$DD_3C/p3.bin"
    xattr -w user.cleft_keep "yes" "$DD_3C/xattr.bin"
    git -C "$DD_3C" add -A
    git -C "$DD_3C" commit -q -m init
    sleep 1
    touch "$DD_3C/.git/index"
    DD_3C_DRY="$("$CLEFT_BIN" -C "$DD_3C" dedupe --json)"
    python3 - "$DD_3C_DRY" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["candidate_files"] == 2 and d["reclaimable_bytes"] == 16384 and d["skipped_other"] == 1, d
PY
    DD_3C_APP="$("$CLEFT_BIN" -C "$DD_3C" dedupe --apply --json)"
    python3 - "$DD_3C_APP" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["deduped_files"] == 2 and d["reclaimed_bytes"] == 16384 and d["skipped_other"] == 1, d
PY
    assert_eq "$(xattr -p user.cleft_keep "$DD_3C/xattr.bin")" "yes" "macOS custom user xattr must be preserved"
fi
# Relative GIT_INDEX_FILE from subdirectory matches Git root resolution
mkdir -p "$DD_OTHER/sub"
(cd "$DD_OTHER" && GIT_INDEX_FILE="alt.idx" git add one.txt)
DD_REL_IDX="$(cd "$DD_OTHER/sub" && GIT_INDEX_FILE="alt.idx" "$CLEFT_BIN" dedupe --json)"
python3 - "$DD_REL_IDX" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["files_scanned"] == 1, d
PY

# Separate git-dir nested inside another repo uses core.worktree, not outer parent
DD_OUTER="$TMP_ROOT/dd_outer_repo"
git init -q -b main "$DD_OUTER"
DD_NEST_GD="$DD_OUTER/inner.git"
DD_NEST_MAIN="$TMP_ROOT/dd_nest_main"
DD_NEST_LINK="$TMP_ROOT/dd_nest_link"
git init -q -b main --separate-git-dir "$DD_NEST_GD" "$DD_NEST_MAIN"
git -C "$DD_NEST_MAIN" config core.worktree "$DD_NEST_MAIN"
python3 - "$DD_NEST_MAIN" <<'PY'
import os, sys
open(os.path.join(sys.argv[1], "n.bin"), "wb").write(b"N" * 8192)
PY
git -C "$DD_NEST_MAIN" add n.bin
git -C "$DD_NEST_MAIN" commit -q -m init
git -C "$DD_NEST_MAIN" worktree add -q -b nest-link "$DD_NEST_LINK" main
sleep 1
touch "$DD_NEST_GD/index" "$DD_NEST_GD/worktrees/dd_nest_link/index"
DD_NEST_JSON="$("$CLEFT_BIN" -C "$DD_NEST_LINK" dedupe --json)"
python3 - "$DD_NEST_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["worktrees_scanned"] == 2 and d["candidate_files"] == 1, d
PY

# >16 clean-filter variants still finds the matching pair without false dirty counts
DD_MANY="$TMP_ROOT/repo_dedupe_many"
git init -q -b main "$DD_MANY"
git -C "$DD_MANY" config filter.norm.clean "tr a-zA-Z X"
git -C "$DD_MANY" config filter.norm.smudge "cat"
printf "*.tok filter=norm\n" > "$DD_MANY/.gitattributes"
python3 - "$DD_MANY" <<'PY'
import os, sys
r = sys.argv[1]
for i in range(17):
    ch = chr(ord("a") + i)
    open(os.path.join(r, f"v{i:02d}.tok"), "wb").write(ch.encode() * 8192)
open(os.path.join(r, "v17.tok"), "wb").write(b"q" * 8192)
PY
git -C "$DD_MANY" add -A
git -C "$DD_MANY" commit -q -m init
sleep 1
touch "$DD_MANY/.git/index"
DD_MANY_JSON="$("$CLEFT_BIN" -C "$DD_MANY" dedupe --json)"
python3 - "$DD_MANY_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["candidate_files"] == 1 and d["reclaimable_bytes"] == 8192 and d["skipped_dirty"] == 0, d
PY

# Read-only main worktree does not block CoW apply on writable linked worktree (when non-root)
if [ "$COW_SUPPORTED" = "1" ] && [ "$(id -u)" != "0" ]; then
    DD_RO="$TMP_ROOT/repo_dedupe_ro"
    DD_RO_WT2="$TMP_ROOT/wt_dedupe_ro2"
    git init -q -b main "$DD_RO"
    python3 - "$DD_RO" <<'PY'
import os, sys
open(os.path.join(sys.argv[1], "ro.bin"), "wb").write(b"R" * 16384)
PY
    git -C "$DD_RO" add ro.bin
    git -C "$DD_RO" commit -q -m init
    git -C "$DD_RO" worktree add -q -b ro2 "$DD_RO_WT2" main
    sleep 1
    touch "$DD_RO/.git/index" "$DD_RO/.git/worktrees/wt_dedupe_ro2/index"
    chmod 555 "$DD_RO"
    DD_RO_APP="$("$CLEFT_BIN" -C "$DD_RO_WT2" dedupe --apply --json)"
    chmod 755 "$DD_RO"
    python3 - "$DD_RO_APP" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["cow_supported"] is True and d["deduped_files"] == 1 and d["reclaimed_bytes"] == 16384, d
PY
fi

# Separate gitdir named admin/.git with core.worktree must scan main, not admin
DD_ADMG="$TMP_ROOT/dd_adm_wrap"
mkdir -p "$DD_ADMG/admin"
DD_ADMM="$TMP_ROOT/dd_adm_main"
DD_ADML="$TMP_ROOT/dd_adm_link"
git init -q -b main --separate-git-dir "$DD_ADMG/admin/.git" "$DD_ADMM"
git -C "$DD_ADMM" config core.worktree "$DD_ADMM"
python3 - "$DD_ADMM" <<'PY'
import os, sys
open(os.path.join(sys.argv[1], "adm.bin"), "wb").write(b"A" * 16384)
PY
git -C "$DD_ADMM" add adm.bin
git -C "$DD_ADMM" commit -q -m init
git -C "$DD_ADMM" worktree add -q -d "$DD_ADML" HEAD
sleep 1
touch "$DD_ADMG/admin/.git/index" "$DD_ADMG/admin/.git/worktrees/dd_adm_link/index"
DD_ADM_JSON="$("$CLEFT_BIN" -C "$DD_ADML" dedupe --json)"
python3 - "$DD_ADM_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["worktrees_scanned"] == 2 and d["candidate_files"] == 1 and d["skipped_dirty"] == 0, d
PY

# Single 0555 worktree root with writable .git still detects CoW and dedupes on Linux
if [ "$COW_SUPPORTED" = "1" ] && [ "$(id -u)" != "0" ] && [ "$(uname -s)" = "Linux" ]; then
    DD_RO1="$TMP_ROOT/repo_dedupe_ro_single"
    git init -q -b main "$DD_RO1"
    python3 - "$DD_RO1" <<'PY'
import os, sys
open(os.path.join(sys.argv[1], "r1.bin"), "wb").write(b"Q" * 16384)
open(os.path.join(sys.argv[1], "r2.bin"), "wb").write(b"Q" * 16384)
PY
    git -C "$DD_RO1" add r1.bin r2.bin
    git -C "$DD_RO1" commit -q -m init
    sleep 1
    touch "$DD_RO1/.git/index"
    chmod 555 "$DD_RO1"
    DD_RO1_APP="$("$CLEFT_BIN" -C "$DD_RO1" dedupe --apply --json)"
    chmod 755 "$DD_RO1"
    python3 - "$DD_RO1_APP" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["cow_supported"] is True and d["deduped_files"] == 1 and d["reclaimed_bytes"] == 16384, d
PY
fi

# Regression: git -c includeIf.onbranch:main does not leak to dest branch, and GIT_CONFIG does not drop git -c
DD_CFG="$TMP_ROOT/repo_r3_cfg"
git init -q -b main "$DD_CFG"
printf "a\n" > "$DD_CFG/a"
ln -s a "$DD_CFG/link"
git -C "$DD_CFG" add a link
git -C "$DD_CFG" commit -q -m init
printf "[core]\n\tsymlinks = false\n" > "$TMP_ROOT/r3_nosym.cfg"
: > "$TMP_ROOT/r3_empty.cfg"
mkdir -p "$TMP_ROOT/r3_bin"
ln -sf "$CLEFT_BIN" "$TMP_ROOT/r3_bin/git-cleft"
(cd "$DD_CFG" && PATH="$TMP_ROOT/r3_bin:$PATH" git -c "includeIf.onbranch:main.path=$TMP_ROOT/r3_nosym.cfg" cleft add -b r3-b1 "$TMP_ROOT/wt_r3_b1" >/dev/null)
[ -L "$TMP_ROOT/wt_r3_b1/link" ] || fail "61: source onbranch includeIf leaked into dest branch"
(cd "$DD_CFG" && PATH="$TMP_ROOT/r3_bin:$PATH" GIT_CONFIG="$TMP_ROOT/r3_empty.cfg" git -c core.symlinks=false cleft add -b r3-b2 "$TMP_ROOT/wt_r3_b2" >/dev/null)
[ ! -L "$TMP_ROOT/wt_r3_b2/link" ] && [ -f "$TMP_ROOT/wt_r3_b2/link" ] || fail "61: GIT_CONFIG suppressed git -c core.symlinks=false"

# Regression: .cleftinclude with tracked pathspec-magic filename on source branch still clones ignored file
DD_INC="$TMP_ROOT/repo_r3_inc"
git init -q -b main "$DD_INC"
printf "base\n" > "$DD_INC/a.txt"
printf "*\n" > "$DD_INC/.cleftinclude"
printf "cache\n" > "$DD_INC/.gitignore"
git -C "$DD_INC" add a.txt .cleftinclude .gitignore
git -C "$DD_INC" commit -q -m init
git -C "$DD_INC" branch other
printf "x\n" > "$DD_INC/:(literal)tracked"
git -C "$DD_INC" --literal-pathspecs add -- ':(literal)tracked'
git -C "$DD_INC" commit -q -m magic
printf "cached\n" > "$DD_INC/cache"
DD_INC_JSON="$("$CLEFT_BIN" -C "$DD_INC" add --json "$TMP_ROOT/wt_r3_inc" other)"
python3 - "$DD_INC_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["included_entries"] == 1, d
PY
[ -f "$TMP_ROOT/wt_r3_inc/cache" ] || fail "61: .cleftinclude failed with tracked pathspec-magic filename"

# Regression: overlong .git gitfile inside enclosing parent repo must fail with exit 128
DD_OV="$TMP_ROOT/repo_r3_overlong"
git init -q -b main "$DD_OV"
printf "hi\n" > "$DD_OV/f"
git -C "$DD_OV" add f
git -C "$DD_OV" commit -q -m init
mkdir -p "$DD_OV/sub"
python3 - "$DD_OV/sub" <<'PY'
import os, sys
p = os.path.abspath(sys.argv[1])
r = "../inner-admin"
while len(p) + 1 + len(r) < 4100:
    r = "./" + r
open(os.path.join(p, ".git"), "w").write("gitdir: " + r + "\n")
PY
set +e
"$CLEFT_BIN" -C "$DD_OV/sub" add -d "$TMP_ROOT/wt_r3_overlong" HEAD >/dev/null 2>&1
RC_OV=$?
set -e
assert_eq "$RC_OV" "128" "overlong .git gitfile must fail with exit 128 without escaping to parent repo"
[ ! -e "$TMP_ROOT/wt_r3_overlong" ] || fail "61: overlong .git gitfile mutated enclosing parent repo"

# Round 4 regressions: overlong absolute gitfile, escaping pathspec-magic symlink in include, literal brackets in gitdir:, gitdir/i: range, symlinked .git marker, and user lock reason starting with initializing
python3 - "$DD_OV/sub" "$DD_OV/.git" <<'PY'
import os, sys
base = os.path.abspath(sys.argv[2])
pad = "/." * ((4100 - len(base)) // 2)
open(os.path.join(sys.argv[1], ".git"), "w").write("gitdir: " + base + pad + "/missing\n")
PY
set +e
"$CLEFT_BIN" -C "$DD_OV/sub" add -d "$TMP_ROOT/wt_r4_overlong" HEAD >/dev/null 2>&1
RC_OV4=$?
set -e
assert_eq "$RC_OV4" "128" "overlong absolute .git gitfile must fail with exit 128"
[ ! -e "$TMP_ROOT/wt_r4_overlong" ] || fail "61: overlong absolute .git gitfile created worktree"

ln -s ../absent "$DD_INC/:(literal)link"
DD_INC4_JSON="$("$CLEFT_BIN" -C "$DD_INC" add --json -d "$TMP_ROOT/wt_r4_inc" other)"
python3 - "$DD_INC4_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["included_entries"] == 1, d
PY
[ -f "$TMP_ROOT/wt_r4_inc/cache" ] || fail "61: escaping pathspec-magic symlink broke .cleftinclude"

DD_BRK="$TMP_ROOT/repo[1]"
git init -q -b main "$DD_BRK"
printf "a\n" > "$DD_BRK/a"
ln -s a "$DD_BRK/link"
git -C "$DD_BRK" add a link
git -C "$DD_BRK" commit -q -m init
git -C "$DD_BRK" config core.symlinks true
git -C "$DD_BRK" config "includeIf.gitdir:./worktrees/.path" "$TMP_ROOT/r3_nosym.cfg"
"$CLEFT_BIN" -C "$DD_BRK" add -d "$TMP_ROOT/wt_r4_brk" HEAD >/dev/null
[ ! -L "$TMP_ROOT/wt_r4_brk/link" ] && [ -f "$TMP_ROOT/wt_r4_brk/link" ] || fail "61: literal brackets broke relative gitdir: include"

DD_IC="$TMP_ROOT/proj_repo"
git init -q -b main "$DD_IC"
printf "a\n" > "$DD_IC/a"
ln -s a "$DD_IC/link"
git -C "$DD_IC" add a link
git -C "$DD_IC" commit -q -m init
git -C "$DD_IC" config core.symlinks true
git -C "$DD_IC" config "includeIf.gitdir/i:proj[.-Z]repo/.path" "$TMP_ROOT/r3_nosym.cfg"
"$CLEFT_BIN" -C "$DD_IC" add -d "$TMP_ROOT/wt_r4_ic" HEAD >/dev/null
[ -L "$TMP_ROOT/wt_r4_ic/link" ] || fail "61: gitdir/i: bracket range falsely matched underscore"

DD_SLK="$TMP_ROOT/repo_r4_symdotgit"
git init -q -b main "$DD_SLK"
dd if=/dev/urandom of="$DD_SLK/blob.bin" bs=16384 count=1 2>/dev/null
git -C "$DD_SLK" add blob.bin
git -C "$DD_SLK" commit -q -m init
git -C "$DD_SLK" worktree add -q -d "$TMP_ROOT/wt_r4_symdotgit" HEAD
mkdir -p "$TMP_ROOT/wt_r4_symdotgit/.meta"
mv "$TMP_ROOT/wt_r4_symdotgit/.git" "$TMP_ROOT/wt_r4_symdotgit/.meta/gitfile"
ln -s .meta/gitfile "$TMP_ROOT/wt_r4_symdotgit/.git"
git -C "$DD_SLK" worktree lock --reason "initializing build cache" "$TMP_ROOT/wt_r4_symdotgit"
sleep 1
touch "$DD_SLK/.git/index" "$DD_SLK/.git/worktrees/wt_r4_symdotgit/index"
SLK_JSON="$("$CLEFT_BIN" -C "$DD_SLK" dedupe --json)"
python3 - "$SLK_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["worktrees_scanned"] == 2 and d["candidate_files"] == 1 and d["reclaimable_bytes"] == 16384, d
PY

# Round 5 regressions: FIFO beside unused PATH git, gitdir:~/ with glob metacharacters in HOME, and long ?-filled ./ config dir
R5_FIFO_DIR="$TMP_ROOT/r5_unused_git"
mkdir -p "$R5_FIFO_DIR/bin" "$R5_FIFO_DIR/etc"
ln -s "$(command -v git)" "$R5_FIFO_DIR/bin/git"
mkfifo "$R5_FIFO_DIR/etc/gitattributes"
(
    unset GIT_ATTR_NOSYSTEM
    PATH="$PATH:$R5_FIFO_DIR/bin" "$CLEFT_BIN" -C "$DD_IC" add -q -d "$TMP_ROOT/wt_r5_fifo" HEAD
)
[ -f "$TMP_ROOT/wt_r5_fifo/a" ] || fail "61: unused PATH gitattributes FIFO blocked cleft add"

R5_REAL="$(cd "$TMP_ROOT" && pwd -P)"
R5_HOME="$R5_REAL/h[1]"
mkdir -p "$R5_HOME/sub" "$R5_REAL/h1/sub"
printf "[core]\n\tsymlinks = true\n[includeIf \"gitdir:~/sub/\"]\n\tpath = %s\n" "$R5_REAL/r3_nosym.cfg" > "$R5_HOME/.gitconfig"
for r5r in "$R5_HOME/sub" "$R5_REAL/h1/sub"; do
    git init -q -b main "$r5r"
    printf "a\n" > "$r5r/a"
    ln -s a "$r5r/link"
    git -C "$r5r" add a link
    git -C "$r5r" commit -q -m init
    git -C "$r5r" config --unset core.symlinks >/dev/null 2>&1 || true
done
HOME="$R5_HOME" "$CLEFT_BIN" -C "$R5_REAL/h1/sub" add -q -d "$TMP_ROOT/wt_r5_h1" HEAD
[ ! -L "$TMP_ROOT/wt_r5_h1/link" ] && [ -f "$TMP_ROOT/wt_r5_h1/link" ] || fail "61: gitdir:~/ escaped HOME metacharacters (h1/sub missed)"
HOME="$R5_HOME" "$CLEFT_BIN" -C "$R5_HOME/sub" add -q -d "$TMP_ROOT/wt_r5_hbrk" HEAD
[ -L "$TMP_ROOT/wt_r5_hbrk/link" ] || fail "61: gitdir:~/ escaped HOME metacharacters (h[1]/sub falsely matched)"

if [ "$(uname -s)" = "Linux" ]; then
    R5_Q="$(python3 - "$TMP_ROOT" <<'PY'
import os, sys
p = sys.argv[1]
for n in (240, 240, 240, 240, 240, 240, 240, 240, 180):
    p = os.path.join(p, "?" * n)
os.makedirs(p, exist_ok=True)
print(p)
PY
)"
    git init -q -b main "$R5_Q"
    printf "a\n" > "$R5_Q/a"
    ln -s a "$R5_Q/link"
    git -C "$R5_Q" add a link
    git -C "$R5_Q" commit -q -m init
    git -C "$R5_Q" config core.symlinks true
    git -C "$R5_Q" config "includeIf.gitdir:./worktrees/.path" "$TMP_ROOT/r3_nosym.cfg"
    "$CLEFT_BIN" -C "$R5_Q" add -q -d "$TMP_ROOT/wt_r5_longq" HEAD
    [ ! -L "$TMP_ROOT/wt_r5_longq/link" ] && [ -f "$TMP_ROOT/wt_r5_longq/link" ] || fail "61: long ?-filled ./ gitdir include failed"
fi

# Round 6 regressions: // in included config filename, // in gitdir: condition, CRLF commit header, and multi-RO dedupe on Linux
R6_SLASH="$TMP_ROOT/r6_slash"
git init -q -b main "$R6_SLASH"
printf "a\n" > "$R6_SLASH/a"
ln -s a "$R6_SLASH/link"
git -C "$R6_SLASH" add a link
git -C "$R6_SLASH" commit -q -m init
git -C "$R6_SLASH" config core.symlinks true
git config --file "$R6_SLASH/.git/policy" "includeIf.gitdir:./worktrees/.path" "$TMP_ROOT/r3_nosym.cfg"
git -C "$R6_SLASH" config include.path "$TMP_ROOT//r6_slash/.git/policy"
"$CLEFT_BIN" -C "$R6_SLASH" add -q -d "$TMP_ROOT/wt_r6_cfgslash" HEAD
[ ! -L "$TMP_ROOT/wt_r6_cfgslash/link" ] && [ -f "$TMP_ROOT/wt_r6_cfgslash/link" ] || fail "61: // in config filename skipped ./ include"

R6_PAT="$TMP_ROOT/r6_pat"
git init -q -b main "$R6_PAT"
printf "a\n" > "$R6_PAT/a"
ln -s a "$R6_PAT/link"
git -C "$R6_PAT" add a link
git -C "$R6_PAT" commit -q -m init
git -C "$R6_PAT" config core.symlinks true
git -C "$R6_PAT" config "includeIf.gitdir:$R6_PAT//[.]git/worktrees/.path" "$TMP_ROOT/r3_nosym.cfg"
"$CLEFT_BIN" -C "$R6_PAT" add -q -d "$TMP_ROOT/wt_r6_patslash" HEAD
[ -L "$TMP_ROOT/wt_r6_patslash/link" ] || fail "61: // in gitdir: condition falsely matched"

R6_CRLF_OID="$(git -C "$R6_PAT" cat-file commit HEAD | python3 -c 'import sys; d=sys.stdin.buffer.read(); i=d.index(b"\n"); sys.stdout.buffer.write(d[:i]+b"\r"+d[i:])' | git -C "$R6_PAT" hash-object --literally -w -t commit --stdin)"
set +e
"$CLEFT_BIN" -C "$R6_PAT" add -q -d "$TMP_ROOT/wt_r6_crlf" "$R6_CRLF_OID" >/dev/null 2>&1
RC_CRLF=$?
set -e
assert_eq "$RC_CRLF" "128" "CRLF commit tree header must fail with exit 128"
[ ! -e "$TMP_ROOT/wt_r6_crlf" ] || fail "61: CRLF commit created corrupt worktree"

if [ "$(uname -s)" = "Linux" ] && [ "$(id -u)" != "0" ]; then
    R6_RO2="$TMP_ROOT/r6_ro2"
    git init -q -b main "$R6_RO2"
    dd if=/dev/urandom of="$R6_RO2/ro1.bin" bs=16384 count=1 2>/dev/null
    dd if="$R6_RO2/ro1.bin" of="$R6_RO2/ro2.bin" bs=16384 2>/dev/null
    chmod 444 "$R6_RO2/ro1.bin" "$R6_RO2/ro2.bin"
    git -C "$R6_RO2" add ro1.bin ro2.bin
    git -C "$R6_RO2" commit -q -m init
    sleep 1
    touch "$R6_RO2/.git/index"
    R6_RO2_JSON="$("$CLEFT_BIN" -C "$R6_RO2" dedupe --json)"
    python3 - "$R6_RO2_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["candidate_files"] == 0 and d["reclaimable_bytes"] == 0 and d["skipped_other"] == 1, d
PY
fi

# Round 7 regressions: branch matching .git/config with -b, onbranch // & leading / & \/, and symlinked included config file
git -C "$R6_PAT" branch config HEAD
"$CLEFT_BIN" -C "$R6_PAT" add -q -b derived_from_config "$TMP_ROOT/wt_r7_cfgbr" config
[ -f "$TMP_ROOT/wt_r7_cfgbr/a" ] || fail "61: branch named config failed with -b"

R7_SYM="$TMP_ROOT/r7_symcfg"
git init -q -b main "$R7_SYM"
printf "a\n" > "$R7_SYM/a"
ln -s a "$R7_SYM/link"
git -C "$R7_SYM" add a link
git -C "$R7_SYM" commit -q -m init
git -C "$R7_SYM" config core.symlinks true
mkdir -p "$TMP_ROOT/r7_other"
git config --file "$TMP_ROOT/r7_other/real" "includeIf.gitdir:./worktrees/.path" "$TMP_ROOT/r3_nosym.cfg"
ln -s "$TMP_ROOT/r7_other/real" "$R7_SYM/.git/policy"
ln -s "$R7_SYM/.git" "$TMP_ROOT/r7_alias"
git -C "$R7_SYM" config include.path "$TMP_ROOT/r7_alias/policy"
"$CLEFT_BIN" -C "$R7_SYM" add -q -d "$TMP_ROOT/wt_r7_symcfg" HEAD
[ -L "$TMP_ROOT/wt_r7_symcfg/link" ] || fail "61: symlinked included config matched wrong gitdir:./"

R7_OB="$TMP_ROOT/r7_onbranch"
git init -q -b main "$R7_OB"
printf "a\n" > "$R7_OB/a"
ln -s a "$R7_OB/link"
git -C "$R7_OB" add a link
git -C "$R7_OB" commit -q -m init
git -C "$R7_OB" config core.symlinks true
git -C "$R7_OB" config "includeIf.onbranch:release[.]1//hotfix.path" "$TMP_ROOT/r3_nosym.cfg"
git -C "$R7_OB" config "includeIf.onbranch:/release[.]1/hotfix.path" "$TMP_ROOT/r3_nosym.cfg"
"$CLEFT_BIN" -C "$R7_OB" add -q -b release.1/hotfix "$TMP_ROOT/wt_r7_ob1" HEAD
[ -L "$TMP_ROOT/wt_r7_ob1/link" ] || fail "61: onbranch // or leading / falsely matched"
git -C "$R7_OB" config "includeIf.onbranch:release[.]1\\/hotfix2.path" "$TMP_ROOT/r3_nosym.cfg"
"$CLEFT_BIN" -C "$R7_OB" add -q -b release.1/hotfix2 "$TMP_ROOT/wt_r7_ob2" HEAD
[ ! -L "$TMP_ROOT/wt_r7_ob2/link" ] && [ -f "$TMP_ROOT/wt_r7_ob2/link" ] || fail "61: onbranch escaped slash missed"

R8_BRK="$TMP_ROOT/r8_brk"
git init -q -b main "$R8_BRK"
printf "a\n" > "$R8_BRK/a"
ln -s a "$R8_BRK/link"
git -C "$R8_BRK" add a link
git -C "$R8_BRK" commit -q -m init
git -C "$R8_BRK" config core.symlinks true
git -C "$R8_BRK" config "includeIf.onbranch:release[^/]1/hotfix.path" "$TMP_ROOT/r3_nosym.cfg"
"$CLEFT_BIN" -C "$R8_BRK" add -q -b release.1/hotfix "$TMP_ROOT/wt_r8_brk" HEAD
[ -f "$TMP_ROOT/wt_r8_brk/link" ] && [ ! -L "$TMP_ROOT/wt_r8_brk/link" ] || fail "61: bracket-slash onbranch includeIf missed"

printf '[includeIf "gitdir:~/"]\n\tpath = %s\n' "$TMP_ROOT/r3_nosym.cfg" > "$TMP_ROOT/r9_home.cfg"
set +e
HOME="" GIT_CONFIG_GLOBAL="$TMP_ROOT/r9_home.cfg" "$CLEFT_BIN" -C "$R8_BRK" add -q -b r9_empty_home "$TMP_ROOT/wt_r9_eh" HEAD >/dev/null 2>&1
RC_EH=$?
set -e
assert_eq "$RC_EH" "128" "HOME='' with gitdir:~/ must fail with exit 128"

R9_DEEP="$(cd "$TMP_ROOT" && pwd -P)/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb/cccccccccccccccccccccccccccccccccccccccccccccccccc/dddddddddddddddddddddddddddddddddddddddddddddddddd/eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee/repo"
mkdir -p "$R9_DEEP"
git init -q -b main "$R9_DEEP"
printf "a\n" > "$R9_DEEP/a"
ln -s a "$R9_DEEP/link"
git -C "$R9_DEEP" add a link && git -C "$R9_DEEP" commit -q -m init
git -C "$R9_DEEP" config --unset-all core.symlinks 2>/dev/null || true
printf '[includeIf "gitdir:%s/.git/worktrees/"]\n\tpath = %s\n' "$R9_DEEP" "$TMP_ROOT/r3_nosym.cfg" > "$TMP_ROOT/r9_deep.cfg"
GIT_CONFIG_GLOBAL="$TMP_ROOT/r9_deep.cfg" "$CLEFT_BIN" -C "$R9_DEEP" add -q -d "$TMP_ROOT/wt_r9_deep" HEAD
[ -f "$TMP_ROOT/wt_r9_deep/link" ] && [ ! -L "$TMP_ROOT/wt_r9_deep/link" ] || fail "61: >255-byte gitdir: subsection truncated"

pass "61 cleft dedupe hardened edge cases (symlink parent, env, conflicts, sparse, split/unreadable, separate gitdir, multi-donor, 3-copy, xattr, ro-main, r3-r7 regressions)"

# 62. CLI help/option validation and contrib wrapper/hook smoke tests
for sub in dedupe doctor include; do
    OUT_H="$("$CLEFT_BIN" "$sub" -h)"
    printf '%s' "$OUT_H" | grep -q "usage: cleft" || fail "62: $sub -h missing usage"
    OUT_HELP="$("$CLEFT_BIN" "$sub" --help)"
    printf '%s' "$OUT_HELP" | grep -q "usage: cleft" || fail "62: $sub --help missing usage"
done

set +e
ERR_DOC="$("$CLEFT_BIN" doctor --bogus 2>&1)"
RC_DOC=$?
ERR_DOC_JSON="$("$CLEFT_BIN" doctor --json --bogus 2>&1)"
RC_DOC_JSON=$?
set -e
assert_eq "$RC_DOC" "128" "62: doctor --bogus must exit 128"
printf '%s' "$ERR_DOC" | grep -q "unknown option '--bogus'" || fail "62: doctor --bogus error message"
assert_eq "$RC_DOC_JSON" "128" "62: doctor --json --bogus must exit 128"
python3 - "$ERR_DOC_JSON" <<'PY' || fail "62: doctor --json --bogus must emit valid error JSON"
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is False and "--bogus" in d["error"], d
PY

INC_CLI="$TMP_ROOT/inc_cli"
mkdir -p "$INC_CLI"
git init -q -b main "$INC_CLI"
printf "tracked\n" > "$INC_CLI/a.txt"
printf "ignored.txt\n" > "$INC_CLI/.gitignore"
printf "ignored.txt\n" > "$INC_CLI/.cleftinclude"
printf "local-secret\n" > "$INC_CLI/ignored.txt"
git -C "$INC_CLI" add a.txt .gitignore .cleftinclude && git -C "$INC_CLI" commit -q -m init
"$CLEFT_BIN" -C "$INC_CLI" add -q --no-include -d "$TMP_ROOT/inc_cli_wt" HEAD
"$CLEFT_BIN" -C "$INC_CLI" add -q --no-include -d "$TMP_ROOT/-dash-wt" HEAD

set +e
ERR_INC_FLAG="$("$CLEFT_BIN" -C "$INC_CLI" include --apply "$TMP_ROOT/inc_cli_wt" 2>&1)"
RC_INC_FLAG=$?
ERR_INC_EXTRA="$("$CLEFT_BIN" -C "$INC_CLI" include "$TMP_ROOT/inc_cli_wt" "$TMP_ROOT/-dash-wt" 2>&1)"
RC_INC_EXTRA=$?
ERR_INC_NONE="$("$CLEFT_BIN" -C "$INC_CLI" include 2>&1)"
RC_INC_NONE=$?
set -e
assert_eq "$RC_INC_FLAG" "128" "62: include --apply must exit 128"
printf '%s' "$ERR_INC_FLAG" | grep -q "unknown option '--apply'" || fail "62: include --apply must reject flag"
assert_eq "$RC_INC_EXTRA" "128" "62: include with two paths must exit 128"
assert_eq "$RC_INC_NONE" "1" "62: include without path must exit 1"

(cd "$TMP_ROOT" && "$CLEFT_BIN" -C "$INC_CLI" include -- "$TMP_ROOT/-dash-wt" >/dev/null)
[ -f "$TMP_ROOT/-dash-wt/ignored.txt" ] || fail "62: include -- <dash-path> must copy included file"

if [ -x "$SCRIPT_REPO_DIR/contrib/git-wrapper/git" ]; then
    WRAP_BIN="$TMP_ROOT/wrap_bin"
    mkdir -p "$WRAP_BIN"
    ln -sf "$CLEFT_BIN" "$WRAP_BIN/cleft"
    cp "$SCRIPT_REPO_DIR/contrib/git-wrapper/git" "$WRAP_BIN/git"
    chmod +x "$WRAP_BIN/git"
    PATH="$WRAP_BIN:$PATH" git -C "$INC_CLI" rev-parse --is-inside-work-tree >/dev/null
    (cd "$INC_CLI" && PATH="$WRAP_BIN:$PATH" git worktree add -q -d "$TMP_ROOT/wt_wrap" HEAD)
    [ -f "$TMP_ROOT/wt_wrap/a.txt" ] || fail "62: contrib git-wrapper failed worktree add"
fi

if command -v jq >/dev/null 2>&1 && [ -x "$SCRIPT_REPO_DIR/contrib/worktree-hooks/worktree-create.sh" ]; then
    HOOK_BIN="$TMP_ROOT/hook_bin"
    mkdir -p "$HOOK_BIN"
    ln -sf "$CLEFT_BIN" "$HOOK_BIN/cleft"
    HOOK_OUT="$(printf '{"cwd":"%s","name":"hook-wt-1"}' "$INC_CLI" | PATH="$HOOK_BIN:$PATH" "$SCRIPT_REPO_DIR/contrib/worktree-hooks/worktree-create.sh" 2>/dev/null)"
    [ -d "$HOOK_OUT" ] && [ -f "$HOOK_OUT/a.txt" ] || fail "62: worktree-create.sh failed"
    printf '{"worktree_path":"%s"}' "$HOOK_OUT" | PATH="$HOOK_BIN:$PATH" "$SCRIPT_REPO_DIR/contrib/worktree-hooks/worktree-remove.sh"
    [ ! -e "$HOOK_OUT" ] || fail "62: worktree-remove.sh failed"
fi

pass "62 CLI help/option validation and contrib wrapper/hook smoke tests"

printf "\nAll %d parity test groups passed (%d skipped on this host).\n" "$PASSED" "$SKIPPED"
