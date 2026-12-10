#!/usr/bin/env python3
"""Compile the upstream SQLite amalgamation with CFabric and diff a smoke test.

    python3 tests/test_sqlite.py          # fetch (once), build, run, compare
    make test-sqlite

The pinned zip is cached in build/sqlite/ (git-ignored).  Exit 77 means the
network was unavailable and the test was skipped; the Makefile target turns
that into a successful "skipped" run.
"""
import hashlib
import os
import platform
import shutil
import subprocess
import sys
import tempfile
import urllib.request
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
CACHE = os.path.join(ROOT, "build", "sqlite")
VERSION = "3550000"
ZIP_NAME = f"sqlite-amalgamation-{VERSION}.zip"
URL = f"https://www.sqlite.org/2026/{ZIP_NAME}"
SHA3 = "d1ae05ff834bde94ce8d795034d3727ea12fae09711b96703539ba580b824214"
SRC_DIR = os.path.join(CACHE, f"sqlite-amalgamation-{VERSION}")
SQLITE_C = os.path.join(SRC_DIR, "sqlite3.c")
SHELL_C = os.path.join(SRC_DIR, "shell.c")
SMOKE_C = os.path.join(ROOT, "tests", "sqlite", "smoke.c")
DEFINES = ["-DSQLITE_WITHOUT_ZONEMALLOC", "-DSQLITE_ENABLE_LOCKING_STYLE=0"]
SHELL_SCRIPT = """\
.mode list
.headers on
.separator |
create table t(a integer primary key, b text);
insert into t values(1,'one'),(2,'two'),(3,'three');
select * from t order by a;
.schema t
PRAGMA integrity_check;
.backup bak.db
.open bak.db
select count(*) from t;
.dump
.quit
"""


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def sha3(path):
    h = hashlib.sha3_256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def download(zpath):
    try:
        subprocess.run(["curl", "-fsSL", "--retry", "3", "-o", zpath, URL],
                       check=True, timeout=180)
    except (OSError, subprocess.CalledProcessError):
        try:
            with urllib.request.urlopen(URL, timeout=180) as src, open(zpath, "wb") as dst:
                shutil.copyfileobj(src, dst)
        except Exception as e:
            print(f"[SKIP] cannot download {URL}: {e}")
            return False
    return True


def ensure_source():
    if os.path.exists(SQLITE_C):
        return True
    os.makedirs(CACHE, exist_ok=True)
    zpath = os.path.join(CACHE, ZIP_NAME)
    for attempt in range(2):
        if not os.path.exists(zpath):
            if not download(zpath):
                return False
        got = sha3(zpath)
        if got == SHA3:
            break
        os.remove(zpath)
        if attempt:
            print(f"[FAIL] {ZIP_NAME}: SHA3-256 {got} != {SHA3}")
            return False
    with zipfile.ZipFile(zpath) as z:
        z.extractall(CACHE)
    if not os.path.exists(SQLITE_C):
        print(f"[FAIL] {ZIP_NAME} does not contain sqlite3.c")
        return False
    return True


def main():
    if not os.path.exists(CF):
        print("[FAIL] build the compiler first (make)")
        return 2
    print(f"\n=== SQLite {VERSION} amalgamation ===")
    if not ensure_source():
        return 77

    env = os.environ.copy()
    if platform.machine().lower() not in ("arm64", "aarch64"):
        # x86-64 object batching is opt-in; ARM64 enables it automatically.
        env["CF_OBJECT_JOBS"] = "1"

    obj = os.path.join(CACHE, "sqlite3.o")
    print("  [..] compiling sqlite3.c with cfabric")
    r = run([CF, "-c", "--grow-buffers", *DEFINES, "-I", SRC_DIR,
             "-o", obj, SQLITE_C], env=env, timeout=900)
    if r.returncode:
        print(f"  [FAIL] sqlite3.c: {r.stderr.strip()[:600]}")
        return 1
    if not os.path.exists(obj) or os.path.getsize(obj) < 100_000:
        print("  [FAIL] sqlite3.o is missing or implausibly small")
        return 1
    print(f"  [PASS] compiled sqlite3.o ({os.path.getsize(obj)} bytes)")

    smoke_obj = os.path.join(CACHE, "smoke.o")
    r = run([CF, "-c", "--grow-buffers", "-I", SRC_DIR,
             "-o", smoke_obj, SMOKE_C], env=env, timeout=120)
    if r.returncode:
        print(f"  [FAIL] smoke.c: {r.stderr.strip()[:600]}")
        return 1

    cc = os.environ.get("CC", "cc")
    libs = ["-lpthread", "-lm"]
    if sys.platform.startswith("linux"):
        libs.append("-ldl")
    cf_exe = os.path.join(CACHE, "smoke-cf")
    ref_exe = os.path.join(CACHE, "smoke-clang")
    r = run([cc, smoke_obj, obj, "-o", cf_exe, *libs])
    if r.returncode:
        print(f"  [FAIL] linking the CFabric object: {r.stderr.strip()[:600]}")
        return 1
    print("  [PASS] linked with sqlite3.o")

    print("  [..] building the clang reference")
    r = run([cc, "-O1", *DEFINES, "-I", SRC_DIR, SQLITE_C, SMOKE_C,
             "-o", ref_exe, *libs], timeout=900)
    if r.returncode:
        print(f"  [FAIL] clang reference: {r.stderr.strip()[:600]}")
        return 1

    outputs = []
    for label, exe in (("cfabric", cf_exe), ("clang", ref_exe)):
        td = tempfile.mkdtemp()
        try:
            r = run([exe], cwd=td, timeout=120)
        finally:
            shutil.rmtree(td, ignore_errors=True)
        outputs.append((label, r.returncode, r.stdout, r.stderr))

    for label, rc, out, err in outputs:
        if rc != 0:
            print(f"  [FAIL] {label} smoke exited {rc}: {err.strip()[:400]}")
            return 1
        if label == "cfabric":
            for line in out.splitlines():
                print(f"       {line}")
    if outputs[0][2] != outputs[1][2]:
        print("  [FAIL] CFabric and clang outputs differ:")
        print("    cfabric:", repr(outputs[0][2]))
        print("    clang:  ", repr(outputs[1][2]))
        return 1
    print("  [PASS] smoke output is identical to clang")

    print("  [..] compiling shell.c with cfabric")
    shell_obj = os.path.join(CACHE, "shell-cf.o")
    r = run([CF, "-c", "--grow-buffers", "-I", SRC_DIR,
             "-o", shell_obj, SHELL_C], env=env, timeout=900)
    if r.returncode:
        print(f"  [FAIL] shell.c: {r.stderr.strip()[:600]}")
        return 1
    shell_cf = os.path.join(CACHE, "sqlite3-cf")
    r = run([cc, shell_obj, obj, "-o", shell_cf, *libs])
    if r.returncode:
        print(f"  [FAIL] linking the CFabric shell: {r.stderr.strip()[:600]}")
        return 1
    print("  [PASS] built the interactive shell with cfabric")

    print("  [..] building the clang shell reference")
    shell_ref = os.path.join(CACHE, "sqlite3-clang")
    r = run([cc, "-O1", *DEFINES, "-I", SRC_DIR, SHELL_C, SQLITE_C,
             "-o", shell_ref, *libs], timeout=900)
    if r.returncode:
        print(f"  [FAIL] clang shell: {r.stderr.strip()[:600]}")
        return 1

    def shell_run(exe):
        td = tempfile.mkdtemp()
        try:
            return run([exe, ":memory:"], cwd=td, input=SHELL_SCRIPT, timeout=120)
        finally:
            shutil.rmtree(td, ignore_errors=True)

    a = shell_run(shell_cf)
    b = shell_run(shell_ref)
    if a.returncode or b.returncode:
        print(f"  [FAIL] shell exited cf={a.returncode} clang={b.returncode}: "
              f"{(a.stderr or b.stderr).strip()[:400]}")
        return 1
    if a.stdout != b.stdout:
        print("  [FAIL] shell sessions differ:")
        print("    cfabric:", repr(a.stdout))
        print("    clang:  ", repr(b.stdout))
        return 1
    print("  [PASS] shell session is identical to clang")
    return 0


if __name__ == "__main__":
    sys.exit(main())
