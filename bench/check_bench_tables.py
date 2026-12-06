#!/usr/bin/env python3
import ast
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def load_competitors(bench_py: Path) -> dict[str, str]:
    tree = ast.parse(bench_py.read_text(encoding="utf-8"), filename=str(bench_py))
    for node in tree.body:
        if isinstance(node, ast.Assign):
            for target in node.targets:
                if isinstance(target, ast.Name) and target.id == "COMPETITORS":
                    val = ast.literal_eval(node.value)
                    if not isinstance(val, dict):
                        raise RuntimeError("COMPETITORS is not a dict")
                    return val
    raise RuntimeError("COMPETITORS dict not found in bench/bench.py")


def main() -> int:
    competitors = load_competitors(ROOT / "bench/bench.py")
    readme = (ROOT / "bench/README.md").read_text(encoding="utf-8")
    errors: list[str] = []

    for tool, subcmd in competitors.items():
        flag = f"--{tool}"
        row_re = re.compile(
            rf"^\|\s*`?{re.escape(flag)}`?\s*\|([^\n]+)$", re.MULTILINE
        )
        m = row_re.search(readme)
        if not m:
            errors.append(f"bench/README.md: missing competitor table row for {flag}")
            continue
        row = m.group(1)
        expected_cmd = f"{tool} {subcmd} --detach PATH REV"
        if expected_cmd not in row:
            errors.append(
                f"bench/README.md: row for {flag} does not match bench/bench.py invocation '{expected_cmd}'"
            )
        if not re.search(r"https://github\.com/[^/]+/[^/]+/tree/[0-9a-f]{40}", row):
            errors.append(f"bench/README.md: row for {flag} must pin a full 40-char commit URL")

    if errors:
        for err in errors:
            print(err, file=sys.stderr)
        return 1

    print(f"Benchmark table sync passed ({len(competitors)} competitors verified against bench/bench.py)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
