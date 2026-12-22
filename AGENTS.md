# clap-arm64-bridge

Run aarch64 Linux VST2 plug-ins (e.g. Open MPC plug-ins for Akai MPC OS) on an
x86_64 Linux host inside CLAP-capable DAWs: a native CLAP front-end, the real
plug-in in a qemu-user process, shared memory + futexes between them. See
README.md for the architecture.

- Build: `./build.sh` (auto: podman/Debian bookworm when the local aarch64
  sysroot is missing), `./build.sh podman`, `./build.sh local`.
- Test: `./build.sh test` — bridge end-to-end + CLAP front-end tests on the
  host; both must print `RESULT: ALL PASS`. `./build.sh real` additionally
  installs real Open MPC plug-ins via cab-manager into `build/real-root/`
  (network, cached) and smoke/params/state-tests them;
  `./build.sh validate` runs clap-validator when available. CI
  (`.github/workflows/ci.yml`) runs build + test + real in bookworm.
- Packages: `packaging/build-packages.sh [rpm|deb|tar|all]` builds RPM
  (Rocky 8, glibc 2.28 baseline), DEB (bookworm) and a tarball in podman;
  the x86_64 front-end is compiled inside each target image. Keep the
  bundled aarch64 sysroot out of rpm's automatic provides/requires
  (private qemu runtime, not system libraries).
- The protocol struct (`include/bridge_protocol.h`) must lay out identically
  on x86_64 and aarch64; `build.sh` verifies this by diffing
  `tests/layout_dump.c` output across architectures. Only fixed-width fields
  in that struct, ever.
- FUTEX_WAIT blocks while the word *equals* the expected value: wait on the
  value just read, never on the value being waited for.
- The shared futexes must stay shared (non-PRIVATE): both processes map the
  same memfd and the kernel keys the futex on the file page, which is what
  lets wakes cross the qemu-user boundary.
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
  into the single-file `build/cab-manager` zipapp by `./build.sh manager`).
  Test it with `--root <tmp>` and `--catalog file://...` so nothing touches
  the real ~/.clap. The sidecar's `uid` must be the plug-in's real VST2
  uniqueId (hex, from the release manifest, catalog manifest as fallback) —
  the CLAP id derives from it so host and MPC identities match; reject
  installs without a valid uid. Installs stage into a temp dir and swap,
  so a failed reinstall keeps the previous files. A parent's `--version`
  never propagates to dependencies. Installs auto-provision the per-user
  runtime on first use (from /usr/lib/clap-arm64-bridge, a prefix install,
  or a project build dir).
- Four-space indentation. Conventional Commits.
