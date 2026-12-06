#!/usr/bin/env python3
import argparse
import re
import subprocess
import sys
from pathlib import Path

NON_IMPERATIVE = re.compile(
    r"^(?:added|fixed|updated|removed|changed|moved|renamed|refactored|cleaned|implemented|"
    r"adding|fixing|updating|removing|changing|moving|renaming|refactoring|cleaning|implementing|"
    r"adds|fixes|updates|removes|changes|moves|renames|refactors|cleans|implements)\b",
    re.IGNORECASE,
)


def validate_message(subject: str, body: str, file_count: int | None, label: str) -> list[str]:
    errs: list[str] = []
    subj = subject.strip()
    if not subj:
        errs.append(f"{label}: empty commit subject")
        return errs
    if len(subj) > 72:
        errs.append(f"{label}: subject length {len(subj)} exceeds 72 characters: {subj!r}")
    if subj.endswith("."):
        errs.append(f"{label}: subject must not end with a period: {subj!r}")
    if NON_IMPERATIVE.match(subj):
        errs.append(f"{label}: subject should use imperative mood: {subj!r}")
    if file_count is not None and file_count > 1 and not body.strip():
        errs.append(f"{label}: multi-file commit ({file_count} files) requires a non-empty body explaining why")
    return errs


def check_rev_range(rev_range: str) -> list[str]:
    revs = subprocess.check_output(["git", "rev-list", rev_range], text=True).splitlines()
    errs: list[str] = []
    for rev in revs:
        raw = subprocess.check_output(["git", "show", "-s", "--format=%s%n%b", rev], text=True)
        lines = raw.splitlines()
        subject = lines[0] if lines else ""
        body = "\n".join(lines[1:])
        files = subprocess.check_output(
            ["git", "diff-tree", "--no-commit-id", "--name-only", "-r", rev], text=True
        ).splitlines()
        errs.extend(validate_message(subject, body, len(files), rev[:12]))
    return errs


def main() -> int:
    parser = argparse.ArgumentParser(description="Validate commit subjects and multi-file commit bodies")
    parser.add_argument("--range", dest="rev_range", help="Git revision range to check (e.g. origin/main..HEAD)")
    parser.add_argument("--subject", help="Single subject line to check (e.g. PR title)")
    parser.add_argument("--file", type=Path, help="Commit message file to check")
    args = parser.parse_args()

    errors: list[str] = []
    if args.rev_range:
        errors.extend(check_rev_range(args.rev_range))
    elif args.subject is not None:
        errors.extend(validate_message(args.subject, "", None, "subject"))
    elif args.file is not None:
        text = args.file.read_text(encoding="utf-8")
        lines = [ln for ln in text.splitlines() if not ln.startswith("#")]
        subject = lines[0] if lines else ""
        body = "\n".join(lines[1:])
        errors.extend(validate_message(subject, body, None, str(args.file)))
    else:
        errors.extend(check_rev_range("HEAD~1..HEAD"))

    if errors:
        for err in errors:
            print(err, file=sys.stderr)
        return 1

    print("Commit message check passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
