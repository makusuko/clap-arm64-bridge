# clap-arm64-bridge

Run aarch64 Linux VST2 plug-ins (e.g. Open MPC plug-ins for Akai MPC OS) on an
x86_64 Linux or Windows host inside CLAP-capable DAWs: a native CLAP front-end,
the real plug-in in a qemu-user process (Linux) or a qemu-system-aarch64 guest
(Windows), shared memory between them. See README.md for the architecture.

- Build: `./build.sh` (auto: podman/Debian bookworm when the local aarch64
  sysroot is missing), `./build.sh podman`, `./build.sh local`.
  Windows cross-build: `./build.sh windows` (MinGW; front-end DLL +
  win-test.exe + layout dump; static libgcc/libstdc++ so no MinGW runtime
  DLLs are needed). `./build.sh windows` also diffs the MinGW layout dump
  (run under Wine) against the native one.
- Test: `./build.sh test` — bridge end-to-end + CLAP front-end tests on the
  host; both must print `RESULT: ALL PASS`. `./build.sh real` additionally
  installs real Open MPC plug-ins via cab-manager into `build/real-root/`
  (network, cached) and smoke/params/state-tests them;
  `./build.sh validate` runs clap-validator when available. CI
  (`.github/workflows/ci.yml`) runs build + test + real in bookworm plus a
  `windows` job (MinGW build, Wine transport test, zip packaging).
- System-VM tests: `tools/build-guest-image.sh [OUTDIR]` builds the guest
  image (default `build/guest-image/`; downloads the Debian arm64 kernel
  over HTTPS with a pinned sha256 — override both via CAB_KERNEL_DEB_URL /
  CAB_KERNEL_DEB_SHA256 when bumping the kernel); `tests/vm-test.sh DIR` (Linux host
  side) and `./build.sh wintest DIR` (Win32 side under Wine) run the full
  bridge suite against it. Both stage the test plug-in into a host directory
  shared read-only over 9p at `/plugins` — the same path the Windows
  front-end uses for installed plug-ins — so the tests exercise the
  production plug-in path. The Wine harness needs two helpers (built by
  win-test.sh): a stay-alive PE launcher (Wine gives shebang-script children
  a handle that signals immediately, which would make the bridge's
  child-dead check misfire) and a `Z:\`→Unix path-translating script (Wine
  cannot CreateProcess a Unix ELF). On real Windows the front-end launches
  qemu-system-aarch64.exe directly. Wine file-mapping write-back is lazy:
  keep the process alive after writing the shared block (the spin does).
- Win32 transport (`#ifdef _WIN32` in bridge_instance.cpp/clap_entry.cpp):
  CreateFileMapping/MapViewOfFile for the shared block, CreateProcess for
  the guest, spin on the reply word with SwitchToThread. Command lines are
  built with MSVCRT-compatible quoting (quoteArg: backslashes double before
  quotes and the closing quote). The front-end allocates the backing file
  exclusively (CREATE_NEW + retry — each installed .clap is its own DLL
  with its own counter, so names must not collide across wrappers in one
  DAW process), pre-sizes it to the power-of-two ivshmem region in the temp
  dir and deletes it on unload (after waiting out TerminateProcess).
  **Open risk:** stock Windows qemu cannot run this transport — verified
  against qemu master: memory-backend-file is POSIX-only
  (system/physmem.c), so Win32 builds have no file-backed guest RAM;
  ivshmem-plain also needs eventfd (qemu#666, open) and virtfs/9p is
  Linux/macOS/FreeBSD-only. A patched build or a stream-transport
  rewrite (virtio-serial/slirp TCP) is needed. Documented in README
  Known limitations.
- Packages: `packaging/build-packages.sh [rpm|deb|tar|all]` builds RPM
  (Rocky 8, glibc 2.28 baseline), DEB (bookworm) and a tarball in podman;
  the x86_64 front-end is compiled inside each target image. Keep the
  bundled aarch64 sysroot out of rpm's automatic provides/requires
  (private qemu runtime, not system libraries). Windows:
  `packaging/build-windows-zip.sh [QEMU_WIN_DIR]` builds
  `dist/*-win-x86_64.zip` (front-end + guest image + cab-manager +
  install.bat; QEMU_WIN_DIR supplies qemu-system-aarch64.exe + DLLs,
  copied flat into runtime\).
- The protocol struct (`include/bridge_protocol.h`) must lay out identically
  on x86_64, aarch64 **and Windows (MinGW)**; `build.sh` verifies this by
  diffing `tests/layout_dump.c` output across architectures (the MinGW dump
  runs under Wine in `./build.sh windows`). Only fixed-width fields in that
  struct, ever.
- FUTEX_WAIT blocks while the word *equals* the expected value: wait on the
  value just read, never on the value being waited for.
- The shared futexes must stay shared (non-PRIVATE): both processes map the
  same memfd and the kernel keys the futex on the file page, which is what
  lets wakes cross the qemu-user boundary.
- Second transport (system VM / Windows path): `bridge_aarch64 --map PATH`
  mmaps the shared block from a file (an ivshmem BAR via sysfs
  `resource2` under qemu-system, or a plain file) and **polls** the sequence
  words; the host side is `BridgeInstance` with `shmPath` (polling) or
  `launchCmd` (qemu-system launch). No futexes cross that boundary — never
  add any. ivshmem facts: BAR2 is the shared memory, BAR0 is a 256-byte
  register block; the guest kernel needs the default highmem machine
  layout (mem64 window) to assign the 64-bit BAR, and maps it via
  `/sys/bus/pci/devices/*/resource2` with no driver. Because no driver
  binds the device, the guest must enable PCI memory decode first
  (pwrite 0x0006 at config offset 0x04) or every BAR read returns
  0xffffffff. The BAR maps as **device memory** on arm64: wide, unaligned
  or SIMD accesses fault, so no pointer into the block may escape to
  libc/plug-in code in --map mode — bulk data bounces through
  normal-memory buffers with aligned 32-bit copies (shm_read/shm_write
  in bridge_main.c). Scalar field accesses stay direct. `tests/vm-test.sh`
  runs the full bridge suite against a qemu-system guest this way.
  The guest image (`tools/build-guest-image.sh` + `tools/guest/init.c`)
  boots the Debian arm64 kernel, loads the 9p module chain
  (netfs, fscache, 9pnet, 9p, virtio_pci_legacy_dev, virtio_pci_modern_dev,
  virtio_pci, 9pnet_virtio — order follows the kernel build's depends)
  with finit_module and mounts the host plug-in share read-only at
  `/plugins` before exec'ing the bridge; a failed mount is a warning, not
  fatal (the baked-in test plug-in still runs).
- The exported `build/aarch64-sysroot` is a **runtime** prefix, trimmed by
  `trim_sysroot` in build.sh to the ELF loader + versioned shared libraries
  (~6 MB): no headers, binaries, static libs or sanitizers. Keep it that
  small — guest images and packages copy it.
- Sequence words (`request`/`reply`) are published with `__ATOMIC_RELEASE`
  and observed with `__ATOMIC_ACQUIRE` on both sides; payload fields are
  ordered against them. A command timeout kills the bridge child — never
  reuse the shared block while the child may still be running.
- Text-conversion probes are single atomic bridge commands
  (`PROBE_TEXT`/`PROBE_PARSE`: set, read, restore child-side) — never split
  them into separate host-side commands, or automation can interleave.
- `cab-manager runtime` refreshes installed front-ends: protocol/command
  changes invalidate stale .clap copies.
- Activation refuses blocks over `BRIDGE_MAX_FRAMES`; processing must never
  silently truncate audio.
- LGPL-3.0-or-later licensed own code; never vendor Steinberg's VST2 SDK — the ABI
  declarations in `include/vst2_abi.h` are written from the public layout.
- `tools/cab_manager.py` is the catalog + install CLI (stdlib only; built
  into the single-file `build/cab-manager` zipapp by `./build.sh manager`,
  python 3.6-compatible). Test it with `--root <tmp>` and
  `--catalog file://...` so nothing touches the real ~/.clap. The sidecar's
  `uid` must be the plug-in's real VST2 uniqueId (hex, from the release
  manifest, catalog manifest as fallback) — the CLAP id derives from it so
  host and MPC identities match; reject installs without a valid uid.
  Installs stage into a temp dir and swap, so a failed reinstall keeps the
  previous files. A parent's `--version` never propagates to dependencies.
  Installs auto-provision the per-user runtime on first use (from
  /usr/lib/clap-arm64-bridge, a prefix install, or a project build dir).
  Windows layout (`platform_layout("nt")`): wrappers into
  `%LOCALAPPDATA%\Programs\Common\CLAP`, everything else under
  `%LOCALAPPDATA%\ClapARMBridge` (runtime\, plugins\, cache\,
  installed.json, .cab-manager.lock). The nt root lock uses
  msvcrt.locking on byte 0 (fcntl/msvcrt are imported only inside their own
  branch — neither exists on the other platform); `rename_with_retry`
  retries locked-file renames on Windows only (a DAW maps loaded .clap
  files); the nt runtime install copies the whole source dir flat (a
  Windows qemu build needs its DLLs next to the .exe) after validating the
  four core files, and sidecars carry `runtime = <dir>` with empty
  bridge/sysroot/qemu keys.
- Four-space indentation. Conventional Commits.
