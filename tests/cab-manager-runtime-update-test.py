#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
# clap-arm64-bridge -- run aarch64 and armv7 VST2/CLAP plug-ins on a
# foreign-arch host.
#
# cab-manager runtime auto-update test: the runtime records a hash of
# the source components it was installed from; a changed source (a
# package upgrade) refreshes the runtime and the installed front-ends
# automatically on the next install, while an unchanged source and a
# manually installed (--from) runtime are left alone. Local file://
# catalog, temp root, CAB_RUNTIME_SRC pinned for hermeticity. Run:
#   python3 tests/cab-manager-runtime-update-test.py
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


def make_source(dirpath, tag):
    """A flat packaged-layout runtime source whose core files carry
    `tag`, so a content change is detectable."""
    dirpath.mkdir(parents=True, exist_ok=True)
    (dirpath / "bridge_aarch64").write_bytes(b"\x7fELF bridge " + tag)
    (dirpath / "clap-arm64-bridge.clap").write_bytes(b"\x7fELF frontend " + tag)
    (dirpath / "sysroot" / "lib").mkdir(parents=True, exist_ok=True)
    (dirpath / "sysroot" / "lib" / "ld-linux-aarch64.so.1").write_bytes(b"loader " + tag)


def run_cli(root, src, *args):
    env = dict(os.environ)
    env["CAB_DESCRIBE"] = "0"
    env["CAB_RUNTIME_SRC"] = str(src)  # hermetic: never the real /usr/lib
    cmd = [sys.executable, str(MANAGER), "--root", str(root)] + list(args)
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          universal_newlines=True, env=env)


def main():
    root = Path(tempfile.mkdtemp(prefix="cab-runtime-update-test-"))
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
    src = work / "src"
    make_source(src, b"v1")
    rt = root / ".local" / "share" / "clap-arm64-bridge"
    marker = rt / ".runtime-source"

    import importlib.util
    spec = importlib.util.spec_from_file_location("cab_manager", MANAGER)
    cm = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(cm)

    # One installable plug-in.
    so = work / "so"
    fake_aarch64_elf(so, "VSTPluginMain")
    zp = work / "p-1.0.0-aarch64.zip"
    with zipfile.ZipFile(zp, "w") as z:
        z.writestr("P/p.so", so.read_bytes())
        z.writestr("P/mpc-plugin.json", json.dumps({"uid": "5479466b", "so": "p.so"}))
    sha = hashlib.sha256(zp.read_bytes()).hexdigest()
    catalog = {"plugins": [{
        "id": "p", "name": "P", "kind": "effect",
        "versions": [{"version": "1.0.0", "channel": "stable",
                      "assets": {"aarch64": {"url": zp.as_uri(), "sha256": sha, "size": 64}}}],
    }]}
    catalog_path = work / "catalog.json"
    catalog_path.write_text(json.dumps(catalog))
    uri = catalog_path.as_uri()

    # First install provisions the runtime and writes the marker.
    r = run_cli(root, src, "--catalog", uri, "install", "p")
    check(r.returncode == 0, f"first install (rc={r.returncode}: {r.stderr.strip()})")
    check("first use" in r.stdout, "first use provisioning announced")
    check(marker.exists(), "marker written")
    check(Path(cm.conf_value(marker, "source")) == src.resolve(),
          "marker records the source path")
    check(bool(cm.conf_value(marker, "hash")), "marker records a hash")
    check(bool(cm.conf_value(marker, "manager")), "marker records the manager binary")
    check(cm.conf_value(marker, "manager_arg") == str(MANAGER),
          "marker records the script for `python3 cab_manager.py` invocation")
    wrapper = (root / ".clap" / "P.clap").resolve()
    check(wrapper.exists(), "wrapper installed")

    # Unchanged source: no refresh on the next install.
    r = run_cli(root, src, "--catalog", uri, "install", "p", "--force")
    check(r.returncode == 0, "reinstall runs")
    check("runtime update" not in r.stdout, "unchanged source: no refresh")
    check((rt / "bridge_aarch64").read_bytes() == b"\x7fELF bridge v1",
          "runtime untouched")

    # Changed source (a package upgrade): automatic refresh of the
    # runtime AND the installed front-ends.
    hash_v1 = cm.conf_value(marker, "hash")
    make_source(src, b"v2")
    r = run_cli(root, src, "--catalog", uri, "install", "p", "--force")
    check(r.returncode == 0, f"install after source change (rc={r.returncode}: {r.stderr.strip()})")
    check("runtime update" in r.stdout, "refresh announced")
    check((rt / "bridge_aarch64").read_bytes() == b"\x7fELF bridge v2",
          "runtime bridge updated")
    check(wrapper.read_bytes() == b"\x7fELF frontend v2",
          "installed front-end refreshed in the same run")
    hash_v2 = cm.conf_value(marker, "hash")
    check(hash_v2 != hash_v1, "marker hash changed with the source")
    check(hash_v2 == cm.runtime_core_hash(rt, "posix"),
          "marker hash equals the installed runtime hash")
    r = run_cli(root, src, "--catalog", uri, "install", "p", "--force")
    check("runtime update" not in r.stdout, "no refresh loop after the update")

    # Legacy runtime (no marker) with matching content: adopted, not
    # recopied.
    marker.unlink()
    r = run_cli(root, src, "--catalog", uri, "install", "p", "--force")
    check(r.returncode == 0, "legacy install runs")
    check("runtime update" not in r.stdout and "first use" not in r.stdout,
          "up-to-date legacy runtime adopted without a copy")
    check(marker.exists(), "marker written for the legacy runtime")

    # Legacy runtime with changed source: refreshed.
    marker.unlink()
    make_source(src, b"v3")
    r = run_cli(root, src, "--catalog", uri, "install", "p", "--force")
    check("runtime update" in r.stdout, "stale legacy runtime refreshed")
    check((rt / "bridge_aarch64").read_bytes() == b"\x7fELF bridge v3",
          "legacy runtime updated")

    # 'update' with nothing installed refreshes a stale runtime but
    # never provisions one (no plug-in needs it; a missing source must
    # not fail the command).
    root3 = root / "root3"
    src3 = work / "src3"
    make_source(src3, b"u1")
    r = run_cli(root3, src3, "--catalog", uri, "update")
    check(r.returncode == 0, f"update with nothing installed (rc={r.returncode})")
    check("nothing installed" in r.stdout, "update reports nothing installed")
    rt3 = root3 / ".local" / "share" / "clap-arm64-bridge"
    check(not (rt3 / "bridge_aarch64").exists(),
          "update does not provision a runtime when nothing is installed")
    r = run_cli(root3, work / "no-such-src", "--catalog", uri, "update")
    check(r.returncode == 0 and "nothing installed" in r.stdout,
          "empty update with a missing source still succeeds")
    # Provision explicitly, then a source change refreshes on update.
    r = run_cli(root3, src3, "--catalog", uri, "runtime", "--from", str(src3))
    check(r.returncode == 0, "explicit runtime provisioning")
    make_source(src3, b"u2")
    r = run_cli(root3, src3, "--catalog", uri, "update")
    check("runtime update" in r.stdout, "update refreshes a stale runtime with no plug-ins")
    check((rt3 / "bridge_aarch64").read_bytes() == b"\x7fELF bridge u2",
          "update refreshed the runtime components")
    # An unknown plug-in id is reported before any runtime refresh.
    make_source(src3, b"u3")
    before = (rt3 / "bridge_aarch64").read_bytes()
    r = run_cli(root3, src3, "--catalog", uri, "update", "nope")
    check(r.returncode == 0 and "nope: not installed" in r.stdout,
          "update reports an unknown id")
    check((rt3 / "bridge_aarch64").read_bytes() == before,
          "unknown id: runtime untouched")

    # --if-stale (the front-end's spawn uses it so concurrent plug-in
    # loads do not stack copies): no copy when fresh, copy when stale.
    r = run_cli(root, src, "--catalog", uri, "runtime", "--if-stale", "--from", str(src))
    check(r.returncode == 0 and "up to date" in r.stdout,
          "--if-stale exits without copying when fresh")
    make_source(src, b"v4")
    r = run_cli(root, src, "--catalog", uri, "runtime", "--if-stale", "--from", str(src))
    check("up to date" not in r.stdout
          and (rt / "bridge_aarch64").read_bytes() == b"\x7fELF bridge v4",
          "--if-stale copies when stale")

    # A runtime diverging from its marker (a source that changed
    # mid-copy, a partial copy) is stale even when the source is
    # unchanged; the next install refreshes it.
    (rt / "bridge_aarch64").write_bytes(b"\x7fELF bridge corrupt")
    r = run_cli(root, src, "--catalog", uri, "install", "p", "--force")
    check("runtime update" in r.stdout, "diverged runtime detected as stale")
    check((rt / "bridge_aarch64").read_bytes() == b"\x7fELF bridge v4",
          "diverged runtime refreshed from the unchanged source")

    # --if-stale is side-effect-free without a marker: it never
    # provisions a new runtime and never adopts a legacy one (the
    # front-end's spawn must not write into a wrong root).
    root4 = root / "root4"
    r = run_cli(root4, src, "--catalog", uri, "runtime", "--if-stale", "--from", str(src))
    check(r.returncode == 0 and "up to date" in r.stdout
          and not (root4 / ".local" / "share" / "clap-arm64-bridge" / "bridge_aarch64").exists(),
          "--if-stale without a marker does not provision")
    marker.unlink()
    r = run_cli(root, src, "--catalog", uri, "runtime", "--if-stale", "--from", str(src))
    check("up to date" in r.stdout and not marker.exists(),
          "--if-stale does not adopt a legacy runtime")

    # A manually installed runtime (--from another source) is left
    # alone even when the default source differs.
    src_b = work / "src-b"
    make_source(src_b, b"manual")
    r = run_cli(root, src_b, "--catalog", uri, "runtime", "--from", str(src_b))
    check(r.returncode == 0, "manual runtime install")
    r = run_cli(root, src, "--catalog", uri, "install", "p", "--force")
    check(r.returncode == 0, "install with a different default source")
    check("runtime update" not in r.stdout,
          "manual runtime left alone (marker names another source)")
    check((rt / "bridge_aarch64").read_bytes() == b"\x7fELF bridge manual",
          "manual runtime content preserved")


if __name__ == "__main__":
    sys.exit(main())
