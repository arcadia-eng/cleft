import os
import re
import subprocess
import sys
from pathlib import Path


C_TOKENS = re.compile(
    r'''(?:"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*')|(?P<comment>//[^\n]*|/\*)''',
    re.DOTALL,
)
PRIVATE_MARKERS = re.compile(
    r"/(?:home|Users)/" + "work|"
    + r"/(?:home|Users)/" + "arca" + "dia|"
    + r"\b" + "arca" + r"dia-(?:work|check)-[\w-]+|"
    + r"\b(?!SHA[-]256\b)[A-Z]{2,}-\d{3,}\b|"
    + r"\b(?:cla[u]de|co[d]ex|g[p]t[- ]\d+(?:\.\d+)?|ag[t]_[A-Za-z0-9]+)\b|"
    + r"\b(?:AKIA|ASIA)[A-Z0-9]{16}\b|"
    + r"\b(?:gh[pousr]_|github_pat_|sk-(?:proj-)?)\w{16,}|"
    + r"-----BEGIN [A-Z ]*PRIVATE KEY-----|"
    + r"(?:[€£]\d|\$\d(?:[\d,.]|\s*(?:USD|EUR|GBP)\b))",
    re.IGNORECASE,
)
SKIP_DIRS = {".git", "dist", "__pycache__"}
SKIP_FILES = {"cleft", "tests/test_unit"}


def list_files():
    probe = subprocess.run(
        ["git", "rev-parse", "--is-inside-work-tree"],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    if probe.returncode == 0:
        tracked = subprocess.check_output(["git", "ls-files", "-z"]).split(b"\0")
        return [Path(os.fsdecode(name)) for name in filter(None, tracked)]
    found = []
    for root, dirs, files in os.walk("."):
        dirs[:] = sorted(d for d in dirs if d not in SKIP_DIRS and not d.endswith(".dSYM"))
        for name in sorted(files):
            if name.endswith(".o") or name.endswith(".pyc"):
                continue
            rel = Path(root, name)
            if rel.parts and rel.parts[0] == ".":
                rel = Path(*rel.parts[1:])
            if rel.as_posix() in SKIP_FILES:
                continue
            found.append(rel)
    return found


def main():
    files = list_files()
    failed = False
    for path in files:
        source = path.read_text(encoding="utf-8", errors="replace")
        for line, value in enumerate(source.splitlines(), 1):
            if PRIVATE_MARKERS.search(value):
                print(f"{path}:{line}: potential private reference or credential", file=sys.stderr)
                failed = True
        is_source = path.parts[0] == "src" and path.suffix in {".c", ".h"}
        if is_source or path == Path("tests/test_unit.c"):
            spliced = re.sub(r"\\\n", "", source)
            for match in C_TOKENS.finditer(spliced):
                if match.group("comment"):
                    print(f"{path}:{spliced.count(chr(10), 0, match.start()) + 1}: C comment", file=sys.stderr)
                    failed = True
    if not failed:
        print(f"Hygiene check passed for {len(files)} tracked files")
    return failed


if __name__ == "__main__":
    sys.exit(main())
