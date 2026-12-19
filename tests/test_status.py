import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


src = Path(sys.argv[1]).resolve()


def main():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        env = dict(os.environ, HOME=tmp, XDG_CONFIG_HOME=tmp, GIT_CONFIG_NOSYSTEM="1")
        env.pop("GIT_CONFIG_COUNT", None)
        if sys.platform == "linux":
            env["ASAN_OPTIONS"] = env.get("ASAN_OPTIONS", "") + ":detect_leaks=1"
            env["LSAN_OPTIONS"] = env.get("LSAN_OPTIONS", "") + ":exitcode=23"

        def run(program, *args, no_git=False):
            return subprocess.check_output(
                [program, "-C", tmp, *args], env=dict(env, PATH="/nonexistent") if no_git else env
            )

        def compare(*args):
            actual = run(src, *args)
            expected = run("git", "--no-optional-locks", *args)
            assert actual == expected, (args, actual, expected)

        run("git", "init", "-q")
        trace = root / ".git" / "trace.json"
        env["GIT_TRACE2_EVENT"] = str(trace)
        tracked = root / "tracked"
        tracked.write_text("before\n")
        (root / "second").write_text("keep\n")
        run("git", "add", ".")
        run("git", "-c", "user.name=Test", "-c", "user.email=test@example.com", "commit", "-qm", "base")
        lane = root / "linked"
        run("git", "worktree", "add", "-q", "--detach", lane)
        base = run("git", "rev-parse", "HEAD").decode().strip()

        def snapshot():
            return json.loads(subprocess.check_output(
                [src, "-C", lane, "lane", "snapshot", "--base", base, "--json"], env=env))

        assert snapshot() == dict(state="known", head=base, base=base, paths=[])
        for name in ("delete", "edit", "copy"):
            (lane / name).write_text(name)
        run("git", "-C", lane, "add", ".")
        run("git", "-C", lane, "-c", "user.name=Test", "-c", "user.email=test@example.com",
            "commit", "-qm", "seed")
        base = run("git", "-C", lane, "rev-parse", "HEAD").decode().strip()
        (lane / "duplicate").write_text("copy")
        run("git", "-C", lane, "add", "duplicate")
        run("git", "-C", lane, "mv", "tracked", "committed")
        run("git", "-C", lane, "-c", "user.name=Test", "-c", "user.email=test@example.com",
            "commit", "-qm", "move")
        head = run("git", "-C", lane, "rev-parse", "HEAD").decode().strip()
        run("git", "-C", lane, "mv", "second", "staged")
        (lane / "delete").unlink()
        (lane / "edit").write_text("unstaged\n")
        (lane / "dir").mkdir()
        for name in ("z", "a\nb"):
            (lane / "dir" / name).touch()
        assert snapshot() == dict(state="known", head=head, base=base,
                                  paths=["committed", "copy", "delete", "dir/a\nb", "dir/z",
                                         "duplicate", "edit", "second", "staged", "tracked"])
        run("git", "worktree", "remove", "--force", lane)
        included = root / ".git" / "status.conf"
        included.write_text("[status]\nshowUntrackedFiles = normal\n")
        run("git", "config", f"includeIf.gitdir:{included.parent.resolve()}.path", included.name)
        compare("status", "--porcelain")
        assert run(src, "diff", no_git=True) == b""

        def patch(*, native=True):
            expected = run("git", "diff")
            assert expected
            if native:
                actual = run(src, "diff", no_git=True)
            else:
                actual = run(src, "diff")
                denied = subprocess.run([src, "-C", tmp, "diff"], env=dict(env, PATH="/nonexistent"),
                                        stdout=subprocess.PIPE)
                assert denied.returncode == 127 and not denied.stdout
                assert run(src, "diff", "--name-only", no_git=True) == run("git", "diff", "--name-only")
            assert actual == expected, (actual, expected)

        upper = root / "TRACKED"
        if upper.exists() and run("git", "config", "--bool", "core.ignorecase").strip() == b"true":
            tracked.rename(upper)
            upper.write_text("changed case\n")
            assert run(src, "status", "--porcelain", no_git=True) == b" M tracked\n"
            patch()
            upper.rename(tracked)

        for data in (b"before\nappend\n", b"edit\n", b"before"):
            tracked.write_bytes(data)
            patch()
        run("git", "config", "core.bigFileThreshold", "1k")
        tracked.write_bytes(b"x" * 1100 + b"\n")
        patch(native=False)
        run("git", "config", "--unset", "core.bigFileThreshold")
        tracked.write_bytes(b"before")
        run("git", "add", "tracked")
        for data in (b"after", b"before\n"):
            tracked.write_bytes(data)
            patch()
        lines = [b"fn_name   \r\n"] + [f"  {i}\n".encode() for i in range(24)]
        tracked.write_bytes(b"".join(lines))
        run("git", "add", "tracked")
        tracked.write_bytes(b"".join(lines[:7] + lines[8:]))
        patch()
        for gap in (6, 7):
            changed = lines.copy()
            changed[6] = b"  first\n"
            changed[7 + gap] = b"  second\n"
            tracked.write_bytes(b"".join(changed))
            patch()
        second = root / "second"
        second.write_bytes(b"also changed\n")
        patch()
        tracked.write_bytes(b"\0binary")
        patch(native=False)
        tracked.unlink()
        patch(native=False)
        tracked.write_bytes(b"".join(changed))
        tracked.chmod(0o755)
        patch(native=False)
        tracked.chmod(0o644)
        run("git", "config", "diff.context", "1")
        patch(native=False)
        run("git", "config", "--unset", "diff.context")
        attrs = root / ".gitattributes"
        attrs.write_text("tracked binary\n")
        patch(native=False)
        attrs.unlink()
        patch()
        tracked.write_bytes(b"\n" * 30 + b"a\n" * 4 + b"\n" + b"a\n" * 4)
        run("git", "add", "tracked")
        tracked.write_bytes(b"\n" * 30 + b"b\n" * 4 + b"\n" + b"b\n" * 4)
        patch(native=False)
        run("git", "reset", "-q", "HEAD", "--", "tracked")
        second.write_text("keep\n")
        for text in ("after", "before", "after"):
            tracked.write_text(text + "\n")
            expected = b"" if text == "before" else b" M tracked\n"
            assert run(src, "status", "--porcelain", no_git=True) == expected
        assert run(src, "diff", "--name-only", no_git=True) == b"tracked\n"
        run("git", "add", "tracked")
        assert run(src, "status", "--porcelain", no_git=True) == b"M  tracked\n"
        assert run(src, "diff", "--name-only", no_git=True) == b""
        tracked.write_text("again\n")
        assert run(src, "status", "--porcelain", no_git=True) == b"MM tracked\n"
        run("git", "reset", "-q", "HEAD", "--", "tracked")
        second.unlink()
        tracked.write_text("other\n")
        assert run(src, "diff", "--name-only", no_git=True) == b"second\ntracked\n"
        order = root / ".git" / "order"
        order.write_text("tracked\n")
        run("git", "config", "diff.orderFile", str(order))
        compare("diff", "--name-only")
        run("git", "config", "--unset", "diff.orderFile")
        compare("status", "--porcelain")
        second.write_text("keep\n")
        assert run(src, "diff", "--name-only", no_git=True) == b"tracked\n"
        compare("diff")
        compare("diff", "--name-only")
        compare("diff", "--stat")
        (root / "new").touch()
        assert run(src, "status", "--porcelain", no_git=True) == b" M tracked\n?? new\n"
        included.write_text("[status]\nshowUntrackedFiles = no\n")
        assert run(src, "status", "--porcelain", no_git=True) == b" M tracked\n"
        compare("status", "--porcelain")
        compare("status", "--porcelain", "-uall")
        run("git", "config", "status.showUntrackedFiles", "normal")
        assert run(src, "status", "--porcelain", no_git=True) == b" M tracked\n?? new\n"
        (root / ".gitignore").write_text("new\n*.ignored\n")
        compare("status", "--porcelain")
        trace.write_text("")
        for i in range(10):
            (root / f"{i}.ignored").touch()
        fifo = root / "test.fifo"
        fifo.touch()
        compare("status", "--porcelain", "-uall")
        events = map(json.loads, trace.read_text().splitlines())
        commands = [event["name"] for event in events if event["event"] == "cmd_name"]
        assert commands.count("check-ignore") == 1, commands
        fifo.unlink()
        os.mkfifo(fifo)
        compare("status", "--porcelain", "-uall")
        fifo.unlink()
        (root / "dir").mkdir()
        (root / "dir/file").touch()
        compare("status", "-s")
        compare("status", "--porcelain", "-uall")
        tracked.unlink()
        compare("status", "--porcelain")
        compare("diff")
        (root / "second").rename(root / "renamed")
        compare("status", "--porcelain")
        run("git", "add", "-A")
        compare("status", "--porcelain")
        compare("diff", "--cached")
        compare("diff")
        assert any(row.get("from") == "second" for row in json.loads(run(src, "status", "--json")))

        run("git", "reset", "-q", "HEAD")
        run("git", "init", "-q", "inner")
        nested = root / "inner/file"
        nested.touch()
        compare("status", "--porcelain", "-uall")
        nested.write_text("inside\n")
        compare("status", "--porcelain", "-uall")


if __name__ == "__main__":
    main()
    print("test_status.py passed")
