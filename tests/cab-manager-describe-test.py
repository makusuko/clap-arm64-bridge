#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
# clap-arm64-bridge -- run aarch64 VST2 and CLAP plug-ins on a foreign-arch host.
#
# cab-manager describe test: a fake qemu-aarch64 on PATH echoes canned
# --describe output, so describe_payload parsing, validation, id matching,
# the name-equality drop and the CAB_DESCRIBE opt-out are tested without a
# real qemu or aarch64 payload. Installs into a temp root; nothing touches
# the real home directory. Run:
#   python3 tests/cab-manager-describe-test.py
import hashlib
import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MANAGER = ROOT / "tools" / "cab_manager.py"

_spec = importlib.util.spec_from_file_location(
    "cab_clap_test", ROOT / "tests" / "cab-manager-clap-test.py")
_clap_test = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_clap_test)  # __main__ guard keeps it inert
fake_aarch64_elf = _clap_test.fake_aarch64_elf

failures = 0


def check(ok, msg):
    global failures
    print(("PASS " if ok else "FAIL ") + msg)
    if not ok:
        failures += 1


def run_cli(root, work, *args, extra_env=None):
    env = os.environ.copy()
    env["PATH"] = str(work / "bin") + os.pathsep + env.get("PATH", "")
    if extra_env:
        env.update(extra_env)
    cmd = [sys.executable, str(MANAGER), "--root", str(root)] + list(args)
    # 3.6-compatible kwargs (no capture_output/text): the manager must run
    # on EL8's python 3.6, and this test verifies that.
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          universal_newlines=True, env=env)


_case_seq = [0]


def make_case(work, canned, clap=True, clap_id="com.example.a", name="Test Plug"):
    """Fake runtime source, fake qemu echoing canned output, release zip
    and catalog for one install case. Returns (root, catalog_uri, marker).
    Each case gets its own payload dir, zip and catalog: reusing one
    payload dir would zip up the previous case's payload alongside the
    new one (harmless only while find_so/find_clap select by manifest
    name)."""
    _case_seq[0] += 1
    case_dir = work / f"case{_case_seq[0]}"
    root = Path(tempfile.mkdtemp(prefix="cab-describe-test-"))
    bin_dir = work / "bin"
    bin_dir.mkdir(exist_ok=True)
    marker = work / "qemu-ran"
    if marker.exists():
        marker.unlink()
    fake = bin_dir / "qemu-aarch64"
    fake.write_text("#!/bin/sh\ntouch \"" + str(marker) + "\"\ncat <<'CABEOF'\n"
                    + canned + "CABEOF\n")
    fake.chmod(0o755)

    rt_src = work / "rt-src"
    rt_src.mkdir(exist_ok=True)
    (rt_src / "bridge_aarch64").write_bytes(b"\x7fELF fake bridge")
    (rt_src / "clap-arm64-bridge.clap").write_bytes(b"\x7fELF fake front-end")
    (rt_src / "sysroot").mkdir(exist_ok=True)

    payload_dir = case_dir / "ziproot" / "TestPlug"
    payload_dir.mkdir(parents=True, exist_ok=True)
    manifest = {"clap_id": clap_id} if clap else {"uid": "1234abcd"}
    if clap:
        fake_aarch64_elf(payload_dir / "testplug.clap", "clap_entry")
        manifest["clap"] = "testplug.clap"
        asset_key, payload_name = "clap", "testplug.clap"
    else:
        fake_aarch64_elf(payload_dir / "testplug.so", "VSTPluginMain")
        manifest["so"] = "testplug.so"
        manifest["folder"] = "TestPlug"
        asset_key, payload_name = "aarch64", "testplug.so"
    (payload_dir / "mpc-plugin.json").write_text(json.dumps(manifest))
    zip_path = case_dir / "testplug.zip"
    with zipfile.ZipFile(zip_path, "w") as z:
        for f in sorted(payload_dir.rglob("*")):
            if f.is_file():
                z.write(f, f.relative_to(payload_dir.parent))
    sha = hashlib.sha256(zip_path.read_bytes()).hexdigest()
    version = {"version": "1.0.0", "channel": "stable",
               "assets": {asset_key: {"url": zip_path.as_uri(), "sha256": sha, "size": 64}}}
    if clap:
        version["clap_id"] = clap_id
    catalog = {"plugins": [{"id": "testplug", "name": name, "kind": "instrument",
                            "versions": [version]}]}
    catalog_path = case_dir / "catalog.json"
    catalog_path.write_text(json.dumps(catalog))
    return root, catalog_path.as_uri(), marker, rt_src


def install(root, work, catalog_uri, rt_src, extra_env=None):
    r = run_cli(root, work, "--catalog", catalog_uri, "runtime", "--from", str(rt_src))
    check(r.returncode == 0, f"runtime install (rc={r.returncode})")
    r = run_cli(root, work, "--catalog", catalog_uri, "install", "testplug",
                extra_env=extra_env)
    check(r.returncode == 0, f"install (rc={r.returncode}: {r.stderr.strip()[:200]})")
    conf = root / ".clap" / "Test-Plug.clap.conf"
    return conf.read_text() if conf.exists() else ""


def main():
    work = Path(tempfile.mkdtemp(prefix="cab-describe-work-"))
    try:
        run(work)
    finally:
        import shutil
        shutil.rmtree(work, ignore_errors=True)
    print("RESULT: " + ("ALL PASS" if not failures else f"{failures} FAILURES"))
    return 1 if failures else 0


def run(work):
    # 1. Multi-descriptor bundle: the record matching clap_id wins.
    canned = ("format: clap\n"
              "id: com.example.a\nname: A\ndescription: First plug\n"
              "id: com.example.b\nname: B\ndescription: Second plug\n")
    root, uri, marker, rt = make_case(work, canned, clap_id="com.example.b")
    conf = install(root, work, uri, rt)
    check("description = Second plug" in conf, "id matching picks the clap_id record")
    check(marker.exists(), "fake qemu ran")

    # 2. The matching record is invalid ('#'): no description, never the
    # other plug-in's.
    canned = ("format: clap\n"
              "id: com.example.a\nname: A\ndescription: First plug\n"
              "id: com.example.b\nname: B\ndescription: Bad # text\n")
    root, uri, marker, rt = make_case(work, canned, clap_id="com.example.b")
    conf = install(root, work, uri, rt)
    check("description =" not in conf, "invalid matching record yields no description")
    check("First plug" not in conf, "no fallback to another plug-in's description")

    # 3. Description equal to the catalog name is dropped.
    canned = ("format: clap\nid: com.example.a\nname: Test Plug\n"
              "description: Test Plug\n")
    root, uri, marker, rt = make_case(work, canned, clap_id="com.example.a")
    conf = install(root, work, uri, rt)
    check("description =" not in conf, "name-equal description dropped")
    check("type = instrument" in conf, "kind key still written")

    # 4. CAB_DESCRIBE=0: the payload is never executed.
    canned = "format: clap\nid: com.example.a\ndescription: Own text\n"
    root, uri, marker, rt = make_case(work, canned, clap_id="com.example.a")
    conf = install(root, work, uri, rt, extra_env={"CAB_DESCRIBE": "0"})
    check(not marker.exists(), "CAB_DESCRIBE=0 skips the payload run")
    check("description =" not in conf, "opt-out leaves no description key")

    # 5. VST2 output (no id: lines): the empty-id record is used.
    canned = ("format: vst2\nuid: 1234abcd\nname: CAB Test Gain\n"
              "description: Test Gain\n")
    root, uri, marker, rt = make_case(work, canned, clap=False)
    conf = install(root, work, uri, rt)
    check("description = Test Gain" in conf, "VST2 record used for the description")

    # 6. Over-long description is rejected.
    canned = ("format: clap\nid: com.example.a\ndescription: "
              + "x" * 300 + "\n")
    root, uri, marker, rt = make_case(work, canned, clap_id="com.example.a")
    conf = install(root, work, uri, rt)
    check("description =" not in conf, "over-long description rejected")

    # 7. Invisible formatting characters (bidi override) are rejected.
    canned = ("format: clap\nid: com.example.a\ndescription: A‮B\n")
    root, uri, marker, rt = make_case(work, canned, clap_id="com.example.a")
    conf = install(root, work, uri, rt)
    check("description =" not in conf, "bidi override rejected")


if __name__ == "__main__":
    sys.exit(main())
