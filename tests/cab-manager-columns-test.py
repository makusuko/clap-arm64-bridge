#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
# clap-arm64-bridge -- run aarch64 and armv7 VST2/CLAP plug-ins on a
# foreign-arch host.
#
# cab-manager column selection test: default search/available columns
# (license off by default), --columns opt-ins (description, license,
# author), unknown column names, and list --columns (arch, description
# from the config file). Local file:// catalog, temp root; nothing
# touches the real home directory. Run:
#   python3 tests/cab-manager-columns-test.py
import hashlib
import json
import os
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MANAGER = ROOT / "tools" / "cab_manager.py"

failures = 0


def check(ok, msg):
    global failures
    print(("PASS " if ok else "FAIL ") + msg)
    if not ok:
        failures += 1


def fake_aarch64_elf(path, entry_symbol):
    """Minimal ELF64 aarch64 shared object exporting one dynamic symbol
    (same construction as tests/cab-manager-clap-test.py)."""
    import struct
    dynstr = b"\0" + entry_symbol.encode() + b"\0"
    shstrtab = b"\0.dynstr\0.dynsym\0.shstrtab\0"
    dynsym = struct.pack("<IBBHQQ", 1, 0x12, 0, 1, 0, 0)
    ehsize = 64
    off_dynstr = ehsize
    off_dynsym = off_dynstr + len(dynstr)
    off_shstrtab = off_dynsym + len(dynsym)
    off_sh = off_shstrtab + len(shstrtab)
    ident = b"\x7fELF" + bytes([2, 1, 1]) + bytes(9)
    ehdr = ident + struct.pack("<HHIQQQIHHHHHH", 3, 183, 1, 0, 0, off_sh, 0,
                               ehsize, 0, 0, 64, 4, 3)

    def shdr(name, typ, off, size, link=0, entsize=0):
        return struct.pack("<IIQQQQIIQQ", name, typ, 0, 0, off, size,
                           link, 0, 1, entsize)

    sections = (
        bytes(64)
        + shdr(1, 3, off_dynstr, len(dynstr))
        + shdr(9, 11, off_dynsym, len(dynsym), link=1, entsize=24)
        + shdr(17, 3, off_shstrtab, len(shstrtab))
    )
    path.write_bytes(ehdr + dynstr + dynsym + shstrtab + sections)


def header_of(r):
    """The table header line (skip the 'fetching ...' info line on a
    catalog cache miss)."""
    for line in r.stdout.splitlines():
        if line.startswith("ID"):
            return line
    return ""


def run_cli(root, *args):
    env = dict(os.environ)
    env["CAB_DESCRIBE"] = "0"
    cmd = [sys.executable, str(MANAGER), "--root", str(root)] + list(args)
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          universal_newlines=True, env=env)


def main():
    root = Path(tempfile.mkdtemp(prefix="cab-columns-test-"))
    try:
        run(root)
    finally:
        import shutil
        shutil.rmtree(root, ignore_errors=True)
    print("RESULT: " + ("ALL PASS" if not failures else f"{failures} FAILURES"))
    return 1 if failures else 0


def run(root):
    work = root / "work"
    work.mkdir(parents=True)

    # Fake runtime source (flat packaged layout, aarch64 only is enough).
    rt_src = work / "rt-src"
    rt_src.mkdir()
    (rt_src / "bridge_aarch64").write_bytes(b"\x7fELF fake bridge")
    (rt_src / "clap-arm64-bridge.clap").write_bytes(b"\x7fELF fake front-end")
    (rt_src / "sysroot" / "lib").mkdir(parents=True)
    (rt_src / "sysroot" / "lib" / "ld-linux-aarch64.so.1").write_bytes(b"loader")

    # One plug-in with a summary, author and license.
    so = work / "so"
    fake_aarch64_elf(so, "VSTPluginMain")
    zp = work / "colplug-1.0.0-aarch64.zip"
    with zipfile.ZipFile(zp, "w") as z:
        z.writestr("ColPlug/colplug.so", so.read_bytes())
        z.writestr("ColPlug/mpc-plugin.json",
                   json.dumps({"uid": "5479466b", "so": "colplug.so",
                               "description": "Config file description text"}))
    sha = hashlib.sha256(zp.read_bytes()).hexdigest()
    summary = ("A very long summary text that should be truncated in the "
               "description column when it exceeds the column width limit "
               "of seventy-two characters for display purposes")
    catalog = {"plugins": [{
        "id": "colplug",
        "name": "Col Plug",
        "kind": "effect",
        "author": "Test Author",
        "license": "MIT",
        "summary": summary,
        "versions": [{
            "version": "1.0.0",
            "channel": "stable",
            "assets": {"aarch64": {"url": zp.as_uri(), "sha256": sha, "size": 64}},
        }],
    }]}
    catalog_path = work / "catalog.json"
    catalog_path.write_text(json.dumps(catalog))
    uri = catalog_path.as_uri()

    # Default search columns: no LICENSE, has ARCH.
    r = run_cli(root, "--catalog", uri, "search")
    header = header_of(r)
    check(r.returncode == 0, "search runs")
    check("LICENSE" not in header, "default search omits the license column")
    check("ARCH" in header and "DESCRIPTION" not in header,
          "default search shows arch, not description")

    # Opt-in columns.
    r = run_cli(root, "--catalog", uri, "search", "--columns", "id,license,author")
    header = header_of(r)
    check("LICENSE" in header and "AUTHOR" in header and "KIND" not in header,
          "--columns selects exactly the named columns")
    check("MIT" in r.stdout and "Test Author" in r.stdout,
          "license and author values shown")

    # Description column: summary shown, truncated to the column width.
    r = run_cli(root, "--catalog", uri, "search", "--columns", "id,description")
    rows = [l for l in r.stdout.splitlines() if l.startswith("colplug")]
    check(rows, "description search row present")
    desc = rows[0][len("colplug"):].strip() if rows else ""
    check(desc == summary[:72], "description column shows the truncated summary")

    # Unknown column names fail, listing the valid ones.
    r = run_cli(root, "--catalog", uri, "search", "--columns", "id,bogus")
    check(r.returncode != 0, "unknown column rejected")
    check("bogus" in r.stderr and "description" in r.stderr,
          "error names the bad column and the valid ones")

    # available shares the search columns.
    r = run_cli(root, "--catalog", uri, "available", "--columns", "id,license")
    check("LICENSE" in header_of(r) and "MIT" in r.stdout,
          "available honors --columns")

    # Install, then list columns: default unchanged, arch and description
    # opt-in (description read from the config file).
    r = run_cli(root, "--catalog", uri, "runtime", "--from", str(rt_src))
    check(r.returncode == 0, "runtime install")
    r = run_cli(root, "--catalog", uri, "install", "colplug")
    check(r.returncode == 0, f"install (rc={r.returncode}: {r.stderr.strip()})")

    r = run_cli(root, "--catalog", uri, "list", "--offline")
    header = header_of(r)
    check("UID/CLAP-ID" in header and "SOURCE" in header and "ARCH" not in header,
          "default list columns unchanged (no arch)")

    # Source inference: strip the recorded source key (legacy registry
    # entry), then online list infers "openmpc" from catalog membership
    # while --offline must not consult the catalog and shows "?".
    reg_path = root / ".local" / "share" / "clap-arm64-bridge" / "installed.json"
    reg = json.loads(reg_path.read_text())
    del reg["plugins"]["colplug"]["source"]
    reg_path.write_text(json.dumps(reg))
    r = run_cli(root, "--catalog", uri, "list")
    row = [l for l in r.stdout.splitlines() if l.startswith("colplug")]
    check(row and "openmpc" in row[0], "online list infers openmpc for a legacy entry")
    r = run_cli(root, "--catalog", uri, "list", "--offline")
    row = [l for l in r.stdout.splitlines() if l.startswith("colplug")]
    check(row and "?" in row[0] and "openmpc" not in row[0],
          "offline list shows ? (no catalog inference)")

    r = run_cli(root, "--catalog", uri, "list", "--offline",
                "--columns", "id,arch,description")
    header = header_of(r)
    check("ARCH" in header and "DESCRIPTION" in header, "list --columns header")
    line = [l for l in r.stdout.splitlines() if l.startswith("colplug")]
    check(line and "aarch64" in line[0], "list shows the registry arch")
    # The config file carries no description key here (CAB_DESCRIBE=0 and
    # the manifest description is not read by cab-manager), so the column
    # is empty; write one by hand and re-check.
    reg = json.loads((root / ".local" / "share" / "clap-arm64-bridge"
                      / "installed.json").read_text())
    conf = Path(reg["plugins"]["colplug"]["conf"])
    conf.write_text(conf.read_text() + "description = Hand written description\n")
    r = run_cli(root, "--catalog", uri, "list", "--offline",
                "--columns", "id,description")
    line = [l for l in r.stdout.splitlines() if l.startswith("colplug")]
    check(line and "Hand written description" in line[0],
          "list description reads the config file")

    # Unknown list column rejected too.
    r = run_cli(root, "--catalog", uri, "list", "--columns", "id,nonsense")
    check(r.returncode != 0 and "nonsense" in r.stderr,
          "unknown list column rejected")


if __name__ == "__main__":
    sys.exit(main())
