#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
r"""cab-manager -- one command for the Open MPC catalog on the host.

Browse the Open MPC catalog and install its aarch64 plug-ins into ~/.clap
as clap-arm64-bridge front-ends, yabridgectl-style:

    cab-manager search 606        # browse the catalog
    cab-manager info tr-6w6       # versions and aarch64 availability
    cab-manager runtime           # one-time: install bridge + sysroot + front-end
    cab-manager install tr-6w6    # download + install into ~/.clap
    cab-manager update            # bring everything to the latest version
    cab-manager list              # what is installed (and what has updates)
    cab-manager remove tr-6w6

The installed host plug-in's CLAP id carries the plug-in's real VST2 uid
(from the aarch64 build's manifest), so the host plug-in keeps the MPC
plug-in's identity and projects transfer.

Paths (overridable with --root for testing):
    Linux:   ~/.clap/                                 the DAW's CLAP folder
             ~/.local/share/clap-arm64-bridge/       runtime, plug-in folders, registry
             ~/.cache/clap-arm64-bridge/             catalog + zip cache
             ~/.cab-manager.lock                     per-root lock
    Windows: %LOCALAPPDATA%\Programs\Common\CLAP\     the DAW's CLAP folder (.clap + .conf)
             %LOCALAPPDATA%\ClapARMBridge\           runtime\, plugins\<id>\, installed.json,
                                                     .cab-manager.lock, cache\
"""

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unicodedata
import urllib.request
import zipfile
from contextlib import contextmanager
from datetime import datetime, timezone
from pathlib import Path, PurePosixPath, PureWindowsPath

CATALOG_URL = "https://open-mpc.github.io/catalog.json"
CACHE_TTL = 6 * 3600
EM_AARCH64 = 183


def fail(msg):
    raise SystemExit(f"cab-manager: error: {msg}")


def info(msg):
    print(msg)


# ---------------------------------------------------------------- paths

def platform_layout(platform, root=None, env=None):
    """Compute cab-manager's per-user directory layout for `platform`
    ("posix", "nt" or "mac"; mac is detected from sys.platform).

    Returns a dict of *pure* paths (PurePosixPath / PureWindowsPath) so the
    layout of a foreign platform renders with that platform's own separators
    even when computed on this host (used to test the "nt"/"mac" branches on
    Linux); Paths() converts them to concrete host paths for actual I/O.
    `root` (--root) relocates the layout under a test root on every
    platform. `env` defaults to os.environ.

    posix:  ~/.clap, ~/.local/share/clap-arm64-bridge (runtime files, plugins/,
            installed.json), ~/.cache/clap-arm64-bridge, ~/.cab-manager.lock
    nt:     %LOCALAPPDATA%\\Programs\\Common\\CLAP (the .clap wrappers + .conf
            config files), and everything else under %LOCALAPPDATA%\\ClapARMBridge:
            runtime\\, plugins\\<id>\\, installed.json, .cab-manager.lock, cache\\
            (LOCALAPPDATA falls back to ~/AppData/Local when unset).
    mac:    ~/Library/Audio/Plug-Ins/CLAP (the .clap wrapper bundles + .conf
            config files), everything else under
            ~/Library/Application Support/ClapARMBridge (runtime/, plugins/,
            installed.json, cache/, .cab-manager.lock).
    """
    env = os.environ if env is None else env
    if root:
        home = Path(root).resolve()
        if platform == "mac":
            data = home / "Library" / "Application Support" / "ClapARMBridge"
            return {
                "clap_dir": home / "Library" / "Audio" / "Plug-Ins" / "CLAP",
                "data_dir": data,
                "runtime_dir": data / "runtime",
                "plugins_dir": data / "plugins",
                "registry_file": data / "installed.json",
                "cache_dir": data / "cache",
                "lock_file": data / ".cab-manager.lock",
            }
        data = home / ".local" / "share" / "clap-arm64-bridge"
        # On nt the front-end finds qemu/vmlinuz/initramfs in the runtime
        # dir next to the plugins dir, so runtime and plugins must be
        # siblings under --root too (the plain layout keeps
        # runtime_dir == data_dir on posix).
        runtime_dir = data / "runtime" if platform == "nt" else data
        return {
            "clap_dir": home / ".clap",
            "data_dir": data,
            "runtime_dir": runtime_dir,
            "plugins_dir": data / "plugins",
            "registry_file": data / "installed.json",
            "cache_dir": home / ".cache" / "clap-arm64-bridge",
            "lock_file": home / ".cab-manager.lock",
        }
    if platform == "nt":
        home = PureWindowsPath(env.get("USERPROFILE") or str(Path.home()))
        local = env.get("LOCALAPPDATA")
        base = PureWindowsPath(local) if local else home / "AppData" / "Local"
        data = base / "ClapARMBridge"
        return {
            "clap_dir": base / "Programs" / "Common" / "CLAP",
            "data_dir": data,
            "runtime_dir": data / "runtime",
            "plugins_dir": data / "plugins",
            "registry_file": data / "installed.json",
            "cache_dir": data / "cache",
            "lock_file": data / ".cab-manager.lock",
        }
    if platform == "mac":
        home = PurePosixPath(env.get("HOME") or str(Path.home()))
        data = home / "Library" / "Application Support" / "ClapARMBridge"
        return {
            "clap_dir": home / "Library" / "Audio" / "Plug-Ins" / "CLAP",
            "data_dir": data,
            "runtime_dir": data / "runtime",
            "plugins_dir": data / "plugins",
            "registry_file": data / "installed.json",
            "cache_dir": data / "cache",
            "lock_file": data / ".cab-manager.lock",
        }
    home = PurePosixPath(str(Path.home()))
    xdg_data = env.get("XDG_DATA_HOME")
    data = (PurePosixPath(xdg_data) if xdg_data
            else home / ".local" / "share") / "clap-arm64-bridge"
    xdg_cache = env.get("XDG_CACHE_HOME")
    cache = (PurePosixPath(xdg_cache) if xdg_cache
             else home / ".cache") / "clap-arm64-bridge"
    return {
        "clap_dir": home / ".clap",
        "data_dir": data,
        "runtime_dir": data,
        "plugins_dir": data / "plugins",
        "registry_file": data / "installed.json",
        "cache_dir": cache,
        "lock_file": home / ".cab-manager.lock",
    }


class Paths:
    def __init__(self, root=None):
        if os.name == "nt":
            self.platform = "nt"
        elif sys.platform == "darwin":
            self.platform = "mac"
        else:
            self.platform = "posix"
        self.is_windows = self.platform == "nt"
        self.is_mac = self.platform == "mac"
        layout = platform_layout(self.platform, root)
        # Concrete host paths for I/O (platform_layout returns pure paths so
        # foreign layouts render with their own separators).
        self.clap_dir = Path(layout["clap_dir"])
        self.data_dir = Path(layout["data_dir"])
        self.runtime_dir = Path(layout["runtime_dir"])
        self.plugins_dir = Path(layout["plugins_dir"])
        self.registry_file = Path(layout["registry_file"])
        self.cache_dir = Path(layout["cache_dir"])
        self.lock_file = Path(layout["lock_file"])

    def load_registry(self):
        if self.registry_file.exists():
            return json.loads(self.registry_file.read_text())
        return {"plugins": {}}

    def save_registry(self, reg):
        self.registry_file.parent.mkdir(parents=True, exist_ok=True)
        tmp = self.registry_file.with_suffix(".tmp")
        tmp.write_text(json.dumps(reg, indent=2) + "\n", encoding="utf-8")
        os.replace(tmp, self.registry_file)


def lexists(p):
    return os.path.lexists(str(p))


def remove_path(p):
    """Remove a file, symlink or directory tree."""
    if p.is_dir() and not p.is_symlink():
        shutil.rmtree(p)
    else:
        p.unlink()


def rename_with_retry(src, dest):
    """Rename src to dest, retrying briefly when the error looks like a
    locked file: on Windows a DAW keeps a loaded .clap memory-mapped and
    renaming a mapped file fails with PermissionError (or a sharing
    violation) until the host releases it. Retries for up to ~2 s, then
    fails with an actionable message. Nothing is ever deleted: a mapped
    file is left exactly where it is. POSIX renames mapped files freely,
    so the retry is Windows-only; elsewhere the error is raised as-is."""
    deadline = time.monotonic() + 2.0
    while True:
        try:
            src.rename(dest)
            return
        except OSError as e:
            retryable = os.name == "nt" and (
                isinstance(e, PermissionError)
                or getattr(e, "winerror", None) in (5, 32, 33))
            if not retryable:
                raise
            if time.monotonic() >= deadline:
                fail(f"cannot replace {dest} ({e}); if a DAW has this plug-in "
                     "loaded, close the DAW and re-run the command")
            time.sleep(0.1)


def swap_staged(staged, dest, backup):
    """Rename staged into dest, moving any previous dest to backup first.
    Returns (dest, backup_or_None); the backup is None when dest did not
    exist. On failure the previous dest is put back. Both renames go
    through rename_with_retry so a DAW holding a mapped .clap on Windows
    does not break the swap."""
    existed = lexists(dest)
    if existed:
        if lexists(backup):
            remove_path(backup)
        rename_with_retry(dest, backup)
    try:
        rename_with_retry(staged, dest)
    except BaseException:
        if existed and not lexists(dest) and lexists(backup):
            backup.rename(dest)
        raise
    return (dest, backup if existed else None)


def rollback(committed):
    """Undo a list of swap_staged results, newest first: remove what was
    put in place and rename the previous file back."""
    for dest, bk in reversed(committed):
        if lexists(dest):
            remove_path(dest)
        if bk is not None and lexists(bk):
            bk.rename(dest)


def drop_backups(committed):
    for dest, bk in committed:
        if bk is not None and lexists(bk):
            remove_path(bk)


@contextmanager
def root_lock(paths):
    """Exclusive per-root lock held across a whole modifying command: the
    registry read-modify-write and the filesystem changes must not race a
    concurrent cab-manager process (lost updates). Read-only commands
    (list, search, available, info, path) do not take it. Never nest:
    the lock is not re-entrant across separate open file descriptions.
    Unix uses fcntl.flock; Windows uses msvcrt.locking on byte 0 of the
    lock file (msvcrt/fcntl are imported only inside their own branch --
    neither module exists on the other platform)."""
    paths.lock_file.parent.mkdir(parents=True, exist_ok=True)
    if os.name == "nt":
        import msvcrt
        # O_CREAT without O_TRUNC: opens the existing lock file or creates
        # it, never truncating a file another process may hold locked.
        fd = os.open(str(paths.lock_file), os.O_RDWR | os.O_CREAT, 0o666)
        with os.fdopen(fd, "r+b") as f:
            while True:
                f.seek(0)  # locking is relative to the current position
                try:
                    msvcrt.locking(f.fileno(), msvcrt.LK_LOCK, 1)
                    break
                except OSError:
                    # LK_LOCK gives up after ~10 s; keep waiting so the
                    # semantics match flock (block until acquired).
                    time.sleep(0.5)
            # Locking past EOF is permitted; create byte 0 only now that
            # the lock is held -- reading a byte another process has
            # locked fails before the lock is acquired.
            f.seek(0)
            if f.read(1) == b"":
                f.write(b"\0")
                f.flush()
            try:
                yield
            finally:
                f.seek(0)
                msvcrt.locking(f.fileno(), msvcrt.LK_UNLCK, 1)
    else:
        import fcntl
        with open(paths.lock_file, "a") as f:
            fcntl.flock(f, fcntl.LOCK_EX)
            try:
                yield
            finally:
                fcntl.flock(f, fcntl.LOCK_UN)


# ---------------------------------------------------------------- catalog

SAFE_COMPONENT = re.compile(r"[A-Za-z0-9._-]+")


def check_component(value, what):
    """Catalog ids and version strings become file and directory names
    (plug-in folders, zip cache names, staging dirs). Reject anything
    that is not a single safe path component -- no separators, no
    absolute paths, no dot components -- before any download or
    filesystem mutation can use it."""
    if (not isinstance(value, str) or not SAFE_COMPONENT.fullmatch(value)
            or value.startswith(".")):
        fail(f"unsafe {what} in catalog: {value!r}")


def validate_catalog(catalog):
    """Choke point: every catalog-supplied path component is validated
    when the catalog is loaded, so no later code can be fed a
    traversing id or version string."""
    for p in catalog.get("plugins", []):
        check_component(p.get("id", ""), "plug-in id")
        for v in p.get("versions", []):
            check_component(v.get("version", ""), "version string")
            clap_id = v.get("clap_id")
            if clap_id is not None and (not isinstance(clap_id, str) or not clap_id
                                         or len(clap_id) > 255
                                         or any(ord(c) < 32 for c in clap_id) or "#" in clap_id):
                fail(f"unsafe clap_id in catalog: {clap_id!r}")
            for dep in v.get("depends", []):
                d = dep if isinstance(dep, str) else dep.get("id", "")
                if d:
                    check_component(d, "dependency id")
                if isinstance(dep, dict):
                    pick = dep.get("pick", {}).get("aarch64")
                    if pick:
                        check_component(pick, "dependency version")
            for c in v.get("conflicts", []):
                c = c if isinstance(c, str) else c.get("id", "")
                if c:
                    check_component(c, "conflict id")
    return catalog


def load_catalog(paths, url, refresh=False):
    paths.cache_dir.mkdir(parents=True, exist_ok=True)
    # Cache per URL: a different --catalog must not read another URL's cache.
    cache = paths.cache_dir / f"catalog-{hashlib.sha1(url.encode()).hexdigest()[:12]}.json"
    if not refresh and cache.exists() and time.time() - cache.stat().st_mtime < CACHE_TTL:
        try:
            return validate_catalog(json.loads(cache.read_text()))
        except (OSError, json.JSONDecodeError):
            pass  # corrupt cache: refetch
    info(f"fetching {url} ...")
    with urllib.request.urlopen(url) as r:
        data = r.read()
    # Parse and validate before caching: never cache garbage, and no
    # catalog-supplied id reaches the filesystem unvalidated.
    catalog = validate_catalog(json.loads(data))
    # Unique temp name: read-only commands fetch without the root lock, so
    # concurrent processes must not share one .tmp path.
    tmp = cache.with_name(f"{cache.name}.{os.getpid()}.tmp")
    tmp.write_bytes(data)
    os.replace(tmp, cache)
    return catalog


def find_plugin(catalog, query):
    plugins = catalog.get("plugins", [])
    for p in plugins:
        if p.get("id") == query:
            return p
    q = query.lower()
    matches = [p for p in plugins if q in p.get("name", "").lower()]
    if len(matches) == 1:
        return matches[0]
    if not matches:
        fail(f"no plug-in matching '{query}' (try: cab-manager search {query})")
    fail(f"'{query}' is ambiguous: " + ", ".join(p["id"] for p in matches[:8]))


def version_key(v):
    return tuple(int(x) for x in re.findall(r"\d+", v)) or (0,)


def aarch64_asset(version):
    return version.get("assets", {}).get("aarch64")


def clap_asset(version):
    """The aarch64 CLAP payload asset (a .clap inside a zip), alternative
    to the VST2 .so asset. When a version ships both, the VST2 one is
    installed (existing behavior); CLAP-only versions install as CLAP."""
    return version.get("assets", {}).get("clap")


def pick_version(plugin, want=None, beta=False):
    versions = [v for v in plugin.get("versions", []) if not v.get("yanked")]
    if want:
        versions = [v for v in versions if v.get("version") == want]
    else:
        channel = "beta" if beta else "stable"
        versions = [v for v in versions if v.get("channel", "stable") == channel]
    versions = [v for v in versions if aarch64_asset(v) or clap_asset(v)]
    if not versions:
        return None
    return max(versions, key=lambda v: version_key(v.get("version", "0")))


# ---------------------------------------------------------------- download / zip

def download(url, dest, sha256=None):
    """Download to a .part file, verify, then atomically rename into place:
    an interrupted transfer never leaves a partial file at the cache path."""
    dest.parent.mkdir(parents=True, exist_ok=True)
    part = dest.with_name(dest.name + ".part")
    h = hashlib.sha256()
    try:
        with urllib.request.urlopen(url) as r, open(part, "wb") as f:
            while True:
                chunk = r.read(1 << 20)
                if not chunk:
                    break
                f.write(chunk)
                h.update(chunk)
        if sha256 and h.hexdigest() != sha256:
            fail(f"sha256 mismatch for {url} (got {h.hexdigest()})")
        os.replace(part, dest)
    except Exception:
        try:
            part.unlink()
        except OSError:
            pass
        raise
    return dest


def verify_cached(path, sha256):
    """True when the cached file exists and matches the expected sha256
    (or no hash is known)."""
    if not path.exists():
        return False
    if not sha256:
        return True
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest() == sha256


def extract_zip(zip_path, dest):
    with zipfile.ZipFile(zip_path) as z:
        for m in z.infolist():
            p = Path(m.filename)
            if p.is_absolute() or ".." in p.parts:
                fail(f"unsafe path in zip: {m.filename}")
        z.extractall(dest)


def is_aarch64_elf(path):
    try:
        with open(path, "rb") as f:
            head = f.read(20)
    except OSError:
        return False
    return (len(head) >= 20 and head[:4] == b"\x7fELF"
            and int.from_bytes(head[18:20], "little") == EM_AARCH64)


def read_manifest(extract_dir):
    for p in sorted(extract_dir.rglob("mpc-plugin.json")):
        try:
            return json.loads(p.read_text())
        except (OSError, json.JSONDecodeError):
            continue
    return {}


def find_so(extract_dir, manifest):
    """Locate the aarch64 .so inside the extracted release zip. The manifest's
    folder/so fields say where it lives; fall back to scanning for an aarch64
    ELF so older package layouts still work."""
    folder, so = manifest.get("folder", ""), manifest.get("so", "")
    roots = [d for d in sorted(extract_dir.iterdir()) if d.is_dir()] or [extract_dir]
    for root in roots:
        if folder and so:
            cands = [root / folder / so]
            fdir = root / folder
            if fdir.is_dir():
                cands.extend(sorted(fdir.glob(f"*/{so}")))
            for cand in cands:
                if cand.exists() and is_aarch64_elf(cand):
                    return cand
        if so:
            for cand in sorted(root.rglob(so)):
                if is_aarch64_elf(cand):
                    return cand
    for cand in sorted(extract_dir.rglob("*.so")):
        if is_aarch64_elf(cand):
            return cand
    fail("no aarch64 .so found in the package")


def find_clap(extract_dir, manifest):
    """Locate the aarch64 .clap inside the extracted release zip: the
    manifest's clap field first, then any aarch64 ELF *.clap."""
    named = manifest.get("clap", "")
    cands = sorted(extract_dir.rglob(named)) if named else []
    cands += sorted(extract_dir.rglob("*.clap"))
    for cand in cands:
        if cand.is_file() and is_aarch64_elf(cand):
            return cand
    fail("no aarch64 .clap found in the package")


def payload_format(path):
    """Detect a payload's format from its ELF dynamic symbol table:
    'clap' when clap_entry is exported, 'vst2' when VSTPluginMain is,
    None when neither is found or the file cannot be parsed. Pure
    stdlib ELF64-LSB parsing (aarch64 payloads are always 64-bit LE);
    works on every host without running the binary, so a catalog that
    labels a payload with the wrong asset key is caught at install
    time instead of producing a front-end with the wrong identity."""
    try:
        data = path.read_bytes()
        if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
            return None
        u16 = lambda o: int.from_bytes(data[o:o + 2], "little")
        u32 = lambda o: int.from_bytes(data[o:o + 4], "little")
        u64 = lambda o: int.from_bytes(data[o:o + 8], "little")
        shoff, shentsize, shnum = u64(0x28), u16(0x3A), u16(0x3C)
        if not shoff or not shentsize or shoff + shentsize * shnum > len(data):
            return None
        names = set()
        for i in range(shnum):
            sh = shoff + i * shentsize
            if sh + 64 > len(data):
                return None
            sh_type, sh_offset, sh_size = u32(sh + 4), u64(sh + 24), u64(sh + 32)
            sh_link, sh_entsize = u32(sh + 40), u64(sh + 56)
            if sh_type != 11 or not sh_entsize:  # SHT_DYNSYM
                continue
            str_sh = shoff + sh_link * shentsize
            if str_sh + 64 > len(data):
                return None
            str_off, str_size = u64(str_sh + 24), u64(str_sh + 32)
            if sh_offset + sh_size > len(data) or str_off + str_size > len(data):
                return None
            for off in range(sh_offset, sh_offset + sh_size, sh_entsize):
                if off + 24 > len(data):
                    break
                name_off = u32(off)
                if name_off >= str_size:
                    continue
                end = data.index(b"\0", str_off + name_off, str_off + str_size)
                names.add(data[str_off + name_off:end])
        if b"clap_entry" in names:
            return "clap"
        if b"VSTPluginMain" in names:
            return "vst2"
        return None
    except (OSError, ValueError, IndexError):
        return None


def _describe_opt_out():
    """CAB_DESCRIBE parsing: '0/no/false/off' (any case) skips the
    install-time payload run. Under root it also skips unless explicitly
    enabled ('1/yes/true/on'), because the payload would run as root."""
    v = os.environ.get("CAB_DESCRIBE", "")
    if v.strip().lower() in ("0", "no", "false", "off"):
        return True
    if hasattr(os, "geteuid") and os.geteuid() == 0:
        return v.strip().lower() not in ("1", "yes", "true", "on")
    return False


def _valid_description(val):
    """True when val may reach a config file line: length cap, no '#'
    (loadConfig truncates lines at '#'), printable (no control chars, DEL,
    C1) and no invisible/formatting characters (bidi overrides, zero-width,
    line/paragraph separators) that could spoof the DAW display."""
    if not val or len(val) > 255 or "#" in val:
        return False
    for c in val:
        o = ord(c)
        if o < 32 or 0x7f <= o <= 0x9f:
            return False
        if o >= 0xa0 and unicodedata.category(c) in ("Cf", "Zl", "Zp", "Co", "Cs"):
            return False
    return True


def describe_payload(paths, payload):
    """The payload's own descriptions, via bridge_aarch64 --describe under
    qemu-user: a list of (id, raw description) pairs, one per descriptor
    the guest prints (VST2 prints one record with an empty id); invalid
    values are kept raw so the caller can tell 'empty' from "another
    plug-in's". Linux only ([] on Windows/macOS, when qemu-user or the
    runtime is missing, the run fails, or CAB_DESCRIBE opts out; the skip
    reason is reported with info()). NOTE the trust change: install
    executes the payload briefly (dlopen constructors, entry point) as
    the user, like loading it in a DAW; opt out with CAB_DESCRIBE=0.
    The run is hardened: stdin closed, minimal environment, cwd the
    payload's folder, own session (killed as a group on timeout),
    utf-8 decoding with replacement. Python 3.6 compatible (no
    capture_output/text kwargs)."""
    if paths.is_windows or paths.is_mac:
        return []
    if _describe_opt_out():
        info("describe: skipped (CAB_DESCRIBE opt-out or root)")
        return []
    qemu = shutil.which("qemu-aarch64")
    bridge = paths.runtime_dir / "bridge_aarch64"
    sysroot = paths.runtime_dir / "sysroot"
    if not qemu or not bridge.exists() or not sysroot.exists():
        info("describe: skipped (qemu-aarch64 or runtime missing)")
        return []
    env = {"PATH": os.environ.get("PATH", "")}
    try:
        proc = subprocess.Popen(
            [qemu, "-L", str(sysroot), str(bridge), "--describe", str(payload)],
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL, cwd=str(payload.parent), env=env,
            universal_newlines=True, encoding="utf-8", errors="replace",
            start_new_session=True)
    except OSError as e:
        info(f"describe: cannot run qemu-user: {e}")
        return []
    try:
        out, _ = proc.communicate(timeout=60)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(proc.pid, 9)
        except OSError:
            pass
        proc.communicate()
        info("describe: timed out after 60 s")
        return []
    if proc.returncode != 0:
        info(f"describe: guest exited with status {proc.returncode}")
        return []
    records = []
    cur_id = ""
    for line in out.splitlines():
        if line.startswith("id:"):
            cur_id = line[len("id:"):].strip()
        elif line.startswith("description:"):
            records.append((cur_id, line[len("description:"):].strip()))
    return records


# ---------------------------------------------------------------- runtime

def default_runtime_src(platform=None):
    """Locate the runtime source dir. `platform` is the Paths platform
    ("nt"/"posix"/"mac"); defaults to the host platform."""
    if platform is None:
        if os.name == "nt":
            platform = "nt"
        elif sys.platform == "darwin":
            platform = "mac"
        else:
            platform = "posix"
    env = os.environ.get("CAB_RUNTIME_SRC")
    if env:
        return Path(env)
    if platform == "nt" or platform == "mac":
        # Windows/macOS runtime: a 'runtime' folder next to the cab-manager
        # script/zipapp holding qemu-system-aarch64(.exe), vmlinuz,
        # initramfs.cpio.gz and the CLAP front-end (-bundle on mac).
        # Marker file proving the folder is a runtime dir:
        marker = "qemu-system-aarch64.exe" if platform == "nt" else "vmlinuz"
        for base in (Path(sys.argv[0]).resolve().parent,
                     Path(__file__).resolve().parent):
            cand = base / "runtime"
            if (cand / marker).exists():
                return cand
        return None
    # Packaged install: runtime lives in a fixed system location.
    system = Path("/usr/lib/clap-arm64-bridge")
    if (system / "bridge_aarch64").exists():
        return system
    # Prefix/tarball install: <prefix>/bin/cab-manager with the runtime in
    # <prefix>/lib/clap-arm64-bridge (sys.argv[0] is the zipapp's full path).
    prefix = Path(sys.argv[0]).resolve().parent.parent / "lib" / "clap-arm64-bridge"
    if (prefix / "bridge_aarch64").exists():
        return prefix
    # Zipapp sitting in a project build dir: <build>/cab-manager with
    # aarch64/, aarch64-sysroot/ and x86_64/ next to it.
    argv0_dir = Path(sys.argv[0]).resolve().parent
    if (argv0_dir / "aarch64" / "bridge_aarch64").exists():
        return argv0_dir
    # Running as a plain script inside the project: <project>/tools/cab_manager.py
    script = Path(__file__).resolve()
    cand = script.parent.parent / "build"
    if (cand / "aarch64" / "bridge_aarch64").exists():
        return cand
    return None


def install_runtime(paths, src):
    """Copy the runtime components from src into the runtime dir, then
    refresh installed front-ends (protocol changes invalidate them).
    Every component is validated and staged before anything is swapped:
    a source missing a component leaves the previous complete runtime
    untouched, and a failure mid-swap rolls back to it."""
    paths.runtime_dir.mkdir(parents=True, exist_ok=True)
    if paths.is_windows:
        # Windows runtime: qemu-system + kernel + initramfs + the CLAP
        # front-end, flat in the source dir. Everything in the source dir
        # is copied -- a Windows qemu build needs its DLLs next to the
        # .exe -- but the four core files must be present.
        names = ("qemu-system-aarch64.exe", "vmlinuz",
                 "initramfs.cpio.gz", "clap-arm64-bridge.clap")
        for n in names:
            if not (src / n).exists():
                fail(f"{src / n} not found in {src}")
        items = [(s, paths.runtime_dir / s.name)
                 for s in sorted(src.iterdir()) if s.is_file()]
    elif paths.is_mac:
        # macOS runtime: kernel + initramfs + the front-end bundle
        # template, flat in the source dir (the DMG payload's runtime/
        # folder). qemu-system-aarch64 is optional: the install script
        # copies it from Homebrew when present, and the front-end falls
        # back to PATH otherwise.
        names = ("vmlinuz", "initramfs.cpio.gz")
        for n in names:
            if not (src / n).exists():
                fail(f"{src / n} not found in {src}")
        # The bundle is a directory: existence of the dir alone would let
        # an empty bundle replace a working runtime.
        bundle_exe = (src / "clap-arm64-bridge.clap" / "Contents" / "MacOS" /
                      "clap-arm64-bridge")
        if not bundle_exe.is_file():
            fail(f"{bundle_exe} not found in {src}")
        items = [(s, paths.runtime_dir / s.name) for s in sorted(src.iterdir())]
    # Two posix source layouts: a project build dir (aarch64/,
    # aarch64-sysroot/, x86_64/) and a packaged install (flat: bridge_aarch64,
    # sysroot/, clap-arm64-bridge.clap).
    elif (src / "aarch64" / "bridge_aarch64").exists():
        items = [
            (src / "aarch64" / "bridge_aarch64", paths.runtime_dir / "bridge_aarch64"),
            (src / "aarch64-sysroot", paths.runtime_dir / "sysroot"),
            (src / "x86_64" / "clap-arm64-bridge.clap", paths.runtime_dir / "clap-arm64-bridge.clap"),
        ]
    else:
        items = [
            (src / "bridge_aarch64", paths.runtime_dir / "bridge_aarch64"),
            (src / "sysroot", paths.runtime_dir / "sysroot"),
            (src / "clap-arm64-bridge.clap", paths.runtime_dir / "clap-arm64-bridge.clap"),
        ]
    # Validate all sources before touching the installed runtime: a
    # partial source must not leave a mixed, protocol-incompatible set.
    for s, d in items:
        if not s.exists():
            fail(f"{s} not found in {src}")
    reg = paths.load_registry()
    stage = Path(tempfile.mkdtemp(prefix=".runtime-new-", dir=str(paths.runtime_dir)))
    backup = Path(tempfile.mkdtemp(prefix=".runtime-old-", dir=str(paths.runtime_dir)))
    ops = [(stage / d.name, d, backup / d.name) for s, d in items]
    committed = []
    try:
        # Stage every component; the installed runtime is untouched so far.
        for s, d in items:
            t = stage / d.name
            if s.is_dir():
                # symlinks=True: the exported sysroot's bin/ holds absolute
                # symlinks into the build container; keep links as links and
                # skip bin/ (the runtime only needs lib/). Other directories
                # (the macOS .clap bundle) are copied whole.
                ignore = (shutil.ignore_patterns("bin")
                          if d.name == "sysroot" else None)
                shutil.copytree(s, t, symlinks=True, ignore=ignore)
            else:
                shutil.copy2(s, t)
        # Stage the refreshed front-ends next to their destinations (same
        # filesystem, so the commit is a rename, never a truncate of a
        # possibly mapped .clap).
        for e in reg.get("plugins", {}).values():
            clap = e.get("clap")
            if not clap:
                continue
            clap = Path(clap)
            if not clap.exists():
                continue
            tmp = clap.with_name(clap.name + ".new")
            # Register the op before copying so a failed copy still gets
            # cleaned up by the finally below.
            ops.append((tmp, clap, clap.with_name(clap.name + ".old")))
            if paths.is_mac:
                shutil.copytree(stage / "clap-arm64-bridge.clap", tmp)
            else:
                shutil.copy2(stage / "clap-arm64-bridge.clap", tmp)
        # Commit: swap the whole set in, keeping the previous one as
        # backup until every piece is in place.
        try:
            for staged, dest, bk in ops[:len(items)]:
                committed.append(swap_staged(staged, dest, bk))
                info(f"installed {dest}")
            for staged, dest, bk in ops[len(items):]:
                committed.append(swap_staged(staged, dest, bk))
                info(f"refreshed {dest}")
        except BaseException:
            rollback(committed)
            raise
    finally:
        shutil.rmtree(stage, ignore_errors=True)
        shutil.rmtree(backup, ignore_errors=True)
        # Staged files left behind by a failed commit.
        for staged, dest, bk in ops:
            if lexists(staged):
                remove_path(staged)
    drop_backups(committed)
    info("runtime ready")


def cmd_runtime(paths, args):
    src = Path(args.runtime_src).resolve() if args.runtime_src else default_runtime_src(paths.platform)
    if not src:
        fail("runtime source not found; pass --from <dir> with the bridge, "
             "sysroot and front-end (project build dir or packaged "
             "/usr/lib/clap-arm64-bridge)")
    with root_lock(paths):
        install_runtime(paths, src)


def ensure_runtime(paths):
    """Provision the per-user runtime automatically on first use, from the
    packaged location (/usr/lib/clap-arm64-bridge), a prefix/tarball
    install, or a project build dir."""
    if paths.is_windows:
        have = all((paths.runtime_dir / n).exists() for n in
                   ("qemu-system-aarch64.exe", "vmlinuz",
                    "initramfs.cpio.gz", "clap-arm64-bridge.clap"))
    elif paths.is_mac:
        have = all(p.exists() for p in (
            paths.runtime_dir / "vmlinuz",
            paths.runtime_dir / "initramfs.cpio.gz",
            paths.runtime_dir / "clap-arm64-bridge.clap" / "Contents" / "MacOS" / "clap-arm64-bridge"))
    else:
        have = all(p.exists() for p in (paths.runtime_dir / "bridge_aarch64",
                                        paths.runtime_dir / "sysroot" / "lib" / "ld-linux-aarch64.so.1",
                                        paths.runtime_dir / "clap-arm64-bridge.clap"))
    if have:
        return
    src = default_runtime_src(paths.platform)
    if not src:
        fail("bridge runtime not found; install the clap-arm64-bridge package "
             "(RPM/DEB/tarball, Windows zip, macOS DMG) or run: "
             "cab-manager runtime --from <dir>")
    info(f"first use: installing the bridge runtime from {src} into {paths.runtime_dir}")
    install_runtime(paths, src)


# ---------------------------------------------------------------- install

def safe_name(name):
    s = re.sub(r"[^A-Za-z0-9._-]+", "-", name).strip("-.")
    return s or "plugin"


def select_version(selected, pid, ver_str, requested_by):
    """Record the version this run uses for a plug-in id. A repeat
    requirement for an id already selected must name the same version,
    otherwise the dependency set would be inconsistent (A needs B v1
    while C needs B v2). Returns False when the id was already selected
    with this same version (nothing more to do)."""
    if pid in selected:
        old_ver, old_by = selected[pid]
        if old_ver != ver_str:
            fail(f"dependency version conflict: {pid} {old_ver} (required by "
                 f"{old_by}) conflicts with {ver_str} (required by {requested_by})")
        return False
    selected[pid] = (ver_str, requested_by)
    return True


def stage_frontend(paths, reg, plugin, version, so_dest, uid, clap_id="",
                   description="", kind=""):
    """Stage the CLAP front-end copy and its config file as .new files
    next to their destinations, without touching the installed files; the
    caller commits them together with the payload folder. The CLAP id
    carries the plug-in's real VST2 uid (VST2 payloads) or its own CLAP
    id verbatim (CLAP payloads), so the host plug-in keeps the MPC
    plug-in's identity. description is the guest's own description
    (bridge_aarch64 --describe at install time) and kind the catalog
    kind; both feed the front-end's description marker. Returns
    (clap_dest, conf, ops)."""
    ensure_runtime(paths)
    paths.clap_dir.mkdir(parents=True, exist_ok=True)
    entry = reg["plugins"].get(plugin["id"], {})
    name = safe_name(plugin.get("name") or plugin["id"])
    clap_dest = paths.clap_dir / f"{name}.clap"
    if entry.get("clap"):
        clap_dest = Path(entry["clap"])  # keep the same file name on updates
    elif clap_dest.exists():
        clap_dest = paths.clap_dir / f"{name}-{plugin['id']}.clap"
    conf = Path(str(clap_dest) + ".conf")
    fe_stage = clap_dest.with_name(clap_dest.name + ".new")
    conf_stage = conf.with_name(conf.name + ".new")
    try:
        # Copy to a sibling temp file and rename at commit time: a DAW may
        # have the destination .clap mapped; truncating a mapped shared
        # object can crash it (SIGBUS). On macOS the wrapper is a bundle
        # directory, copied the same way.
        fe_src = paths.runtime_dir / "clap-arm64-bridge.clap"
        if paths.is_mac:
            shutil.copytree(fe_src, fe_stage)
        else:
            shutil.copy2(fe_src, fe_stage)
        lines = [
            f"# clap-arm64-bridge config for {plugin.get('name', plugin['id'])} {version.get('version', '')}",
            f"plugin = {so_dest}",
        ]
        if paths.is_windows or paths.is_mac:
            # The system-VM front-ends build their qemu launch command
            # from the runtime dir; the qemu-user bridge/sysroot paths are
            # meaningless there, so those keys are written empty.
            lines += [
                "bridge = ",
                "sysroot = ",
                "qemu = ",
                f"runtime = {paths.runtime_dir}",
            ]
        else:
            lines += [
                f"bridge = {paths.runtime_dir / 'bridge_aarch64'}",
                f"sysroot = {paths.runtime_dir / 'sysroot'}",
                "qemu = qemu-aarch64",
            ]
        if uid:
            lines.append(f"uid = {uid}")
        if clap_id:
            lines.append(f"clap_id = {clap_id}")
        lines.append(f"id = {plugin['id']}")
        lines.append(f"name = {plugin.get('name', plugin['id'])}")
        if kind:
            lines.append(f"type = {kind}")
        if description:
            # Validated by describe_payload: printable, no '#', <= 255 chars.
            lines.append(f"description = {description}")
        conf_stage.write_text("\n".join(lines) + "\n", encoding="utf-8")
    except BaseException:
        for p in (fe_stage, conf_stage):
            if lexists(p):
                remove_path(p)
        raise
    ops = [
        (fe_stage, clap_dest, clap_dest.with_name(clap_dest.name + ".old")),
        (conf_stage, conf, conf.with_name(conf.name + ".old")),
    ]
    return clap_dest, conf, ops


def install_one(paths, catalog, plugin_id, args, reg, selected, want_version=None,
                requested_by="the command line"):
    plugin = find_plugin(catalog, plugin_id)
    pid = plugin["id"]
    if plugin.get("kind") not in ("instrument", "effect"):
        fail(f"{pid} is a '{plugin.get('kind')}' -- MPC OS addins are not VST2 "
             "plug-ins and cannot run on the host")
    # want_version is this call's only version selector: a parent's
    # --version must not propagate to dependencies.
    version = pick_version(plugin, want_version, args.beta)
    if not version:
        fail(f"{pid}: no aarch64 build"
             + (f" for version {want_version}" if want_version else ""))
    ver_str = version.get("version", "?")
    # One version per plug-in id per run: a repeat request must name the
    # same version, otherwise the dependency set would be inconsistent.
    if not select_version(selected, pid, ver_str, requested_by):
        return

    # dependencies first, conflicts never; entries are either id strings or
    # {"id": ..., "pick": {"aarch64": "x.y.z"}} objects. An installed
    # dependency is kept unless pick names a different version.
    for dep in version.get("depends", []):
        d = dep if isinstance(dep, str) else dep.get("id", "")
        if not d:
            continue
        pick = dep.get("pick", {}).get("aarch64") if isinstance(dep, dict) else None
        installed = reg["plugins"].get(d)
        if installed and (not pick or installed.get("version") == pick):
            # Kept as installed; still record the version this run relies
            # on so a later conflicting requirement is rejected.
            select_version(selected, d, installed.get("version", "?"), pid)
            continue
        info(f"{pid}: installing dependency {d}" + (f" {pick}" if pick else ""))
        install_one(paths, catalog, d, args, reg, selected, want_version=pick,
                    requested_by=pid)
    for conflict in version.get("conflicts", []):
        c = conflict if isinstance(conflict, str) else conflict.get("id", "")
        if c and c in reg["plugins"]:
            fail(f"{pid} conflicts with installed {c}")

    existing = reg["plugins"].get(pid)
    if existing and existing.get("version") == ver_str and not args.force:
        info(f"{pid} {ver_str} already installed")
        return

    asset = aarch64_asset(version)
    clap = clap_asset(version)
    if existing:
        # An update must not silently change the payload format: the
        # front-end id derives from it (uid vs clap_id), so a flip
        # would make the DAW see a different plug-in and break existing
        # projects. Stay on the installed format; refuse when the new
        # version offers only the other one.
        want = existing.get("format") or ("clap" if existing.get("clap_id") else "vst2")
        if want == "clap":
            if not clap:
                fail(f"{pid}: the update has no CLAP payload; switching formats "
                     "would change the plug-in's CLAP id and break existing projects")
            asset = None
        else:
            if not asset:
                fail(f"{pid}: the update has no VST2 payload; switching formats "
                     "would change the plug-in's CLAP id and break existing projects")
            clap = None
    else:
        clap = None if asset else clap  # fresh installs prefer VST2
    payload_kind = "clap" if clap else "aarch64"
    asset = clap or asset
    info(f"installing {plugin.get('name', pid)} {ver_str} "
         f"({payload_kind}, {asset.get('size', 0) // 1024} KiB)")
    zip_path = paths.cache_dir / "zips" / f"{pid}-{ver_str}-{payload_kind}.zip"
    if args.force or not verify_cached(zip_path, asset.get("sha256")):
        download(asset["url"], zip_path, asset.get("sha256"))
    dest_dir = paths.plugins_dir / pid
    staging = paths.plugins_dir / f".{pid}.new"
    backup = paths.plugins_dir / f".{pid}.old"
    with tempfile.TemporaryDirectory() as td:
        extract_zip(zip_path, Path(td))
        manifest = read_manifest(Path(td))
        uid = ""
        clap_id = ""
        if clap:
            payload = find_clap(Path(td), manifest)
            # The config file's clap_id must be the plug-in's own CLAP id: the
            # release manifest first, the catalog version as fallback.
            clap_id = str(manifest.get("clap_id") or version.get("clap_id") or "")
            if (not clap_id or len(clap_id) > 255
                    or any(ord(c) < 32 for c in clap_id) or "#" in clap_id):
                fail(f"{pid}: no valid clap_id in the release manifest; "
                     "host/MPC plug-in identity would not match")
        else:
            payload = find_so(Path(td), manifest)
            # The config file's uid must be the plug-in's real VST2 uniqueId (hex):
            # the release manifest first, the catalog manifest as fallback.
            uid = str(manifest.get("uid") or version.get("manifest", {}).get("uid") or "")
            if not re.fullmatch(r"[0-9a-fA-F]{1,8}", uid):
                fail(f"{pid}: no valid VST2 uid in the release manifest; "
                     "host/MPC plug-in identity would not match")
        # Verify the payload really is the format the catalog asset
        # claims (the identity in the config file derives from it).
        fmt = payload_format(payload)
        want_fmt = "clap" if clap else "vst2"
        if fmt and fmt != want_fmt:
            fail(f"{pid}: payload format mismatch: the catalog asset says "
                 f"{want_fmt} but {payload.name} exports {fmt} entry symbols")
        if not fmt:
            info(f"{pid}: warning: could not verify the payload format of {payload.name}")
        # Keep the whole plug-in folder: engines find their data next to
        # the payload file.
        payload_dest = dest_dir / payload.parent.name / payload.name
        for d in (staging, backup):
            if lexists(d):
                remove_path(d)
        # Stage the payload, the front-end copy and the config file, then
        # commit all of them plus the registry entry as one transaction:
        # on any failure the previous install is restored whole, and a
        # failed first install removes every file that was created.
        ops = [(staging, dest_dir, backup)]
        committed = []
        try:
            shutil.copytree(payload.parent, staging / payload.parent.name)
            # The guest's own description for the config file (the front-end
            # descriptor is static, so it cannot query the guest live).
            # cmd_install/cmd_update already ensured the runtime.
            records = describe_payload(paths, payload)
            description = ""
            if records:
                ids = [i for i, _ in records]
                if clap_id and clap_id in ids:
                    # A matching descriptor exists: use only its record,
                    # validated; an invalid one means no description, never
                    # another plug-in's.
                    raw = [v for i, v in records if i == clap_id][0]
                    description = raw if _valid_description(raw) else ""
                elif not clap_id or clap_id not in ids:
                    # No id match (VST2's empty id, or a catalog clap_id the
                    # guest does not print): first valid record; the bridge
                    # hosts the bundle's first descriptor anyway.
                    description = next((v for _, v in records
                                        if _valid_description(v)), "")
            if (description
                    and description.casefold() == (plugin.get("name") or "").casefold()):
                # The product string often just repeats the name; the kind
                # fallback carries more information.
                description = ""
            clap_dest, conf, fe_ops = stage_frontend(paths, reg, plugin, version,
                                                     payload_dest, uid, clap_id,
                                                     description, plugin.get("kind", ""))
            ops.extend(fe_ops)
            for staged, dest, bk in ops:
                committed.append(swap_staged(staged, dest, bk))
            reg["plugins"][pid] = {
                "name": plugin.get("name", pid),
                "version": ver_str,
                "uid": uid,
                "clap_id": clap_id,
                "format": "clap" if clap else "vst2",
                "source": getattr(args, "catalog", CATALOG_URL),
                "clap": str(clap_dest),
                "conf": str(conf),
                "plugin_dir": str(dest_dir),
                "so": str(payload_dest),
                "installed": datetime.now(timezone.utc).isoformat(timespec="seconds"),
            }
            paths.save_registry(reg)
        except BaseException:
            rollback(committed)
            raise
        finally:
            # Staged files left behind by a failed commit.
            for staged, dest, bk in ops:
                if lexists(staged):
                    remove_path(staged)
    drop_backups(committed)
    identity = clap_id or f"dev.clap-arm64-bridge.{uid or pid}"
    info(f"installed {clap_dest} (id {identity})")
    info("rescan your DAW's plug-in list to pick it up")


def cmd_install(paths, catalog, args):
    with root_lock(paths):
        ensure_runtime(paths)
        reg = paths.load_registry()
        selected = {}
        for pid in args.plugins:
            install_one(paths, catalog, pid, args, reg, selected,
                        want_version=args.version)


def cmd_update(paths, catalog, args):
    with root_lock(paths):
        reg = paths.load_registry()
        ids = args.plugins or sorted(reg["plugins"])
        if not ids:
            info("nothing installed")
            return
        ensure_runtime(paths)
        selected = {}
        for pid in ids:
            if pid not in reg["plugins"]:
                info(f"{pid}: not installed")
                continue
            plugin = find_plugin(catalog, pid)
            version = pick_version(plugin, None, args.beta)
            if not version:
                info(f"{pid}: no aarch64 build available")
                continue
            cur = reg["plugins"][pid].get("version")
            new = version.get("version")
            if cur == new and not args.force:
                info(f"{pid} {cur} is up to date")
                continue
            info(f"{pid}: {cur} -> {new}")
            install_one(paths, catalog, pid, args, reg, selected,
                        want_version=new, requested_by="update")


def cmd_remove(paths, args):
    with root_lock(paths):
        reg = paths.load_registry()
        for pid in args.plugins:
            entry = reg["plugins"].pop(pid, None)
            if not entry:
                info(f"{pid}: not installed")
                continue
            for key in ("clap", "conf"):
                raw = entry.get(key)
                if raw:
                    p = Path(raw)
                    if p.exists():
                        p.unlink()
                        info(f"removed {p}")
            raw = entry.get("plugin_dir")
            if raw:
                d = Path(raw)
                if d.exists():
                    shutil.rmtree(d)
                    info(f"removed {d}")
        paths.save_registry(reg)


# ---------------------------------------------------------------- browsing

def plugin_has_arch(plugin, arch):
    """True when any non-yanked version ships an asset for arch. A CLAP
    payload asset counts as aarch64 too."""
    return any(not v.get("yanked") and (arch in (v.get("assets") or {})
               or (arch == "aarch64" and "clap" in (v.get("assets") or {})))
               for v in plugin.get("versions", []))


def arch_label(plugin, latest):
    """AARCH64 column value: yes / beta / no (<other archs present>)."""
    if latest:
        return "yes"
    if pick_version(plugin, beta=True):
        return "beta"
    archs = set()
    for v in plugin.get("versions", []):
        if not v.get("yanked"):
            archs.update((v.get("assets") or {}).keys())
    archs.discard("aarch64")
    archs.discard("clap")
    return "no" + (f" ({','.join(sorted(archs))})" if archs else "")


def cmd_search(paths, catalog, args):
    q = (getattr(args, "query", "") or "").lower()
    arch = getattr(args, "arch", "all")
    rows = []
    for p in catalog.get("plugins", []):
        if arch != "all" and not plugin_has_arch(p, arch):
            continue
        if args.kind and p.get("kind") != args.kind:
            continue
        if args.tag and args.tag not in p.get("tags", []):
            continue
        hay = " ".join([p.get("id", ""), p.get("name", ""), p.get("author", ""),
                        p.get("summary", ""), " ".join(p.get("tags", []))]).lower()
        if q and q not in hay:
            continue
        latest = pick_version(p)
        rows.append((p, latest))
    rows.sort(key=lambda r: (-(r[0].get("downloads", 0)), r[0].get("name", "")))
    if not rows:
        info("no matches")
        return
    print(f"{'ID':<28} {'NAME':<32} {'KIND':<10} {'VERSION':<10} {'AARCH64':<12} LICENSE")
    shown = rows if args.limit <= 0 else rows[:args.limit]
    for p, latest in shown:
        # Version shown: newest stable aarch64, else newest beta aarch64.
        shown_ver = latest or pick_version(p, beta=True)
        ver = shown_ver.get("version", "-") if shown_ver else "-"
        print(f"{p['id']:<28} {p.get('name', '')[:32]:<32} {p.get('kind', ''):<10} "
              f"{ver:<10} {arch_label(p, latest):<12} {p.get('license', '')}")
    if len(rows) > len(shown):
        info(f"... {len(rows) - len(shown)} more (raise --limit)")


def cmd_info(paths, catalog, args):
    p = find_plugin(catalog, args.plugin)
    print(f"{p.get('name')} ({p['id']})")
    print(f"  author:      {p.get('author')}")
    print(f"  kind:        {p.get('kind')}   license: {p.get('license')}")
    print(f"  repo:        {p.get('repo')}")
    print(f"  summary:     {p.get('summary')}")
    print(f"  downloads:   {p.get('downloads')}")
    print("  versions:")
    print(f"    {'VERSION':<10} {'AARCH64':<8} {'MAX_GLIBC':<10} FLAGS")
    for v in sorted(p.get("versions", []), key=lambda v: version_key(v.get("version", "0")), reverse=True):
        a = aarch64_asset(v)
        c = clap_asset(v)
        payload = "both" if a and c else "vst2" if a else "clap" if c else "-"
        flags = []
        if v.get("yanked"):
            flags.append("YANKED")
        if v.get("channel") == "beta":
            flags.append("beta")
        print(f"    {v.get('version'):<10} {payload:<8} "
              f"{v.get('max_glibc', '?'):<10} {' '.join(flags)}")


def source_label(entry, pid, catalog, offline):
    """Where an installed plug-in came from: the Open MPC catalog, a local
    file/other catalog URL, or unknown (legacy entries without a recorded
    source are inferred from catalog membership)."""
    src = entry.get("source", "")
    if src == CATALOG_URL:
        return "openmpc"
    if src:
        if src.startswith("file://"):
            return "local file"
        return src.split("://")[-1].split("/")[0] if "://" in src else "local"
    if catalog and not offline:
        try:
            find_plugin(catalog, pid)
            return "openmpc"
        except SystemExit:
            pass
    return "?"


def cmd_list(paths, catalog, args):
    reg = paths.load_registry()
    managed = {str(Path(e.get("clap", ""))) for e in reg["plugins"].values()}
    lines = []
    for pid, e in sorted(reg["plugins"].items()):
        # Identity key: the VST2 uid, or the plug-in's own CLAP id.
        ident = e.get("uid") or e.get("clap_id") or "-"
        fmt = e.get("format") or ("clap" if e.get("clap_id") else "vst2")
        line = f"{pid:<28} {e.get('name', '')[:32]:<32} {e.get('version', '?'):<10} {fmt:<5} {ident:<24}"
        line += f"{source_label(e, pid, catalog, args.offline)}"
        if catalog and not args.offline:
            try:
                latest = pick_version(find_plugin(catalog, pid))
                if latest and latest.get("version") != e.get("version"):
                    line += f"  -> update to {latest.get('version')}"
            except SystemExit:
                pass
        lines.append(line)
    # Front-ends in the CLAP dir that cab-manager did not install (manual
    # copies, hand-written config files, other tools).
    if paths.clap_dir.is_dir():
        for clap in sorted(paths.clap_dir.glob("*.clap")):
            if str(clap) in managed:
                continue
            name, uid, fmt = clap.stem, "-", "-"
            conf = Path(str(clap) + ".conf")
            if conf.exists():
                for line in conf.read_text().splitlines():
                    if line.startswith("name = "):
                        name = line[len("name = "):].strip()
                    elif line.startswith("uid = "):
                        uid = line[len("uid = "):].strip()
                    elif line.startswith("clap_id = "):
                        uid = line[len("clap_id = "):].strip()
                        fmt = "clap"
            lines.append(f"{clap.name:<28} {name[:32]:<32} {'-':<10} {fmt:<5} {uid:<24}"
                         f"manual (not managed by cab-manager)")
    if not lines:
        info("nothing installed (try: cab-manager available)")
        return
    print(f"{'ID':<28} {'NAME':<32} {'VERSION':<10} {'FMT':<5} {'UID/CLAP-ID':<24} SOURCE")
    for line in lines:
        print(line)


def cmd_path(paths, args):
    print(f"clap dir:   {paths.clap_dir}")
    print(f"data dir:   {paths.data_dir}")
    if paths.runtime_dir != paths.data_dir:
        print(f"runtime dir: {paths.runtime_dir}")
    print(f"cache dir:  {paths.cache_dir}")


# ---------------------------------------------------------------- main

def main(argv=None):
    # Windows consoles use a legacy code page (e.g. cp437) that cannot print
    # non-ASCII plug-in names; replace unencodable characters instead of
    # crashing. reconfigure() is 3.7+; the hasattr guard skips it on 3.6.
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(errors="replace")
    ap = argparse.ArgumentParser(prog="cab-manager", description=__doc__.splitlines()[0],
                                 formatter_class=argparse.RawDescriptionHelpFormatter,
                                 epilog="run 'cab-manager <command> --help' for help on a "
                                        "specific command.\n"
                                        "typical flow: available --arch aarch64 -> install <id> -> list")
    ap.add_argument("--root", help="relocate ~/.clap and the data/cache dirs (testing)")
    ap.add_argument("--catalog", default=os.environ.get("CAB_CATALOG", CATALOG_URL),
                    help="catalog URL (default: the Open MPC catalog; file:// for local catalogs)")
    ap.add_argument("--refresh", action="store_true", help="refetch the catalog, ignoring the cache")
    ap.add_argument("--runtime-src", "--from", dest="runtime_src",
                    help="runtime source dir for 'runtime' (or CAB_RUNTIME_SRC; default: auto-detect)")
    # required=True on add_subparsers needs python 3.7+; check manually so
    # cab-manager also runs on EL8's stock python 3.6.
    sub = ap.add_subparsers(dest="cmd")
    fmt = argparse.RawDescriptionHelpFormatter

    sp = sub.add_parser("search", help="search the catalog", formatter_class=fmt,
                        description="Search the catalog by name, id, author, summary or tags.",
                        epilog="examples:\n"
                               "  cab-manager search 606\n"
                               "  cab-manager search drum --kind instrument --arch aarch64")
    sp.add_argument("query", nargs="?", default="", help="search term (empty: list all)")
    sp.add_argument("--kind", choices=["instrument", "effect"], help="filter by plug-in kind")
    sp.add_argument("--tag", help="filter by tag (e.g. drums)")
    sp.add_argument("--arch", default="all",
                    help="only plug-ins with a build for this architecture (e.g. aarch64)")
    sp.add_argument("--limit", type=int, default=25, help="max results (0 = all)")

    sp = sub.add_parser("available", help="list all plug-ins available in the catalog",
                        formatter_class=fmt,
                        description="List every plug-in in the catalog, with its newest "
                                    "aarch64 version and license.",
                        epilog="examples:\n"
                               "  cab-manager available --arch aarch64\n"
                               "  cab-manager available --kind effect --limit 10")
    sp.add_argument("--kind", choices=["instrument", "effect"], help="filter by plug-in kind")
    sp.add_argument("--tag", help="filter by tag (e.g. drums)")
    sp.add_argument("--arch", default="all",
                    help="only plug-ins with a build for this architecture (e.g. aarch64)")
    sp.add_argument("--limit", type=int, default=0, help="max results (0 = all)")

    sp = sub.add_parser("info", help="show a plug-in and its versions", formatter_class=fmt,
                        description="Show a plug-in's author, license, summary and all "
                                    "versions with aarch64 availability and glibc requirement.",
                        epilog="example:\n  cab-manager info tr-6w6")
    sp.add_argument("plugin", help="plug-in id (see 'available'/'search')")

    sp = sub.add_parser("runtime", help="install or refresh the per-user bridge runtime",
                        formatter_class=fmt,
                        description="Copy the runtime components (bridge, sysroot and CLAP "
                                    "front-end on Linux; qemu-system-aarch64.exe, vmlinuz, "
                                    "initramfs.cpio.gz and the front-end on Windows) into the "
                                    "per-user runtime dir, and refresh installed front-ends. "
                                    "Done automatically on the first install/update; run "
                                    "manually after a package upgrade.",
                        epilog="examples:\n"
                               "  cab-manager runtime                      # auto-detect the source\n"
                               "  cab-manager runtime --from ~/dev/clap-arm64-bridge/build")
    sp.add_argument("--from", "--runtime-src", dest="runtime_src", default=argparse.SUPPRESS,
                    help="runtime source dir (project build dir or packaged /usr/lib/clap-arm64-bridge; "
                         "default: auto-detect)")

    sp = sub.add_parser("install", help="download and install plug-ins into ~/.clap",
                        formatter_class=fmt,
                        description="Download plug-ins from the catalog and install them into "
                                    "~/.clap as CLAP front-ends, including missing dependencies. "
                                    "The bridge runtime is provisioned automatically on first use.",
                        epilog="examples:\n"
                               "  cab-manager install tr-6w6\n"
                               "  cab-manager install tr-6w6 --version 1.3.2\n"
                               "  cab-manager install poli-shhhhh --force   # reinstall")
    sp.add_argument("plugins", nargs="+", help="plug-in ids to install")
    sp.add_argument("--version", help="install this exact version instead of the newest stable")
    sp.add_argument("--beta", action="store_true", help="allow beta-channel builds")
    sp.add_argument("--force", action="store_true", help="reinstall even when already installed")

    sp = sub.add_parser("update", help="update installed plug-ins to the newest aarch64 build",
                        formatter_class=fmt,
                        description="Update installed plug-ins to the newest stable aarch64 "
                                    "build (or beta with --beta). With no arguments, updates all.",
                        epilog="examples:\n"
                               "  cab-manager update\n"
                               "  cab-manager update tr-6w6 --force")
    sp.add_argument("plugins", nargs="*", help="plug-in ids to update (default: all installed)")
    sp.add_argument("--beta", action="store_true", help="allow beta-channel builds")
    sp.add_argument("--force", action="store_true", help="reinstall even when up to date")

    sp = sub.add_parser("list", help="list installed plug-ins", formatter_class=fmt,
                        description="List installed plug-ins with version, uid, source "
                                    "(openmpc / local file / manual) and available updates. "
                                    "Also lists front-ends in ~/.clap that cab-manager did not "
                                    "install, marked 'manual'.",
                        epilog="examples:\n"
                               "  cab-manager list\n"
                               "  cab-manager list --offline   # no catalog fetch, no update hints")
    sp.add_argument("--offline", action="store_true",
                    help="do not fetch the catalog (no update hints, no source inference)")

    sp = sub.add_parser("remove", help="remove installed plug-ins", formatter_class=fmt,
                        description="Remove installed plug-ins: front-end, config file, "
                                    "plug-in files and registry entry.",
                        epilog="example:\n  cab-manager remove tr-6w6")
    sp.add_argument("plugins", nargs="+", help="plug-in ids to remove")

    sub.add_parser("path", help="print the directories used", formatter_class=fmt,
                   description="Print the CLAP directory, data directory and cache directory "
                               "cab-manager uses (respects --root).")

    args = ap.parse_args(argv)
    if not args.cmd:
        ap.error("a command is required (see --help)")
    paths = Paths(args.root)

    if args.cmd == "runtime":
        cmd_runtime(paths, args)
        return
    if args.cmd == "path":
        cmd_path(paths, args)
        return
    if args.cmd == "remove":
        cmd_remove(paths, args)
        return

    catalog = None
    if args.cmd != "list" or not args.offline:
        catalog = load_catalog(paths, args.catalog, args.refresh)
    if args.cmd in ("search", "available"):
        cmd_search(paths, catalog, args)
    elif args.cmd == "info":
        cmd_info(paths, catalog, args)
    elif args.cmd == "install":
        cmd_install(paths, catalog, args)
    elif args.cmd == "update":
        cmd_update(paths, catalog, args)
    elif args.cmd == "list":
        cmd_list(paths, catalog, args)


if __name__ == "__main__":
    main()
