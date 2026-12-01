#!/usr/bin/env python3
"""Debug/tooling smoke tests: --netlist, --stats, --wasm-names, table export.

These are the interfaces used while debugging codegen (and by the Game Boy
harness); a silent regression there is expensive, so keep them pinned.
"""
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")

SRC = """static int g = 7;                       /* forces a __cf_init_globals core */
int add(int a, int b) { return a + b; }
int muladd(int a, int b, int c) { return a * b + c; }
int main(void) { return add(muladd(2, 3, 4), g); }
"""


def run(args, timeout=120, cwd=ROOT):
    return subprocess.run(args, cwd=cwd, capture_output=True, text=True, timeout=timeout)


def test_native_executable(td):
    if sys.platform != "linux" or os.uname().machine != "aarch64":
        print("  [SKIP] native executable emission requires Linux ARM64")
        return True

    src = os.path.join(td, "hosted.c")
    with open(src, "w") as f:
        f.write(
            '#include <stdio.h>\n#include <errno.h>\n'
            'static int bias = 7;\n'
            'static int add(int n) { return n + bias; }\n'
            'static int (*fn)(int) = add;\n'
            'int main(int argc, char **argv) {\n'
            '    errno = EACCES;\n'
            '    fprintf(stdout, "%s:%d:%d\\n", argv[1], fn(argc), errno);\n'
            '    return bias;\n'
            '}\n'
        )

    existing = os.path.join(td, "hosted app")
    with open(existing, "w") as f:
        f.write("keep this file\n")
    for arg in ("-o", "--"):
        r = run([CF, src, arg, "hosted app"], cwd=td)
        if (r.returncode, r.stdout) != (7, f"{arg}:10:13\n"):
            print(f"  [FAIL] JIT argument forwarding: {r.returncode} {r.stdout!r} {r.stderr!r}")
            return False
    with open(existing, "rb") as f:
        if f.read() != b"keep this file\n":
            print("  [FAIL] JIT argument forwarding replaced an existing file")
            return False
    print("  [PASS] JIT receives trailing -o and -- arguments")

    for args, output in [(["-o", "leading", src], "leading"),
                         (["--exe", src, "-o", "hosted app"], "hosted app"),
                         (["--exe", src], "a.out")]:
        r = run([CF, *args], cwd=td)
        if r.returncode != 0 or r.stdout or not os.access(os.path.join(td, output), os.X_OK):
            print(f"  [FAIL] native executable build: {r.returncode} {r.stdout!r} {r.stderr!r}")
            return False

    os.unlink(src)
    for output in ("leading", "hosted app", "a.out"):
        r = run(["./" + output, "hello"], cwd=td)
        if (r.returncode, r.stdout) != (7, "hello:9:13\n"):
            print(f"  [FAIL] native executable run: {r.returncode} {r.stdout!r} {r.stderr!r}")
            return False
    print("  [PASS] native executables run with arguments after source removal")
    return True


def test_native_object(td):
    if sys.platform != "linux" or os.uname().machine != "aarch64":
        print("  [SKIP] native object emission requires Linux ARM64")
        return True

    sources = {
        "library.c": """
            #if __PIC__ == 2 && __pic__ == 2
            int exported = 9;
            #endif
            int exported;
            extern int external;
            int extra(void);
            static int hidden = 4;
            static int table[] = {6, 7};
            static int *cell = &table[1];
            int *remote = &external;
            int values[] = {[2] = 5, [0] = 4, [2] = 0};
            int public_fn(int x) { return x + hidden; }
            int (*callback)(int) = public_fn;
            int drive(int n) {
                static int visits = 2;
                return public_fn(n) + callback(n) + exported + *cell +
                       *remote + extra() + values[0] + values[2] + visits++;
            }
        """,
        "data.c": "int external = 5;\nint extra(void) { return external; }\n",
        "host.c": """
            int drive(int);
            extern int exported;
            #ifdef OVERRIDE
            int public_fn(int x) { return x * 10; }
            int exported = 20;
            #endif
            int main(void) {
            #ifdef OVERRIDE
                return exported != 20 || drive(3) != 103;
            #else
                return exported != 9 || drive(3) != 46;
            #endif
            }
        """,
    }
    for path, source in sources.items():
        with open(os.path.join(td, path), "w") as f:
            f.write(source)

    shared = ["-L.", "-lcfobject", "-Wl,-rpath,$ORIGIN"]
    for cmd in (
        [CF, "-c", "library.c", "-fPIC", "-o", "library part.o"],
        [CF, "-c", "data.c"],
        ["cc", "-shared", "-Wl,-z,defs,-z,text", "-o", "libcfobject.so", "library part.o", "data.o"],
        ["cc", "-o", "shared-host", "host.c", *shared],
        ["./shared-host"],
        ["cc", "-DOVERRIDE", "-o", "override-host", "host.c", *shared],
        ["./override-host"],
        ["ar", "rcs", "libcfobject.a", "library part.o", "data.o"],
        ["cc", "-o", "archive-host", "host.c", "libcfobject.a"],
        ["./archive-host"],
    ):
        r = run(cmd, cwd=td)
        if r.returncode:
            print(f"  [FAIL] object output {cmd}: {r.returncode} {r.stderr}")
            return False
    print("  [PASS] -c and -fPIC objects link and run in archives and shared libraries")
    return True


def main():
    print("\n=== Debug tooling (netlist / stats / wasm names) ===")
    if not os.path.exists(CF):
        print("  [SKIP] cfabric binary not built")
        return 0
    fails = 0
    with tempfile.TemporaryDirectory() as td:
        if not test_native_executable(td):
            fails += 1
        if not test_native_object(td):
            fails += 1

        src = os.path.join(td, "t.c")
        with open(src, "w") as f:
            f.write(SRC)

        # --netlist: one banner per core, and node lines with op + inputs.
        r = run([CF, "--netlist", src])
        out = r.stderr
        cores = re.findall(r"=== IP Core: (\S+) ", out)
        node_lines = re.findall(r"^\s+w\d+\s+(\S+)\s+in=\(", out, re.M)
        ok = (cores[:3] == ["add", "muladd", "main"] and len(node_lines) > 6 and
              "ADD" in node_lines and "RET" in node_lines)
        print(f"  [{'PASS' if ok else 'FAIL'}] --netlist: {len(cores)} cores, "
              f"{len(node_lines)} nodes ({','.join(cores[:3])})")
        if not ok:
            print(f"         stderr head: {out[:160]!r}")
            fails += 1

        # --stats: the telemetry line the benchmarks/README quote.
        r = run([CF, "--stats", src])
        m = re.search(r"\[CFabric (?:ARM64|x86-64)\] compile=([\d.]+) us .*?nodes=(\d+) "
                      r"live=(\d+) dead=(\d+) fold=(\d+)", r.stderr)
        ok = m is not None and int(m.group(2)) >= int(m.group(3))
        print(f"  [{'PASS' if ok else 'FAIL'}] --stats: "
              f"{'nodes=' + m.group(2) + ' live=' + m.group(3) if m else r.stderr.strip()[:120]}")
        if not ok:
            fails += 1

        node = shutil.which("node")
        if not node:
            print("  [SKIP] --wasm-names: node not found")
        else:
            plain = os.path.join(td, "plain.wasm")
            named = os.path.join(td, "named.wasm")
            r1 = run([CF, "--wasm", "-o", plain, src])
            r2 = run([CF, "--wasm-names", "-o", named, src])
            validate = shutil.which("wasm-validate")
            invalid = ""
            if validate and r1.returncode == 0 and r2.returncode == 0:
                for path in (plain, named):
                    v = run([validate, path])
                    if v.returncode != 0:
                        invalid = v.stderr.strip()[:200]
            if r1.returncode != 0 or r2.returncode != 0:
                print(f"  [FAIL] --wasm-names: build failed: {r1.stderr or r2.stderr}")
                fails += 1
            elif invalid:
                print(f"  [FAIL] --wasm-names: wasm-validate: {invalid}")
                fails += 1
            else:
                script = (
                    "const fs=require('fs');(async()=>{"
                    "const b=fs.readFileSync(process.argv[1]);"
                    "const m=new WebAssembly.Module(b);"
                    "const i=await WebAssembly.instantiate(m,{});"
                    "console.log(JSON.stringify({"
                    "table: i.exports.table instanceof WebAssembly.Table,"
                    "len: i.exports.table ? i.exports.table.length : -1,"
                    "hasName: b.includes(Buffer.from('\\x04name'))}));"
                    "})()")
                rr = run([node, "-e", script, named])
                try:
                    info = json.loads(rr.stdout.strip().splitlines()[-1])
                except (ValueError, IndexError):
                    info = {}
                ok = (info.get("table") is True and info.get("len", 0) >= 3 and
                      info.get("hasName") is True and os.path.getsize(named) >
                      os.path.getsize(plain))
                print(f"  [{'PASS' if ok else 'FAIL'}] --wasm-names: table exported "
                      f"({info.get('len')} slots), name section "
                      f"{'present' if info.get('hasName') else 'missing'}")
                if not ok:
                    print(f"         plain={os.path.getsize(plain)}B "
                          f"named={os.path.getsize(named)}B err={rr.stderr[:120]!r}")
                    fails += 1

                # Without the flag there must be no name section.
                rr = run([node, "-e", script, plain])
                try:
                    info = json.loads(rr.stdout.strip().splitlines()[-1])
                except (ValueError, IndexError):
                    info = {}
                ok = info.get("hasName") is False
                print(f"  [{'PASS' if ok else 'FAIL'}] --wasm keeps release modules "
                      f"name-free")
                if not ok:
                    fails += 1

        # Implicit declarations are rejected (C99) instead of miscompiling: the
        # ABI needs the fixed/variadic split to place arguments correctly.
        with tempfile.NamedTemporaryFile("w", suffix=".c", delete=False) as f:
            f.write("int main(void){ return strlen(\"abc\") == 3 ? 0 : 1; }\n")
            imp = f.name
        with tempfile.NamedTemporaryFile("w", suffix=".c", delete=False) as f:
            f.write("#include <string.h>\n"
                    "int main(void){ return strlen(\"abc\") == 3 ? 0 : 1; }\n")
            decl = f.name
        try:
            a = run([CF, imp])
            ok = (a.returncode != 0 and "implicit declaration" in a.stderr)
            print(f"  [{'PASS' if ok else 'FAIL'}] implicit declaration rejected")
            if not ok:
                fails += 1
            b = run([CF, decl])
            ok = (b.returncode == 0)
            print(f"  [{'PASS' if ok else 'FAIL'}] declared function still compiles")
            if not ok:
                fails += 1
        finally:
            os.unlink(imp)
            os.unlink(decl)

        # --disasm prints a hex bitstream.
        r = run([CF, "--disasm", src])
        ok = bool(re.search(r"^  [0-9a-f]{4}: ", r.stderr, re.M))
        print(f"  [{'PASS' if ok else 'FAIL'}] --disasm: hex bitstream present")
        if not ok:
            fails += 1

        # netlist_svg.py: the docs figure must be well-formed and describe the
        # exact dump it was given -- one mosaic cell per kind, counts summing
        # to the live-node total.
        svg = os.path.join(td, "n.svg")
        tool = os.path.join(ROOT, "tools", "netlist_svg.py")
        r = run([sys.executable, tool, src, "-o", svg, "--cfabric", CF])
        ok = r.returncode == 0 and os.path.exists(svg)
        if not ok:
            print(f"  [FAIL] netlist_svg: generator failed: {r.stderr[:160]}")
            fails += 1
        else:
            import xml.etree.ElementTree as ET
            NS = "{http://www.w3.org/2000/svg}"
            try:
                root = ET.parse(svg).getroot()
                meta = root.find(f"{NS}metadata")
                data = json.loads(meta.text)
                cells = root.findall(f".//{NS}g[@data-kind]")
                total = sum(int(c.get("data-n")) for c in cells)
                box = root.get("viewBox").split()
                ok = (len(cells) == len(data["kinds"]) and
                      total == data["live_nodes"] and
                      int(box[2]) > 0 and int(box[3]) > 0 and
                      not re.search(r"(nan|inf)", open(svg).read()))
                detail = (f"{len(cells)} cells, {total} nodes, "
                          f"viewBox {box[2]}x{box[3]}")
            except Exception as e:  # noqa: BLE001 - report, don't crash the suite
                ok, detail = False, repr(e)
            print(f"  [{'PASS' if ok else 'FAIL'}] netlist_svg: {detail}")
            if not ok:
                fails += 1

        # netlist_graph.py: poster + viewer + single-core detail. The viewer's
        # embedded JSON must describe exactly the dump, both SVGs must parse,
        # and there must be real edges (the whole point of the graph).
        poster = os.path.join(td, "p.svg")
        viewer = os.path.join(td, "v.html")
        coresvg = os.path.join(td, "c.svg")
        tool = os.path.join(ROOT, "tools", "netlist_graph.py")
        r = run([sys.executable, tool, src, "--poster", poster,
                 "--viewer", viewer, "--core", "add", "--core-svg", coresvg,
                 "--cfabric", CF])
        if r.returncode != 0:
            print(f"  [FAIL] netlist_graph: generator failed: {r.stderr[:160]}")
            fails += 1
        else:
            import xml.etree.ElementTree as ET
            NS = "{http://www.w3.org/2000/svg}"
            try:
                dump = run([CF, "--netlist", src]).stderr
                n_dump = len(re.findall(r"^\s+w\d+\s+\S+\s+in=\(", dump, re.M))
                html = open(viewer).read()
                m = re.search(r'<script type="application/json" id="data">(.*?)'
                              r"</script>", html, re.S)
                data = json.loads(m.group(1))
                proot = ET.parse(poster).getroot()
                croot = ET.parse(coresvg).getroot()
                ok = (len(data["nodes"]) == n_dump and len(data["edges"]) > 0 and
                      proot.tag == NS + "svg" and croot.tag == NS + "svg" and
                      int(float(proot.get("viewBox").split()[2])) > 0 and
                      not re.search(r"(nan|inf)", open(poster).read()))
                detail = (f"{len(data['nodes'])} nodes, {len(data['edges'])} edges, "
                          f"poster {proot.get('width')}x{proot.get('height')}, "
                          f"core {croot.get('width')}x{croot.get('height')}")
            except Exception as e:  # noqa: BLE001 - report, don't crash the suite
                ok, detail = False, repr(e)
            print(f"  [{'PASS' if ok else 'FAIL'}] netlist_graph: {detail}")
            if not ok:
                fails += 1

        # Multi-TU dumps: netlist wire ids restart at 0 in every TU, so the
        # graph must key nodes by (TU, wire).  The linker's hook writes one
        # dump per TU; check both appear and nothing is merged.
        a = os.path.join(td, "a.c")
        b = os.path.join(td, "b.c")
        open(a, "w").write("int f(int x){return x*3;}\n")
        open(b, "w").write("int f(int);\nint g(void){return f(4);}\n")
        dump = os.path.join(td, "link.txt")
        env = dict(os.environ, CF_LINK_NETLIST=dump)
        if os.path.exists(dump):
            os.unlink(dump)
        lr = subprocess.run([CF, "--link", a, b, "--emit-only"], cwd=ROOT,
                            capture_output=True, text=True, env=env)
        if lr.returncode != 0 or not os.path.exists(dump):
            print(f"  [FAIL] CF_LINK_NETLIST: {lr.stderr[:160]}")
            fails += 1
        else:
            n_dump = len(re.findall(r"^\s+w\d+\s+\S+\s+in=\(",
                                    open(dump).read(), re.M))
            v2 = os.path.join(td, "v2.html")
            r = run([sys.executable, tool, "--dump", dump, "--label", "link",
                     "--poster", os.path.join(td, "p2.svg"), "--viewer", v2,
                     "--no-core-svg"])
            try:
                data = json.loads(re.search(r'id="data">(.*?)</script>',
                                            open(v2).read(), re.S).group(1))
                ok = (r.returncode == 0 and len(data["nodes"]) == n_dump and
                      len(data["cores"]) == 2 and len(data["edges"]) >= 2)
                detail = (f"{len(data['nodes'])} nodes, {len(data['cores'])} "
                          f"cores (dump {n_dump})")
            except Exception as e:  # noqa: BLE001
                ok, detail = False, repr(e)
            print(f"  [{'PASS' if ok else 'FAIL'}] multi-TU netlist: {detail}")
            if not ok:
                fails += 1

    if fails:
        print(f"\n{fails} tooling test(s) FAILED")
        return 1
    print("  all tooling tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
