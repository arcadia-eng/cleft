import html
import re
import sys
import unicodedata
from functools import lru_cache
from pathlib import Path
from urllib.parse import unquote, urlsplit


ROOT = Path(__file__).resolve().parents[1]
DOCS = ROOT / "docs"
INDEX = DOCS / "README.md"
GUIDE = DOCS / "llms.txt"
COMMANDS = set("add list lock unlock move remove repair prune include doctor "
               "dedupe gc attic fetch status diff switch".split())
DECLARATION = re.compile(r"^(?!typedef\b)(?:\[\[.*?\]\]\s*)?(?:\w+[ \t]+)+\**(\w+)\s*\(", re.M)
FUNCTION = re.compile(
    r"^- `[^`(]*\b(source_\w+|monitor_\w+|status_event|(?:open|close)_donor_roots|dedup_source|write_odb_entry_at)\("
)
LINK = re.compile(
    r"(?:\]\(\s*|^ {0,3}\[[^\]]+\]:\s*)(?:<([^>]+)>|((?:[^\s()]|\([^()]*\))+))"
    r"""|<[^>]*?\b(?:href|src|srcset)\s*=\s*["']([^"']+)["']""", re.I
)
MARK = re.compile(r"[\u2014\u2013\u00b7\u00a4\u2026]|\.{3}")
RETIRED_NAME = re.compile(r"c[l]eft", re.I)
HEADING = re.compile(r"^ {0,3}#{1,6}\s+(.+)")


def prose(page, errors=None):
    fence = ""
    for number, line in enumerate(page.read_text(encoding="utf-8").splitlines(), 1):
        if errors is not None:
            where = f"{page.relative_to(ROOT)}:{number}"
            if RETIRED_NAME.search(line):
                errors.append(f"{where}: obsolete product name")
            for mark in MARK.findall(line):
                errors.append(f"{where}: forbidden mark {mark!r}")
        if fence:
            if re.fullmatch(r" {0,3}" + fence + fence[0] + r"*\s*", line):
                fence = ""
        elif start := re.match(r" {0,3}(`{3,}|~{3,})", line):
            fence = start[1]
        else:
            yield number, line


@lru_cache(None)
def anchors(page):
    result = set()
    previous, last = "", 0
    for number, line in prose(page):
        match = HEADING.match(line)
        if match:
            title = match[1]
        elif previous and number == last + 1 and re.fullmatch(r" {0,3}(?:=+|-+)\s*", line):
            title = previous
        else:
            previous, last = line.strip(), number
            continue
        previous = ""
        title = re.sub(r"\[([^]]+)\]\([^)]+\)", r"\1", title)
        title = html.unescape(re.sub(r"<[^>]*>", "", title)).strip().lower()
        base = "".join(c for c in title if c in "_- " or unicodedata.category(c)[0] in "LNM").replace(" ", "-")
        slug = base
        index = 0
        while slug in result:
            index += 1
            slug = f"{base}-{index}"
        result.add(slug)
    return result


def check_pages(pages, errors):
    links = 0
    graph = {page: set() for page in pages}
    listed = set()
    for page in [ROOT / "README.md", GUIDE, *pages]:
        for number, line in prose(page, errors):
            where = f"{page.relative_to(ROOT)}:{number}"
            line = re.sub(r"(`+).+?\1", "code", line)
            for match in LINK.finditer(line):
                href = next(group for group in match.groups() if group)
                url = urlsplit(html.unescape(href))
                if url.scheme or url.netloc:
                    continue
                links += 1
                base = ROOT if url.path.startswith("/") else page.parent
                target = (base / unquote(url.path.lstrip("/"))).resolve() if url.path else page
                if target.is_dir() and (url.fragment or (target / "README.md").is_file()):
                    target /= "README.md"
                if not target.exists():
                    errors.append(f"{where}: missing target {href}")
                elif url.fragment and unquote(url.fragment) not in anchors(target):
                    errors.append(f"{where}: missing heading {href}")
                elif page == GUIDE:
                    listed.add(target)
                elif page in graph and target in graph:
                    graph[page].add(target)
    for page in sorted(graph.keys() - listed):
        errors.append(f"{page.relative_to(ROOT)}: missing from docs/llms.txt")
    reached = set()
    pending = [INDEX] if INDEX in graph else []
    while pending:
        page = pending.pop()
        reached.add(page)
        pending.extend(graph[page] - reached)
    if INDEX not in graph:
        errors.append("missing docs/README.md")
    if len(pages) < 25:
        errors.append(f"expected at least 25 docs pages, found {len(pages)}")
    for page in sorted(graph.keys() - reached):
        errors.append(f"{page.relative_to(ROOT)}: unreachable from docs/README.md")
    return links, len(reached)


def check_reference(errors):
    names = set()
    commands = set()
    reference = DOCS / "reference"
    for page in reference.glob("c23-*.md"):
        for _, line in prose(page):
            names.update(FUNCTION.findall(line))
    for page in reference.glob("cli-*.md"):
        headings = {match[1].strip(" `").lower().removeprefix("src ")
                    for _, line in prose(page) if (match := HEADING.match(line))}
        usage = set(re.findall(r"^src (\w+)\b", page.read_text(encoding="utf-8"), re.M))
        commands.update(headings & usage)
    headers = sorted((ROOT / "src").glob("*.h"))
    functions = set()
    for header in headers:
        declared = set(DECLARATION.findall(header.read_text(encoding="utf-8")))
        functions.update(declared)
        if missing := declared - names:
            errors.append(f"{header.relative_to(ROOT)}: missing reference for " + ", ".join(sorted(missing)))
    if not functions:
        errors.append("no functions found in src/*.h")
    if missing := COMMANDS - commands:
        errors.append("missing CLI sections or src usage: " + ", ".join(sorted(missing)))
    return (f"{len(headers)} headers, {len(names & functions)}/{len(functions)} functions, "
            f"{len(commands & COMMANDS)}/{len(COMMANDS)} commands")


def main():
    errors = []
    pages = sorted(DOCS.rglob("*.md"))
    links, reached = check_pages(pages, errors)
    coverage = check_reference(errors)
    print(f"{reached}/{len(pages)} docs pages reachable, {links} relative links, {coverage}")
    if errors:
        sys.exit("\n".join(errors))


if __name__ == "__main__":
    main()
