import json
import os
import re
import subprocess
import sys
from pathlib import Path


C_TOKENS = re.compile(
    r'''(?:"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*')|(?P<comment>//[^\n]*|/\*)''',
    re.DOTALL,
)
IGNORED_DIAGNOSTIC = re.compile(r"^[ \t]*#[ \t]*pragma\s+(?:GCC|clang)\s+diagnostic\s+ignored\b", re.MULTILINE)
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
MD_LINK_RE = re.compile(r"(?<!!)\[[^\]]*\]\(([^)\s]+)(?:\s+\"[^\"]*\")?\)")
HTML_HREF_RE = re.compile(r'<a\s+[^>]*href="([^"]+)"')
HEADING_RE = re.compile(r"^#{1,6}\s+(.+?)\s*#*\s*$")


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


def heading_slug(text: str) -> str:
    cleaned = re.sub(r"`([^`]*)`", r"\1", text)
    cleaned = re.sub(r"\[([^\]]+)\]\([^)]+\)", r"\1", cleaned)
    cleaned = cleaned.strip().lower()
    cleaned = re.sub(r"[^a-z0-9\s-]", "", cleaned)
    cleaned = re.sub(r"\s+", "-", cleaned)
    return cleaned


def collect_anchors(text: str) -> set[str]:
    anchors: set[str] = set()
    counts: dict[str, int] = {}
    in_fence = False
    for line in text.splitlines():
        if line.lstrip().startswith("```"):
            in_fence = not in_fence
            continue
        if in_fence:
            continue
        m = HEADING_RE.match(line)
        if not m:
            continue
        base = heading_slug(m.group(1))
        n = counts.get(base, 0)
        counts[base] = n + 1
        anchors.add(base if n == 0 else f"{base}-{n}")
    return anchors


def check_markdown_links(md_files: list[Path], anchor_cache: dict[Path, set[str]]) -> bool:
    failed = False
    repo_root = Path.cwd().resolve()
    for path in md_files:
        text = path.read_text(encoding="utf-8", errors="replace")
        in_fence = False
        for lineno, line in enumerate(text.splitlines(), 1):
            if line.lstrip().startswith("```"):
                in_fence = not in_fence
                continue
            if in_fence:
                continue
            targets = [m.group(1) for m in MD_LINK_RE.finditer(line)]
            targets.extend(m.group(1) for m in HTML_HREF_RE.finditer(line))
            for raw in targets:
                if raw.startswith(("http://", "https://", "mailto:", "tel:")):
                    continue
                if raw.startswith("#"):
                    anchor = raw[1:]
                    if anchor not in anchor_cache.get(path, set()):
                        print(f"{path}:{lineno}: broken anchor '#{anchor}'", file=sys.stderr)
                        failed = True
                    continue
                file_part, _, anchor = raw.partition("#")
                target = (path.parent / file_part).resolve()
                try:
                    rel_target = target.relative_to(repo_root)
                except ValueError:
                    print(f"{path}:{lineno}: link escapes repository: {raw}", file=sys.stderr)
                    failed = True
                    continue
                if not target.exists():
                    print(f"{path}:{lineno}: broken relative link '{raw}'", file=sys.stderr)
                    failed = True
                    continue
                if anchor and rel_target.suffix == ".md":
                    if rel_target not in anchor_cache:
                        anchor_cache[rel_target] = collect_anchors(
                            target.read_text(encoding="utf-8", errors="replace")
                        )
                    if anchor not in anchor_cache[rel_target]:
                        print(f"{path}:{lineno}: broken anchor '{raw}'", file=sys.stderr)
                        failed = True
    return failed


def main():
    files = list_files()
    failed = False
    md_files: list[Path] = []
    anchor_cache: dict[Path, set[str]] = {}
    for path in files:
        if not path.exists():
            continue
        source = path.read_text(encoding="utf-8", errors="replace")
        for line, value in enumerate(source.splitlines(), 1):
            if PRIVATE_MARKERS.search(value):
                print(f"{path}:{line}: potential private reference or credential", file=sys.stderr)
                failed = True
        is_source = path.parts[0] == "src" and path.suffix in {".c", ".h"}
        if is_source or path == Path("tests/test_unit.c"):
            spliced = re.sub(r"\\\n", "", source)
            for match in IGNORED_DIAGNOSTIC.finditer(spliced):
                line = spliced.count("\n", 0, match.start()) + 1
                print(f"{path}:{line}: compiler warning suppression", file=sys.stderr)
                failed = True
            for match in C_TOKENS.finditer(spliced):
                if match.group("comment"):
                    print(f"{path}:{spliced.count(chr(10), 0, match.start()) + 1}: C comment", file=sys.stderr)
                    failed = True
        if path.suffix == ".md":
            md_files.append(path)
            anchor_cache[path] = collect_anchors(source)
        if path.suffix == ".json":
            try:
                json.loads(source)
            except json.JSONDecodeError as exc:
                print(f"{path}: invalid JSON: {exc}", file=sys.stderr)
                failed = True
    if check_markdown_links(md_files, anchor_cache):
        failed = True
    if not failed:
        print(f"Hygiene check passed for {len(files)} tracked files")
    return failed


if __name__ == "__main__":
    sys.exit(main())
