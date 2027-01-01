#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
# clap-arm64-bridge -- run aarch64 VST2 and CLAP plug-ins on a foreign-arch host.
#
# cab-manager CLAP payload test: installs an aarch64 CLAP plug-in from a
# local file:// catalog into a temp root and checks the config file (clap_id
# key, no uid key), the registry entry (format/clap_id) and the list
# output. Nothing touches the real home directory. Run:
#   python3 tests/cab-manager-clap-test.py
import hashlib
import json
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
    """Minimal valid ELF64 LSB aarch64 shared object exporting one
    dynamic symbol (clap_entry or VSTPluginMain): enough for
    is_aarch64_elf and payload_format (real .dynsym/.dynstr sections)."""
    import struct
    dynstr = b"\0" + entry_symbol.encode() + b"\0"
    shstrtab = b"\0.dynstr\0.dynsym\0.shstrtab\0"
    # Symbol: st_name=1, st_info=0x12 (GLOBAL FUNC), st_shndx=1
    dynsym = struct.pack("<IBBHQQ", 1, 0x12, 0, 1, 0, 0)
    ehsize = 64
    off_dynstr = ehsize
    off_dynsym = off_dynstr + len(dynstr)
    off_shstrtab = off_dynsym + len(dynsym)
    off_sh = off_shstrtab + len(shstrtab)
    shnum = 4
    ident = b"\x7fELF" + bytes([2, 1, 1]) + bytes(9)
    ehdr = ident + struct.pack("<HHIQQQIHHHHHH", 3, 183, 1, 0, 0, off_sh, 0,
                               ehsize, 0, 0, 64, shnum, 3)

    def shdr(name, typ, off, size, link=0, entsize=0):
        return struct.pack("<IIQQQQIIQQ", name, typ, 0, 0, off, size,
                           link, 0, 1, entsize)

    sections = (
        bytes(64)
        + shdr(1, 3, off_dynstr, len(dynstr))                    # .dynstr
        + shdr(9, 11, off_dynsym, len(dynsym), link=1, entsize=24)  # .dynsym
        + shdr(17, 3, off_shstrtab, len(shstrtab))               # .shstrtab
    )
    path.write_bytes(ehdr + dynstr + dynsym + shstrtab + sections)


def run_cli(root, *args):
    cmd = [sys.executable, str(MANAGER), "--root", str(root)] + list(args)
    # python 3.6 compatible (no capture_output/text kwargs), like the
    # sibling tests that also run on EL8.
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          universal_newlines=True)


def main():
    root = Path(tempfile.mkdtemp(prefix="cab-clap-test-"))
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

    # Fake posix runtime source (flat packaged layout).
    rt_src = work / "rt-src"
    rt_src.mkdir()
    (rt_src / "bridge_aarch64").write_bytes(b"\x7fELF fake bridge")
    (rt_src / "clap-arm64-bridge.clap").write_bytes(b"\x7fELF fake front-end")
    (rt_src / "sysroot").mkdir()
    (rt_src / "sysroot" / "lib").mkdir()

    # Fake CLAP release zip: folder with the .clap payload + manifest.
    zip_path = work / "testclap-1.0.0-clap.zip"
    payload_dir = work / "ziproot" / "TestClap"
    payload_dir.mkdir(parents=True)
    fake_aarch64_elf(payload_dir / "testclap.clap", "clap_entry")
    (payload_dir / "mpc-plugin.json").write_text(json.dumps({
        "clap": "testclap.clap",
        "clap_id": "com.example.testclap",
    }))
    with zipfile.ZipFile(zip_path, "w") as z:
        for f in sorted(payload_dir.rglob("*")):
            if f.is_file():
                z.write(f, f.relative_to(payload_dir.parent))
    sha = hashlib.sha256(zip_path.read_bytes()).hexdigest()

    catalog = {
        "plugins": [{
            "id": "testclap",
            "name": "Test CLAP",
            "kind": "instrument",
            "versions": [{
                "version": "1.0.0",
                "channel": "stable",
                "clap_id": "com.example.testclap",
                "assets": {"clap": {"url": zip_path.as_uri(), "sha256": sha, "size": 64}},
            }],
        }],
    }
    catalog_path = work / "catalog.json"
    catalog_path.write_text(json.dumps(catalog))

    r = run_cli(root, "--catalog", catalog_path.as_uri(), "runtime", "--from", str(rt_src))
    check(r.returncode == 0, f"runtime install (rc={r.returncode}: {r.stderr.strip()})")

    r = run_cli(root, "--catalog", catalog_path.as_uri(), "install", "testclap")
    check(r.returncode == 0, f"install testclap (rc={r.returncode}: {r.stderr.strip()})")
    if r.returncode != 0:
        return

    # Config: clap_id key, payload path, no uid key.
    reg_path = None
    for p in root.rglob("installed.json"):
        reg_path = p
    check(reg_path is not None, "registry written")
    if not reg_path:
        return
    reg = json.loads(reg_path.read_text())
    entry = reg["plugins"].get("testclap", {})
    check(entry.get("format") == "clap", "registry format == clap")
    check(entry.get("clap_id") == "com.example.testclap", "registry clap_id")
    check(entry.get("uid") == "", "registry uid empty for CLAP payloads")
    conf = Path(entry.get("conf", ""))
    check(conf.exists(), "config file exists")
    if conf.exists():
        text = conf.read_text()
        check("clap_id = com.example.testclap" in text, "config clap_id key")
        check("uid = " not in text, "config file has no uid key")
        check("plugin = " in text and text.split("plugin = ")[1].splitlines()[0].endswith("testclap.clap"),
              "config file plugin key points at the .clap payload")
    clap_dest = Path(entry.get("clap", ""))
    check(bool(entry.get("clap")) and clap_dest.exists(), "wrapper .clap installed")
    payload = Path(entry.get("so", ""))
    check(payload.exists() and payload.name == "testclap.clap", "payload .clap installed")

    # List shows the format and the CLAP id.
    r = run_cli(root, "--catalog", catalog_path.as_uri(), "list")
    check(r.returncode == 0, "list runs")
    check("clap" in r.stdout and "com.example.testclap" in r.stdout,
          "list shows format and clap_id")

    # Remove cleans up.
    r = run_cli(root, "--catalog", catalog_path.as_uri(), "remove", "testclap")
    check(r.returncode == 0, "remove runs")
    check(not clap_dest.exists(), "wrapper removed")
    check(not payload.exists(), "payload removed")

    # A catalog clap_id with control characters is rejected at load.
    bad = dict(catalog)
    bad["plugins"] = [dict(catalog["plugins"][0])]
    bad["plugins"][0]["versions"] = [dict(catalog["plugins"][0]["versions"][0])]
    bad["plugins"][0]["versions"][0]["clap_id"] = "bad\nid"
    bad_path = work / "bad-catalog.json"
    bad_path.write_text(json.dumps(bad))
    r = run_cli(root, "--catalog", bad_path.as_uri(), "search")
    check(r.returncode != 0, "catalog with control-char clap_id rejected")

    # Payload format mismatch: a "clap" asset whose binary exports
    # VSTPluginMain must be refused, not installed with a wrong identity.
    mm_dir = work / "mmroot" / "MisMatch"
    mm_dir.mkdir(parents=True)
    fake_aarch64_elf(mm_dir / "mis.clap", "VSTPluginMain")
    (mm_dir / "mpc-plugin.json").write_text(json.dumps({"clap_id": "com.example.mis"}))
    mm_zip = work / "mis-1.0.0-clap.zip"
    with zipfile.ZipFile(mm_zip, "w") as z:
        for f in sorted(mm_dir.rglob("*")):
            if f.is_file():
                z.write(f, f.relative_to(mm_dir.parent))
    mm_catalog = {
        "plugins": [{
            "id": "misclap", "name": "Mis Match", "kind": "effect",
            "versions": [{
                "version": "1.0.0", "channel": "stable",
                "clap_id": "com.example.mis",
                "assets": {"clap": {"url": mm_zip.as_uri(),
                                     "sha256": hashlib.sha256(mm_zip.read_bytes()).hexdigest(),
                                     "size": 64}},
            }],
        }],
    }
    mm_path = work / "mm-catalog.json"
    mm_path.write_text(json.dumps(mm_catalog))
    r = run_cli(root, "--catalog", mm_path.as_uri(), "install", "misclap")
    check(r.returncode != 0 and "format mismatch" in (r.stderr + r.stdout),
          "payload format mismatch refused")

    # Update must not flip the payload format (CLAP id would change).
    v2_dir = work / "v2root" / "TestClap"
    v2_dir.mkdir(parents=True)
    fake_aarch64_elf(v2_dir / "testclap.so", "VSTPluginMain")
    (v2_dir / "mpc-plugin.json").write_text(json.dumps({"uid": "43414247"}))
    v2_zip = work / "testclap-2.0.0-aarch64.zip"
    with zipfile.ZipFile(v2_zip, "w") as z:
        for f in sorted(v2_dir.rglob("*")):
            if f.is_file():
                z.write(f, f.relative_to(v2_dir.parent))
    flip = json.loads(catalog_path.read_text())
    flip["plugins"][0]["versions"].append({
        "version": "2.0.0", "channel": "stable",
        "assets": {"aarch64": {"url": v2_zip.as_uri(),
                               "sha256": hashlib.sha256(v2_zip.read_bytes()).hexdigest(),
                               "size": 64}},
    })
    flip_path = work / "flip-catalog.json"
    flip_path.write_text(json.dumps(flip))
    # Reinstall the CLAP 1.0.0 first (it was removed above), then update.
    r = run_cli(root, "--catalog", catalog_path.as_uri(), "install", "testclap")
    check(r.returncode == 0, "reinstall CLAP 1.0.0 for the update test")
    r = run_cli(root, "--catalog", flip_path.as_uri(), "update")
    check(r.returncode != 0 and "CLAP id" in (r.stderr + r.stdout),
          "format-flipping update refused")


if __name__ == "__main__":
    sys.exit(main())
