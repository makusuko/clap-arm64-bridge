#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
# clap-arm64-bridge -- run aarch64 VST2 and CLAP plug-ins on a foreign-arch host.
#
# cab-manager describe test: a fake qemu-aarch64 on PATH echoes canned
# --describe output (or exits/crashes/hangs on demand), so describe_payload
# parsing, exit classification, install-time VST2 validation, id matching,
# the name-equality drop and the CAB_DESCRIBE opt-out are tested without a
# real qemu or aarch64 payload. Installs into a temp root; nothing touches
# the real home directory. Run:
#   python3 tests/cab-manager-describe-test.py
import hashlib
import importlib.util
import json
import os
import shlex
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

# The manager as a module, for direct parser/validator unit checks.
_spec = importlib.util.spec_from_file_location("cab_manager", MANAGER)
cm = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(cm)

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


def make_case(work, canned, clap=True, clap_id="com.example.a", name="Test Plug",
              exit_code=0, stderr_text="", sleep=0, crash=False):
    """Fake runtime source, fake qemu echoing canned output (or failing as
    requested), release zip and catalog for one install case. Returns
    (root, catalog_uri, marker, rt_src). Each case gets its own payload
    dir, zip and catalog: reusing one payload dir would zip up the previous
    case's payload alongside the new one (harmless only while
    find_so/find_clap select by manifest name)."""
    _case_seq[0] += 1
    case_dir = work / f"case{_case_seq[0]}"
    root = Path(tempfile.mkdtemp(prefix="cab-describe-test-"))
    bin_dir = work / "bin"
    bin_dir.mkdir(exist_ok=True)
    marker = work / "qemu-ran"
    if marker.exists():
        marker.unlink()
    script = "#!/bin/sh\ntouch " + shlex.quote(str(marker)) + "\n"
    if crash:
        script += "kill -SEGV $$\n"
    if sleep:
        script += f"sleep {sleep}\n"
    if stderr_text:
        script += "echo " + shlex.quote(stderr_text) + " >&2\n"
    script += "cat <<'CABEOF'\n" + canned + "CABEOF\n"
    script += f"exit {exit_code}\n"
    fake = bin_dir / "qemu-aarch64"
    fake.write_text(script)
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
        asset_key = "clap"
    else:
        fake_aarch64_elf(payload_dir / "testplug.so", "VSTPluginMain")
        manifest["so"] = "testplug.so"
        manifest["folder"] = "TestPlug"
        asset_key = "aarch64"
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
    """Runtime + install; returns (proc, conf text). The install is
    expected to succeed."""
    r = run_cli(root, work, "--catalog", catalog_uri, "runtime", "--from", str(rt_src))
    check(r.returncode == 0, f"runtime install (rc={r.returncode})")
    r = run_cli(root, work, "--catalog", catalog_uri, "install", "testplug",
                extra_env=extra_env)
    check(r.returncode == 0, f"install (rc={r.returncode}: {r.stderr.strip()[:200]})")
    conf = root / ".clap" / "Test-Plug.clap.conf"
    return r, conf.read_text() if conf.exists() else ""


def install_fail(root, work, catalog_uri, rt_src, extra_env=None):
    """Runtime + install; the install is expected to fail. Returns the
    install proc."""
    r = run_cli(root, work, "--catalog", catalog_uri, "runtime", "--from", str(rt_src))
    check(r.returncode == 0, f"runtime install (rc={r.returncode})")
    return run_cli(root, work, "--catalog", catalog_uri, "install", "testplug",
                   extra_env=extra_env)


def framed(body):
    """Wrap record body lines in the --describe record framing."""
    return "--cab-describe-begin v1\n" + body + "--cab-describe-end\n"


VST2_META = ("format: vst2\nuid: 1234abcd\nname: CAB Test Gain\n"
             "vendor: test\nproduct: Test Gain\ndescription: Test Gain\n"
             "vendor_version: 1\neffect_version: 1\nvst_version: 2400\n"
             "category: 1\nflags: 00000010\nins: 2\nouts: 2\nparams: 1\n"
             "programs: 1\ndelay: 0\nchunk_bank: 0\nchunk_program: 0\n"
             "param_defaults: 0000803f\nmeta_version: 1\n")


def unit_tests():
    # Parser: marker-framed VST2 record with an escaped value.
    out = framed("format: vst2\nuid: 1234abcd\ndescription: A\\x23B\n")
    status, reason, fmt, records = cm._parse_describe_output(out, "vst2")
    check(status == "ok" and fmt == "vst2", f"parser: framed VST2 ok ({reason})")
    check(records[0]["uid"] == "1234abcd", "parser: uid key parsed")
    check(records[0]["description"] == "A#B", "parser: \\xHH value unescaped")

    # Parser: duplicate key rejected; "feature" may repeat.
    out = framed("format: clap\nid: a\nid: b\n")
    status, reason, _, _ = cm._parse_describe_output(out, "clap")
    check(status == "error" and "duplicate" in reason,
          "parser: duplicate key rejected")
    out = framed("format: clap\nid: a\nfeature: x\nfeature: y\n")
    status, _, _, records = cm._parse_describe_output(out, "clap")
    check(status == "ok" and records[0]["feature"] == ["x", "y"],
          "parser: feature repeats accumulate")

    # Parser: record separators split records.
    out = framed("format: clap\nid: a\n--cab-describe-record\nid: b\n")
    status, _, _, records = cm._parse_describe_output(out, "clap")
    check(status == "ok" and [r["id"] for r in records] == ["a", "b"],
          "parser: record separators split records")

    # Parser: malformed line, missing end marker, format mismatch.
    out = framed("format: clap\nno-colon-line\n")
    status, reason, _, _ = cm._parse_describe_output(out, "clap")
    check(status == "error" and "malformed" in reason,
          "parser: malformed line rejected")
    status, reason, _, _ = cm._parse_describe_output(
        "--cab-describe-begin v1\nformat: clap\nid: a\n", "clap")
    check(status == "error" and "unterminated" in reason,
          "parser: missing end marker rejected")
    out = framed("format: clap\nid: a\n")
    status, reason, _, _ = cm._parse_describe_output(out, "vst2")
    check(status == "error" and "entry symbols" in reason,
          "parser: format mismatch rejected")
    out = "--cab-describe-begin v1\nid: a\n--cab-describe-end\n"
    status, reason, _, _ = cm._parse_describe_output(out, "clap")
    check(status == "error" and "format: line" in reason,
          "parser: missing format line rejected")

    # Parser: legacy marker-less output, CLAP accepted raw, VST2 rejected.
    out = "id: com.example.a\ndescription: Raw text\n"
    status, _, fmt, records = cm._parse_describe_output(out, "clap")
    check(status == "ok" and fmt == "" and records[0]["description"] == "Raw text",
          "parser: legacy CLAP output accepted raw")
    out = "id: com.example.a\ndescription: A\\x23B\n"
    status, _, _, records = cm._parse_describe_output(out, "clap")
    check(records[0]["description"] == "A\\x23B",
          "parser: legacy backslashes not unescaped")
    status, reason, _, _ = cm._parse_describe_output(out, "vst2")
    check(status == "error" and "runtime too old" in reason,
          "parser: legacy VST2 output rejected")

    # Validator: uid, channel count, negative counts.
    check("uniqueId" in cm._validate_vst2_metadata({"uid": "00000000"}),
          "validator: uid 0 rejected")
    check("hexadecimal" in cm._validate_vst2_metadata({"uid": "xyz"}),
          "validator: non-hex uid rejected")
    check("8-channel" in cm._validate_vst2_metadata(
        {"uid": "1", "ins": "10", "outs": "2"}), "validator: channel limit")
    check("negative" in cm._validate_vst2_metadata({"uid": "1", "params": "-1"}),
          "validator: negative params rejected")
    check("negative" in cm._validate_vst2_metadata({"uid": "1", "programs": "-2"}),
          "validator: negative programs rejected")
    check(cm._validate_vst2_metadata(
        {"uid": "1234abcd", "ins": "2", "outs": "2",
         "params": "1", "programs": "1"}) == "",
        "validator: good record accepted")


def run(work):
    unit_tests()

    # 1. Multi-descriptor bundle: the record matching clap_id wins.
    canned = framed("format: clap\nid: com.example.a\nname: A\n"
                    "description: First plug\n--cab-describe-record\n"
                    "id: com.example.b\nname: B\ndescription: Second plug\n")
    root, uri, marker, rt = make_case(work, canned, clap_id="com.example.b")
    _, conf = install(root, work, uri, rt)
    check("description = Second plug" in conf, "id matching picks the clap_id record")
    check(marker.exists(), "fake qemu ran")

    # 2. The matching record is invalid ('#', escaped on the wire): no
    # description, never the other plug-in's.
    canned = framed("format: clap\nid: com.example.a\nname: A\n"
                    "description: First plug\n--cab-describe-record\n"
                    "id: com.example.b\nname: B\ndescription: Bad \\x23 text\n")
    root, uri, marker, rt = make_case(work, canned, clap_id="com.example.b")
    _, conf = install(root, work, uri, rt)
    check("description =" not in conf, "invalid matching record yields no description")
    check("First plug" not in conf, "no fallback to another plug-in's description")

    # 3. Description equal to the catalog name is dropped.
    canned = framed("format: clap\nid: com.example.a\nname: Test Plug\n"
                    "description: Test Plug\n")
    root, uri, marker, rt = make_case(work, canned, clap_id="com.example.a")
    _, conf = install(root, work, uri, rt)
    check("description =" not in conf, "name-equal description dropped")
    check("type = instrument" in conf, "kind key still written")

    # 4. CAB_DESCRIBE=0: the payload is never executed.
    canned = framed("format: clap\nid: com.example.a\ndescription: Own text\n")
    root, uri, marker, rt = make_case(work, canned, clap_id="com.example.a")
    _, conf = install(root, work, uri, rt, extra_env={"CAB_DESCRIBE": "0"})
    check(not marker.exists(), "CAB_DESCRIBE=0 skips the payload run")
    check("description =" not in conf, "opt-out leaves no description key")

    # 5. VST2 framed output with full metadata: description extracted,
    # metadata validated.
    root, uri, marker, rt = make_case(work, framed(VST2_META), clap=False)
    _, conf = install(root, work, uri, rt)
    check("description = Test Gain" in conf, "VST2 record used for the description")

    # 6. Over-long description is rejected.
    canned = framed("format: clap\nid: com.example.a\ndescription: "
                    + "x" * 300 + "\n")
    root, uri, marker, rt = make_case(work, canned, clap_id="com.example.a")
    _, conf = install(root, work, uri, rt)
    check("description =" not in conf, "over-long description rejected")

    # 7. Invisible formatting characters (bidi override, escaped on the
    # wire) are rejected.
    canned = framed("format: clap\nid: com.example.a\ndescription: A\\xe2\\x80\\xaeB\n")
    root, uri, marker, rt = make_case(work, canned, clap_id="com.example.a")
    _, conf = install(root, work, uri, rt)
    check("description =" not in conf, "bidi override rejected")

    # 8. Legacy marker-less CLAP output (older runtime) still installs.
    canned = "format: clap\nid: com.example.a\ndescription: Legacy text\n"
    root, uri, marker, rt = make_case(work, canned, clap_id="com.example.a")
    _, conf = install(root, work, uri, rt)
    check("description = Legacy text" in conf, "legacy CLAP output still accepted")

    # 9. VST2 with marker-less output: runtime too old, install fails.
    canned = "format: vst2\nuid: 1234abcd\ndescription: Test Gain\n"
    root, uri, marker, rt = make_case(work, canned, clap=False)
    r = install_fail(root, work, uri, rt)
    check(r.returncode != 0 and "runtime too old" in r.stderr,
          f"VST2 marker-less output fails the install ({r.stderr.strip()[:120]})")

    # 10. VST2 uid 00000000: install fails, no files left behind.
    canned = framed(VST2_META.replace("uid: 1234abcd", "uid: 00000000"))
    root, uri, marker, rt = make_case(work, canned, clap=False)
    r = install_fail(root, work, uri, rt)
    check(r.returncode != 0 and "uniqueId" in r.stderr,
          f"VST2 uid 0 fails the install ({r.stderr.strip()[:120]})")
    check(not (root / ".clap" / "testplug").exists()
          and not (root / ".clap" / ".testplug.new").exists()
          and not (root / ".clap" / "Test-Plug.clap.conf").exists(),
          "failed install leaves no files behind")

    # 11. VST2 over the channel limit: install fails.
    canned = framed(VST2_META.replace("ins: 2", "ins: 10"))
    root, uri, marker, rt = make_case(work, canned, clap=False)
    r = install_fail(root, work, uri, rt)
    check(r.returncode != 0 and "8-channel" in r.stderr,
          f"VST2 channel limit fails the install ({r.stderr.strip()[:120]})")

    # 12. Guest exit 1 with a stderr diagnostic, VST2: install fails with
    # the guest's stated reason.
    root, uri, marker, rt = make_case(
        work, framed(VST2_META), clap=False, exit_code=1,
        stderr_text="error while loading shared libraries: libasound.so.2")
    r = install_fail(root, work, uri, rt)
    check(r.returncode != 0 and "libasound.so.2" in r.stderr,
          f"VST2 guest failure states the reason ({r.stderr.strip()[:160]})")

    # 13. Same guest failure, CLAP: install continues without a description.
    root, uri, marker, rt = make_case(
        work, framed("format: clap\nid: com.example.a\ndescription: X\n"),
        exit_code=1, stderr_text="boom")
    r, conf = install(root, work, uri, rt)
    check("install continues" in r.stdout, "CLAP guest failure only warns")
    check("description =" not in conf, "CLAP guest failure leaves no description")

    # 14. Guest crash (signal): classified, VST2 install fails.
    root, uri, marker, rt = make_case(work, framed(VST2_META), clap=False,
                                      crash=True)
    r = install_fail(root, work, uri, rt)
    check(r.returncode != 0 and "crashed (signal 11)" in r.stderr,
          f"guest crash classified ({r.stderr.strip()[:120]})")

    # 15. Guest hang: timeout is an error, not a skip (short timeout via
    # CAB_DESCRIBE_TIMEOUT).
    root, uri, marker, rt = make_case(work, framed(VST2_META), clap=False,
                                      sleep=5)
    r = install_fail(root, work, uri, rt,
                     extra_env={"CAB_DESCRIBE_TIMEOUT": "2"})
    check(r.returncode != 0 and "timed out" in r.stderr,
          f"guest timeout fails the install ({r.stderr.strip()[:120]})")


if __name__ == "__main__":
    work = Path(tempfile.mkdtemp(prefix="cab-describe-work-"))
    try:
        run(work)
    finally:
        import shutil
        shutil.rmtree(work, ignore_errors=True)
    print("RESULT: " + ("ALL PASS" if not failures else f"{failures} FAILURES"))
    sys.exit(1 if failures else 0)
