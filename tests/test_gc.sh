#!/usr/bin/env bash
set -euo pipefail

CLEFT_BIN="${1:-./cleft}"
CLEFT_BIN="$(cd "$(dirname "$CLEFT_BIN")" && pwd)/$(basename "$CLEFT_BIN")"

TMP_BASE="${TMPDIR:-/tmp}"
TMP_BASE="${TMP_BASE%/}"
TMP_ROOT="$(mktemp -d "$TMP_BASE/cleft-gc-XXXXXX")"
BG_PIDS=()

cleanup() {
    local p
    for p in "${BG_PIDS[@]:-}"; do
        if [ -n "$p" ]; then
            kill "$p" 2>/dev/null || true
            wait "$p" 2>/dev/null || true
        fi
    done
    rm -rf "$TMP_ROOT"
}
trap cleanup EXIT

PASSED=0
FAILED=0

pass() {
    PASSED=$((PASSED + 1))
    printf "  PASS: %s\n" "$1"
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

set_tree_mtime_ago() {
    local target="$1"
    local secs_ago="$2"
    python3 - "$target" "$secs_ago" <<'PY'
import os, sys, time
root = sys.argv[1]
t = int(time.time()) - int(sys.argv[2])
for cur, dirs, files in os.walk(root, topdown=False):
    dirs[:] = [d for d in dirs if d != ".git"]
    for name in files:
        if cur == root and name == ".git":
            continue
        p = os.path.join(cur, name)
        try:
            os.utime(p, (t, t), follow_symlinks=False)
        except (NotImplementedError, OSError):
            if not os.path.islink(p):
                os.utime(p, (t, t))
    for name in dirs:
        p = os.path.join(cur, name)
        os.utime(p, (t, t))
os.utime(root, (t, t))
PY
}

assert_json_err_128() {
    local label="$1"
    shift
    local out rc
    set +e
    out="$("$@" 2>/dev/null)"
    rc=$?
    set -e
    assert_eq "$rc" "128" "$label: exit code"
    python3 - "$out" "$label" <<'PY'
import json, sys
raw, label = sys.argv[1], sys.argv[2]
try:
    d = json.loads(raw)
except Exception as exc:
    sys.stderr.write(f"{label}: invalid JSON error output: {exc}: {raw!r}\n")
    sys.exit(1)
assert d.get("ok") is False, (label, d)
assert isinstance(d.get("error"), str) and len(d["error"]) > 0, (label, d)
PY
}

assert_plain_err_128() {
    local label="$1"
    shift
    local rc
    set +e
    "$@" >/dev/null 2>&1
    rc=$?
    set -e
    assert_eq "$rc" "128" "$label: exit code"
}

assert_help_ok() {
    local label="$1"
    shift
    local out rc
    set +e
    out="$("$@" 2>&1)"
    rc=$?
    set -e
    assert_eq "$rc" "0" "$label: exit code"
    if [ -z "$out" ]; then
        fail "$label: empty help output"
    fi
}

DOCTOR_JSON="$(cd "$TMP_ROOT" && "$CLEFT_BIN" doctor --json)"
COW_SUPPORTED="$(python3 -c 'import json,sys; print("1" if json.loads(sys.argv[1])["cow_supported"] else "0")' "$DOCTOR_JSON")"
FS_TYPE="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["filesystem"])' "$DOCTOR_JSON")"
printf "Running cleft gc/attic wall suite on filesystem=%s cow_supported=%s\n" "$FS_TYPE" "$COW_SUPPORTED"

if [ "$COW_SUPPORTED" = "0" ]; then
    export CLEFT_ALLOW_COPY_FALLBACK=1
fi

export GIT_AUTHOR_NAME="Test Author"
export GIT_AUTHOR_EMAIL="test@example.invalid"
export GIT_COMMITTER_NAME="Test Author"
export GIT_COMMITTER_EMAIL="test@example.invalid"

# Group 1: Safety wall - dirty worktree never deleted without --attic
REPO1="$TMP_ROOT/repo1"
git init -q -b main "$REPO1"
printf "alpha base\n" > "$REPO1/tracked_a.txt"
printf "beta base\n" > "$REPO1/tracked_b.txt"
printf "gamma base\n" > "$REPO1/clean.txt"
git -C "$REPO1" add -A
git -C "$REPO1" commit -q -m "initial commit"

WT1_DIRTY="$TMP_ROOT/wt1_dirty"
git -C "$REPO1" worktree add -q -b feat-dirty "$WT1_DIRTY" main
printf "alpha unstaged edit\n" > "$WT1_DIRTY/tracked_a.txt"
printf "beta staged edit\n" > "$WT1_DIRTY/tracked_b.txt"
git -C "$WT1_DIRTY" add tracked_b.txt
printf "brand new untracked note\n" > "$WT1_DIRTY/untracked_note.txt"
set_tree_mtime_ago "$WT1_DIRTY" 172800

WT1_MERGE="$TMP_ROOT/wt1_inprog"
git -C "$REPO1" worktree add -q -b feat-inprog "$WT1_MERGE" main
WT1_MERGE_ADMIN="$(git -C "$WT1_MERGE" rev-parse --absolute-git-dir)"
git -C "$WT1_MERGE" rev-parse HEAD > "$WT1_MERGE_ADMIN/MERGE_HEAD"
set_tree_mtime_ago "$WT1_MERGE" 172800

G1_JSON="$("$CLEFT_BIN" -C "$REPO1" gc --older-than 0 --json)"
python3 - "$G1_JSON" "$WT1_DIRTY" "$WT1_MERGE" <<'PY'
import json, os, sys

d = json.loads(sys.argv[1])
wt_dirty = os.path.realpath(sys.argv[2])
wt_merge = os.path.realpath(sys.argv[3])

want_top = {
    "ok", "dry_run", "attic", "older_than_seconds", "main_ref",
    "scanned", "removed", "attic_removed", "skipped_locked",
    "skipped_active", "kept_dirty", "reclaimed_bytes", "worktrees",
    "elapsed_ms",
}
assert set(d.keys()) == want_top, f"unexpected top keys: {set(d.keys()) ^ want_top}"
assert d["ok"] is True, d
assert d["dry_run"] is False, d
assert d["attic"] is False, d
assert d["older_than_seconds"] == 0, d
assert isinstance(d["main_ref"], str) and len(d["main_ref"]) > 0, d
assert d["scanned"] == 2, d
assert d["removed"] == 0, d
assert d["attic_removed"] == 0, d
assert d["skipped_locked"] == 0, d
assert d["skipped_active"] == 0, d
assert d["kept_dirty"] == 2, d
assert d["reclaimed_bytes"] == 0, d
assert isinstance(d["elapsed_ms"], (int, float)) and d["elapsed_ms"] >= 0, d

want_wt = {
    "path", "admin_name", "branch", "head", "status", "action", "reason",
    "locked", "dirty_files", "untracked_files", "unmerged_commits",
    "disk_bytes", "last_mtime", "attic_id",
}
by_path = {}
for w in d["worktrees"]:
    assert set(w.keys()) == want_wt, f"unexpected wt keys: {set(w.keys()) ^ want_wt}"
    by_path[os.path.realpath(w["path"])] = w

wd = by_path[wt_dirty]
assert wd["branch"] == "feat-dirty", wd
assert wd["status"] == "dirty", wd
assert wd["action"] == "kept", wd
assert wd["locked"] is False, wd
assert wd["dirty_files"] == 2, wd
assert wd["untracked_files"] == 1, wd
assert wd["unmerged_commits"] == 0, wd
assert wd["disk_bytes"] > 0, wd
assert isinstance(wd["last_mtime"], int) and wd["last_mtime"] > 0, wd
assert wd["attic_id"] == "", wd

wm = by_path[wt_merge]
assert wm["status"] == "dirty", wm
assert wm["action"] == "kept", wm
assert wm["locked"] is False, wm
assert wm["attic_id"] == "", wm
PY

assert_eq "$(cat "$WT1_DIRTY/tracked_a.txt")" "alpha unstaged edit" "G1: unstaged edit preserved"
assert_eq "$(cat "$WT1_DIRTY/tracked_b.txt")" "beta staged edit" "G1: staged edit preserved"
assert_eq "$(cat "$WT1_DIRTY/untracked_note.txt")" "brand new untracked note" "G1: untracked file preserved"
[ -d "$WT1_MERGE" ] || fail "G1: in-progress merge worktree must not be deleted"
git -C "$REPO1" worktree list --porcelain | grep -q "wt1_dirty" || fail "G1: dirty worktree registration missing"

WT_UNBORN="$TMP_ROOT/first-commit"
git -C "$REPO1" worktree add -q --detach "$WT_UNBORN" main
git -C "$WT_UNBORN" checkout -q --orphan draft
printf "draft\n" > "$WT_UNBORN/notes"
git -C "$WT_UNBORN" add notes
printf "edited\n" > "$WT_UNBORN/notes"

G1_DRY_ATTIC="$("$CLEFT_BIN" -C "$REPO1" gc --dry-run --attic --older-than 0 --json)"
python3 - "$G1_DRY_ATTIC" "$WT1_DIRTY" "$WT1_MERGE" <<'PY'
import json, os, sys
d = json.loads(sys.argv[1])
wt_dirty = os.path.realpath(sys.argv[2])
wt_merge = os.path.realpath(sys.argv[3])
assert d["ok"] is True and d["dry_run"] is True and d["attic"] is True, d
assert d["attic_removed"] == 0 and d["removed"] == 0, d
by_path = {os.path.realpath(w["path"]): w for w in d["worktrees"]}
assert by_path[wt_dirty]["action"] == "would_attic", by_path[wt_dirty]
assert by_path[wt_merge]["action"] == "kept", by_path[wt_merge]
assert by_path[wt_merge]["reason"] == "in_progress_op", by_path[wt_merge]
assert next(w for w in d["worktrees"] if w["branch"] == "draft")["action"] == "kept", d
PY
[ -d "$WT1_DIRTY" ] || fail "G1: --dry-run --attic must not delete dirty worktree"
[ ! -d "$REPO1/.git/cleft-attic" ] || [ -z "$(ls -A "$REPO1/.git/cleft-attic" 2>/dev/null)" ] || fail "G1: --dry-run --attic must not create snapshot"
"$CLEFT_BIN" -C "$REPO1" gc --attic --older-than 0 --json >/dev/null
assert_eq "$(git -C "$WT_UNBORN" show :notes)" draft "unborn branch lost staged contents"
assert_eq "$(cat "$WT_UNBORN/notes")" edited "unborn branch lost edits"
pass "01 safety wall: dirty and in-progress worktrees never deleted without --attic"

# Group 2: Safety wall - clean unmerged worktree never deleted without --attic
REPO2="$TMP_ROOT/repo2"
git init -q -b main "$REPO2"
printf "base\n" > "$REPO2/base.txt"
git -C "$REPO2" add -A
git -C "$REPO2" commit -q -m "base"

WT2_UNMERGED="$TMP_ROOT/wt2_unmerged"
git -C "$REPO2" worktree add -q -b feat-unmerged "$WT2_UNMERGED" main
printf "commit 1\n" > "$WT2_UNMERGED/c1.txt"
git -C "$WT2_UNMERGED" add c1.txt
git -C "$WT2_UNMERGED" commit -q -m "unmerged commit 1"
printf "commit 2\n" > "$WT2_UNMERGED/c2.txt"
git -C "$WT2_UNMERGED" add c2.txt
git -C "$WT2_UNMERGED" commit -q -m "unmerged commit 2"
WT2_HEAD="$(git -C "$WT2_UNMERGED" rev-parse HEAD)"
set_tree_mtime_ago "$WT2_UNMERGED" 172800

G2_JSON="$("$CLEFT_BIN" -C "$REPO2" gc --older-than 0 --json)"
python3 - "$G2_JSON" "$WT2_UNMERGED" "$WT2_HEAD" <<'PY'
import json, os, sys
d = json.loads(sys.argv[1])
wt = os.path.realpath(sys.argv[2])
head = sys.argv[3]
assert d["ok"] is True, d
assert d["scanned"] == 1, d
assert d["removed"] == 0, d
assert d["attic_removed"] == 0, d
assert d["kept_dirty"] == 1, d
assert d["reclaimed_bytes"] == 0, d
w = d["worktrees"][0]
assert os.path.realpath(w["path"]) == wt, w
assert w["branch"] == "feat-unmerged", w
assert w["head"] == head, w
assert w["status"] == "unmerged", w
assert w["action"] == "kept", w
assert w["dirty_files"] == 0, w
assert w["untracked_files"] == 0, w
assert w["unmerged_commits"] == 2, w
assert w["disk_bytes"] > 0, w
PY
assert_eq "$(git -C "$WT2_UNMERGED" rev-parse HEAD)" "$WT2_HEAD" "G2: unmerged HEAD intact"
assert_eq "$(cat "$WT2_UNMERGED/c2.txt")" "commit 2" "G2: unmerged file intact"
pass "02 safety wall: clean unmerged worktree never deleted without --attic"

# Group 3: Safety wall - locked worktrees never deleted or snapshotted even with --attic --older-than 0
REPO3="$TMP_ROOT/repo3"
git init -q -b main "$REPO3"
printf "base\n" > "$REPO3/base.txt"
git -C "$REPO3" add -A
git -C "$REPO3" commit -q -m "base"

WT3_CLEAN="$TMP_ROOT/wt3_locked_clean"
git -C "$REPO3" worktree add -q -b feat-locked-clean "$WT3_CLEAN" main
git -C "$REPO3" worktree lock --reason "pinned build" "$WT3_CLEAN"
set_tree_mtime_ago "$WT3_CLEAN" 172800

WT3_DIRTY="$TMP_ROOT/wt3_locked_dirty"
git -C "$REPO3" worktree add -q -b feat-locked-dirty "$WT3_DIRTY" main
printf "wip\n" > "$WT3_DIRTY/wip.txt"
git -C "$REPO3" worktree lock "$WT3_DIRTY"
set_tree_mtime_ago "$WT3_DIRTY" 172800

G3_JSON="$("$CLEFT_BIN" -C "$REPO3" gc --attic --older-than 0 --json)"
python3 - "$G3_JSON" "$WT3_CLEAN" "$WT3_DIRTY" <<'PY'
import json, os, sys
d = json.loads(sys.argv[1])
wt_c = os.path.realpath(sys.argv[2])
wt_d = os.path.realpath(sys.argv[3])
assert d["ok"] is True, d
assert d["attic"] is True, d
assert d["scanned"] == 2, d
assert d["removed"] == 0, d
assert d["attic_removed"] == 0, d
assert d["skipped_locked"] == 2, d
assert d["kept_dirty"] == 0, d
assert d["reclaimed_bytes"] == 0, d
by_path = {os.path.realpath(w["path"]): w for w in d["worktrees"]}
for p in (wt_c, wt_d):
    w = by_path[p]
    assert w["status"] == "locked", w
    assert w["action"] == "skip", w
    assert w["reason"] == "git_locked", w
    assert w["locked"] is True, w
    assert w["attic_id"] == "", w
PY
[ -d "$WT3_CLEAN" ] || fail "G3: locked clean worktree deleted"
[ -d "$WT3_DIRTY" ] || fail "G3: locked dirty worktree deleted"
assert_eq "$(cat "$WT3_DIRTY/wip.txt")" "wip" "G3: locked dirty file changed"
G3_ATTIC="$("$CLEFT_BIN" -C "$REPO3" attic list --json)"
python3 - "$G3_ATTIC" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["snapshots"] == [], d
PY
WT_CLOSED="$TMP_ROOT/closed"
git -C "$REPO3" worktree add -q -d "$WT_CLOSED" HEAD
printf 'local\n' > "$WT_CLOSED/local"
"$CLEFT_BIN" -C "$REPO3" gc --attic --older-than 0 >&-
CLOSED_ID="$("$CLEFT_BIN" -C "$REPO3" attic list --json | python3 -c 'import json,sys; print(json.load(sys.stdin)["snapshots"][0]["id"])')"
"$CLEFT_BIN" -C "$REPO3" attic restore "$CLOSED_ID" >/dev/null
assert_eq "$(cat "$WT_CLOSED/local")" local "GC with closed stdout lost an untracked file"
WT_PARENT="$TMP_ROOT/parent"
git -C "$REPO3" worktree add -q -d "$WT_PARENT" HEAD
printf '.cleft-worktrees/\n' >> "$REPO3/.git/info/exclude"
WT_CHILD="$WT_PARENT/.cleft-worktrees/child"
git -C "$REPO1" worktree add -q -d --lock "$WT_CHILD" HEAD
printf 'keep\n' > "$WT_CHILD/notes"
"$CLEFT_BIN" -C "$REPO3" gc --older-than 0 --json >/dev/null
assert_eq "$(cat "$WT_CHILD/notes")" keep "GC removed a locked nested checkout"
printf 'edit\n' > "$WT_PARENT/edit"
"$CLEFT_BIN" -C "$REPO3" gc --attic --older-than 0 --json >/dev/null
assert_eq "$(cat "$WT_CHILD/notes")" keep "attic removed a locked nested checkout"
WT_HIDDEN="$TMP_ROOT/hidden-edits"
git -C "$REPO3" worktree add -q -d "$WT_HIDDEN" HEAD
hidden_file=base.txt
printf 'local edit\n' > "$WT_HIDDEN/$hidden_file"
for flag in --assume-unchanged --skip-worktree; do
    git -C "$WT_HIDDEN" update-index --no-assume-unchanged "$hidden_file"
    git -C "$WT_HIDDEN" update-index "$flag" "$hidden_file"
    "$CLEFT_BIN" -C "$REPO3" gc --attic --older-than 0 --json >/dev/null
    assert_eq "$(cat "$WT_HIDDEN/$hidden_file")" "local edit" "cleanup lost edits hidden by $flag"
done
pass "03 safety wall: locked worktrees never deleted or snapshotted even with --attic --older-than 0"

# Group 4: Safety wall - active worktrees skipped even with --attic --older-than 0, and dead PID does not block GC
REPO4="$TMP_ROOT/repo4"
git init -q -b main "$REPO4"
printf "base\n" > "$REPO4/base.txt"
printf ".cleft.lock\n" > "$REPO4/.gitignore"
git -C "$REPO4" add -A
git -C "$REPO4" commit -q -m "base"

# 4a: current worktree containing cwd (root and nested subdir)
WT4_CWD="$TMP_ROOT/wt4_cwd"
git -C "$REPO4" worktree add -q -b feat-cwd "$WT4_CWD" main
mkdir -p "$WT4_CWD/nested/sub"
set_tree_mtime_ago "$WT4_CWD" 172800

G4A_JSON="$(cd "$WT4_CWD" && "$CLEFT_BIN" gc --attic --older-than 0 --json)"
G4A_SUB_JSON="$(cd "$WT4_CWD/nested/sub" && "$CLEFT_BIN" gc --attic --older-than 0 --json)"
python3 - "$G4A_JSON" "$G4A_SUB_JSON" "$WT4_CWD" <<'PY'
import json, os, sys
wt = os.path.realpath(sys.argv[3])
for raw in (sys.argv[1], sys.argv[2]):
    d = json.loads(raw)
    assert d["ok"] is True, d
    assert d["scanned"] == 1 and d["removed"] == 0 and d["attic_removed"] == 0, d
    assert d["skipped_active"] == 1, d
    w = d["worktrees"][0]
    assert os.path.realpath(w["path"]) == wt, w
    assert w["status"] == "active", w
    assert w["action"] == "skip", w
    assert w["reason"] == "current_worktree", w
PY
[ -d "$WT4_CWD" ] || fail "G4a: current worktree was deleted"
git -C "$REPO4" worktree remove --force "$WT4_CWD"

# 4b: live PID in .cleft.lock and non-numeric sentinel in .cleft.lock
WT4_LIVE="$TMP_ROOT/wt4_livepid"
WT4_SENTINEL="$TMP_ROOT/wt4_sentinel"
git -C "$REPO4" worktree add -q -b feat-livepid "$WT4_LIVE" main
git -C "$REPO4" worktree add -q -b feat-sentinel "$WT4_SENTINEL" main

sleep 60 &
LIVE_PID=$!
BG_PIDS+=("$LIVE_PID")
printf "%s\n" "$LIVE_PID" > "$WT4_LIVE/.cleft.lock"
printf "session-active\n" > "$WT4_SENTINEL/.cleft.lock"
set_tree_mtime_ago "$WT4_LIVE" 172800
set_tree_mtime_ago "$WT4_SENTINEL" 172800

G4B_JSON="$("$CLEFT_BIN" -C "$REPO4" gc --attic --older-than 0 --json)"
kill "$LIVE_PID" 2>/dev/null || true
wait "$LIVE_PID" 2>/dev/null || true

python3 - "$G4B_JSON" "$WT4_LIVE" "$WT4_SENTINEL" <<'PY'
import json, os, sys
d = json.loads(sys.argv[1])
wt_live = os.path.realpath(sys.argv[2])
wt_sent = os.path.realpath(sys.argv[3])
assert d["ok"] is True, d
assert d["scanned"] == 2 and d["removed"] == 0 and d["attic_removed"] == 0, d
assert d["skipped_active"] == 2, d
by_path = {os.path.realpath(w["path"]): w for w in d["worktrees"]}
assert by_path[wt_live]["status"] == "active", by_path[wt_live]
assert by_path[wt_live]["action"] == "skip", by_path[wt_live]
assert by_path[wt_live]["reason"] == "live_pid", by_path[wt_live]
assert by_path[wt_sent]["status"] == "active", by_path[wt_sent]
assert by_path[wt_sent]["action"] == "skip", by_path[wt_sent]
assert by_path[wt_sent]["reason"] == "live_lock", by_path[wt_sent]
PY
[ -d "$WT4_LIVE" ] || fail "G4b: live PID worktree deleted"
[ -d "$WT4_SENTINEL" ] || fail "G4b: sentinel lock worktree deleted"
git -C "$REPO4" worktree remove --force "$WT4_LIVE"
git -C "$REPO4" worktree remove --force "$WT4_SENTINEL"

# 4c: git index.lock present in admin dir
WT4_IDX="$TMP_ROOT/wt4_idxlock"
git -C "$REPO4" worktree add -q -b feat-idxlock "$WT4_IDX" main
WT4_IDX_ADMIN="$(git -C "$WT4_IDX" rev-parse --absolute-git-dir)"
: > "$WT4_IDX_ADMIN/index.lock"
set_tree_mtime_ago "$WT4_IDX" 172800

G4C_JSON="$("$CLEFT_BIN" -C "$REPO4" gc --attic --older-than 0 --json)"
rm -f "$WT4_IDX_ADMIN/index.lock"
python3 - "$G4C_JSON" "$WT4_IDX" <<'PY'
import json, os, sys
d = json.loads(sys.argv[1])
wt = os.path.realpath(sys.argv[2])
assert d["ok"] is True, d
assert d["scanned"] == 1 and d["removed"] == 0 and d["attic_removed"] == 0, d
assert d["skipped_active"] == 1, d
w = d["worktrees"][0]
assert os.path.realpath(w["path"]) == wt, w
assert w["status"] == "active" and w["action"] == "skip" and w["reason"] == "git_lock_file", w
PY
[ -d "$WT4_IDX" ] || fail "G4c: index.lock worktree deleted"
git -C "$REPO4" worktree remove --force "$WT4_IDX"

# 4d: newly created worktree skipped by --older-than 24h (and default 24h), duration units verified
WT4_FRESH="$TMP_ROOT/wt4_fresh"
git -C "$REPO4" worktree add -q -b feat-fresh "$WT4_FRESH" main

G4D_24H="$("$CLEFT_BIN" -C "$REPO4" gc --attic --older-than 24h --json)"
G4D_DEF="$("$CLEFT_BIN" -C "$REPO4" gc --attic --json)"
python3 - "$G4D_24H" "$G4D_DEF" "$WT4_FRESH" <<'PY'
import json, os, sys
wt = os.path.realpath(sys.argv[3])
for raw in (sys.argv[1], sys.argv[2]):
    d = json.loads(raw)
    assert d["ok"] is True and d["older_than_seconds"] == 86400, d
    assert d["scanned"] == 1 and d["removed"] == 0 and d["attic_removed"] == 0, d
    assert d["skipped_active"] == 1, d
    w = d["worktrees"][0]
    assert os.path.realpath(w["path"]) == wt, w
    assert w["status"] == "active" and w["action"] == "skip" and w["reason"] == "newer_than_threshold", w
PY
[ -d "$WT4_FRESH" ] || fail "G4d: fresh worktree deleted under --older-than 24h"

G4D_S="$("$CLEFT_BIN" -C "$REPO4" gc --dry-run --older-than=10s --json)"
G4D_M="$("$CLEFT_BIN" -C "$REPO4" gc --dry-run --older-than 5m --json)"
G4D_D="$("$CLEFT_BIN" -C "$REPO4" gc --dry-run --older-than 3d --json)"
G4D_W="$("$CLEFT_BIN" -C "$REPO4" gc --dry-run --older-than 1w --json)"
python3 - "$G4D_S" "$G4D_M" "$G4D_D" "$G4D_W" <<'PY'
import json, sys
want = [10, 300, 259200, 604800]
for raw, exp in zip(sys.argv[1:], want):
    d = json.loads(raw)
    assert d["ok"] is True and d["older_than_seconds"] == exp, (exp, d)
PY

set_tree_mtime_ago "$WT4_FRESH" 172800
G4D_OLD="$("$CLEFT_BIN" -C "$REPO4" gc --dry-run --older-than 24h --json)"
python3 - "$G4D_OLD" "$WT4_FRESH" <<'PY'
import json, os, sys
d = json.loads(sys.argv[1])
wt = os.path.realpath(sys.argv[2])
w = d["worktrees"][0]
assert os.path.realpath(w["path"]) == wt, w
assert w["status"] == "clean_merged" and w["action"] == "would_remove", w
PY
git -C "$REPO4" worktree remove --force "$WT4_FRESH"

# 4e: dead PID in .cleft.lock does NOT block cleanup of clean merged worktree
( exit 0 ) &
DEAD_PID=$!
wait "$DEAD_PID"
if kill -0 "$DEAD_PID" 2>/dev/null; then
    fail "G4e: expected reaped PID $DEAD_PID to be dead"
fi

WT4_DEAD="$TMP_ROOT/wt4_deadpid"
git -C "$REPO4" worktree add -q -b feat-deadpid "$WT4_DEAD" main
printf "%s\n" "$DEAD_PID" > "$WT4_DEAD/.cleft.lock"
set_tree_mtime_ago "$WT4_DEAD" 172800

G4E_JSON="$("$CLEFT_BIN" -C "$REPO4" gc --older-than 0 --json)"
python3 - "$G4E_JSON" "$WT4_DEAD" <<'PY'
import json, os, sys
d = json.loads(sys.argv[1])
wt = os.path.realpath(sys.argv[2])
assert d["ok"] is True, d
assert d["scanned"] == 1 and d["removed"] == 1 and d["skipped_active"] == 0, d
w = d["worktrees"][0]
assert os.path.realpath(w["path"]) == wt, w
assert w["status"] == "clean_merged" and w["action"] == "removed", w
PY
[ ! -e "$WT4_DEAD" ] || fail "G4e: dead PID worktree should have been removed"
if git -C "$REPO4" worktree list --porcelain | grep -q "wt4_deadpid"; then
    fail "G4e: removed worktree still registered"
fi
pass "04 safety wall: active worktrees (cwd, live PID, sentinel, index.lock, recent mtime) skipped; dead PID cleaned"

# Group 5: Clean + merged worktree dry-run, real removal, prunable skip, and main worktree protection
REPO5="$TMP_ROOT/repo5"
git init -q -b main "$REPO5"
python3 - "$REPO5/payload.bin" <<'PY'
import sys
open(sys.argv[1], "wb").write(b"P" * 65536)
PY
git -C "$REPO5" add -A
git -C "$REPO5" commit -q -m "base payload"

WT5_MERGED="$TMP_ROOT/wt5_merged"
git -C "$REPO5" worktree add -q -b feat-merged "$WT5_MERGED" main
printf "merged feature\n" > "$WT5_MERGED/feature.txt"
git -C "$WT5_MERGED" add feature.txt
git -C "$WT5_MERGED" commit -q -m "merged feature commit"
git -C "$REPO5" merge --no-ff -q feat-merged -m "merge feat-merged"
set_tree_mtime_ago "$WT5_MERGED" 172800

WT5_PRUNE="$TMP_ROOT/wt5_prunable"
git -C "$REPO5" worktree add -q -b feat-prunable "$WT5_PRUNE" main
rm -rf "$WT5_PRUNE"

printf "main local dirty file\n" > "$REPO5/main_dirty.txt"
set_tree_mtime_ago "$REPO5" 259200

G5_DRY="$("$CLEFT_BIN" -C "$REPO5" gc --dry-run --older-than 0 --json)"
G5_DRY_SHORT="$("$CLEFT_BIN" -C "$REPO5" gc -n --older-than 0 --json)"
python3 - "$G5_DRY" "$G5_DRY_SHORT" "$WT5_MERGED" "$WT5_PRUNE" "$REPO5" <<'PY'
import json, os, sys
wt_m = os.path.realpath(sys.argv[3])
wt_p = os.path.realpath(sys.argv[4])
main_p = os.path.realpath(sys.argv[5])
for raw in (sys.argv[1], sys.argv[2]):
    d = json.loads(raw)
    assert d["ok"] is True and d["dry_run"] is True, d
    assert d["scanned"] == 2 and d["removed"] == 0 and d["reclaimed_bytes"] == 0, d
    paths = {os.path.realpath(w["path"]): w for w in d["worktrees"]}
    assert main_p not in paths, "main worktree must never appear in GC worktrees"
    assert paths[wt_m]["status"] == "clean_merged" and paths[wt_m]["action"] == "would_remove", paths[wt_m]
    assert paths[wt_m]["disk_bytes"] > 0, paths[wt_m]
    assert paths[wt_p]["status"] == "prunable" and paths[wt_p]["action"] == "skip" and paths[wt_p]["reason"] == "missing_dir", paths[wt_p]
PY
[ -d "$WT5_MERGED" ] || fail "G5: --dry-run must not remove clean merged worktree"

G5_LIVE="$("$CLEFT_BIN" -C "$REPO5" gc --older-than 0 --json)"
python3 - "$G5_LIVE" "$WT5_MERGED" "$REPO5" <<'PY'
import json, os, sys
d = json.loads(sys.argv[1])
wt_m = os.path.realpath(sys.argv[2])
main_p = os.path.realpath(sys.argv[3])
assert d["ok"] is True and d["dry_run"] is False, d
assert d["scanned"] == 2 and d["removed"] == 1 and d["reclaimed_bytes"] > 0, d
paths = {os.path.realpath(w["path"]): w for w in d["worktrees"]}
assert main_p not in paths, "main worktree must never be touched"
assert paths[wt_m]["status"] == "clean_merged" and paths[wt_m]["action"] == "removed", paths[wt_m]
PY
[ ! -e "$WT5_MERGED" ] || fail "G5: clean merged worktree still exists after gc"
if git -C "$REPO5" worktree list --porcelain | grep -q "wt5_merged"; then
    fail "G5: clean merged worktree registration not removed"
fi
[ -d "$REPO5" ] || fail "G5: main worktree missing"
assert_eq "$(cat "$REPO5/main_dirty.txt")" "main local dirty file" "G5: main worktree dirty file intact"
pass "05 clean merged worktree dry-run, real removal, prunable skip, and main worktree protection"

# Group 6: Full byte-for-byte attic round-trip
REPO6="$TMP_ROOT/repo6"
git init -q -b main "$REPO6"
printf "line-1\nline-2\nline-3\nline-4\n" > "$REPO6/file_a.txt"
printf "delete me later\n" > "$REPO6/to_delete.txt"
printf "*.log\n" > "$REPO6/.gitignore"
git -C "$REPO6" add -A
git -C "$REPO6" commit -q -m "base repo6"

WT6="$TMP_ROOT/wt6_attic"
git -C "$REPO6" worktree add -q -b feat-attic "$WT6" main

# (a) 2 unmerged commits including binary file
printf "unmerged commit one\n" > "$WT6/c1.txt"
python3 - "$WT6/bin_commit.dat" <<'PY'
import sys
open(sys.argv[1], "wb").write(bytes(range(256)) * 16)
PY
git -C "$WT6" add c1.txt bin_commit.dat
git -C "$WT6" commit -q -m "attic unmerged commit 1"

printf "unmerged commit two\n" > "$WT6/c2.txt"
printf "unmerged commit one updated\n" > "$WT6/c1.txt"
git -C "$WT6" add c1.txt c2.txt
git -C "$WT6" commit -q -m "attic unmerged commit 2"

# (b) staged edit on file_a.txt
printf "line-1\nline-2-STAGED-ONLY\nline-3\nline-4\n" > "$WT6/file_a.txt"
git -C "$WT6" add file_a.txt

# (c) different unstaged edit on the SAME file_a.txt
printf "line-1\nline-2-STAGED-ONLY\nline-3\nline-4-UNSTAGED-DIFF\n" > "$WT6/file_a.txt"

# (d) staged new file + unstaged deletion
printf "staged new file payload\n" > "$WT6/staged_new.txt"
git -C "$WT6" add staged_new.txt
rm "$WT6/to_delete.txt"

# (e) nested untracked text + binary untracked + executable untracked + relative symlink
mkdir -p "$WT6/untracked_dir/nested"
printf "nested untracked notes\nsecond line\n" > "$WT6/untracked_dir/nested/notes.txt"
python3 - "$WT6/untracked_dir/blob.bin" <<'PY'
import sys
open(sys.argv[1], "wb").write(b"\x00\x01\x02BIN\xff\xfe\x00" * 128)
PY
printf "#!/bin/sh\necho hi\n" > "$WT6/untracked_dir/run.sh"
chmod 0755 "$WT6/untracked_dir/run.sh"
ln -s "nested/notes.txt" "$WT6/untracked_dir/rel_link"

# (f) gitignored file
printf "ignored diagnostic log\n" > "$WT6/debug.log"

# Capture ground-truth before attic GC
SNAP6_REF="$TMP_ROOT/ref6"
mkdir -p "$SNAP6_REF"
ORIG6_HEAD="$(git -C "$WT6" rev-parse HEAD)"
git -C "$WT6" log --format='%H %s' main..HEAD > "$SNAP6_REF/log.txt"
git -C "$WT6" diff --cached --binary --full-index --no-ext-diff > "$SNAP6_REF/staged.diff"
git -C "$WT6" diff --binary --full-index --no-ext-diff > "$SNAP6_REF/unstaged.diff"
git -C "$WT6" show :file_a.txt > "$SNAP6_REF/file_a.index"
cp "$WT6/file_a.txt" "$SNAP6_REF/file_a.wt"
cp "$WT6/bin_commit.dat" "$SNAP6_REF/bin_commit.dat"
cp "$WT6/untracked_dir/nested/notes.txt" "$SNAP6_REF/notes.txt"
cp "$WT6/untracked_dir/blob.bin" "$SNAP6_REF/blob.bin"
cp "$WT6/untracked_dir/run.sh" "$SNAP6_REF/run.sh"
git -C "$WT6" status --porcelain=v1 --untracked-files=all > "$SNAP6_REF/status.txt"

set_tree_mtime_ago "$WT6" 172800

G6_GC="$("$CLEFT_BIN" -C "$REPO6" gc --attic --older-than 0 --json)"
ATTIC6_ID="$(python3 - "$G6_GC" "$WT6" "$ORIG6_HEAD" <<'PY'
import json, os, sys
d = json.loads(sys.argv[1])
wt = os.path.realpath(sys.argv[2])
head = sys.argv[3]
assert d["ok"] is True and d["attic"] is True and d["dry_run"] is False, d
assert d["scanned"] == 1 and d["removed"] == 0 and d["attic_removed"] == 1, d
assert d["reclaimed_bytes"] > 0, d
w = d["worktrees"][0]
assert os.path.realpath(w["path"]) == wt, w
assert w["status"] == "dirty_unmerged", w
assert w["action"] == "attic_removed", w
assert w["head"] == head, w
assert w["unmerged_commits"] == 2, w
assert w["untracked_files"] == 4, w
assert w["dirty_files"] == 3, w
assert isinstance(w["attic_id"], str) and len(w["attic_id"]) > 0, w
print(w["attic_id"])
PY
)"

[ ! -e "$WT6" ] || fail "G6: worktree must be removed after verified attic snapshot"
if git -C "$REPO6" worktree list --porcelain | grep -q "wt6_attic"; then
    fail "G6: worktree registration must be removed after attic gc"
fi

SNAP6_DIR="$REPO6/.git/cleft-attic/$ATTIC6_ID"
for req in meta.json manifest.sha256 staged.patch unstaged.patch commits.bundle untracked.list; do
    [ -f "$SNAP6_DIR/$req" ] || fail "G6: missing snapshot artifact $req"
done
[ -d "$SNAP6_DIR/untracked" ] || fail "G6: missing untracked/ dir in snapshot"

python3 - "$SNAP6_DIR/meta.json" "$ATTIC6_ID" "$WT6" "$ORIG6_HEAD" <<'PY'
import json, os, sys
meta = json.loads(open(sys.argv[1], "r", encoding="utf-8").read())
aid, wt, head = sys.argv[2], os.path.realpath(sys.argv[3]), sys.argv[4]
want_keys = {
    "id", "created_at", "created_epoch", "original_path", "branch", "head",
    "base", "main_ref", "dirty_files", "staged_files", "unstaged_files",
    "untracked_files", "unmerged_commits", "disk_bytes", "has_staged_patch",
    "has_unstaged_patch", "has_bundle", "has_untracked", "manifest_sha256",
}
assert want_keys.issubset(set(meta.keys())), f"missing meta keys: {want_keys - set(meta.keys())}"
assert meta["id"] == aid, meta
assert os.path.realpath(meta["original_path"]) == wt, meta
assert meta["branch"] == "feat-attic", meta
assert meta["head"] == head, meta
assert meta["unmerged_commits"] == 2, meta
assert meta["untracked_files"] == 4, meta
assert meta["dirty_files"] == 3, meta
assert meta["staged_files"] == 2, meta
assert meta["unstaged_files"] == 2, meta
assert meta["has_staged_patch"] is True, meta
assert meta["has_unstaged_patch"] is True, meta
assert meta["has_bundle"] is True, meta
assert meta["has_untracked"] is True, meta
assert isinstance(meta["manifest_sha256"], str) and len(meta["manifest_sha256"]) == 64, meta
PY

G6_LIST="$("$CLEFT_BIN" -C "$REPO6" attic list --json)"
python3 - "$G6_LIST" "$REPO6/.git/cleft-attic" "$ATTIC6_ID" "$ORIG6_HEAD" <<'PY'
import json, os, sys
d = json.loads(sys.argv[1])
attic_dir = os.path.realpath(sys.argv[2])
aid, head = sys.argv[3], sys.argv[4]
assert d["ok"] is True, d
assert os.path.realpath(d["attic_dir"]) == attic_dir, d
assert len(d["snapshots"]) == 1, d
s = d["snapshots"][0]
assert s["id"] == aid and s["head"] == head and s["unmerged_commits"] == 2, s
PY

WT6_RESTORED="$TMP_ROOT/wt6_restored"
G6_RESTORE="$("$CLEFT_BIN" -C "$REPO6" attic restore --json "$ATTIC6_ID" "$WT6_RESTORED")"
python3 - "$G6_RESTORE" "$ATTIC6_ID" "$WT6_RESTORED" "$ORIG6_HEAD" <<'PY'
import json, os, sys
d = json.loads(sys.argv[1])
aid = sys.argv[2]
dest = os.path.realpath(sys.argv[3])
head = sys.argv[4]
want = {
    "ok", "id", "path", "branch", "head", "detached",
    "staged_applied", "unstaged_applied", "bundle_applied", "untracked_restored",
}
assert want.issubset(set(d.keys())), f"missing restore keys: {want - set(d.keys())}"
assert d["ok"] is True, d
assert d["id"] == aid, d
assert os.path.realpath(d["path"]) == dest, d
assert d["head"] == head, d
assert d["branch"] == "feat-attic", d
assert d["detached"] is False, d
assert d["staged_applied"] is True, d
assert d["unstaged_applied"] is True, d
assert d["bundle_applied"] is True, d
assert d["untracked_restored"] == 4, d
PY

assert_eq "$(git -C "$WT6_RESTORED" rev-parse HEAD)" "$ORIG6_HEAD" "G6: restored HEAD OID"
git -C "$WT6_RESTORED" log --format='%H %s' main..HEAD > "$SNAP6_REF/restored_log.txt"
cmp "$SNAP6_REF/log.txt" "$SNAP6_REF/restored_log.txt" || fail "G6: restored commit log mismatch"
cmp "$SNAP6_REF/bin_commit.dat" "$WT6_RESTORED/bin_commit.dat" || fail "G6: committed binary file mismatch"

git -C "$WT6_RESTORED" diff --cached --binary --full-index --no-ext-diff > "$SNAP6_REF/restored_staged.diff"
cmp "$SNAP6_REF/staged.diff" "$SNAP6_REF/restored_staged.diff" || fail "G6: staged diff byte-for-byte mismatch"

git -C "$WT6_RESTORED" diff --binary --full-index --no-ext-diff > "$SNAP6_REF/restored_unstaged.diff"
cmp "$SNAP6_REF/unstaged.diff" "$SNAP6_REF/restored_unstaged.diff" || fail "G6: unstaged diff byte-for-byte mismatch"

git -C "$WT6_RESTORED" show :file_a.txt > "$SNAP6_REF/restored_file_a.index"
cmp "$SNAP6_REF/file_a.index" "$SNAP6_REF/restored_file_a.index" || fail "G6: file_a.txt index content mismatch"
cmp "$SNAP6_REF/file_a.wt" "$WT6_RESTORED/file_a.txt" || fail "G6: file_a.txt working tree content mismatch"

assert_eq "$(cat "$WT6_RESTORED/staged_new.txt")" "staged new file payload" "G6: staged_new.txt content"
[ ! -e "$WT6_RESTORED/to_delete.txt" ] || fail "G6: unstaged deletion to_delete.txt should remain deleted"

cmp "$SNAP6_REF/notes.txt" "$WT6_RESTORED/untracked_dir/nested/notes.txt" || fail "G6: nested untracked file mismatch"
cmp "$SNAP6_REF/blob.bin" "$WT6_RESTORED/untracked_dir/blob.bin" || fail "G6: binary untracked file mismatch"
cmp "$SNAP6_REF/run.sh" "$WT6_RESTORED/untracked_dir/run.sh" || fail "G6: executable untracked file mismatch"
[ -x "$WT6_RESTORED/untracked_dir/run.sh" ] || fail "G6: executable bit lost on untracked run.sh"
[ -L "$WT6_RESTORED/untracked_dir/rel_link" ] || fail "G6: untracked symlink lost"
assert_eq "$(readlink "$WT6_RESTORED/untracked_dir/rel_link")" "nested/notes.txt" "G6: untracked symlink target"

git -C "$WT6_RESTORED" status --porcelain=v1 --untracked-files=all > "$SNAP6_REF/restored_status.txt"
cmp "$SNAP6_REF/status.txt" "$SNAP6_REF/restored_status.txt" || fail "G6: git status --porcelain mismatch"

# Verify restore is non-destructive and second restore while branch in use falls back to detach
[ -d "$SNAP6_DIR" ] || fail "G6: attic restore must be non-destructive"
WT6_RESTORED_2="$TMP_ROOT/wt6_restored_detached"
G6_RESTORE_2="$("$CLEFT_BIN" -C "$REPO6" attic restore --json "$ATTIC6_ID" "$WT6_RESTORED_2")"
python3 - "$G6_RESTORE_2" "$ORIG6_HEAD" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["head"] == sys.argv[2] and d["detached"] is True, d
PY

# Drop snapshot and verify removal from disk and attic list
G6_DROP="$("$CLEFT_BIN" -C "$REPO6" attic drop --json "$ATTIC6_ID")"
python3 - "$G6_DROP" "$ATTIC6_ID" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["id"] == sys.argv[2] and d["dropped"] is True, d
PY
[ ! -e "$SNAP6_DIR" ] || fail "G6: snapshot directory still exists after attic drop"
G6_LIST_AFTER="$("$CLEFT_BIN" -C "$REPO6" attic list --json)"
python3 - "$G6_LIST_AFTER" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["snapshots"] == [], d
PY
pass "06 full byte-for-byte attic snapshot, list, restore, detach fallback, and drop round-trip"

# Group 7: Integrity, path traversal, and CLI error/help walls
REPO7="$TMP_ROOT/repo7"
git init -q -b main "$REPO7"
printf "alpha\n" > "$REPO7/a.txt"
git -C "$REPO7" add -A
git -C "$REPO7" commit -q -m "base7"

WT7="$TMP_ROOT/wt7_src"
git -C "$REPO7" worktree add -q -b feat-sec "$WT7" main
git -C "$WT7" mv a.txt a
git -C "$WT7" commit -qm short
mv "$WT7/a" "$WT7/renamed"
git -C "$WT7" add -N renamed
printf "beta staged\n" > "$WT7/a.txt"
git -C "$WT7" add a.txt
printf "untracked payload\n" > "$WT7/extra.txt"
set_tree_mtime_ago "$WT7" 172800

G7_GC="$("$CLEFT_BIN" -C "$REPO7" gc --attic --older-than 0 --json)"
SNAP7_ID="$(python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["attic_removed"]==1; print(d["worktrees"][0]["attic_id"])' "$G7_GC")"
SNAP7_DIR="$REPO7/.git/cleft-attic/$SNAP7_ID"
[ -f "$SNAP7_DIR/staged.patch" ] || fail "G7: missing staged.patch"
[ -f "$SNAP7_DIR/untracked/extra.txt" ] || fail "G7: missing untracked/extra.txt"

flip_byte() {
    python3 - "$1" <<'PY'
import sys
p = sys.argv[1]
data = bytearray(open(p, "rb").read())
assert len(data) > 0, f"empty file {p}"
data[0] ^= 0x01
open(p, "wb").write(data)
PY
}

# 7a: tamper staged.patch, untracked file, and manifest.sha256
flip_byte "$SNAP7_DIR/staged.patch"
assert_plain_err_128 "G7a: tampered staged.patch plain" "$CLEFT_BIN" -C "$REPO7" attic restore "$SNAP7_ID" "$TMP_ROOT/wt7_t1"
[ ! -e "$TMP_ROOT/wt7_t1" ] || fail "G7a: tampered staged.patch must not create destination"
assert_json_err_128 "G7a: tampered staged.patch json" "$CLEFT_BIN" -C "$REPO7" attic restore --json "$SNAP7_ID" "$TMP_ROOT/wt7_t1j"
[ ! -e "$TMP_ROOT/wt7_t1j" ] || fail "G7a: tampered staged.patch json must not create destination"
flip_byte "$SNAP7_DIR/staged.patch"

flip_byte "$SNAP7_DIR/untracked/extra.txt"
assert_json_err_128 "G7a: tampered untracked file" "$CLEFT_BIN" -C "$REPO7" attic restore --json "$SNAP7_ID" "$TMP_ROOT/wt7_t2"
[ ! -e "$TMP_ROOT/wt7_t2" ] || fail "G7a: tampered untracked file must not create destination"
flip_byte "$SNAP7_DIR/untracked/extra.txt"

flip_byte "$SNAP7_DIR/manifest.sha256"
assert_json_err_128 "G7a: tampered manifest.sha256" "$CLEFT_BIN" -C "$REPO7" attic restore --json "$SNAP7_ID" "$TMP_ROOT/wt7_t3"
[ ! -e "$TMP_ROOT/wt7_t3" ] || fail "G7a: tampered manifest.sha256 must not create destination"
flip_byte "$SNAP7_DIR/manifest.sha256"

"$CLEFT_BIN" -C "$REPO7" attic restore --json -- "$SNAP7_ID" "$TMP_ROOT/wt7_valid" >/dev/null
assert_eq "$(cat "$TMP_ROOT/wt7_valid/renamed")" alpha "G7a: unstaged rename lost content"
[ -f "$TMP_ROOT/wt7_valid/extra.txt" ] || fail "G7a: untampered snapshot failed to restore after restoring bytes"

# 7b: path traversal and invalid IDs rejected on both restore and drop
mkdir -p "$REPO7/.git/escape"
printf "do not delete\n" > "$REPO7/.git/escape/sentinel.txt"
for bad_id in "../escape" "foo/bar" ".hidden" "" ".." "."; do
    assert_plain_err_128 "G7b: restore bad id '$bad_id'" "$CLEFT_BIN" -C "$REPO7" attic restore "$bad_id" "$TMP_ROOT/wt7_bad"
    [ ! -e "$TMP_ROOT/wt7_bad" ] || fail "G7b: bad id '$bad_id' created destination"
    assert_json_err_128 "G7b: restore --json bad id '$bad_id'" "$CLEFT_BIN" -C "$REPO7" attic restore --json "$bad_id" "$TMP_ROOT/wt7_bad"
    assert_plain_err_128 "G7b: drop bad id '$bad_id'" "$CLEFT_BIN" -C "$REPO7" attic drop "$bad_id"
    assert_json_err_128 "G7b: drop --json bad id '$bad_id'" "$CLEFT_BIN" -C "$REPO7" attic drop --json "$bad_id"
done
[ -f "$REPO7/.git/escape/sentinel.txt" ] || fail "G7b: path traversal deleted sibling sentinel file"

# 7c: CLI error and help walls
assert_plain_err_128 "G7c: gc --bogus" "$CLEFT_BIN" -C "$REPO7" gc --bogus
assert_json_err_128 "G7c: gc --json --bogus" "$CLEFT_BIN" -C "$REPO7" gc --json --bogus
assert_plain_err_128 "G7c: gc --older-than bogus" "$CLEFT_BIN" -C "$REPO7" gc --older-than bogus
assert_json_err_128 "G7c: gc --json --older-than bogus" "$CLEFT_BIN" -C "$REPO7" gc --json --older-than bogus
assert_json_err_128 "G7c: gc --older-than=bogus --json" "$CLEFT_BIN" -C "$REPO7" gc --older-than=bogus --json
assert_plain_err_128 "G7c: gc --older-than missing value" "$CLEFT_BIN" -C "$REPO7" gc --older-than
assert_plain_err_128 "G7c: attic bogus" "$CLEFT_BIN" -C "$REPO7" attic bogus
assert_json_err_128 "G7c: attic bogus --json" "$CLEFT_BIN" -C "$REPO7" attic bogus --json
assert_plain_err_128 "G7c: attic drop nonexistent" "$CLEFT_BIN" -C "$REPO7" attic drop nonexistent
assert_json_err_128 "G7c: attic drop --json nonexistent" "$CLEFT_BIN" -C "$REPO7" attic drop --json nonexistent
assert_plain_err_128 "G7c: attic restore nonexistent" "$CLEFT_BIN" -C "$REPO7" attic restore nonexistent "$TMP_ROOT/wt7_noexist"
assert_json_err_128 "G7c: attic restore --json nonexistent" "$CLEFT_BIN" -C "$REPO7" attic restore --json nonexistent "$TMP_ROOT/wt7_noexist"
assert_json_err_128 "G7c: gc outside git repo" "$CLEFT_BIN" -C "$TMP_ROOT" gc --json

assert_help_ok "G7c: gc -h" "$CLEFT_BIN" gc -h
assert_help_ok "G7c: gc --help" "$CLEFT_BIN" gc --help
assert_help_ok "G7c: attic -h" "$CLEFT_BIN" attic -h
assert_help_ok "G7c: attic --help" "$CLEFT_BIN" attic --help
pass "07 integrity tamper walls, path traversal rejection, and CLI error/help walls"

# Group 8: Adversarial regression walls (config-proof patches, conflicts/in-progress ops, dirty submodules, restore rollback, CLI help/errors)

# 8a: User git diff/color config must not corrupt attic patches
REPO8A="$TMP_ROOT/repo8a"
git init -q -b main "$REPO8A"
printf "line1\nline2\nline3\nline4\nline5\n" > "$REPO8A/code.txt"
printf "other1\nother2\nother3\nother4\nother5\n" > "$REPO8A/other.txt"
git -C "$REPO8A" add -A
git -C "$REPO8A" commit -q -m "base8a"
git -C "$REPO8A" config color.ui always
git -C "$REPO8A" config color.diff always
git -C "$REPO8A" config diff.context 0
git -C "$REPO8A" config diff.noprefix true
git -C "$REPO8A" config diff.mnemonicPrefix true
git -C "$REPO8A" config diff.external /bin/false
git -C "$REPO8A" config diff.relative true
git -C "$REPO8A" config core.quotepath false

WT8A="$TMP_ROOT/wt8a_cfg"
git -C "$REPO8A" worktree add -q -b feat-cfg "$WT8A" main
printf "line1\nSTAGED\nline3\nline4\nline5\n" > "$WT8A/code.txt"
git -C "$WT8A" add code.txt
printf "other1\nUNSTAGED\nother3\nother4\nother5\n" > "$WT8A/other.txt"
printf "untracked cfg note\n" > "$WT8A/note.txt"
git -C "$WT8A" status --porcelain=v1 --untracked-files=all > "$TMP_ROOT/wt8a_status.txt"
set_tree_mtime_ago "$WT8A" 172800

G8A_GC="$("$CLEFT_BIN" -C "$REPO8A" gc --attic --older-than 0 --json)"
ATTIC8A_ID="$(python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["ok"] and d["attic_removed"]==1, d; print(d["worktrees"][0]["attic_id"])' "$G8A_GC")"
[ ! -e "$WT8A" ] || fail "8a: worktree should be removed into attic"

WT8A_RESTORED="$TMP_ROOT/wt8a_restored"
G8A_RES="$("$CLEFT_BIN" -C "$REPO8A" attic restore --json "$ATTIC8A_ID" "$WT8A_RESTORED")"
python3 - "$G8A_RES" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["staged_applied"] is True and d["unstaged_applied"] is True and d["untracked_restored"] == 1, d
PY
assert_eq "$(cat "$WT8A_RESTORED/code.txt")" "$(printf 'line1\nSTAGED\nline3\nline4\nline5')" "8a: staged edit round-trip"
assert_eq "$(cat "$WT8A_RESTORED/other.txt")" "$(printf 'other1\nUNSTAGED\nother3\nother4\nother5')" "8a: unstaged edit round-trip"
assert_eq "$(cat "$WT8A_RESTORED/note.txt")" "untracked cfg note" "8a: untracked file round-trip"
git -C "$WT8A_RESTORED" status --porcelain=v1 --untracked-files=all > "$TMP_ROOT/wt8a_restored_status.txt"
cmp "$TMP_ROOT/wt8a_status.txt" "$TMP_ROOT/wt8a_restored_status.txt" || fail "8a: git status mismatch after config-proof restore"

# 8b: Conflicted merge (UU) and in-progress op must NEVER be deleted even with --attic
REPO8B="$TMP_ROOT/repo8b"
git init -q -b main "$REPO8B"
printf "shared base\n" > "$REPO8B/conflict.txt"
git -C "$REPO8B" add conflict.txt
git -C "$REPO8B" commit -q -m "base8b"
git -C "$REPO8B" branch side
printf "main version\n" > "$REPO8B/conflict.txt"
git -C "$REPO8B" add conflict.txt
git -C "$REPO8B" commit -q -m "main edit"

WT8B_CONF="$TMP_ROOT/wt8b_conflict"
git -C "$REPO8B" worktree add -q "$WT8B_CONF" side
printf "side version\n" > "$WT8B_CONF/conflict.txt"
git -C "$WT8B_CONF" add conflict.txt
git -C "$WT8B_CONF" commit -q -m "side edit"
set +e
git -C "$WT8B_CONF" merge --no-edit main >/dev/null 2>&1
set -e
set_tree_mtime_ago "$WT8B_CONF" 172800

WT8B_REBASE="$TMP_ROOT/wt8b_rebase"
git -C "$REPO8B" worktree add -q -b feat-reb "$WT8B_REBASE" main
WT8B_REBASE_ADMIN="$(git -C "$WT8B_REBASE" rev-parse --absolute-git-dir)"
git -C "$WT8B_REBASE" rev-parse HEAD > "$WT8B_REBASE_ADMIN/REBASE_HEAD"
set_tree_mtime_ago "$WT8B_REBASE" 172800

G8B_GC="$("$CLEFT_BIN" -C "$REPO8B" gc --attic --older-than 0 --json)"
python3 - "$G8B_GC" "$WT8B_CONF" "$WT8B_REBASE" <<'PY'
import json, os, sys
d = json.loads(sys.argv[1])
wc = os.path.realpath(sys.argv[2])
wr = os.path.realpath(sys.argv[3])
assert d["ok"] is True and d["attic"] is True, d
assert d["attic_removed"] == 0 and d["removed"] == 0 and d["kept_dirty"] == 2, d
by_path = {os.path.realpath(w["path"]): w for w in d["worktrees"]}
assert by_path[wc]["action"] == "kept" and by_path[wc]["reason"] == "unmerged_conflicts", by_path[wc]
assert by_path[wr]["action"] == "kept" and by_path[wr]["reason"] == "in_progress_op", by_path[wr]
PY
[ -d "$WT8B_CONF" ] || fail "8b: conflicted worktree was deleted"
grep -q "<<<<<<<" "$WT8B_CONF/conflict.txt" || fail "8b: conflict markers lost"
[ -d "$WT8B_REBASE" ] || fail "8b: in-progress rebase worktree was deleted"
[ ! -d "$REPO8B/.git/cleft-attic" ] || [ -z "$(ls -A "$REPO8B/.git/cleft-attic" 2>/dev/null)" ] || fail "8b: attic snapshot must not be created for conflict/in-progress worktrees"

# 8c: Dirty submodule and untracked nested git repo must NEVER be deleted even with --attic
REPO8C_SUB="$TMP_ROOT/repo8c_sub"
git init -q -b main "$REPO8C_SUB"
printf "sub v1\n" > "$REPO8C_SUB/sub.txt"
git -C "$REPO8C_SUB" add sub.txt
git -C "$REPO8C_SUB" commit -q -m "sub init"

REPO8C="$TMP_ROOT/repo8c"
git init -q -b main "$REPO8C"
printf "root\n" > "$REPO8C/root.txt"
git -C "$REPO8C" add root.txt
git -C "$REPO8C" commit -q -m "root init"
git -C "$REPO8C" -c protocol.file.allow=always submodule add -q "$REPO8C_SUB" libs/sub
git -C "$REPO8C" commit -q -m "add submodule"

WT8C_SUB="$TMP_ROOT/wt8c_dirty_sub"
git -C "$REPO8C" worktree add -q -b feat-sub "$WT8C_SUB" main
git -C "$WT8C_SUB" -c protocol.file.allow=always submodule update --init -q
printf "precious dirty submodule change\n" > "$WT8C_SUB/libs/sub/sub.txt"
set_tree_mtime_ago "$WT8C_SUB" 172800

WT8C_NESTED="$TMP_ROOT/wt8c_nested"
git -C "$REPO8C" worktree add -q -b feat-nested "$WT8C_NESTED" main
git init -q -b main "$WT8C_NESTED/nested_repo"
printf "precious nested repo file\n" > "$WT8C_NESTED/nested_repo/data.txt"
set_tree_mtime_ago "$WT8C_NESTED" 172800

G8C_GC="$("$CLEFT_BIN" -C "$REPO8C" gc --attic --older-than 0 --json)"
python3 - "$G8C_GC" "$WT8C_SUB" "$WT8C_NESTED" <<'PY'
import json, os, sys
d = json.loads(sys.argv[1])
ws = os.path.realpath(sys.argv[2])
wn = os.path.realpath(sys.argv[3])
assert d["ok"] is True and d["attic"] is True, d
assert d["attic_removed"] == 0 and d["removed"] == 0 and d["kept_dirty"] == 2, d
by_path = {os.path.realpath(w["path"]): w for w in d["worktrees"]}
assert by_path[ws]["action"] == "kept" and by_path[ws]["reason"] == "dirty_submodule", by_path[ws]
assert by_path[wn]["action"] == "kept" and by_path[wn]["reason"] == "dirty_submodule", by_path[wn]
PY
assert_eq "$(cat "$WT8C_SUB/libs/sub/sub.txt")" "precious dirty submodule change" "8c: dirty submodule file intact"
assert_eq "$(cat "$WT8C_NESTED/nested_repo/data.txt")" "precious nested repo file" "8c: nested git repo file intact"
[ ! -d "$REPO8C/.git/cleft-attic" ] || [ -z "$(ls -A "$REPO8C/.git/cleft-attic" 2>/dev/null)" ] || fail "8c: attic snapshot must not be created for dirty submodule"

# 8d: Failed attic restore rolls back created worktree AND brand-new -b branch cleanly
REPO8D="$TMP_ROOT/repo8d"
git init -q -b main "$REPO8D"
printf "hello\n" > "$REPO8D/f.txt"
git -C "$REPO8D" add f.txt
git -C "$REPO8D" commit -q -m "base8d"

WT8D="$TMP_ROOT/wt8d_src"
git -C "$REPO8D" worktree add -q -b feat-rollback "$WT8D" main
printf "staged change\n" > "$WT8D/f.txt"
git -C "$WT8D" add f.txt
set_tree_mtime_ago "$WT8D" 172800

G8D_GC="$("$CLEFT_BIN" -C "$REPO8D" gc --attic --older-than 0 --json)"
SNAP8D_ID="$(python3 -c 'import json,sys; d=json.loads(sys.argv[1]); assert d["attic_removed"]==1; print(d["worktrees"][0]["attic_id"])' "$G8D_GC")"
SNAP8D_DIR="$REPO8D/.git/cleft-attic/$SNAP8D_ID"
git -C "$REPO8D" branch -D feat-rollback >/dev/null

printf '#!/bin/sh\nexit 7\n' > "$REPO8D/.git/hooks/post-checkout"
chmod +x "$REPO8D/.git/hooks/post-checkout"
assert_json_err_128 "8d: failed checkout hook" "$CLEFT_BIN" -C "$REPO8D" attic restore --json "$SNAP8D_ID"
[ ! -e "$WT8D" ] || fail "8d: hook failure left a partial restore"
[ -z "$(git -C "$REPO8D" branch --list feat-rollback)" ] || fail "8d: hook failure left a new branch"
printf '#!/bin/sh\ngit update-index --assume-unchanged f.txt\necho local > f.txt\nexit 7\n' > "$REPO8D/.git/hooks/post-checkout"
assert_json_err_128 "8d: hook modified checkout" "$CLEFT_BIN" -C "$REPO8D" attic restore --json "$SNAP8D_ID"
assert_eq "$(cat "$WT8D/f.txt")" local "8d: hook edits were deleted"
git -C "$REPO8D" worktree remove -f "$WT8D"
git -C "$REPO8D" branch -D feat-rollback >/dev/null
printf '#!/bin/sh\ngit -c core.hooksPath=/dev/null switch -q --detach\necho moved > f.txt\ngit commit -qam moved\n' > "$REPO8D/.git/hooks/post-checkout"
assert_json_err_128 "8d: hook committed changes" "$CLEFT_BIN" -C "$REPO8D" attic restore --json "$SNAP8D_ID"
assert_eq "$(git -C "$WT8D" show HEAD:f.txt)" moved "8d: detached hook commit lost"
git -C "$REPO8D" worktree remove "$WT8D"
git -C "$REPO8D" branch -D feat-rollback >/dev/null
rm "$REPO8D/.git/hooks/post-checkout"

cp "$SNAP8D_DIR/staged.patch" "$TMP_ROOT/staged8d.orig"
cp "$SNAP8D_DIR/manifest.sha256" "$TMP_ROOT/manifest8d.orig"
cp "$SNAP8D_DIR/meta.json" "$TMP_ROOT/meta8d.orig"

python3 - "$SNAP8D_DIR" <<'PY'
import hashlib, json, os, sys
sd = sys.argv[1]
bad_patch = b"diff --git a/f.txt b/f.txt\n--- a/f.txt\n+++ b/f.txt\n@@ -1 +1 @@\n-NONEXISTENT_CONTEXT\n+BROKEN\n"
open(os.path.join(sd, "staged.patch"), "wb").write(bad_patch)
ph = hashlib.sha256(bad_patch).hexdigest()
mdata = f"{ph}  staged.patch\n".encode()
open(os.path.join(sd, "manifest.sha256"), "wb").write(mdata)
meta_p = os.path.join(sd, "meta.json")
meta = json.load(open(meta_p))
meta["manifest_sha256"] = hashlib.sha256(mdata).hexdigest()
open(meta_p, "w").write(json.dumps(meta) + "\n")
PY

WT8D_FAIL="$TMP_ROOT/wt8d_fail"
assert_json_err_128 "8d: failed apply restore" "$CLEFT_BIN" -C "$REPO8D" attic restore --json "$SNAP8D_ID" "$WT8D_FAIL"
[ ! -e "$WT8D_FAIL" ] || fail "8d: failed restore left destination directory behind"
! git -C "$REPO8D" worktree list --porcelain | grep -q "wt8d_fail" || fail "8d: failed restore left stale worktree registration"
! git -C "$REPO8D" show-ref --verify --quiet refs/heads/feat-rollback || fail "8d: failed restore left newly created -b branch behind"

cp "$TMP_ROOT/staged8d.orig" "$SNAP8D_DIR/staged.patch"
cp "$TMP_ROOT/manifest8d.orig" "$SNAP8D_DIR/manifest.sha256"
cp "$TMP_ROOT/meta8d.orig" "$SNAP8D_DIR/meta.json"
"$CLEFT_BIN" -C "$REPO8D" attic restore --json "$SNAP8D_ID" "$WT8D_FAIL" >/dev/null
assert_eq "$(cat "$WT8D_FAIL/f.txt")" "staged change" "8d: retry restore succeeded after rollback"

# 8e: CLI help and specific error message walls (never bare "unknown")
HELP_OUT="$("$CLEFT_BIN" --help 2>&1)"
printf "%s" "$HELP_OUT" | grep -q "gc" || fail "8e: --help missing gc"
printf "%s" "$HELP_OUT" | grep -q "attic" || fail "8e: --help missing attic"
printf "%s" "$HELP_OUT" | grep -q "add|list|lock|unlock" || fail "8e: --help missing subcommand list"

assert_err_contains() {
    local label="$1"
    local want_rc="$2"
    local needle="$3"
    shift 3
    local out rc
    set +e
    out="$("$@" 2>&1)"
    rc=$?
    set -e
    assert_eq "$rc" "$want_rc" "$label: exit code"
    python3 - "$out" "$needle" "$label" <<'PY'
import sys
out, needle, label = sys.argv[1], sys.argv[2], sys.argv[3]
assert needle in out, f"{label}: expected {needle!r} in {out!r}"
assert out.strip() != "fatal: unknown", f"{label}: got bare fatal: unknown"
PY
}

assert_err_contains "8e: missing -C dir" "129" "No directory given for -C." "$CLEFT_BIN" -C
assert_err_contains "8e: --reason without --lock" "128" "the option '--reason' requires '--lock'" "$CLEFT_BIN" add --reason x p
assert_err_contains "8e: -b with --detach" "128" "options '-b', '-B', and '--detach' cannot be used together" "$CLEFT_BIN" add -b foo --detach p
assert_err_contains "8e: include missing path" "1" "usage: cleft include [--json] <path>" "$CLEFT_BIN" include
assert_err_contains "8e: attic missing subcommand" "128" "missing attic subcommand" "$CLEFT_BIN" attic
assert_err_contains "8e: gc unknown option names arg and cmd" "128" "unknown option '--bogus' for 'cleft gc'" "$CLEFT_BIN" -C "$REPO8D" gc --bogus
assert_err_contains "8e: attic bogus subcommand names arg and cmd" "128" "unknown option 'bogus' for 'cleft attic'" "$CLEFT_BIN" -C "$REPO8D" attic bogus

DROP_MISSING_JSON="$("$CLEFT_BIN" -C "$REPO8D" attic drop --json 2>/dev/null || true)"
python3 - "$DROP_MISSING_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is False and "missing snapshot id" in d["error"] and d["error"] != "unknown", d
PY
pass "08 adversarial regression walls: config-proof patches, conflict/in-progress/submodule safety, restore rollback, and CLI errors"

printf "\nAll %d gc/attic wall test groups passed.\n" "$PASSED"
