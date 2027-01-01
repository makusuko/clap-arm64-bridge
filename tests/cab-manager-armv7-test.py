#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
# clap-arm64-bridge -- run aarch64 and armv7 VST2/CLAP plug-ins on a
# foreign-arch host.
#
# cab-manager armv7 test: installs armv7-only and dual-arch plug-ins from
# a local file:// catalog into a temp root and checks the arch selection
# (aarch64 preferred, armv7 fallback), the config file keys (arch, qemu,
# bridge, sysroot), the registry arch field, the ARCH search column, the
# format verification of ELF32 payloads and the arch stability across
# updates. Nothing touches the real home directory. Run:
#   python3 tests/cab-manager-armv7-test.py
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


def fake_elf(path, machine, entry_symbol):
    """Minimal valid ELF shared object exporting one dynamic symbol:
    ELF64 for EM_AARCH64 (183), ELF32 for EM_ARM (40); enough for
    elf_arch and payload_format (real .dynsym/.dynstr sections)."""
    import struct
    is64 = machine == 183
    dynstr = b"\0" + entry_symbol.encode() + b"\0"
    shstrtab = b"\0.dynstr\0.dynsym\0.shstrtab\0"
    if is64:
        dynsym = struct.pack("<IBBHQQ", 1, 0x12, 0, 1, 0, 0)
        ehsize, shentsize, symentsize = 64, 64, 24
        ident = b"\x7fELF" + bytes([2, 1, 1]) + bytes(9)
        ehdr = ident + struct.pack("<HHIQQQIHHHHHH", 3, machine, 1, 0, 0, 0, 0,
                                   ehsize, 0, 0, shentsize, 4, 3)

        def shdr(name, typ, off, size, link=0, entsize=0):
            return struct.pack("<IIQQQQIIQQ", name, typ, 0, 0, off, size,
                               link, 0, 1, entsize)
    else:
        dynsym = struct.pack("<IIIBBH", 1, 0, 0, 0x12, 0, 1)
        ehsize, shentsize, symentsize = 52, 40, 16
        ident = b"\x7fELF" + bytes([1, 1, 1]) + bytes(9)
        ehdr = ident + struct.pack("<HHIIIIIHHHHHH", 3, machine, 1, 0, 0, 0, 0,
                                   ehsize, 0, 0, shentsize, 4, 3)

        def shdr(name, typ, off, size, link=0, entsize=0):
            return struct.pack("<IIIIIIIIII", name, typ, 0, 0, off, size,
                               link, 0, 1, entsize)
    off_dynstr = ehsize
    off_dynsym = off_dynstr + len(dynstr)
    off_shstrtab = off_dynsym + len(dynsym)
    off_sh = off_shstrtab + len(shstrtab)
    # Patch e_shoff (offset 0x28 u64 for ELF64, 0x20 u32 for ELF32).
    if is64:
        ehdr = ehdr[:0x28] + struct.pack("<Q", off_sh) + ehdr[0x30:]
    else:
        ehdr = ehdr[:0x20] + struct.pack("<I", off_sh) + ehdr[0x24:]
    sections = (
        bytes(shentsize)
        + shdr(1, 3, off_dynstr, len(dynstr))                     # .dynstr
        + shdr(9, 11, off_dynsym, len(dynsym), link=1, entsize=symentsize)
        + shdr(17, 3, off_shstrtab, len(shstrtab))                # .shstrtab
    )
    path.write_bytes(ehdr + dynstr + dynsym + shstrtab + sections)


def make_zip(work, name, files):
    """Zip {arcname: bytes} into work/name and return (path, sha256)."""
    zp = work / name
    with zipfile.ZipFile(zp, "w") as z:
        for arc, data in files.items():
            z.writestr(arc, data)
    return zp, hashlib.sha256(zp.read_bytes()).hexdigest()


def header_of(r):
    """The table header line (skip the 'fetching ...' info line on a
    catalog cache miss)."""
    for line in r.stdout.splitlines():
        if line.startswith("ID"):
            return line
    return ""


def run_cli(root, *args, env=None):
    e = dict(os.environ)
    e["CAB_DESCRIBE"] = "0"  # no real qemu-user bridge in the fake runtime
    if env:
        e.update(env)
    cmd = [sys.executable, str(MANAGER), "--root", str(root)] + list(args)
    # python 3.6 compatible (no capture_output/text kwargs), like the
    # describe test that also runs on EL8.
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          universal_newlines=True, env=e)


def main():
    root = Path(tempfile.mkdtemp(prefix="cab-armv7-test-"))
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

    # Fake posix runtime source (flat packaged layout) with both archs.
    rt_src = work / "rt-src"
    rt_src.mkdir()
    (rt_src / "bridge_aarch64").write_bytes(b"\x7fELF fake bridge")
    (rt_src / "bridge_armv7").write_bytes(b"\x7fELF fake bridge")
    (rt_src / "clap-arm64-bridge.clap").write_bytes(b"\x7fELF fake front-end")
    (rt_src / "sysroot" / "lib").mkdir(parents=True)
    (rt_src / "sysroot" / "lib" / "ld-linux-aarch64.so.1").write_bytes(b"loader")
    (rt_src / "sysroot-armhf" / "lib").mkdir(parents=True)
    (rt_src / "sysroot-armhf" / "lib" / "ld-linux-armhf.so.3").write_bytes(b"loader")

    # armv7-only plug-in: ELF32 .so exporting VSTPluginMain + manifest uid.
    so7 = work / "so7"
    fake_elf(so7, 40, "VSTPluginMain")
    z7, sha7 = make_zip(work, "arm7only-1.0.0-armv7.zip", {
        "Arm7Only/arm7only.so": so7.read_bytes(),
        "Arm7Only/mpc-plugin.json": json.dumps({"uid": "5479466b", "so": "arm7only.so"}),
    })
    # Dual-arch plug-in: separate aarch64 and armv7 zips.
    so64 = work / "so64"
    fake_elf(so64, 183, "VSTPluginMain")
    z64, sha64 = make_zip(work, "dual-1.0.0-aarch64.zip", {
        "Dual/dual.so": so64.read_bytes(),
        "Dual/mpc-plugin.json": json.dumps({"uid": "54365736", "so": "dual.so"}),
    })
    z7b, sha7b = make_zip(work, "dual-1.0.0-armv7.zip", {
        "Dual/dual-arm32.so": so7.read_bytes(),
        "Dual/mpc-plugin.json": json.dumps({"uid": "54365736", "so": "dual-arm32.so"}),
    })
    # armv7 asset whose binary exports clap_entry: format mismatch.
    badso = work / "badso"
    fake_elf(badso, 40, "clap_entry")
    zbad, shabad = make_zip(work, "badfmt-1.0.0-armv7.zip", {
        "BadFmt/badfmt.so": badso.read_bytes(),
        "BadFmt/mpc-plugin.json": json.dumps({"uid": "11111111", "so": "badfmt.so"}),
    })
    # armv7-only v2 of arm7only, now dual-arch (update must stay armv7).
    z7v2, sha7v2 = make_zip(work, "arm7only-2.0.0-armv7.zip", {
        "Arm7Only/arm7only.so": so7.read_bytes(),
        "Arm7Only/mpc-plugin.json": json.dumps({"uid": "5479466b", "so": "arm7only.so"}),
    })
    z64v2, sha64v2 = make_zip(work, "arm7only-2.0.0-aarch64.zip", {
        "Arm7Only/arm7only.so": so64.read_bytes(),
        "Arm7Only/mpc-plugin.json": json.dumps({"uid": "5479466b", "so": "arm7only.so"}),
    })

    def plugin(pid, name, versions):
        return {"id": pid, "name": name, "kind": "instrument", "versions": versions}

    def ver(version, assets):
        return {"version": version, "channel": "stable", "assets": assets}

    catalog = {"plugins": [
        plugin("arm7only", "Arm7 Only", [
            ver("1.0.0", {"armv7": {"url": z7.as_uri(), "sha256": sha7, "size": 64}}),
        ]),
        plugin("dual", "Dual Arch", [
            ver("1.0.0", {
                "aarch64": {"url": z64.as_uri(), "sha256": sha64, "size": 64},
                "armv7": {"url": z7b.as_uri(), "sha256": sha7b, "size": 64},
            }),
        ]),
        plugin("badfmt", "Bad Format", [
            ver("1.0.0", {"armv7": {"url": zbad.as_uri(), "sha256": shabad, "size": 64}}),
        ]),
    ]}
    catalog_path = work / "catalog.json"
    catalog_path.write_text(json.dumps(catalog))
    uri = catalog_path.as_uri()

    r = run_cli(root, "--catalog", uri, "runtime", "--from", str(rt_src))
    check(r.returncode == 0, f"runtime install (rc={r.returncode}: {r.stderr.strip()})")
    rt = root / ".local" / "share" / "clap-arm64-bridge"
    check((rt / "bridge_armv7").exists(), "runtime carries bridge_armv7")
    check((rt / "sysroot-armhf" / "lib" / "ld-linux-armhf.so.3").exists(),
          "runtime carries the armhf sysroot")

    # armv7-only plug-in installs as armv7.
    r = run_cli(root, "--catalog", uri, "install", "arm7only")
    check(r.returncode == 0, f"install arm7only (rc={r.returncode}: {r.stderr.strip()})")
    reg = json.loads((rt / "installed.json").read_text())
    e = reg["plugins"].get("arm7only", {})
    check(e.get("arch") == "armv7", "registry arch == armv7")
    check(e.get("format") == "vst2", "registry format == vst2")
    check(e.get("uid") == "5479466b", "registry uid from the manifest")
    conf = Path(e.get("conf", ""))
    text = conf.read_text() if conf.exists() else ""
    check("arch = armv7" in text, "config arch key")
    check("qemu = qemu-arm" in text, "config qemu-arm")
    check("bridge_armv7" in text, "config bridge_armv7")
    check("sysroot-armhf" in text, "config sysroot-armhf")
    check(bool(e.get("clap")) and Path(e["clap"]).exists(), "wrapper .clap installed")

    # Dual-arch plug-in prefers aarch64.
    r = run_cli(root, "--catalog", uri, "install", "dual")
    check(r.returncode == 0, f"install dual (rc={r.returncode}: {r.stderr.strip()})")
    reg = json.loads((rt / "installed.json").read_text())
    e = reg["plugins"].get("dual", {})
    check(e.get("arch") == "aarch64", "dual-arch install prefers aarch64")
    text = Path(e.get("conf", "")).read_text()
    check("arch = aarch64" in text and "qemu = qemu-aarch64" in text,
          "dual config uses the aarch64 keys")

    # Format verification parses ELF32: an armv7 asset exporting
    # clap_entry is refused, not installed with a wrong identity.
    r = run_cli(root, "--catalog", uri, "install", "badfmt")
    check(r.returncode != 0, "armv7 clap_entry payload refused")
    check("format mismatch" in r.stderr, "refusal names the format mismatch")

    # Search shows the ARCH column; --arch armv7 filters.
    r = run_cli(root, "--catalog", uri, "search")
    check("ARCH" in header_of(r), "search header has an ARCH column")
    row7 = [l for l in r.stdout.splitlines() if l.startswith("arm7only")]
    rowd = [l for l in r.stdout.splitlines() if l.startswith("dual")]
    check(row7 and "armv7" in row7[0] and "both" not in row7[0],
          "armv7-only row shows armv7")
    check(rowd and "both" in rowd[0], "dual-arch row shows both")
    r = run_cli(root, "--catalog", uri, "available", "--arch", "armv7")
    check("arm7only" in r.stdout and "dual" in r.stdout and "badfmt" in r.stdout,
          "available --arch armv7 lists armv7 plug-ins")
    r = run_cli(root, "--catalog", uri, "available", "--arch", "aarch64")
    check("arm7only" not in r.stdout and "dual" in r.stdout,
          "available --arch aarch64 excludes armv7-only plug-ins")

    # Update keeps the installed arch: arm7only 2.0.0 ships both archs,
    # the installed armv7 build must not flip to aarch64. 1.0.0 stays in
    # the catalog (the refusal test below pins it).
    catalog["plugins"][0]["versions"] = [
        ver("1.0.0", {"armv7": {"url": z7.as_uri(), "sha256": sha7, "size": 64}}),
        ver("2.0.0", {
            "aarch64": {"url": z64v2.as_uri(), "sha256": sha64v2, "size": 64},
            "armv7": {"url": z7v2.as_uri(), "sha256": sha7v2, "size": 64},
        }),
    ]
    catalog_path.write_text(json.dumps(catalog))
    r = run_cli(root, "--catalog", uri, "--refresh", "update", "arm7only")
    check(r.returncode == 0, f"update arm7only (rc={r.returncode}: {r.stderr.strip()})")
    reg = json.loads((rt / "installed.json").read_text())
    e = reg["plugins"].get("arm7only", {})
    check(e.get("version") == "2.0.0", "update reached 2.0.0")
    check(e.get("arch") == "armv7", "update keeps the installed armv7 arch")
    text = Path(e.get("conf", "")).read_text()
    check("arch = armv7" in text and "qemu = qemu-arm" in text,
          "updated config still uses the armv7 keys")

    # Arch fallback on update: an installed aarch64 plug-in whose new
    # version is armv7-only switches arch with a visible note (the
    # identity, the uid, is unchanged).
    zf1, shaf1 = make_zip(work, "flip-1.0.0-aarch64.zip", {
        "Flip/flip.so": so64.read_bytes(),
        "Flip/mpc-plugin.json": json.dumps({"uid": "22222222", "so": "flip.so"}),
    })
    zf2, shaf2 = make_zip(work, "flip-2.0.0-armv7.zip", {
        "Flip/flip.so": so7.read_bytes(),
        "Flip/mpc-plugin.json": json.dumps({"uid": "22222222", "so": "flip.so"}),
    })
    catalog["plugins"].append(plugin("flip", "Flip", [
        ver("1.0.0", {"aarch64": {"url": zf1.as_uri(), "sha256": shaf1, "size": 64}}),
        ver("2.0.0", {"armv7": {"url": zf2.as_uri(), "sha256": shaf2, "size": 64}}),
    ]))
    catalog_path.write_text(json.dumps(catalog))
    r = run_cli(root, "--catalog", uri, "--refresh", "install", "flip", "--version", "1.0.0")
    check(r.returncode == 0, f"install flip 1.0.0 (rc={r.returncode}: {r.stderr.strip()})")
    r = run_cli(root, "--catalog", uri, "update", "flip")
    check(r.returncode == 0, f"update flip (rc={r.returncode}: {r.stderr.strip()})")
    check("no aarch64 build; using armv7" in r.stdout,
          "arch fallback is announced")
    reg = json.loads((rt / "installed.json").read_text())
    e = reg["plugins"].get("flip", {})
    check(e.get("version") == "2.0.0" and e.get("arch") == "armv7",
          "update fell back to the armv7 build")
    check(e.get("uid") == "22222222", "identity (uid) unchanged across the arch switch")

    # A runtime source without the armv7 pair fails armv7 installs with a
    # clear message instead of a broken front-end. CAB_RUNTIME_SRC pins
    # the source so the check is hermetic on any machine.
    root2 = root / "root2"
    rt_src2 = work / "rt-src2"
    rt_src2.mkdir()
    (rt_src2 / "bridge_aarch64").write_bytes(b"\x7fELF fake bridge")
    (rt_src2 / "clap-arm64-bridge.clap").write_bytes(b"\x7fELF fake front-end")
    (rt_src2 / "sysroot" / "lib").mkdir(parents=True)
    (rt_src2 / "sysroot" / "lib" / "ld-linux-aarch64.so.1").write_bytes(b"loader")
    r = run_cli(root2, "--catalog", uri, "runtime", "--from", str(rt_src2))
    check(r.returncode == 0, "aarch64-only runtime installs")
    r = run_cli(root2, "--catalog", uri, "install", "arm7only", "--version", "1.0.0",
                env={"CAB_RUNTIME_SRC": str(rt_src2)})
    check(r.returncode != 0, "armv7 install refused without the armv7 runtime")
    check("has no armv7 bridge" in r.stderr,
          "refusal names the missing armv7 bridge (not a version pick error)")

    # Half an armv7 pair in the source is refused.
    rt_src3 = work / "rt-src3"
    rt_src3.mkdir()
    (rt_src3 / "bridge_aarch64").write_bytes(b"\x7fELF fake bridge")
    (rt_src3 / "bridge_armv7").write_bytes(b"\x7fELF fake bridge")
    (rt_src3 / "clap-arm64-bridge.clap").write_bytes(b"\x7fELF fake front-end")
    (rt_src3 / "sysroot" / "lib").mkdir(parents=True)
    (rt_src3 / "sysroot" / "lib" / "ld-linux-aarch64.so.1").write_bytes(b"loader")
    r = run_cli(root / "root3", "--catalog", uri, "runtime", "--from", str(rt_src3))
    check(r.returncode != 0 and "incomplete armv7 runtime" in r.stderr,
          "half an armv7 pair refused")

    # A runtime refresh from a source without the armv7 pair drops a
    # previously installed pair (no mixed-revision runtime).
    r = run_cli(root, "--catalog", uri, "runtime", "--from", str(rt_src2))
    check(r.returncode == 0, f"refresh from aarch64-only source (rc={r.returncode})")
    check(not (rt / "bridge_armv7").exists() and not (rt / "sysroot-armhf").exists(),
          "stale armv7 pair dropped on refresh")
    check("no armv7 runtime" in r.stdout, "the drop is announced")

    # Unit level: elf_arch rejects a class/machine mismatch, and
    # pick_version(allow_armv7=False) skips armv7-only versions (the
    # Windows/macOS path).
    import importlib.util
    spec = importlib.util.spec_from_file_location("cab_manager", MANAGER)
    cm = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(cm)
    mismatch = work / "mismatch.so"
    data = bytearray(so64.read_bytes())  # ELF64...
    data[18:20] = (40).to_bytes(2, "little")  # ...with e_machine EM_ARM
    mismatch.write_bytes(bytes(data))
    check(cm.elf_arch(mismatch) is None, "elf_arch rejects ELF64 + EM_ARM")
    check(cm.elf_arch(so7) == "armv7" and cm.elf_arch(so64) == "aarch64",
          "elf_arch classifies both payload classes")
    flip = catalog["plugins"][-1]
    check(cm.pick_version(flip)["version"] == "2.0.0",
          "pick_version picks the armv7-only newest when allowed")
    check(cm.pick_version(flip, allow_armv7=False)["version"] == "1.0.0",
          "pick_version(allow_armv7=False) falls back to the aarch64 version")

    # Remove cleans up.
    r = run_cli(root, "--catalog", uri, "remove", "arm7only")
    check(r.returncode == 0, "remove runs")
    reg = json.loads((rt / "installed.json").read_text())
    check("arm7only" not in reg["plugins"], "registry entry removed")


if __name__ == "__main__":
    sys.exit(main())
