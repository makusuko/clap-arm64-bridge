#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
# clap-arm64-bridge -- run aarch64 VST2 plug-ins on a foreign-arch host.
#
# cab-manager macOS layout test: renders the "mac" platform layout and
# exercises the mac branches of install_runtime / stage_frontend with a
# forced-mac Paths object (the host runs Linux, so the real Paths would
# be posix). Nothing touches the real home directory -- everything
# happens under a temp root. Run: python3 tests/cab-manager-mac-test.py
import contextlib
import io
import os
import shutil
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
import cab_manager as cm  # noqa: E402

failures = 0


def check(ok, msg):
    global failures
    print(("PASS " if ok else "FAIL ") + msg)
    if not ok:
        failures += 1


def main():
    root = Path(tempfile.mkdtemp(prefix="cab-mac-test-"))
    try:
        run(root)
    finally:
        shutil.rmtree(root, ignore_errors=True)
    print("RESULT: " + ("ALL PASS" if not failures else f"{failures} FAILURES"))
    return 1 if failures else 0


def run(root):
    # Layout rendering (pure paths, foreign platform on this host).
    lay = cm.platform_layout("mac", env={"HOME": "/Users/test"})
    check(str(lay["clap_dir"]) == "/Users/test/Library/Audio/Plug-Ins/CLAP",
          "mac clap_dir is ~/Library/Audio/Plug-Ins/CLAP")
    check(str(lay["runtime_dir"]) == "/Users/test/Library/Application Support/"
          "ClapARMBridge/runtime", "mac runtime_dir under Application Support")
    check(str(lay["lock_file"]).endswith("ClapARMBridge/.cab-manager.lock"),
          "mac lock file inside the data dir")

    # Fake DMG-payload runtime source.
    src = root / "payload" / "runtime"
    bundle = src / "clap-arm64-bridge.clap" / "Contents" / "MacOS"
    bundle.mkdir(parents=True)
    (src / "vmlinuz").write_bytes(b"kernel")
    (src / "initramfs.cpio.gz").write_bytes(b"initramfs")
    (bundle / "clap-arm64-bridge").write_bytes(b"macho")
    (bundle.parent / "Info.plist").write_text("plist")

    # Paths forced to mac under a test root (the host is Linux).
    p = cm.Paths(root=str(root / "home"))
    lay = cm.platform_layout("mac", root=str(root / "home"))
    p.platform, p.is_mac, p.is_windows = "mac", True, False
    for k in ("clap_dir", "data_dir", "runtime_dir", "plugins_dir",
              "registry_file", "cache_dir", "lock_file"):
        setattr(p, k, Path(lay[k]))

    cm.install_runtime(p, src)
    check((p.runtime_dir / "vmlinuz").exists(), "mac runtime: vmlinuz installed")
    check((p.runtime_dir / "clap-arm64-bridge.clap" / "Contents" / "MacOS"
           / "clap-arm64-bridge").exists(), "mac runtime: bundle template installed")

    reg = {"plugins": {}}
    plugin = {"id": "testplug", "name": "Test Plug"}
    so_dest = p.plugins_dir / "testplug" / "testplug.so"
    so_dest.parent.mkdir(parents=True)
    so_dest.write_bytes(b"so")
    clap_dest, conf, ops = cm.stage_frontend(p, reg, plugin, {"version": "1.0"},
                                             so_dest, "54365736")
    for staged, dest, bk in ops:
        cm.swap_staged(staged, dest, bk)
    check(clap_dest.is_dir(), "mac wrapper is a bundle directory")
    check(clap_dest.parent == p.clap_dir, "mac wrapper lands in the CLAP folder")
    check((clap_dest / "Contents" / "MacOS" / "clap-arm64-bridge").exists(),
          "mac wrapper bundle binary copied")
    check(conf == Path(str(clap_dest) + ".conf"), "mac config file next to the bundle")
    text = conf.read_text()
    check(f"runtime = {p.runtime_dir}" in text, "mac config file carries runtime")
    check("uid = 54365736" in text, "mac config file carries the uid")
    check("qemu = qemu-aarch64" not in text, "mac config file leaves qemu-user keys empty")

    # ensure_runtime must see the provisioned runtime as complete: with
    # CAB_RUNTIME_SRC pinned to the same source, the marker hash matches
    # and it returns without copying anything (a missing component would
    # fail or provision from a source).
    os.environ["CAB_RUNTIME_SRC"] = str(src)
    try:
        before = sorted(x.name for x in p.runtime_dir.iterdir())
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            cm.ensure_runtime(p)
        out = buf.getvalue()
        after = sorted(x.name for x in p.runtime_dir.iterdir())
    finally:
        del os.environ["CAB_RUNTIME_SRC"]
    check(before == after, "mac ensure_runtime accepts the provisioned runtime (no copy)")
    check("runtime update" not in out and "first use" not in out,
          "mac ensure_runtime does not flag the fresh runtime as stale")


if __name__ == "__main__":
    sys.exit(main())
