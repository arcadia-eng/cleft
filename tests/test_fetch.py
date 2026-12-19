import concurrent.futures
from contextlib import contextmanager
import http.server
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time

src = Path(sys.argv[1]).resolve()
advertisements = 0
requests = 0
broken = False
gate = threading.Event()
gate.set()


def git(repo, *args):
    return subprocess.check_output(["git", "-C", repo, *args], text=True).strip()


class Upload(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def reply(self, body, kind):
        self.send_response(200)
        self.send_header("Content-Type", "application/x-git-upload-pack-" + kind)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        global advertisements
        advertisements += 1
        self.reply(self.pack("--advertise-refs"), "advertisement")

    def do_POST(self):
        global requests
        data = self.rfile.read(int(self.headers["Content-Length"]))
        if b"command=ls-refs" in data:
            requests += 1
            if broken:
                stalled.set()
                assert gate.wait(10)
                self.reply(b"zzzz", "result")
                return
            assert gate.wait(10)
        self.reply(self.pack("--stateless-rpc", data), "result")

    def pack(self, option, data=b""):
        return subprocess.check_output(["git", "upload-pack", option, source], input=data,
            env=dict(server_env, GIT_PROTOCOL=self.headers.get("Git-Protocol", "")))

    def log_message(self, *args):
        pass


def fetch(repo):
    output = subprocess.check_output([src, "-C", repo, "fetch", "--json", "-q", "origin", "main"], timeout=20)
    return json.loads(output)


def check(repo):
    oid = git(source, "rev-parse", "main")
    assert git(repo, "rev-parse", "origin/main") == oid
    data = (Path(git(repo, "rev-parse", "--absolute-git-dir")) / "FETCH_HEAD").read_text()
    assert data == f"{oid}\t\tbranch 'main' of {url[:-4]}\n", data
    git(repo, "fsck", "--full", "--strict")


@contextmanager
def brokers(server):
    with tempfile.TemporaryDirectory(dir="/tmp") as tmp:
        try:
            yield tmp
        finally:
            runtime = Path(tmp, f"source-{os.getuid()}")
            for path in runtime.glob("*"):
                if path.is_socket():
                    path.unlink(missing_ok=True)
            endpoint = f"http://127.0.0.1:{server.server_port}/source.git"
            deadline = time.monotonic() + 3
            while True:
                processes = subprocess.check_output(["ps", "-axww", "-o", "pid=,command="], text=True)
                left = [line for line in processes.splitlines()
                        if (tmp + "/" in line and " fetch " in line) or
                        (endpoint in line and "remote-http" in line)]
                if not left or time.monotonic() >= deadline:
                    break
                time.sleep(0.02)
            assert not left, left


with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Upload) as server, brokers(server) as tmp:
    os.environ.update(GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM="1",
                      XDG_RUNTIME_DIR=tmp, GIT_AUTHOR_NAME="qa", GIT_COMMITTER_NAME="qa",
                      GIT_AUTHOR_EMAIL="qa@example.org", GIT_COMMITTER_EMAIL="qa@example.org")
    if sys.platform == "linux":
        os.environ["ASAN_OPTIONS"] = os.environ.get("ASAN_OPTIONS", "") + ":detect_leaks=1"
    source = Path(tmp, "source")
    repo = Path(tmp, "clone")
    git(tmp, "init", "-q", "-b", "main", source)
    git(source, "commit", "--allow-empty", "-qm", "base")
    git(tmp, "clone", "-q", source, repo)
    url = f"http://127.0.0.1:{server.server_port}/source.git"
    git(repo, "remote", "set-url", "origin", url)
    server_env = os.environ.copy()
    threading.Thread(target=server.serve_forever, daemon=True).start()
    git(repo, "config", "fetch.prune", "true")
    assert fetch(repo)["outcome"] == "unchanged"
    check(repo)
    head = repo / ".git" / "FETCH_HEAD"
    head.write_text("preserve")
    subprocess.check_call([src, "-C", repo, "fetch", "--no-write-fetch-head", "--no-tags",
                           "origin", "refs/heads/main"], timeout=20)
    assert head.read_text() == "preserve" and advertisements == 1 and requests == 2
    git(source, "commit", "--allow-empty", "-qm", "advance")
    assert fetch(repo)["outcome"] == "fetched"
    check(repo)
    delegated = {"outcome": "delegated", "exit_code": 0}
    git(repo, "replace", "origin/main", "HEAD")
    head.unlink()
    assert fetch(repo) == delegated
    check(repo)
    git(repo, "replace", "-d", "origin/main")
    git(source, "reset", "--hard", "HEAD^")
    assert fetch(repo)["outcome"] == "fetched"
    check(repo)
    trees = [Path(tmp, str(i)) for i in range(10)]
    for tree in trees:
        git(repo, "worktree", "add", "-q", "--detach", tree)
    trace = Path(tmp, "trace")
    os.environ["GIT_TRACE2_EVENT"] = str(trace)
    assert fetch(repo)["outcome"] == "unchanged"

    def config_starts():
        return sum(event["event"] == "cmd_name" and event["name"] == "config"
                   for event in map(json.loads, trace.read_text().splitlines()))

    assert config_starts() > 0
    trace.write_bytes(b"")
    os.environ.update(OLDPWD=str(source), _="src")
    warm = fetch(repo)
    assert config_starts() == 0
    assert warm["outcome"] == "unchanged"
    requests = 0
    gate.clear()

    def timed_fetch(tree):
        result = fetch(tree)
        return result["shared"], time.time_ns()

    with concurrent.futures.ThreadPoolExecutor(10) as pool:
        futures = [pool.submit(timed_fetch, tree) for tree in trees]
        threading.Timer(1, gate.set).start()
        waiters = sorted(end for shared, end in (f.result() for f in futures) if shared)
    assert len(waiters) == 9 and requests == 1
    published = max(p.stat().st_mtime_ns for p in (repo / ".git/source/fetch").glob("*.result"))
    starts = sum(json.loads(entry)["event"] == "start" for entry in trace.read_text().splitlines())
    print(f"Warm check: {warm['elapsed_ns'] / 1e6:.2f} ms; Git starts across warm check and batch: {starts}; "
          f"waiter ms from result mtime: {[(end - published) / 1e6 for end in waiters]}")
    del os.environ["GIT_TRACE2_EVENT"]
    for tree in trees:
        check(tree)
    ssh = Path(tmp, "ssh")
    ssh.write_text('#!/bin/sh\ncase "$*" in *custom-upload-pack*) exec git upload-pack "$SOURCE/view";; esac\n'
                   'exec git upload-pack "$SOURCE"\n')
    ssh.chmod(0o700)
    os.environ.update(PATH=tmp + os.pathsep + os.environ["PATH"], SOURCE=str(source),
                      GIT_TERMINAL_PROMPT="0")
    git(repo, "remote", "set-url", "origin", "ssh://git@example.invalid:2222/source.git")
    git(source, "pack-refs", "--all")
    assert fetch(repo)["outcome"] == "unchanged"
    git(source, "commit", "--allow-empty", "-qm", "ssh")
    git(source, "pack-refs", "--all")
    assert fetch(repo)["outcome"] == "fetched"
    assert git(repo, "rev-parse", "origin/main") == git(source, "rev-parse", "HEAD")
    git(source, "reset", "--hard", "HEAD^")
    assert fetch(repo)["outcome"] == "fetched"
    view = source / "view"
    git(tmp, "clone", "-q", source, view)
    git(view, "commit", "--allow-empty", "-qm", "custom view")
    git(repo, "config", "remote.origin.uploadpack", "custom-upload-pack")
    assert fetch(repo) == delegated
    assert git(repo, "rev-parse", "origin/main") == git(view, "rev-parse", "main")
    git(repo, "config", "--unset", "remote.origin.uploadpack")
    git(repo, "remote", "set-url", "origin", url)
    assert fetch(repo)["outcome"] == "fetched"
    global_config = Path(tmp, "global")
    os.environ["GIT_CONFIG_GLOBAL"] = str(global_config)
    git(tmp, "config", "--global", "remote.origin.tagOpt", "--no-tags")
    assert fetch(repo)["outcome"] == "unchanged"
    git(tmp, "config", "--global", "remote.origin.tagOpt", "--tags")
    assert fetch(repo) == delegated
    global_config.unlink()
    assert fetch(repo)["outcome"] == "unchanged"
    policy = Path(tmp, "policy")
    git(repo, "config", "include.path", str(policy))
    assert fetch(repo)["outcome"] == "unchanged"
    policy.write_text("[remote \"origin\"]\n tagOpt = --tags\n")
    assert fetch(repo) == delegated
    policy.unlink()
    assert fetch(repo)["outcome"] == "unchanged"
    os.environ.update(GIT_CONFIG_COUNT="1", GIT_CONFIG_KEY_0="remote.origin.tagOpt",
                      GIT_CONFIG_VALUE_0="--no-tags")
    assert fetch(repo)["outcome"] == "unchanged"
    os.environ["GIT_CONFIG_VALUE_0"] = "--tags"
    assert fetch(repo) == delegated
    os.environ["GIT_CONFIG_COUNT"] = "0"
    git(repo, "config", "extensions.worktreeConfig", "true")
    git(trees[0], "config", "--worktree", "remote.origin.tagOpt", "--tags")
    assert fetch(trees[0]) == delegated
    assert fetch(trees[1])["outcome"] == "unchanged"
    git(trees[0], "config", "--worktree", "--unset", "remote.origin.tagOpt")
    assert fetch(trees[0])["outcome"] == "unchanged"
    broken = True
    args = [src, "-C", repo, "fetch", "-q", "origin", "main"]
    gate.clear()
    stalled = threading.Event()
    with subprocess.Popen(args) as pending:
        try:
            assert stalled.wait(10)
            assert head.read_bytes() == b""
            subprocess.check_call([src, "-C", repo, "fetch", "-q", "--prune", source, "main"], timeout=10)
            published = head.read_bytes()
            assert published.startswith(git(source, "rev-parse", "main").encode() + b"\t")
        finally:
            gate.set()
        assert pending.wait(timeout=20) == 1
    assert head.read_bytes() == published
    broken = False
    git(source, "tag", "published")
    git(repo, "config", "remote.origin.tagOpt", "--tags")
    assert fetch(repo) == delegated
    assert git(repo, "rev-parse", "refs/tags/published") == git(source, "rev-parse", "HEAD")
    git(repo, "config", "--unset", "remote.origin.tagOpt")
    git(source, "tag", "main")
    assert fetch(repo) == delegated
    assert "\t\ttag 'main' of " in head.read_text()
    git(source, "tag", "-d", "main")
    git(source, "checkout", "--detach", "-q")
    git(source, "branch", "-D", "main")
    failure = subprocess.run([*args, "--json"], stdout=subprocess.PIPE, timeout=20)
    assert failure.returncode == 128
    assert json.loads(failure.stdout) == {"outcome": "delegated", "exit_code": 128}
    server.shutdown()

print("Fetch interoperability and single-flight walls passed")
