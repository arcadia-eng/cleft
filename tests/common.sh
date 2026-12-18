SRC_BIN="${1:-./bin/src}"
SRC_BIN="$(cd "$(dirname "$SRC_BIN")" && pwd)/$(basename "$SRC_BIN")"

TMP_BASE="${TMPDIR:-/tmp}"
TMP_BASE="${TMP_BASE%/}"
TMP_ROOT="$(mktemp -d "$TMP_BASE/source-test-XXXXXX")"
trap 'rm -rf "$TMP_ROOT"' EXIT

PASSED=0

pass() {
    PASSED=$((PASSED + 1))
    printf "  PASS: %s\n" "$1"
}

fail() {
    printf "  FAIL: %s\n" "$1" >&2
    exit 1
}

assert_eq() {
    if [ "$1" != "$2" ]; then
        fail "$3 (got '$1', want '$2')"
    fi
}

assert_json_err_128() {
    local label="$1" out rc=0
    shift
    out="$("$@" 2>/dev/null)" || rc=$?
    assert_eq "$rc" 128 "$label"
    python3 -c '
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is False and d["error"], (sys.argv[2], d)' "$out" "$label"
}

probe="$(cd "$TMP_ROOT" && "$SRC_BIN" doctor --json | python3 -c '
import json, sys
d = json.load(sys.stdin)
print(int(d["cow_supported"]), d["filesystem"])')"
read -r COW_SUPPORTED FS_TYPE <<< "$probe"
printf "Running %s on filesystem=%s cow_supported=%s\n" "$0" "$FS_TYPE" "$COW_SUPPORTED"

if [ "$COW_SUPPORTED" = "0" ]; then
    export SOURCE_ALLOW_COPY_FALLBACK=1
fi

export GIT_AUTHOR_NAME="Test Author"
export GIT_AUTHOR_EMAIL="test@example.invalid"
export GIT_COMMITTER_NAME="Test Author"
export GIT_COMMITTER_EMAIL="test@example.invalid"
