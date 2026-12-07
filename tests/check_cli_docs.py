#!/usr/bin/env python3
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def extract_c_string_array(source: str, name: str, required: bool = True) -> list[str]:
    m = re.search(rf"\b{re.escape(name)}\s*\[\d*\]\s*=\s*\{{(.*?)\}};", source, re.DOTALL)
    if not m:
        if required:
            raise RuntimeError(f"Could not find C array '{name}' in src/main.c")
        return []
    return re.findall(r'"([^"]*)"', m.group(1))


def unique_extend(base: list[str], extra: list[str]) -> list[str]:
    seen = set(base)
    out = list(base)
    for item in extra:
        if item not in seen:
            seen.add(item)
            out.append(item)
    return out


def normalize_roff(text: str) -> str:
    return text.replace("\\-", "-")


def has_flag_fish(text: str, flag: str) -> bool:
    if flag.startswith("--"):
        return re.search(rf"-l\s+['\"]?{re.escape(flag[2:])}['\"]?\b", text) is not None
    if flag.startswith("-") and len(flag) == 2:
        return re.search(rf"-s\s+['\"]?{re.escape(flag[1])}['\"]?\b", text) is not None
    return re.search(rf"\b{re.escape(flag)}\b", text) is not None


def has_token(text: str, token: str) -> bool:
    if token.startswith("-"):
        return re.search(rf"(?<![A-Za-z0-9_-]){re.escape(token)}(?![A-Za-z0-9_-])", text) is not None
    return re.search(rf"\b{re.escape(token)}\b", text) is not None


def main() -> int:
    main_c = (ROOT / "src/main.c").read_text(encoding="utf-8")
    gc_c_path = ROOT / "src/gc.c"
    gc_c = gc_c_path.read_text(encoding="utf-8") if gc_c_path.exists() else ""

    k_cmds = extract_c_string_array(main_c, "k_cmds")
    k_bool_names = extract_c_string_array(main_c, "k_bool_names")
    k_val_opts = extract_c_string_array(main_c, "k_val_opts")
    k_df = extract_c_string_array(main_c, "k_df")
    k_gc_opts = extract_c_string_array(main_c, "k_gc_opts", required=False)
    if not k_gc_opts and gc_c:
        k_gc_opts = extract_c_string_array(gc_c, "k_gc_opts", required=False)

    subcommands = [c for c in k_cmds if not c.startswith("-") and c not in {"help", "version"}]
    subcommands = unique_extend(subcommands, ["gc", "attic"])

    add_all_flags = [f"--{n}" for n in k_bool_names]
    add_all_flags += [f"--no-{n}" for n in k_bool_names[7:]]
    add_all_flags += list(k_val_opts)

    shared_df_flags = [f for f in k_df if f not in {"-h", "--help"}]
    gc_flags = ["--dry-run", "-n", "--older-than", "--attic", "--json"]
    gc_flags = unique_extend(
        gc_flags,
        [f.rstrip("=") for f in k_gc_opts if f not in {"-h", "--help"}],
    )
    attic_actions = ["list", "restore", "drop"]

    cleft_doc_flags = unique_extend(
        [
            "--require-cow",
            "--json",
            "--include",
            "--no-include",
            "--verify",
            "--index-version",
        ]
        + shared_df_flags,
        gc_flags,
    )

    man_flags = unique_extend(add_all_flags + shared_df_flags, gc_flags)
    comp_flags = unique_extend(add_all_flags + shared_df_flags, gc_flags)

    docs_text = (ROOT / "docs/cleft-docs.md").read_text(encoding="utf-8")
    man_text = normalize_roff((ROOT / "man/cleft.1").read_text(encoding="utf-8"))
    bash_text = (ROOT / "completions/cleft.bash").read_text(encoding="utf-8")
    zsh_text = (ROOT / "completions/_cleft").read_text(encoding="utf-8")
    fish_text = (ROOT / "completions/cleft.fish").read_text(encoding="utf-8")

    errors: list[str] = []

    for cmd in subcommands:
        for rel, txt in [
            ("docs/cleft-docs.md", docs_text),
            ("man/cleft.1", man_text),
            ("completions/cleft.bash", bash_text),
            ("completions/_cleft", zsh_text),
            ("completions/cleft.fish", fish_text),
        ]:
            if not has_token(txt, cmd):
                errors.append(f"{rel}: missing subcommand '{cmd}' from src/main.c")

    for action in attic_actions:
        for rel, txt in [
            ("docs/cleft-docs.md", docs_text),
            ("man/cleft.1", man_text),
            ("completions/cleft.bash", bash_text),
            ("completions/_cleft", zsh_text),
            ("completions/cleft.fish", fish_text),
        ]:
            if not has_token(txt, action):
                errors.append(f"{rel}: missing attic action '{action}'")

    for flag in cleft_doc_flags:
        if not has_token(docs_text, flag):
            errors.append(f"docs/cleft-docs.md: missing option '{flag}'")

    for flag in man_flags:
        if not has_token(man_text, flag):
            errors.append(f"man/cleft.1: missing option '{flag}'")

    for flag in comp_flags:
        for rel, txt in [
            ("completions/cleft.bash", bash_text),
            ("completions/_cleft", zsh_text),
        ]:
            if not has_token(txt, flag):
                errors.append(f"{rel}: missing option '{flag}'")
        if not has_flag_fish(fish_text, flag):
            errors.append(f"completions/cleft.fish: missing option '{flag}'")

    if errors:
        for err in errors:
            print(err, file=sys.stderr)
        return 1

    print(
        f"CLI docs sync passed ({len(subcommands)} subcommands, "
        f"{len(comp_flags)} options, {len(attic_actions)} attic actions "
        f"checked across docs, man page, and completions)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
