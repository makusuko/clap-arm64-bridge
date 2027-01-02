#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
r"""cab-manager -- one command for the Open MPC catalog on the host.

Browse the Open MPC catalog and install its aarch64 and armv7 plug-ins
into ~/.clap as clap-arm64-bridge front-ends, yabridgectl-style:

    cab-manager search 606        # browse the catalog
    cab-manager info tr-6w6       # versions and arch availability
    cab-manager runtime           # one-time: install bridge + sysroot + front-end
    cab-manager install tr-6w6    # download + install into ~/.clap
    cab-manager update            # bring everything to the latest version
    cab-manager list              # what is installed (and what has updates)
    cab-manager remove tr-6w6

The installed host plug-in's CLAP id carries the plug-in's real VST2 uid
(from the guest build's manifest), so the host plug-in keeps the MPC
plug-in's identity and projects transfer. aarch64 builds are preferred
when a version ships both archs; armv7 (32-bit) builds install when no
aarch64 build exists. armv7 runs on Linux only (qemu-arm); the
Windows/macOS system VM hosts aarch64 plug-ins.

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
EM_ARM = 40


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
        self.root = root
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
                    for arch_key in ("aarch64", "armv7"):
                        pick = dep.get("pick", {}).get(arch_key)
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


def armv7_asset(version):
    """The armv7 (32-bit armhf) VST2 payload asset. No armv7 CLAP assets
    exist; CLAP payloads are aarch64."""
    return version.get("assets", {}).get("armv7")


def clap_asset(version):
    """The aarch64 CLAP payload asset (a .clap inside a zip), alternative
    to the VST2 .so asset. When a version ships both, the VST2 one is
    installed (existing behavior); CLAP-only versions install as CLAP."""
    return version.get("assets", {}).get("clap")


def pick_version(plugin, want=None, beta=False, allow_armv7=True):
    """Newest matching version with an installable payload. allow_armv7
    is False on Windows/macOS (their VM guest is aarch64-only), so an
    armv7-only newest version does not hide an older aarch64 one."""
    versions = [v for v in plugin.get("versions", []) if not v.get("yanked")]
    if want:
        versions = [v for v in versions if v.get("version") == want]
    else:
        channel = "beta" if beta else "stable"
        versions = [v for v in versions if v.get("channel", "stable") == channel]
    versions = [v for v in versions if aarch64_asset(v) or clap_asset(v)
                or (allow_armv7 and armv7_asset(v))]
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


def elf_arch(path):
    """The guest arch of an ELF file: 'aarch64' (EM_AARCH64, 64-bit) or
    'armv7' (EM_ARM, 32-bit), None for non-ELF/other machines. The class
    byte must match the machine (armv7 payloads are ELF32, aarch64
    ELF64), so a mislabeled asset is caught here."""
    try:
        with open(path, "rb") as f:
            head = f.read(20)
    except OSError:
        return None
    if len(head) < 20 or head[:4] != b"\x7fELF":
        return None
    machine = int.from_bytes(head[18:20], "little")
    if machine == EM_AARCH64 and head[4] == 2:
        return "aarch64"
    if machine == EM_ARM and head[4] == 1:
        return "armv7"
    return None


def is_aarch64_elf(path):
    return elf_arch(path) == "aarch64"


def read_manifest(extract_dir):
    for p in sorted(extract_dir.rglob("mpc-plugin.json")):
        try:
            return json.loads(p.read_text())
        except (OSError, json.JSONDecodeError):
            continue
    return {}


def find_so(extract_dir, manifest, arch="aarch64"):
    """Locate the .so for `arch` inside the extracted release zip. The
    manifest's folder/so fields say where it lives; fall back to scanning
    for an ELF of the right arch so older package layouts still work (a
    dual-arch version's manifest names the armv7 .so, which the aarch64
    zip does not contain)."""
    folder, so = manifest.get("folder", ""), manifest.get("so", "")
    roots = [d for d in sorted(extract_dir.iterdir()) if d.is_dir()] or [extract_dir]
    for root in roots:
        if folder and so:
            cands = [root / folder / so]
            fdir = root / folder
            if fdir.is_dir():
                cands.extend(sorted(fdir.glob(f"*/{so}")))
            for cand in cands:
                if cand.exists() and elf_arch(cand) == arch:
                    return cand
        if so:
            for cand in sorted(root.rglob(so)):
                if elf_arch(cand) == arch:
                    return cand
    for cand in sorted(extract_dir.rglob("*.so")):
        if elf_arch(cand) == arch:
            return cand
    fail(f"no {arch} .so found in the package")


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
    stdlib ELF parsing (ELF64 for aarch64, ELF32 for armv7 payloads,
    both little-endian); works on every host without running the
    binary, so a catalog that labels a payload with the wrong asset key
    is caught at install time instead of producing a front-end with the
    wrong identity."""
    try:
        data = path.read_bytes()
        if len(data) < 52 or data[:4] != b"\x7fELF" or data[5] != 1:
            return None
        is64 = data[4] == 2
        if not is64 and data[4] != 1:
            return None
        if len(data) < (64 if is64 else 52):
            return None
        u16 = lambda o: int.from_bytes(data[o:o + 2], "little")
        u32 = lambda o: int.from_bytes(data[o:o + 4], "little")
        u64 = lambda o: int.from_bytes(data[o:o + 8], "little")
        if is64:
            shoff, shentsize, shnum = u64(0x28), u16(0x3A), u16(0x3C)
            sh_type_off, sh_off_off, sh_size_off = 4, 24, 32
            sh_link_off, sh_entsize_off = 40, 56
            shdr_len, sym_size = 64, 24
        else:
            shoff, shentsize, shnum = u32(0x20), u16(0x2E), u16(0x30)
            sh_type_off, sh_off_off, sh_size_off = 4, 16, 20
            sh_link_off, sh_entsize_off = 24, 36
            shdr_len, sym_size = 40, 16
        if not shoff or not shentsize or shoff + shentsize * shnum > len(data):
            return None
        names = set()
        for i in range(shnum):
            sh = shoff + i * shentsize
            if sh + shdr_len > len(data):
                return None
            sh_type = u32(sh + sh_type_off)
            sh_offset = (u64 if is64 else u32)(sh + sh_off_off)
            sh_size_field = (u64 if is64 else u32)(sh + sh_size_off)
            sh_link = u32(sh + sh_link_off)
            sh_entsize = (u64 if is64 else u32)(sh + sh_entsize_off)
            if sh_type != 11 or not sh_entsize:  # SHT_DYNSYM
                continue
            str_sh = shoff + sh_link * shentsize
            if str_sh + shdr_len > len(data):
                return None
            str_off = (u64 if is64 else u32)(str_sh + sh_off_off)
            str_size = (u64 if is64 else u32)(str_sh + sh_size_off)
            if sh_offset + sh_size_field > len(data) or str_off + str_size > len(data):
                return None
            for off in range(sh_offset, sh_offset + sh_size_field, sh_entsize):
                if off + sym_size > len(data):
                    break
                name_off = u32(off)  # st_name leads both Elf32_Sym/Elf64_Sym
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


def _describe_unescape(value):
    """Rebuild the bytes from the --describe transport escaping
    (\\xHH) and decode them (strict UTF-8, cp1252 fallback). Only
    applied to marker-framed output: marker-less output from older
    runtimes is raw, and a literal backslash must not be mis-decoded."""
    out = bytearray()
    i = 0
    n = len(value)
    while i < n:
        if value[i] == "\\" and i + 3 < n and value[i + 1] == "x":
            try:
                out.append(int(value[i + 2:i + 4], 16))
                i += 4
                continue
            except ValueError:
                pass
        ch = value[i]
        if ord(ch) < 128:
            out.append(ord(ch))
        else:
            out.extend(ch.encode("utf-8"))
        i += 1
    raw = bytes(out)
    try:
        return raw.decode("utf-8")
    except UnicodeDecodeError:
        return raw.decode("cp1252", "replace")


def _parse_describe_output(out, payload_fmt):
    """Parse --describe stdout. Returns (status, reason, fmt, records):
    status "ok" with the parsed records, or "error" with the stated
    reason. fmt is the guest-reported format ("vst2"/"clap", "" for
    legacy marker-less output); records are key dicts, "feature" maps
    to a list (the key may repeat).

    Marker-framed output (current runtimes): --cab-describe-begin v1,
    a format: line, records separated by --cab-describe-record lines,
    --cab-describe-end; values are \\xHH-escaped (unescaped here) and
    duplicate keys per record are rejected. Marker-less output (older
    runtimes) is raw and accepted for CLAP description extraction
    only: VST2 installs need the metadata keys, so a VST2 payload
    with marker-less output is a "runtime too old" error."""
    lines = out.splitlines()
    if "--cab-describe-begin v1" not in lines:
        if payload_fmt == "vst2":
            return ("error",
                    "runtime too old (marker-less --describe output); "
                    "run: cab-manager runtime", "", [])
        records = []
        cur = None
        for line in lines:
            if line.startswith("id:"):
                cur = {"id": line[len("id:"):].strip()}
                records.append(cur)
            elif line.startswith("description:"):
                if cur is None:
                    cur = {}
                    records.append(cur)
                cur["description"] = line[len("description:"):].strip()
        return ("ok", "", "", records)
    try:
        begin = lines.index("--cab-describe-begin v1")
        end = lines.index("--cab-describe-end")
    except ValueError:
        return ("error", "unterminated --describe record framing", "", [])
    if end < begin:
        return ("error", "misordered --describe markers", "", [])
    body = lines[begin + 1:end]
    if not body or not body[0].startswith("format: "):
        return ("error", "missing format: line in --describe output", "", [])
    fmt = body[0][len("format: "):].strip()
    if not fmt:
        return ("error", "empty format: line in --describe output", "", [])
    if payload_fmt and fmt != payload_fmt:
        return ("error",
                f"describe format {fmt} but the payload exports "
                f"{payload_fmt} entry symbols", "", [])
    records = []
    cur = {}
    for line in body[1:]:
        if line == "--cab-describe-record":
            records.append(cur)
            cur = {}
            continue
        key, sep, value = line.partition(": ")
        if not sep:
            return ("error", f"malformed --describe line: {line[:40]!r}", "", [])
        value = _describe_unescape(value)
        if key == "feature":
            cur.setdefault("feature", []).append(value)
        elif key in cur:
            return ("error", f"duplicate key {key!r} in a --describe record", "", [])
        else:
            cur[key] = value
    records.append(cur)
    return ("ok", "", fmt, records)


def _validate_vst2_metadata(rec):
    """Install-time rejection of VST2 metadata the bridge cannot host;
    returns the stated reason, or "" when the record is acceptable.
    The front-end refuses these plug-ins at load anyway; failing the
    install here states the reason up front."""
    uid = rec.get("uid", "")
    try:
        if int(uid, 16) == 0:
            return "uid 00000000 is not a valid VST2 uniqueId"
    except ValueError:
        return f"uid {uid!r} is not hexadecimal"

    def count(key):
        try:
            return int(rec.get(key, ""))
        except ValueError:
            return 0
    ins, outs = count("ins"), count("outs")
    if ins > 8 or outs > 8:
        return (f"channel count {ins}/{outs} exceeds the 8-channel "
                "bridge limit")
    if count("params") < 0:
        return "negative parameter count"
    if count("programs") < 0:
        return "negative program count"
    return ""


def describe_payload(paths, payload):
    """Run the payload's own --describe under qemu-user (Linux only)
    and parse it. Returns a dict: status "ok" (records parsed),
    "skip" (not run: Windows/macOS, CAB_DESCRIBE opt-out or root,
    qemu-user/runtime missing, qemu not executable; reason stated) or
    "error" (the guest ran and failed: crash, non-zero exit, timeout,
    malformed output; reason stated). "format" is the guest-reported
    format, "records" the parsed key dicts. NOTE the trust change:
    install executes the payload briefly (dlopen constructors, entry
    point) as the user, like loading it in a DAW; opt out with
    CAB_DESCRIBE=0. The run is hardened: stdin closed, minimal
    environment, cwd the payload's folder, own session (killed as a
    group on timeout; CAB_DESCRIBE_TIMEOUT overrides the 60 s limit),
    utf-8 decoding with replacement, stderr captured and truncated to
    its last 2048 chars. Python 3.6 compatible (no capture_output/text
    kwargs)."""
    result = {"status": "skip", "reason": "", "format": "", "records": []}
    if paths.is_windows or paths.is_mac:
        result["reason"] = "Windows/macOS: no qemu-user"
        return result
    if _describe_opt_out():
        result["reason"] = "CAB_DESCRIBE opt-out or root"
        return result
    arch = elf_arch(payload) or "aarch64"
    qemu = shutil.which("qemu-arm" if arch == "armv7" else "qemu-aarch64")
    bridge = paths.runtime_dir / ("bridge_armv7" if arch == "armv7" else "bridge_aarch64")
    sysroot = paths.runtime_dir / ("sysroot-armhf" if arch == "armv7" else "sysroot")
    if not qemu or not bridge.exists() or not sysroot.exists():
        result["reason"] = f"qemu-user for {arch} or runtime missing"
        return result
    env = {"PATH": os.environ.get("PATH", "")}
    try:
        timeout = float(os.environ.get("CAB_DESCRIBE_TIMEOUT", "60"))
    except ValueError:
        timeout = 60.0
    try:
        proc = subprocess.Popen(
            [qemu, "-L", str(sysroot), str(bridge), "--describe", str(payload)],
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, cwd=str(payload.parent), env=env,
            universal_newlines=True, encoding="utf-8", errors="replace",
            start_new_session=True)
    except OSError as e:
        result["reason"] = f"cannot run qemu-user: {e}"
        return result
    try:
        out, err = proc.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(proc.pid, 9)
        except OSError:
            pass
        proc.communicate()
        result["status"] = "error"
        result["reason"] = f"guest timed out after {timeout:g} s"
        return result
    err = err[-2048:]
    if proc.returncode < 0:
        result["status"] = "error"
        result["reason"] = f"guest crashed (signal {-proc.returncode})"
        return result
    if proc.returncode != 0:
        # The guest's own diagnostic: its last stderr line.
        lines = err.strip().splitlines()
        tail = lines[-1][:200] if lines else ""
        result["status"] = "error"
        result["reason"] = (f"guest exited with status {proc.returncode}"
                            + (f": {tail}" if tail else ""))
        return result
    status, reason, fmt, records = _parse_describe_output(
        out, payload_format(payload))
    result["status"] = status
    result["reason"] = reason
    result["format"] = fmt
    result["records"] = records
    return result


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
        # Resolved: the marker records this path and the front-end passes
        # it back as --from, so symlinked homes (/home -> /var/home) must
        # compare equal on both sides.
        return Path(env).resolve()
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
    # aarch64/, armv7/, aarch64-sysroot/, armv7-sysroot/ and x86_64/
    # next to it.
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
    Every required component is validated and staged before anything is
    swapped: a source missing a component leaves the previous complete
    runtime untouched, and a failure mid-swap rolls back to it. The
    armv7 bridge + sysroot pair is optional (all-or-nothing: half a pair
    fails); older sources without it install an aarch64-only runtime."""
    paths.runtime_dir.mkdir(parents=True, exist_ok=True)
    removals = []  # (dest, name) runtime components the source drops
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
    # Two posix source layouts: a project build dir (aarch64/, armv7/,
    # aarch64-sysroot/, armv7-sysroot/, x86_64/) and a packaged install
    # (flat: bridge_aarch64, bridge_armv7, sysroot/, sysroot-armhf/,
    # clap-arm64-bridge.clap).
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
    if not paths.is_windows and not paths.is_mac:
        # Optional armv7 pair: current packages carry it, older runtimes
        # do not. All-or-nothing: half a pair is a broken source.
        if (src / "armv7" / "bridge_armv7").exists():
            arm_bridge, arm_sysroot = src / "armv7" / "bridge_armv7", src / "armv7-sysroot"
        else:
            arm_bridge, arm_sysroot = src / "bridge_armv7", src / "sysroot-armhf"
        if arm_bridge.exists() != arm_sysroot.exists():
            fail(f"{src}: incomplete armv7 runtime (bridge_armv7 and the "
                 "armhf sysroot must come together)")
        if arm_bridge.exists():
            items += [(arm_bridge, paths.runtime_dir / "bridge_armv7"),
                      (arm_sysroot, paths.runtime_dir / "sysroot-armhf")]
        else:
            # The source has no armv7 pair: drop any installed one in the
            # same commit, so the runtime never mixes revisions (a stale
            # bridge_armv7 with a refreshed front-end would be a silent
            # protocol mismatch). Installed armv7 plug-ins then fail
            # loudly at load instead.
            for name in ("bridge_armv7", "sysroot-armhf"):
                d = paths.runtime_dir / name
                if lexists(d):
                    removals.append((d, name))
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
                          if d.name in ("sysroot", "sysroot-armhf") else None)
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
            for dest, name in removals:
                bk = backup / name
                if lexists(bk):
                    remove_path(bk)
                rename_with_retry(dest, bk)
                committed.append((dest, bk))
                info(f"removed {dest} (the source has no armv7 runtime)")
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
    # The marker records the hash of the runtime AS INSTALLED (not the
    # source's): a source that changed mid-copy then reads as stale on
    # the next check instead of pinning a mixed runtime forever.
    digest = runtime_core_hash(paths.runtime_dir, paths.platform)
    if digest:
        _write_runtime_marker(paths, src, digest)
    info("runtime ready")


def cmd_runtime(paths, args):
    src = Path(args.runtime_src).resolve() if args.runtime_src else default_runtime_src(paths.platform)
    if not src:
        if getattr(args, "if_stale", False):
            info("no runtime source found; nothing to refresh")
            return
        fail("runtime source not found; pass --from <dir> with the bridge, "
             "sysroot and front-end (project build dir or packaged "
             "/usr/lib/clap-arm64-bridge)")
    with root_lock(paths):
        if getattr(args, "if_stale", False):
            # Spawned by the front-end's load-time check (once per plug-in
            # module): refresh only a runtime that already carries this
            # source's marker. Never provision a new runtime, never adopt
            # a legacy one, never touch a runtime whose marker names
            # another source: the spawn must be side-effect-free when the
            # manager's root differs from the front-end's (a DAW with a
            # different XDG_DATA_HOME). Concurrent spawns serialize on the
            # root lock; the first refresh makes the rest no-ops.
            if not _read_runtime_marker(paths) or not _runtime_stale(paths, src):
                info("runtime is up to date")
                return
        install_runtime(paths, src)


RUNTIME_MARKER = ".runtime-source"


def runtime_core_hash(root, platform):
    """sha256 over a runtime's core components (the files whose change
    means a new runtime: bridges, front-end, guest image), fed as
    '<name>\\0<content>' per file. Detects both source layouts (project
    build dir and flat packaged runtime); the installed runtime is
    always flat. Sysroots are deliberately excluded: they are copied
    with ignore rules, so their trees need not match byte for byte.
    Returns None when root is not a runtime source (a required file
    missing or unreadable)."""
    if platform == "nt":
        files = [(n, root / n) for n in
                 ("qemu-system-aarch64.exe", "vmlinuz",
                  "initramfs.cpio.gz", "clap-arm64-bridge.clap")]
        required = {n for n, _ in files}
    elif platform == "mac":
        files = [("vmlinuz", root / "vmlinuz"),
                 ("initramfs.cpio.gz", root / "initramfs.cpio.gz"),
                 ("clap-arm64-bridge.clap",
                  root / "clap-arm64-bridge.clap" / "Contents" / "MacOS" /
                  "clap-arm64-bridge")]
        required = {n for n, _ in files}
    elif (root / "aarch64" / "bridge_aarch64").exists():
        files = [("bridge_aarch64", root / "aarch64" / "bridge_aarch64"),
                 ("clap-arm64-bridge.clap",
                  root / "x86_64" / "clap-arm64-bridge.clap")]
        required = {"bridge_aarch64", "clap-arm64-bridge.clap"}
        arm = root / "armv7" / "bridge_armv7"
        if arm.exists():
            files.append(("bridge_armv7", arm))
    else:
        files = [("bridge_aarch64", root / "bridge_aarch64"),
                 ("clap-arm64-bridge.clap", root / "clap-arm64-bridge.clap")]
        required = {"bridge_aarch64", "clap-arm64-bridge.clap"}
        arm = root / "bridge_armv7"
        if arm.exists():
            files.append(("bridge_armv7", arm))
    h = hashlib.sha256()
    seen = set()
    for name, p in files:
        # Read fully before feeding: an unreadable required file means
        # "not a runtime source" (None), an unreadable optional one is
        # skipped, and a file that fails mid-read must not leave a
        # half-fed hash behind (the C++ front-end reads the same way).
        data = None
        try:
            if p.is_file():
                with open(p, "rb") as f:
                    data = f.read()
        except OSError:
            data = None
        if data is None:
            if name in required:
                return None
            continue
        h.update(name.encode() + b"\0")
        h.update(data)
        seen.add(name)
    return h.hexdigest() if required <= seen else None


def _write_runtime_marker(paths, src, digest):
    """Conf-style marker (cab-manager and the CLAP front-end's
    load-time staleness check both parse it like a config file):
    the source dir, the --root value, the cab-manager invocation to
    use for a refresh, and the core component hash. Written
    atomically (temp file + rename) so a reading front-end never
    sees a partial marker."""
    manager = ""
    manager_arg = ""
    try:
        argv0 = Path(sys.argv[0]).resolve()
        script = Path(__file__).resolve()
        if argv0 == script:
            # python3 tools/cab_manager.py: exec via the interpreter.
            manager = sys.executable
            manager_arg = str(script)
        elif argv0.is_file() and os.access(str(argv0), os.X_OK):
            # Zipapp or installed executable.
            manager = str(argv0)
    except OSError:
        pass
    root = ""
    if paths.root:
        try:
            root = str(Path(paths.root).resolve())
        except OSError:
            root = str(paths.root)
    lines = [
        "# written by cab-manager install_runtime; do not edit",
        f"source = {src}",
        f"root = {root}",
        f"manager = {manager}",
        f"manager_arg = {manager_arg}",
        f"hash = {digest}",
    ]
    marker = paths.runtime_dir / RUNTIME_MARKER
    tmp = paths.runtime_dir / (RUNTIME_MARKER + ".tmp")
    try:
        tmp.write_text("\n".join(lines) + "\n", encoding="utf-8")
        os.replace(str(tmp), str(marker))
    except OSError as e:
        info(f"warning: cannot write {marker}: {e}")
        try:
            tmp.unlink()
        except OSError:
            pass


def _read_runtime_marker(paths):
    """The marker fields that are present (missing file/keys -> {})."""
    marker = paths.runtime_dir / RUNTIME_MARKER
    out = {}
    for key in ("source", "root", "manager", "manager_arg", "hash"):
        v = conf_value(marker, key)
        if v:
            out[key] = v
    return out


def _marker_source(marker):
    """The marker's source dir as a resolved Path, or None when
    absent/unresolvable."""
    try:
        return Path(marker.get("source", "")).resolve()
    except OSError:
        return None


def _runtime_stale(paths, src):
    """True when the installed runtime's core components differ from the
    current source (a package upgrade or a rebuilt project dir), so
    ensure_runtime refreshes the runtime and the installed front-ends.
    A marker naming a different source path means the runtime was
    installed manually (--from / CAB_RUNTIME_SRC): leave it alone."""
    m = _read_runtime_marker(paths)
    if m:
        if _marker_source(m) != src:
            return False
        want = runtime_core_hash(src, paths.platform)
        if want is None:
            return False
        if m.get("hash") != want:
            return True
        # The marker records the hash of the runtime as installed; a
        # runtime that diverges from it (a source that changed mid-copy,
        # a partial or failed copy) is stale even when the source is
        # unchanged. Matches the front-end's hash == rtHash check.
        return runtime_core_hash(paths.runtime_dir, paths.platform) != m.get("hash")
    # Legacy runtime (installed before the marker existed): compare the
    # installed core files directly, so an up-to-date runtime is adopted
    # (marker written) instead of needlessly recopied.
    want = runtime_core_hash(src, paths.platform)
    if want is None:
        return False
    if runtime_core_hash(paths.runtime_dir, paths.platform) == want:
        _write_runtime_marker(paths, src, want)
        return False
    info(f"runtime at {paths.runtime_dir} has no source marker and differs "
         f"from {src}; refreshing (to pin a manual source, run "
         f"'cab-manager runtime --from <dir>')")
    return True


def runtime_present(paths, arch="aarch64"):
    """True when the per-user runtime holds the components `arch` needs."""
    if paths.is_windows:
        return all((paths.runtime_dir / n).exists() for n in
                   ("qemu-system-aarch64.exe", "vmlinuz",
                    "initramfs.cpio.gz", "clap-arm64-bridge.clap"))
    if paths.is_mac:
        return all(p.exists() for p in (
            paths.runtime_dir / "vmlinuz",
            paths.runtime_dir / "initramfs.cpio.gz",
            paths.runtime_dir / "clap-arm64-bridge.clap" / "Contents" / "MacOS" / "clap-arm64-bridge"))
    need = [paths.runtime_dir / "clap-arm64-bridge.clap"]
    if arch == "armv7":
        need += [paths.runtime_dir / "bridge_armv7",
                 paths.runtime_dir / "sysroot-armhf" / "lib" / "ld-linux-armhf.so.3"]
    else:
        need += [paths.runtime_dir / "bridge_aarch64",
                 paths.runtime_dir / "sysroot" / "lib" / "ld-linux-aarch64.so.1"]
    return all(p.exists() for p in need)


def ensure_runtime(paths, arch="aarch64"):
    """Provision the per-user runtime automatically on first use, and
    refresh it when the source changes (a package upgrade or a rebuilt
    project dir): a hash mismatch reinstalls the runtime and all
    installed front-ends in one transaction. `arch` is the guest arch
    the caller needs ("aarch64" or "armv7"); the armv7 components are
    optional in the source, so a missing pair fails with a clear
    message instead of a broken front-end later. A runtime whose marker
    names a different source is left alone; a legacy runtime without a
    marker is adopted when it matches the source, else refreshed once
    with an announcement."""
    have = runtime_present(paths, arch)
    src = default_runtime_src(paths.platform)
    if have:
        if not src or not _runtime_stale(paths, src):
            return
        info(f"runtime update: refreshing from {src}")
    else:
        if not src:
            fail("bridge runtime not found; install the clap-arm64-bridge package "
                 "(RPM/DEB/tarball, Windows zip, macOS DMG) or run: "
                 "cab-manager runtime --from <dir>")
        info(f"first use: installing the bridge runtime from {src} into {paths.runtime_dir}")
    install_runtime(paths, src)
    if not paths.is_windows and not paths.is_mac and arch == "armv7" \
            and not (paths.runtime_dir / "bridge_armv7").exists():
        fail(f"the runtime at {paths.runtime_dir} has no armv7 bridge; "
             "install a clap-arm64-bridge package with armv7 support "
             "(0.8.0+) and run: cab-manager runtime")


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
                   description="", kind="", arch="aarch64"):
    """Stage the CLAP front-end copy and its config file as .new files
    next to their destinations, without touching the installed files; the
    caller commits them together with the payload folder. The CLAP id
    carries the plug-in's real VST2 uid (VST2 payloads) or its own CLAP
    id verbatim (CLAP payloads), so the host plug-in keeps the MPC
    plug-in's identity. description is the guest's own description
    (bridge --describe at install time) and kind the catalog kind; both
    feed the front-end's description marker. arch is the guest arch
    ("aarch64" or "armv7"); it selects the bridge/sysroot/qemu config
    keys on Linux. Returns (clap_dest, conf, ops)."""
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
            if arch == "armv7":
                lines += [
                    f"bridge = {paths.runtime_dir / 'bridge_armv7'}",
                    f"sysroot = {paths.runtime_dir / 'sysroot-armhf'}",
                    "qemu = qemu-arm",
                    "arch = armv7",
                ]
            else:
                lines += [
                    f"bridge = {paths.runtime_dir / 'bridge_aarch64'}",
                    f"sysroot = {paths.runtime_dir / 'sysroot'}",
                    "qemu = qemu-aarch64",
                    "arch = aarch64",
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
    allow_armv7 = not (paths.is_windows or paths.is_mac)
    version = pick_version(plugin, want_version, args.beta, allow_armv7)
    if not version:
        what = "aarch64 or armv7" if allow_armv7 else "aarch64"
        fail(f"{pid}: no {what} build"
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
        pick = (dep.get("pick", {}).get("aarch64") or dep.get("pick", {}).get("armv7")) \
            if isinstance(dep, dict) else None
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

    asset64 = aarch64_asset(version)
    clap = clap_asset(version)
    asset7 = armv7_asset(version)
    arch = "aarch64"
    if existing:
        # An update must not silently change the payload format: the
        # front-end id derives from it (uid vs clap_id), so a flip
        # would make the DAW see a different plug-in and break existing
        # projects. Stay on the installed format; refuse when the new
        # version offers only the other one. The guest arch stays too
        # when the new version still offers it (it selects the bridge
        # binary, not the identity).
        want = existing.get("format") or ("clap" if existing.get("clap_id") else "vst2")
        want_arch = existing.get("arch") or "aarch64"
        if want == "clap":
            if not clap:
                fail(f"{pid}: the update has no CLAP payload; switching formats "
                     "would change the plug-in's CLAP id and break existing projects")
            asset64 = None
            asset7 = None
        elif want_arch == "armv7" and asset7:
            asset64 = None
            clap = None
            arch = "armv7"
        elif asset64:
            if want_arch == "armv7":
                info(f"{pid}: the update has no armv7 build; using aarch64")
            clap = None
            asset7 = None
        elif asset7:
            info(f"{pid}: the update has no aarch64 build; using armv7")
            clap = None
            arch = "armv7"
        else:
            fail(f"{pid}: the update has no VST2 payload; switching formats "
                 "would change the plug-in's CLAP id and break existing projects")
    else:
        # Fresh installs prefer VST2 aarch64, then CLAP aarch64, then
        # VST2 armv7 (pick_version guarantees at least one exists).
        if asset64:
            clap = None
            asset7 = None
        elif clap:
            asset7 = None
        elif asset7:
            arch = "armv7"
    if arch == "armv7" and (paths.is_windows or paths.is_mac):
        fail(f"{pid}: armv7 plug-ins run on Linux only (qemu-arm); the "
             "Windows/macOS system VM hosts aarch64 plug-ins")
    payload_kind = "clap" if clap else arch
    asset = clap or (asset7 if arch == "armv7" else asset64)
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
            payload = find_so(Path(td), manifest, arch)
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
            # Ensure the runtime carries this arch's bridge before the
            # describe run (cmd_install/cmd_update ensured aarch64 already).
            ensure_runtime(paths, arch)
            desc = describe_payload(paths, payload)
            if desc["status"] == "skip":
                info(f"describe: skipped ({desc['reason']})")
            elif desc["status"] == "error":
                if clap:
                    # CLAP installs keep going without a description (the
                    # id comes from the manifest, not from describe).
                    info(f"describe: {desc['reason']} (install continues)")
                else:
                    # VST2 installs are validated against the describe
                    # metadata; without it the wrapper would hit the same
                    # failure at load. Fail with the guest's stated reason.
                    fail(f"{pid}: describe: {desc['reason']}")
            records = desc["records"]
            if desc["status"] == "ok" and desc["format"] == "vst2" and records:
                reason = _validate_vst2_metadata(records[0])
                if reason:
                    fail(f"{pid}: describe: {reason}")
            description = ""
            if records:
                ids = [r.get("id", "") for r in records]
                if clap_id and clap_id in ids:
                    # A matching descriptor exists: use only its record,
                    # validated; an invalid one means no description, never
                    # another plug-in's.
                    raw = next(r.get("description", "") for r in records
                               if r.get("id", "") == clap_id)
                    description = raw if _valid_description(raw) else ""
                elif not clap_id or clap_id not in ids:
                    # No id match (VST2 prints no id, or a catalog clap_id
                    # the guest does not print): first valid record; the
                    # bridge hosts the bundle's first descriptor anyway.
                    description = next((r.get("description", "") for r in records
                                        if _valid_description(r.get("description", ""))), "")
            if (description
                    and description.casefold() == (plugin.get("name") or "").casefold()):
                # The product string often just repeats the name; the kind
                # fallback carries more information.
                description = ""
            clap_dest, conf, fe_ops = stage_frontend(paths, reg, plugin, version,
                                                     payload_dest, uid, clap_id,
                                                     description, plugin.get("kind", ""),
                                                     arch=arch)
            ops.extend(fe_ops)
            for staged, dest, bk in ops:
                committed.append(swap_staged(staged, dest, bk))
            reg["plugins"][pid] = {
                "name": plugin.get("name", pid),
                "version": ver_str,
                "uid": uid,
                "clap_id": clap_id,
                "format": "clap" if clap else "vst2",
                "arch": arch,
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
        known = []
        for pid in ids:
            if pid in reg["plugins"]:
                known.append(pid)
            else:
                info(f"{pid}: not installed")
        if not known:
            # Refresh a stale runtime (a package upgrade) when updating
            # everything, but never provision one here: no installed
            # plug-in needs it, and a missing source must not fail the
            # command. Explicit plug-in arguments that are not installed
            # leave the runtime alone.
            if not args.plugins:
                src = default_runtime_src(paths.platform)
                if src and runtime_present(paths) and _runtime_stale(paths, src):
                    info(f"runtime update: refreshing from {src}")
                    install_runtime(paths, src)
                info("nothing installed")
            return
        # The runtime refreshes first (a package upgrade changes the
        # source hash).
        ensure_runtime(paths)
        selected = {}
        for pid in known:
            plugin = find_plugin(catalog, pid)
            allow_armv7 = not (paths.is_windows or paths.is_mac)
            version = pick_version(plugin, None, args.beta, allow_armv7)
            if not version:
                what = "aarch64 or armv7" if allow_armv7 else "aarch64"
                info(f"{pid}: no {what} build available")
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
    """ARCH column value: the guest archs of the newest stable supported
    version ('aarch64', 'armv7', 'both'), 'beta' when only a beta-channel
    build exists, 'no (<other asset keys>)' when none. Non-payload asset
    keys (sdk) are not archs."""
    if latest:
        # latest comes from pick_version, so at least one payload arch
        # is present.
        archs = set()
        if aarch64_asset(latest) or clap_asset(latest):
            archs.add("aarch64")
        if armv7_asset(latest):
            archs.add("armv7")
        if len(archs) == 2:
            return "both"
        return next(iter(archs))
    if pick_version(plugin, beta=True):
        return "beta"
    archs = set()
    for v in plugin.get("versions", []):
        if not v.get("yanked"):
            archs.update((v.get("assets") or {}).keys())
    archs -= {"aarch64", "clap", "armv7", "sdk"}
    return "no" + (f" ({','.join(sorted(archs))})" if archs else "")


# ---------------------------------------------------------------- tables

def parse_columns(arg, specs, default):
    """--columns value -> list of column names (default when unset).
    Unknown names fail, listing the valid ones."""
    if not arg:
        return list(default)
    cols = [c.strip() for c in arg.split(",") if c.strip()]
    if not cols:
        fail("--columns needs at least one column name")
    unknown = [c for c in cols if c not in specs]
    if unknown:
        fail(f"unknown column(s): {', '.join(unknown)}; valid: "
             f"{', '.join(sorted(specs))}")
    return cols


def _cell(v):
    """One table cell: str() plus control-character sanitizing, so
    catalog-supplied text (author, summary, name) cannot inject terminal
    escape sequences or break the table layout."""
    s = str(v)
    return "".join("?" if ord(c) < 32 or 0x7f <= ord(c) <= 0x9f else c for c in s)


def render_table(columns, specs, rows):
    """Render rows (dicts column name -> value) as a padded table.
    specs maps name -> (header, width); non-last cells are padded to
    the width (never truncated: long ids printed in full, like the old
    fixed-format output), the last column prints unpadded. Callers
    pre-truncate free-text values (name, description). Line ends are
    right-stripped."""
    lines = []
    header = " ".join(specs[c][0].ljust(specs[c][1]) for c in columns).rstrip()
    lines.append(header)
    for row in rows:
        cells = []
        for i, c in enumerate(columns):
            v = _cell(row.get(c, ""))
            cells.append(v if i == len(columns) - 1 else v.ljust(specs[c][1]))
        lines.append(" ".join(cells).rstrip())
    return lines


SEARCH_COLUMN_SPECS = {
    "id": ("ID", 28),
    "name": ("NAME", 32),
    "kind": ("KIND", 10),
    "version": ("VERSION", 10),
    "arch": ("ARCH", 12),
    "license": ("LICENSE", 14),
    "author": ("AUTHOR", 24),
    "description": ("DESCRIPTION", 72),
}
SEARCH_DEFAULT_COLUMNS = ["id", "name", "kind", "version", "arch"]

LIST_COLUMN_SPECS = {
    "id": ("ID", 28),
    "name": ("NAME", 32),
    "version": ("VERSION", 10),
    "fmt": ("FMT", 5),
    "ident": ("UID/CLAP-ID", 24),
    "arch": ("ARCH", 8),
    "source": ("SOURCE", 14),
    "description": ("DESCRIPTION", 60),
}
LIST_DEFAULT_COLUMNS = ["id", "name", "version", "fmt", "ident", "source"]


def conf_value(conf, key):
    """A `key = value` line from a front-end config file, "" when the
    file or the key is absent. Read as UTF-8 with replacement (the
    writer uses UTF-8; the locale encoding may be ASCII under a C
    locale, which would raise UnicodeDecodeError on non-ASCII text)."""
    try:
        for line in Path(conf).read_text(encoding="utf-8", errors="replace").splitlines():
            if line.startswith(key + " = "):
                return line[len(key) + 3:].strip()
    except OSError:
        pass
    return ""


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
    columns = parse_columns(getattr(args, "columns", None),
                            SEARCH_COLUMN_SPECS, SEARCH_DEFAULT_COLUMNS)
    shown = rows if args.limit <= 0 else rows[:args.limit]
    table = []
    for p, latest in shown:
        # Version shown: newest stable supported build, else newest beta.
        shown_ver = latest or pick_version(p, beta=True)
        table.append({
            "id": p["id"],
            "name": str(p.get("name") or "")[:SEARCH_COLUMN_SPECS["name"][1]],
            "kind": p.get("kind", ""),
            "version": shown_ver.get("version", "-") if shown_ver else "-",
            "arch": arch_label(p, latest),
            "license": p.get("license", ""),
            "author": p.get("author", ""),
            "description": str(p.get("summary") or "")[:SEARCH_COLUMN_SPECS["description"][1]],
        })
    for line in render_table(columns, SEARCH_COLUMN_SPECS, table):
        print(line)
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
    print(f"    {'VERSION':<10} {'PAYLOAD':<16} {'MAX_GLIBC':<10} FLAGS")
    for v in sorted(p.get("versions", []), key=lambda v: version_key(v.get("version", "0")), reverse=True):
        parts = []
        if aarch64_asset(v):
            parts.append("vst2")
        if clap_asset(v):
            parts.append("clap")
        if armv7_asset(v):
            parts.append("vst2-armv7")
        payload = "+".join(parts) or "-"
        flags = []
        if v.get("yanked"):
            flags.append("YANKED")
        if v.get("channel") == "beta":
            flags.append("beta")
        print(f"    {v.get('version'):<10} {payload:<16} "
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
    columns = parse_columns(getattr(args, "columns", None),
                            LIST_COLUMN_SPECS, LIST_DEFAULT_COLUMNS)
    want_desc = "description" in columns
    rows = []
    for pid, e in sorted(reg["plugins"].items()):
        # Identity key: the VST2 uid, or the plug-in's own CLAP id.
        row = {
            "id": pid,
            "name": str(e.get("name") or "")[:LIST_COLUMN_SPECS["name"][1]],
            "version": e.get("version", "?"),
            "fmt": e.get("format") or ("clap" if e.get("clap_id") else "vst2"),
            "ident": e.get("uid") or e.get("clap_id") or "-",
            "arch": e.get("arch") or "aarch64",
            "source": source_label(e, pid, catalog, args.offline),
            "description": (conf_value(e.get("conf", ""), "description")
                            [:LIST_COLUMN_SPECS["description"][1]]) if want_desc else "",
        }
        hint = ""
        if catalog and not args.offline:
            try:
                latest = pick_version(find_plugin(catalog, pid),
                                     allow_armv7=not (paths.is_windows or paths.is_mac))
                if latest and latest.get("version") != e.get("version"):
                    hint = f"  -> update to {latest.get('version')}"
            except SystemExit:
                pass
        row["hint"] = hint
        rows.append(row)
    # Front-ends in the CLAP dir that cab-manager did not install (manual
    # copies, hand-written config files, other tools).
    if paths.clap_dir.is_dir():
        for clap in sorted(paths.clap_dir.glob("*.clap")):
            if str(clap) in managed:
                continue
            conf = Path(str(clap) + ".conf")
            name = conf_value(conf, "name") or clap.stem
            ident = conf_value(conf, "clap_id") or conf_value(conf, "uid") or "-"
            fmt = "clap" if conf_value(conf, "clap_id") else "-"
            rows.append({
                "id": clap.name,
                "name": str(name)[:LIST_COLUMN_SPECS["name"][1]],
                "version": "-",
                "fmt": fmt,
                "ident": ident,
                "arch": conf_value(conf, "arch") or "-",
                "source": "manual (not managed by cab-manager)",
                "description": (conf_value(conf, "description")
                                [:LIST_COLUMN_SPECS["description"][1]]) if want_desc else "",
                "hint": "",
            })
    if not rows:
        info("nothing installed (try: cab-manager available)")
        return
    lines = render_table(columns, LIST_COLUMN_SPECS, rows)
    print(lines[0])
    for line, row in zip(lines[1:], rows):
        print(line + row["hint"])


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
                               "  cab-manager search drum --kind instrument --arch aarch64\n"
                               "  cab-manager search 606 --columns id,name,description")
    sp.add_argument("query", nargs="?", default="", help="search term (empty: list all)")
    sp.add_argument("--kind", choices=["instrument", "effect"], help="filter by plug-in kind")
    sp.add_argument("--tag", help="filter by tag (e.g. drums)")
    sp.add_argument("--arch", default="all",
                    help="only plug-ins with a build for this architecture "
                         "(aarch64 or armv7)")
    sp.add_argument("--limit", type=int, default=25, help="max results (0 = all)")
    sp.add_argument("--columns",
                    help="comma-separated columns to show: id,name,kind,version,arch,"
                         "license,author,description (default: id,name,kind,version,arch; "
                         "license is opt-in)")

    sp = sub.add_parser("available", help="list all plug-ins available in the catalog",
                        formatter_class=fmt,
                        description="List every plug-in in the catalog, with its newest "
                                    "supported version and license.",
                        epilog="examples:\n"
                               "  cab-manager available --arch aarch64\n"
                               "  cab-manager available --arch armv7\n"
                               "  cab-manager available --kind effect --limit 10")
    sp.add_argument("--kind", choices=["instrument", "effect"], help="filter by plug-in kind")
    sp.add_argument("--tag", help="filter by tag (e.g. drums)")
    sp.add_argument("--arch", default="all",
                    help="only plug-ins with a build for this architecture "
                         "(aarch64 or armv7)")
    sp.add_argument("--limit", type=int, default=0, help="max results (0 = all)")
    sp.add_argument("--columns",
                    help="comma-separated columns to show: id,name,kind,version,arch,"
                         "license,author,description (default: id,name,kind,version,arch)")

    sp = sub.add_parser("info", help="show a plug-in and its versions", formatter_class=fmt,
                        description="Show a plug-in's author, license, summary and all "
                                    "versions with payload availability (vst2/clap/armv7) "
                                    "and glibc requirement.",
                        epilog="example:\n  cab-manager info tr-6w6")
    sp.add_argument("plugin", help="plug-in id (see 'available'/'search')")

    sp = sub.add_parser("runtime", help="install or refresh the per-user bridge runtime",
                        formatter_class=fmt,
                        description="Copy the runtime components (aarch64 and armv7 "
                                    "bridges, sysroots and the CLAP front-end on Linux; "
                                    "qemu-system-aarch64.exe, vmlinuz, "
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
    sp.add_argument("--if-stale", action="store_true",
                    help="exit without copying when the runtime already matches the source "
                         "(used by the front-end's load-time check)")

    sp = sub.add_parser("install", help="download and install plug-ins into ~/.clap",
                        formatter_class=fmt,
                        description="Download plug-ins from the catalog and install them into "
                                    "~/.clap as CLAP front-ends, including missing dependencies. "
                                    "aarch64 builds are preferred; armv7 (32-bit) builds "
                                    "install when no aarch64 build exists (Linux only). "
                                    "The bridge runtime is provisioned automatically on first use.",
                        epilog="examples:\n"
                               "  cab-manager install tr-6w6\n"
                               "  cab-manager install tr-6w6 --version 1.3.2\n"
                               "  cab-manager install poli-shhhhh --force   # reinstall")
    sp.add_argument("plugins", nargs="+", help="plug-in ids to install")
    sp.add_argument("--version", help="install this exact version instead of the newest stable")
    sp.add_argument("--beta", action="store_true", help="allow beta-channel builds")
    sp.add_argument("--force", action="store_true", help="reinstall even when already installed")

    sp = sub.add_parser("update", help="update the runtime and all plug-ins",
                        formatter_class=fmt,
                        description="With no arguments: refresh the bridge runtime when its "
                                    "source changed (a package upgrade; never provisions a "
                                    "runtime when nothing is installed) and update all "
                                    "installed plug-ins to the newest stable build (or beta "
                                    "with --beta). With plug-in arguments, updates only those.",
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
    sp.add_argument("--columns",
                    help="comma-separated columns to show: id,name,version,fmt,ident,arch,"
                         "source,description (default: id,name,version,fmt,ident,source; "
                         "description reads the config file)")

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
