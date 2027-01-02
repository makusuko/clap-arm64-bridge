# clap-arm64-bridge

Run **aarch64 (ARM64) and armv7 (32-bit ARM) Linux VST2 and CLAP plug-ins
(such as the Open MPC plug-ins built for Akai MPC OS standalones) on an
x86_64 Linux, Windows or macOS host**, inside any CLAP-capable DAW
(Bitwig, Reaper, Ardour, …) or CLAP host, the way
[yabridge](https://github.com/robbert-vdh/yabridge) runs Windows VSTs
under Wine: a native plug-in on the host side, the real plug-in in a
separate process, audio and control over shared memory. armv7 plug-ins
run on Linux only (qemu-arm); Windows and macOS host aarch64 plug-ins.

## Status

- **Linux (qemu-user transport): tested on real systems** (aarch64):
  developed on x86_64 Linux, installed and used in a real DAW (Bitwig);
  CI runs the full suite on Debian bookworm. armv7/32-bit (qemu-arm) is
  covered by the same full suite plus a real armv7-only plug-in
  (TinyFreaky, in the `./build.sh real` defaults); running an armv7
  payload in a real DAW is still pending.
- **Windows and macOS ports: proof of concept.** The host-side code is
  proven under [Wine](https://www.winehq.org/) (Win32 transport test,
  `./build.sh wintest`) and [Darling](https://www.darlinghq.org/) (full
  macOS stack: installer, installed bundle, VM launch, plug-in,
  `tests/darling-frontend-test.sh`), but **neither port has been tested on
  a real Windows or macOS system**. The Windows transport additionally
  needs a patched qemu build (see Known limitations).
- **LLM disclosure:** developed with LLM assistance (Mistral Vibe,
  Mistral AI); all code is human-reviewed and tested.

```
 DAW (x86_64)                    host process                 qemu-user process (aarch64)
 ┌───────────────┐      ┌──────────────────────────┐      ┌─────────────────────────────┐
 │ clap-arm64-   │      │ BridgeInstance           │      │ bridge_aarch64              │
 │ bridge.clap   │─────▶│  memfd + futex protocol  │─────▶│  dlopen("plugin.so")        │
 │ (CLAP front)  │◀─────│  (bridge_protocol.h)     │◀─────│  VST2 host callback         │
 └───────────────┘      └──────────────────────────┘      │  processReplacing()         │
                                                          └─────────────────────────────┘
         native x86_64          shared memory, same page on both sides        emulated aarch64
```

The DAW only ever sees a native x86_64 CLAP plug-in. The guest plug-in runs
under `qemu-aarch64` (aarch64 payloads) or `qemu-arm` (armv7 payloads)
user-mode emulation; both processes map the same memfd,
so the kernel keys the shared futexes on the file page and a wake on one side
reaches the other, across the emulation boundary. The front-end picks the
arch from the plug-in's ELF header (config key `arch` overrides).

A native VST2 front-end also exists (`src/host/vst2_entry.cpp`, built as
`build/x86_64/cab-vst2.so`): a VST2 plug-in that hosts one VST2 guest, so
VST2-only DAWs (Ableton Live) can load bridged plug-ins without a CLAP
host. It fills its effect struct from install-time metadata and starts the
guest lazily on the first opcode that needs live state -- a DAW plug-in
scan launches no emulator (mains-off and program selection before start
only record). cab-manager does not install this wrapper yet; VST2 payloads
still get CLAP front-ends.

The command protocol is at v3 (magic `CAB3`): fixed-width fields only,
layout-diffed across x86_64/aarch64/armv7/MinGW. v3 added the commands and
fields the native VST2 wrapper needs (static identity queries, bank/program
chunk selection, direct sample position and time signature, a guest-to-host
automation ring) and grew the state area to 2 MiB. Plug-in-initiated
automation reaches the host as CLAP parameter/gesture events on `out_events`
(the ring carries the exact index/value pairs; no per-parameter rescan
storms). A version mismatch is signaled through fixed header words (the
guest checks the magic on a one-page mapping, writes its magic and a marker
into i4/i5, and exits before mapping the full block) so the host can tell it
apart from a launch race and ask for a DAW restart instead of retrying.

**Second transport (system VM, the Windows path).** Where qemu-user does not
exist (Windows), the same protocol runs inside `qemu-system-aarch64`: a minimal
aarch64 Linux guest boots the same `bridge_aarch64` binary, and the shared
block lives in an ivshmem PCI BAR backed by a host file both sides map.
Futexes cannot cross that boundary, so both sides **poll** the sequence words
(`bridge_aarch64 --map PATH` on the guest, the polling transport in
`BridgeInstance` on the host). The front-ends configure a **serial wake**
channel by default: a virtconsole (`/dev/hvc0`) whose chardev is a UDP socket on
localhost lets the guest block on a tty read instead of spinning (the host
sends one-byte wake datagrams after each command publish). Measured under
TCG: an idle VM drops from ~100% of one host core to under 1%. The BAR maps as
device memory on arm64, so the
guest bounces bulk data through normal-memory buffers. The protocol struct is
identical; only the transport differs. On Windows the front-end is a MinGW
DLL: it creates the backing file in the temp dir, pre-sizes it to the ivshmem
region, and launches `qemu-system-aarch64.exe` itself with `CreateProcess`,
no server, no manual steps. `tests/vm-test.sh` proves the transport on Linux,
`tests/win-test.sh` proves the Win32 host side (file mapping + CreateProcess +
spin) end to end under Wine.

## Status

Working end to end (see `./build.sh test`), validated with the official
[clap-validator](https://github.com/free-audio/clap-validator):

- CLAP front-end with `clap.params` (names, values, automation events,
  value-to-text/text-to-value), `clap.state` (VST2 chunks), `clap.audio-ports`,
  `clap.note-ports`, `clap.latency`, `clap.tail`, and **presets**: the plug-in's
  VST2 programs are exposed through `clap.preset-discovery-factory/2` +
  `clap.preset-load/2` (PLUGIN-kind location, load key = program index).
- Note on/off/choke and raw MIDI events forwarded as VST2 MIDI events;
  transport (playing, ppq position, sample position, tempo) forwarded to
  `audioMasterGetTime`. Wildcard note-offs (CLAP -1 channel/key/note_id)
  expand to the matching active notes.
- Parameter text conversion is robust across plug-in conventions:
  `effString2Parameter` (verified by round trip), then a cached display-text
  map sampled over the value range (stores the value actually read back, so
  stepped/snapping plug-ins round trip), then a numeric fallback. All probes
  are **atomic single bridge commands** (set, read, restore child-side), so
  automation can never be clobbered by a text conversion.
- State loads request a params rescan (`request_callback` + on-main-thread
  `clap_host_params.rescan`) when values change, per the CLAP contract.
- Verified against a test VST2 gain plug-in built for both architectures:
  the bridged aarch64 output matches the native x86_64 output **bit for bit**.
- The protocol struct layout is verified identical on x86_64, aarch64,
  armv7 **and Windows (MinGW)** at build time (`tests/layout_dump.c`,
  diffed by `build.sh`; the MinGW dump runs under Wine).
- **Windows host side**: the front-end cross-builds with MinGW
  (`./build.sh windows`) and runs the system-VM transport natively,
  `CreateFileMapping` for the shared block, `CreateProcess` for
  qemu-system-aarch64, spin-wait on the reply word. Proven end to end under
  Wine (`./build.sh wintest`): open, params, audio and state all pass.
- **RAM-backed transport** for hosts whose qemu has no ivshmem (macOS):
  the whole guest RAM is a host-visible backing file
  (`memory-backend-file,share=on`), the guest's `cab_shm.ko` carves the
  shared block out of that RAM and maps it as `/dev/cab_shm`, and the
  guest init hands the block's physical address to the host through a
  small rw 9p control share. Proven end to end with the full bridge
  suite both on Linux qemu (`tests/ram-test.sh`) and on **macOS qemu
  10.2 running under Darling** (`tests/darling-test.sh`).
- **macOS front-end**: `./build.sh macos` cross-builds the front-end with
  zig as a **universal2** (x86_64 + arm64) Mach-O inside a `.clap`
  bundle (`Contents/MacOS` binary + `Contents/Info.plist`). With a
  runtime dir configured it launches qemu-system-aarch64 itself with
  the RAM-backed transport (`-machine virt,accel=hvf:tcg,memory-backend=mem`
 : HVF on Apple Silicon when the qemu build has it, TCG otherwise).
  Proven **full stack under Darling** (`tests/darling-frontend-test.sh`):
  install.command provisions the per-user layout, the installed bundle
  loads from its bundle path, and params/audio/state all pass through
  the bridged plug-in. Wrappers install into
  `~/Library/Audio/Plug-Ins/CLAP` as bundles; the runtime lives in
  `~/Library/Application Support/ClapARMBridge`.
- `cab-manager`: browse the Open MPC catalog and install aarch64 and armv7
  plug-ins
  into `~/.clap` on Linux, `%LOCALAPPDATA%\Programs\Common\CLAP` on
  Windows or `~/Library/Audio/Plug-Ins/CLAP` on macOS (as .clap bundles),
  yabridgectl-style (below).

### clap-validator results (current upstream source)

| Plug-in | Result | Notes |
|---|---|---|
| test gain (fixture) | 39 passed, 0 failed | 5 skips: unimplemented extensions (audio-ports-config, double processing, …) |
| CLAP test plug-in (fixture, CLAP guest mode) | 39 passed, 0 failed | same front-end, CLAP pass-through mode |
| Grit In 0.2.1 | 39 passed, 0 failed | real Open MPC plug-in, incl. presets |
| Arena 100 1.0.0 | 39 passed, 0 failed | real Open MPC plug-in, incl. presets |
| 6W6 1.3.2 (89 params) | 35 passed, 3 failed | the 3 failures are 6W6's own state chunk: it does not store all params and its chunk bytes/size are non-deterministic between runs (verified by direct bridge debugging) |
| Daemon Listen 1.0.1 | 34 passed, 5 failed | plug-in has no state chunk at all |
| Melodee Modules 0.2.0 (CLAP guest) | 36 passed, 2 failed | failures are plug-in-side, reproduced without the bridge: factory sound loaded on create (param defaults), crash at 1234.57 Hz (contained by the bridge); see `tests/fixtures/melodee-modules/README.md` |

> **Note on the prebuilt clap-validator 0.4.1 binary**: it has a self-deadlock
> in `begin_preset` (the `result` mutex guard is held across `flush_preset()`,
> which locks it again): any plug-in declaring **more than one** container
> preset hangs its preset-discovery tests for 45 s. Fixed upstream (the lock is
> now scoped); build from source to get the fix:
> `git clone https://github.com/free-audio/clap-validator && cd clap-validator && cargo build --release`
> (or `podman run --rm -v $PWD/clap-validator:/src -w /src docker.io/library/rust:1-bookworm cargo build --release`, run from the parent directory of the clone).
> Run validations **sequentially**: concurrent runs starve each other's
> emulated plug-ins and cause spurious timeouts.

## CLAP guest plug-ins

Besides VST2, the guest hosts **aarch64 Linux CLAP plug-ins** (`.clap`
ELF files, e.g. [melodee-modules](https://github.com/keremimo/melodee-modules)
or plug-ins built with the
[sample-plugin-sdk](https://github.com/keremimo/sample-plugin-sdk)). The
guest detects the format by entry symbol (`clap_entry` vs `VSTPluginMain`);
the front-end learns it from the OPEN reply and switches to the CLAP pass-
through mode:

- Parameter **ids, ranges, defaults and flags pass through unchanged**
  (VST2 guests are normalized to 0..1 indices instead); `value_to_text` /
  `text_to_value` call the guest plug-in directly.
- **Events cross losslessly**: note ids, per-note channels/keys, double
  velocities and param cookies survive (VST2 guests get 4-byte MIDI
  translation with wildcard expansion). Param automation is sample-accurate
  in both modes' event carrier; note expressions and gestures are not
  bridged.
- **State** is the plug-in's own `clap.state` blob; plug-ins without the
  extension get a guest-synthesized parameter dump, so save/load always
  works. CLAP guests have no programs: presets travel as DAW state.
- **Identity**: a CLAP payload keeps its own CLAP id verbatim as the
  front-end id (config key `clap_id`, written by cab-manager from the
  catalog/release manifest), so projects transfer with the exact identity.
- Lifecycle maps 1:1 (`activate`/`start_processing`/`reset`/...), latency
  and tail extensions pass through, note input ports are mirrored from the
  guest, and guest host callbacks (params rescan, restart, latency change)
  are deferred to the host through a request word published with each
  command reply.

Limits (CLAP guests): the first plug-in of a multi-plug-in bundle; one
audio port per direction, up to 8 channels; note inputs only (no note
outputs, no plug-in-to-host events); no thread-pool/timer/posix-fd host
extensions; no GUI; param module strings dropped.

`bridge_aarch64 --describe PLUGIN` prints a payload's format and identity
(used by cab-manager and the tests). cab-manager installs CLAP payloads
from catalogs whose version carries an `assets.clap` zip plus a `clap_id`
(VST2 `assets.aarch64` keeps priority when a version ships both); the
`list` output shows the format and the identity key.

## armv7 (32-bit) plug-ins

Many Open MPC catalog plug-ins ship **armv7 (armhf, 32-bit) builds**
alongside or instead of aarch64 (128 of 708 catalog plug-ins are
armv7-only). On Linux these run the same way through `qemu-arm`:

- The protocol struct is fixed-width and lays out identically on armv7
  (verified by the build's layout diff), so no protocol change was
  needed; shared futexes cross the qemu-arm boundary like they do for
  qemu-aarch64.
- cab-manager prefers **aarch64** when a version ships both archs and
  falls back to `assets.armv7` (VST2 zips; no armv7 CLAP assets exist)
  when no aarch64 build exists. Updates keep the installed arch when
  the new version still offers it; when it does not, cab-manager
  announces the switch (the uid identity is unchanged).
- The runtime and the packages carry both bridges and sysroots:
  `bridge_aarch64` + `sysroot/` and `bridge_armv7` + `sysroot-armhf/`.
  The front-end selects qemu/bridge/sysroot from the config file's
  `arch` key (written by cab-manager) or the plug-in's ELF header.
- The description marker reads `[arm32] ` for armv7 plug-ins (`[arm64] `
  for aarch64); ids, names and file names stay 1:1 either way.
- **Windows and macOS do not support armv7**: their system-VM transport
  boots an aarch64 guest (qemu-system-aarch64 + arm64 kernel); a
  qemu-system-arm guest with a 32-bit armhf kernel would be needed.
  cab-manager refuses armv7 installs there with a clear message.

## Build

Requires: a C++ compiler, aarch64 and armv7 (armhf) cross compilers with
their libcs, and `qemu-aarch64` + `qemu-arm` (or just **podman**, which
this project uses by default):

```sh
./build.sh          # auto: podman (Debian bookworm image) when the local
                    # aarch64 sysroot is missing, else a local build
./build.sh podman  # force the container build (bookworm + cross toolchains)
./build.sh local   # build with the machine's own compilers
./build.sh test    # end-to-end tests with the fixture plug-in
./build.sh real    # tests with real Open MPC plug-ins (network; cached)
./build.sh validate # clap-validator over the built/installed plug-ins
./build.sh manager # build the cab-manager CLI
./build.sh windows # cross-build the Windows front-end + harness (MinGW)
./build.sh macos   # cross-build the macOS front-end bundle (zig, universal2)
./build.sh wintest # run the Windows transport test under Wine
```

`./build.sh macos` needs **zig** and **llvm-lipo** (override: `ZIG`,
`LIPO`); it produces `build/macos/clap-arm64-bridge.clap`
(universal2 bundle) and a universal2 `clap_host_test` for smoke tests.
The build strips at link time (`-Wl,-s`, before zig ad-hoc signs the
arm64 slice) and uses zig caches inside gitignored `build/`, so no
builder paths end up in the shipped binaries.

The podman build also exports the container's sysroots to
`build/aarch64-sysroot/` and `build/armv7-sysroot/`, trimmed to the
runtime set (ELF loader + versioned shared libraries, ~6 MB each; no
headers, binaries or static libs), so `./build.sh test` runs the bridged
binaries against the same libraries they were built with, on any host
with qemu-user.

## Testing

- `./build.sh test`: bridge end-to-end (bridged output vs the native x86_64
  build, bit for bit) over **both** transports (memfd+futex and the polling
  transport), for **both guest archs** (aarch64 via qemu-aarch64, armv7 via
  qemu-arm), the CLAP front-end host test, the protocol layout diff, and a
  state round trip. Everything must print `RESULT: ALL PASS`.
- `tests/vm-test.sh GUEST_IMAGE_DIR`: the system-VM path: boots an aarch64
  guest under qemu-system-aarch64 with an ivshmem shared region and runs the
  same bridge test suite through the polling transport. The test plug-in
  reaches the guest through the same read-write 9p share (`/plugins`, the
  plug-in's own payload tree) the Windows front-end uses for installed
  plug-ins. Build the image with
  `tools/build-guest-image.sh [OUTDIR]` (default `build/guest-image/`;
  downloads the Debian arm64 kernel, cross-compiles `tools/guest/init.c`
  and `tools/guest/cab_shm.c` against that kernel's headers, packs the
  bridge, runtime libs, the 9p module chain and `cab_shm.ko`); the
  directory needs `vmlinuz`, `initramfs.cpio.gz` and `size.txt`
  (power-of-two region size).
- `tests/ram-test.sh GUEST_IMAGE_DIR`: the **RAM-backed transport**: the
  guest RAM itself is the host-visible backing file, `cab_shm.ko` carves
  the shared block out of it (no ivshmem needed), and the guest hands the
  block address to the host through a rw 9p control share (`cabctl`).
  Same suite, same guest image as vm-test.sh.
- `tests/darling-test.sh [GUEST_IMAGE_DIR]`: the RAM-backed suite with
  the guest on **macOS qemu inside Darling** (see the script header for
  the prerequisites); the host side runs natively on Linux.
- `tests/darling-frontend-test.sh`: the **macOS front-end full stack**
  under Darling: install.command provisions the per-user layout, the
  installed universal2 bundle loads from its bundle path, and the
  front-end launches qemu and drives the plug-in (params, audio, state).
- `python3 tests/cab-manager-mac-test.py`: the cab-manager macOS layout
  and install branches (bundle wrappers, config files, runtime provisioning)
  under a temp root.
- `python3 tests/cab-manager-clap-test.py`: the cab-manager CLAP payload
  branch (local file:// catalog with an `assets.clap` zip, config file
  `clap_id`, registry format, list/remove) under a temp root.
- `./build.sh test` also runs the **CLAP guest** suite: `test_host_clap`
  (bridge level, memfd + polling transports) and
  `clap_frontend_clap_test` (front-end level: ids, ranges, text
  conversion, note ports, latency/tail, lossless note events, state round
  trip) against `tests/clap_test_plugin.c`, an aarch64 CLAP fixture.
- `tests/measure-cost.sh [N ...]`: the **Phase 0 cost measurement**:
  `multi_instance_test` loads the front-end .clap once and creates N
  instances in one process (the way a DAW does), reporting per-instance
  init (bridge boot) time, host/children RSS and idle CPU with all
  instances alive. Linux qemu-user transport; the front-end's system-VM
  path exists only on Windows/macOS, so VM numbers need those platforms.
- `tests/sandbox-test.sh` (also run by `./build.sh test`): proves the
  write confinement end to end: a probe binary exec'd as the bridge
  child attempts writes inside and outside the confined tree and reports
  what the kernel denied; skips on kernels without Landlock.
- `./build.sh wintest GUEST_IMAGE_DIR`: the same suite through the **Win32
  transport under Wine**: the MinGW `win-test.exe` maps the backing file with
  `CreateFileMapping`, launches the guest via `CreateProcess` and spins on
  the reply word. Wine cannot `CreateProcess` a Unix ELF and gives script
  children a non-waitable handle, so the test launches through two tiny
  harness helpers (a stay-alive PE launcher + a `Z:\`→Unix path-translating
  script); on real Windows the front-end launches qemu-system-aarch64.exe
  directly. Uses a dedicated `WINEPREFIX` (default
  `~/.cache/cab-wineprefix`, override with `CAB_WINEPREFIX`).
- `./build.sh real [plugin-id ...]`: installs real aarch64 and armv7
  plug-ins **through cab-manager itself** into `build/real-root/`
  (downloads cached there; default Open MPC set `poli-shhhhh` +
  `sinwarp` + `tinyfreaky` (armv7-only, proves the qemu-arm path with a
  real payload), override with `CAB_REAL_PLUGINS` or arguments), plus
  any local fixture catalogs
  under `tests/fixtures/*/catalog.json` (currently `melodee-modules`, a
  real aarch64 CLAP plug-in; a fixture's `payload-extra/` tree is merged
  into the release zip next to the payload file before install, e.g. its
  `.mmod` synth modules). Then
  runs against each installed front-end: the CLAP host smoke test,
  parameter enumeration, a state save/load round trip, and a chunk
  byte-reproducibility check (`state_tool repro`: save+save and
  save+load+save must be identical). clap-validator also runs when
  available; its failures on real plug-ins are reported, not fatal: real
  plug-ins have their own chunk quirks (a validator crash/timeout is
  fatal).
- `./build.sh validate [extra .clap ...]`: clap-validator over the built
  front-end and installed plug-ins; skips cleanly when not installed.
- CI (`.github/workflows/ci.yml`) runs build + test + real in a Debian
  bookworm container on every push and pull request.

### Building clap-validator

The prebuilt 0.4.1 binary has the preset-discovery self-deadlock described
above; build from source instead:

```sh
git clone https://github.com/free-audio/clap-validator
cd clap-validator && cargo build --release
# or without a local cargo:
podman run --rm -v $PWD:/src -w /src docker.io/library/rust:1-bookworm cargo build --release
```

Then either put `target/release/clap-validator` on `PATH`, set
`CLAP_VALIDATOR=/path/to/clap-validator`, or place it at
`/tmp/clap-validator-src/target/release/clap-validator` (auto-detected).
Run validations **sequentially**.

Artifacts:

| Path | What |
|---|---|
| `build/x86_64/clap-arm64-bridge.clap` | the CLAP front-end (load this in the DAW) |
| `build/x86_64/bridge_aarch64` | the aarch64 bridge process (keep next to the .clap) |
| `build/x86_64/bridge_armv7` | the armv7 bridge process (qemu-arm) |
| `build/aarch64/test_gain.so` | the aarch64 test plug-in |
| `build/armv7/test_gain.so` | the armv7 test plug-in |
| `build/windows/clap-arm64-bridge.clap` | the Windows front-end (MinGW DLL) |
| `build/windows/win-test.exe` | the Windows transport test harness |

## Use

### Windows

`packaging/build-windows-zip.sh [QEMU_WIN_DIR]` produces
`dist/clap-arm64-bridge-<ver>-win-x86_64.zip`: the MinGW front-end, the
guest image, cab-manager and an `install.bat`. On the Windows machine:

1. Run `install.bat`: provisions `%LOCALAPPDATA%\ClapARMBridge\runtime`
   (front-end, guest kernel + initramfs, qemu when bundled via
   `QEMU_WIN_DIR`; otherwise copy `qemu-system-aarch64.exe` + its DLLs
   from a *patched* Windows qemu build into that runtime dir: stock
   builds such as qemu.weilnetz.de/w64 lack the required features, see
   Known limitations).
2. `cab-manager.bat install <plugin-id>`: installs per-plug-in
   front-ends + config files into `%LOCALAPPDATA%\Programs\Common\CLAP`
   (needs Python 3 with the py launcher). All cab-manager commands work
   on Windows; everything per-user lives under
   `%LOCALAPPDATA%\ClapARMBridge` (runtime, plugins, cache, registry).
3. Rescan the DAW's plug-in list. The first load boots the guest (a few
   seconds); each plug-in instance runs its own VM, and the guest mounts
   the plug-in's own payload directory read-write over 9p at `/plugins`.

### macOS

`packaging/build-macos-pkg.sh [QEMU_MAC_DIR]` produces
`dist/clap-arm64-bridge-<ver>-macos.tar.gz` plus a compressed `.dmg`
(hdiutil on macOS; on Linux via libdmg-hfsplus, verified by extract
round-trip): the universal2 front-end bundle, the guest image,
cab-manager and an `install.command`. On the Mac:

1. Extract and run `install.command`: provisions
   `~/Library/Application Support/ClapARMBridge` (runtime + cab-manager;
   qemu from the payload, `QEMU_MAC_DIR`, or Homebrew: `brew install
   qemu` otherwise). Homebrew's fixed prefixes make this
   zero-configuration: the installer auto-detects qemu at
   `/opt/homebrew/bin` (Apple Silicon) or `/usr/local/bin` (Intel,
   both Homebrew, per-user) and `/opt/local/bin` (MacPorts,
   system-wide). Manual installs are not auto-detected: copy the
   binary into the runtime dir. `QEMU_MAC_DIR`
   must hold a self-contained qemu: a Homebrew bottle references its
   Cellar dylibs by absolute path, so a copied bottle qemu launches
   only on Macs with Homebrew at the same prefix.
2. `"$HOME/Library/Application Support/ClapARMBridge/cab-manager"
   install <plugin-id>` (quote the path: it contains a space),
   installs per-plug-in wrapper **bundles** + config files into
   `~/Library/Audio/Plug-Ins/CLAP`.
3. Rescan the DAW's plug-in list. Unsigned build: Gatekeeper may warn
   on first load (right-click > Open).

### Easy path: cab-manager (one CLI for catalog + installs)

`./build.sh manager` produces `build/cab-manager`, a single-file executable
CLI (python zipapp, stdlib only) that covers both browsing the Open MPC
catalog and yabridgectl-style install/update:

```sh
./build/cab-manager available                   # list everything in the catalog
./build/cab-manager available --arch aarch64   # ...only what the bridge can run
./build/cab-manager available --arch armv7      # ...only 32-bit ARM builds
./build/cab-manager search 606                 # browse the catalog
./build/cab-manager search 606 --columns id,name,description
./build/cab-manager info tr-6w6                # versions, payload availability
./build/cab-manager install tr-6w6             # download + install into ~/.clap
./build/cab-manager update                     # runtime (if stale) + all plug-ins
./build/cab-manager list                       # installed + source + updates
./build/cab-manager list --columns id,arch,description
./build/cab-manager remove tr-6w6
./build/cab-manager runtime --from "$PWD/build" # optional: manually (re)install
                                                # the runtime (automatic on first install)
```

`search`/`available` show `id,name,kind,version,arch` by default (license
is opt-in); `--columns` picks any of `id,name,kind,version,arch,license,
author,description` (description = the catalog summary, truncated).
`list` defaults to `id,name,version,fmt,ident,source` and additionally
offers `arch` (from the registry) and `description` (read from the
front-end config file).

`list` shows each installed plug-in's **source**: `openmpc` (installed from
the Open MPC catalog), `local file` (installed from a `--catalog file://...`
catalog), or `manual` (a front-end in `~/.clap` that cab-manager did not
install: its config file is read for name/uid when present). Legacy
installs without a recorded source are inferred from catalog membership.

On the first `install`/`update`, the runtime (both bridges, both sysroots,
front-end) is copied **automatically** into
`~/.local/share/clap-arm64-bridge`, from the packaged location
`/usr/lib/clap-arm64-bridge` (RPM/DEB), a prefix/tarball install, or the
project build dir. The runtime records a hash of its core components as
installed (Linux: bridges + front-end; Windows: qemu-system-aarch64.exe +
guest image + front-end; macOS: guest image + front-end; sysroots
excluded) in a `.runtime-source` marker; when the source changes (a package upgrade or a
rebuilt project dir), the next `install`/`update` **refreshes the runtime
and all installed front-ends automatically** in one transaction. A runtime
whose marker names another source (`cab-manager runtime --from ...`) is
left alone; a pre-0.8.1 runtime without a marker is adopted when it matches
the source, otherwise refreshed once with an announcement. `cab-manager
update` with no arguments refreshes a stale runtime even when no plug-ins
are installed (it never provisions one there); with plug-in arguments it
updates only those. `cab-manager runtime` re-runs the copy manually at any
time. The Linux front-end also checks freshness itself once per plug-in
module at load (same hash comparison against the marker) and spawns
`cab-manager [--root R] runtime --if-stale --from <source>` when stale, so
a DAW session picks up a package upgrade without any manual command;
concurrent spawns serialize on the manager's root lock and only the first
copies. `--if-stale` never provisions or adopts a runtime without a marker,
so the spawn is side-effect-free when the manager's root differs from the
front-end's. A mid-session refresh takes full effect after a DAW restart
(the protocol magic check fails cleanly if a refresh lands between
front-end and bridge versions). On Windows/macOS the hash covers the core
files only: Windows detects a qemu-system-aarch64.exe update but not its
DLLs; macOS detects no qemu update at all (qemu comes from Homebrew).
Run `cab-manager runtime` after upgrading qemu there).

How an install works: the manager reads the catalog
(`https://open-mpc.github.io/catalog.json`), picks the newest stable version
with an `aarch64`, `clap` or `armv7` asset (aarch64 preferred when a version
ships several), downloads the release zip, verifies its sha256,
unpacks the **whole plug-in folder** (engines find their data next to the
`.so`), and registers a per-plug-in front-end in `~/.clap`: a copy of
`clap-arm64-bridge.clap` plus a `<name>.clap.conf` file. The CLAP plug-in
id carries the plug-in's **real VST2 uid** from the guest build's manifest
(e.g. `dev.clap-arm64-bridge.4772496e` for Grit In), so the host plug-in
keeps the MPC plug-in's identity and projects transfer. The config file
records the guest arch (`arch = aarch64|armv7`) and the matching
bridge/sysroot/qemu paths. Rescan the DAW's plug-in list after installing.

CLAP payloads install the same way from catalogs whose version carries an
`assets.clap` zip (an aarch64 `.clap` inside) plus a `clap_id` (the plug-in's
own CLAP id, in the release manifest or the catalog version); the config file
gets `clap_id = ...` instead of `uid = ...` and the front-end id is that CLAP
id verbatim. A version shipping both assets installs the VST2 one. Local
catalogs (`--catalog file://...`) work for CLAP payloads too.

### State and project transfer (x86_64 host ↔ arm MPC)

The `clap.state` blob **is the plug-in's raw VST2 chunk**, passed through
verbatim in both directions, for plug-ins with VST2 chunk support.
Chunk-less plug-ins fall back to a bridge-specific parameter/program blob
(CABP magic) that is host-only and not MPC-transferable. Because the host runs the *same aarch64 binary*
that runs on the MPC (emulated), the chunk bytes are identical on both sides:
a state saved on the host loads on the MPC and vice versa. Parameter ids are
the VST2 indices and values are normalized 0..1 on both sides, so automation
maps 1:1 as well. DAW projects wrap the blob in their own format: extract it
with `state_tool`:

```sh
./build/x86_64/state_tool ~/.clap/Grit-In.clap params            # list params
./build/x86_64/state_tool ~/.clap/Grit-In.clap save /tmp/grit.state
./build/x86_64/state_tool ~/.clap/Grit-In.clap load /tmp/grit.state
./build/x86_64/state_tool ~/.clap/Grit-In.clap roundtrip          # self-test
```

Caveat: the chunk's *contents* are the plug-in's own serialization: plug-ins
that don't store all params in their chunk (e.g. 6W6) behave the same on the
MPC and the host. Plug-ins with **no chunk at all** fall back to a host-side
blob (magic `CABP`: program index + all parameter values), so their state
still persists through the DAW.

CLAP guests keep their own state format end to end: the `clap.state` blob is
the guest plug-in's own serialization (or a guest-synthesized parameter dump
when it has no state extension), parameter ids and values are the plug-in's
real ones on both sides, and the front-end id is the plug-in's own CLAP id,
so a project saved on the host references the same identity the MPC-side
CLAP host uses.

### Identity and markers in the DAW

The CLAP descriptor `id` is the project identity and never carries a marker:
CLAP guests keep their own id verbatim, VST2 guests embed the device
uniqueId. The display name and the file names also stay 1:1 with the
device, on purpose: `.flp` matches plug-ins by name (no stable id exists),
and `.dawproject` imports synthesize the plug-in path from the device name,
so a name marker would break project resolution in both directions.

The marker lives in the `description`, which no project format resolves by.
Tiers, first match wins:

1. The guest's own description (config file `description` key). cab-manager
   extracts it at install time by running `bridge_aarch64 --describe`
   under qemu-user against the freshly extracted release zip (Linux only,
   needs `qemu-aarch64` on PATH; Windows/macOS and qemu-less hosts never
   get this tier). The front-end descriptor is static, so a live guest
   query cannot work. A description equal to the plug-in name is dropped
   (the kind tier carries more information). Trust note: this runs the
   payload briefly as the user at install time, like loading it in a DAW;
   opt out with `CAB_DESCRIBE=0`.
2. The catalog kind (config file `type` key): `[arm64] <name>, bridged, <kind>`.
3. The bridge itself: `[arm64] <name>, bridged by clap-arm64-bridge <version>`.

```
[arm64] Polyphonic synth with two oscillators and a filter
[arm64] Shhhhh, bridged, effect
[arm64] Some Plug-in, bridged by clap-arm64-bridge 0.7.0
```

A plug-in whose factory is empty in the shipped zip (melodee-modules
before any `.mmod` module exists) yields no descriptor to read at install
time, so it gets tier 2; the description is extracted from the release
zip, not from the installed folder, so later module installs do not
change it. Config files written by 0.6.0 lack the `type`/`description`
keys and show tier 3 until refreshed: run `cab-manager update --force`
(or reinstall) after upgrading.

`vendor` is fixed `clap-arm64-bridge` as well, so DAW vendor grouping
separates bridged plug-ins. `.als` sets reference VST2 uniqueIds and VST3
class ids, not names, but Ableton Live hosts no CLAP plug-ins, so bridged
plug-ins would need a VST3 front-end (not implemented) for `.als`
transfer regardless of markers.

### Manual path: environment variables

Point the front-end at the aarch64 or armv7 VST2 `.so` to host, through
environment variables (a bridged plug-in has no GUI of its own yet):

```sh
export CAB_PLUGIN=/path/to/openmpc-plugin.aarch64.so   # required
export CAB_QEMU=qemu-aarch64                            # default; qemu-arm for armv7
export CAB_SYSROOT=$PWD/build/aarch64-sysroot           # default: /usr/aarch64-linux-gnu
export CAB_BRIDGE=$PWD/build/x86_64/bridge_aarch64      # default: next to the .clap
export CAB_ARCH=aarch64                                 # optional; default: detected
from                                                    # the plug-in's ELF header
export CAB_TRACE=1                                     # optional lifecycle trace
```

`CAB_TRACE` (or the config file key `trace = 1`, which also works for
Finder/Dock-launched DAWs that inherit no shell environment) enables an
opt-in lifecycle trace: one file per process (`<tmp>/cab-trace-<pid>.log`
by default, or `trace = <path>`), created 0600 with O_NOFOLLOW, single
write() per line with a size cap, never called from audio-thread
callbacks (factory/provider calls from indexer threads are
mutex-serialized). Events: module init, instance create/init/destroy
with boot duration, activate/deactivate, preset provider lifecycle,
guest death cause. Home-directory prefixes are redacted; do not commit
raw traces. Off by default.

Then install `clap-arm64-bridge.clap` into the DAW's CLAP path
(`~/.clap/` for Bitwig) and rescan. The DAW shows the bridged plug-in's
parameters in its generic plug-in UI.

For a real Open MPC plug-in, use an **aarch64 (Gen2) build** and a sysroot
with a glibc new enough for it: the bookworm sysroot exported by the build
works for plug-ins built against glibc ≤ 2.36. Plug-ins that need MPC OS
specifics (the MPC screen skin, Q-Link display updates) lose those here; the
audio engine, parameters and state chunks carry over.

## Packages

`packaging/build-packages.sh [rpm|deb|tar|all]` builds installable packages
in podman containers. The x86_64 front-end is compiled **inside each target
image**, so every package gets that distro's glibc baseline:

| Package | Built on | glibc baseline | Install |
|---|---|---|---|
| `dist/*.rpm` | Rocky Linux 8 | 2.28: EL8/EL9, Fedora, recent openSUSE | `sudo dnf install dist/*.rpm` |
| `dist/*.deb` | Debian bookworm | 2.36 | `sudo apt install ./dist/*.deb` |
| `dist/*-linux-x86_64.tar.gz` | bookworm | 2.36 | extract, then `./install.sh [PREFIX]` (default `~/.local`) |
| `dist/*-macos.tar.gz` (+ `.dmg`) | this host (zig) | n/a (Mach-O) | extract, run `install.command` |

The macOS package is built by `packaging/build-macos-pkg.sh [QEMU_MAC_DIR]`
(needs `./build.sh macos` + the guest image): payload tar.gz everywhere,
plus a compressed `.dmg` (UDIF/zlib, the hdiutil UDZO format): via
`hdiutil` on macOS, or on Linux via `tools/make-dmg.sh` (mkfs.hfsplus +
libdmg-hfsplus from `tools/build-libdmg.sh`, pinned; needs hfsplus-tools
on Fedora; Debian bookworm has no mkfs.hfsplus package). Every
Linux-built image is verified by round-trip (fsck + extract + diff
against the payload) before the script finishes, so filesystem-level
corruption fails here instead of on a user's Mac. `install.command` provisions
`~/Library/Application Support/ClapARMBridge` per user; wrappers install
into `~/Library/Audio/Plug-Ins/CLAP` as `.clap` bundles. qemu comes from
the payload, `QEMU_MAC_DIR`, or Homebrew on the target Mac.

The three Linux packages carry the same payload: the CLAP front-end, `bridge_aarch64`, the
aarch64 sysroot (trimmed), `cab-manager`, man pages (`cab-manager(1)`,
`clap-arm64-bridge(7)`) and the README/LICENSE. Requirements: `qemu-user`
(qemu-aarch64) and python3 (3.6+: cab-manager is compatible with EL8's
stock interpreter). The per-user runtime is provisioned
automatically on the first `cab-manager install` (from
`/usr/lib/clap-arm64-bridge`); run `cab-manager runtime` manually to refresh
it after a package upgrade.

Notes: minimal container images (docker library fedora/debian)
strip man pages at install time (`tsflags=nodocs`, dpkg path-excludes); normal
systems keep them. The RPM excludes the bundled aarch64 sysroot from
rpm's automatic dependency generator: it is a private qemu runtime, not
system libraries.

**Windows**: `packaging/build-windows-zip.sh [QEMU_WIN_DIR]` builds
`dist/*-win-x86_64.zip` (front-end + guest image + cab-manager +
`install.bat`; see [Use → Windows](#windows)). The CI `windows` job
builds it and uploads it as an artifact.

## Known limitations

- **armv7 plug-ins are Linux-only.** The Windows/macOS system-VM transport
  boots an aarch64 guest; hosting armv7 payloads there needs a
  qemu-system-arm guest with a 32-bit armhf kernel (not implemented).
  cab-manager refuses armv7 installs on Windows/macOS with a clear message.
- **Plug-in writes are confined to the plug-in's own payload tree.** On
  every platform a bridged plug-in may write only inside the directory
  tree it ships in (its payload directory, data subdirectories
  included): the VM transports export exactly that directory read-write
  over 9p at `/plugins`, and the Linux qemu-user transport confines the
  bridge child with Landlock (write-class accesses only; reads, directory
  listings and exec stay unrestricted; verified end to end by
  `tests/sandbox-test.sh`). A plug-in that insists on writing elsewhere
  (e.g. `$HOME`) fails there; set `CAB_SANDBOX=0` to disable the Linux
  sandbox (kernels without Landlock, e.g. EL8's 4.18, degrade to no
  sandbox with a warning). Boundaries: the confined tree is the payload's
  parent directory, so an ad-hoc `CAB_PLUGIN` inside a shared directory
  exposes sibling files to writes (cab-manager installs use per-plug-in
  directories); install-time plug-in description runs unconfined; on the
  VM transports a plug-in cannot see sibling plug-ins' directories, so
  catalog `depends` chains that read a dependency's files do not work
  there yet. Shipped files stay writable inside the tree; making them
  read-only is possible hardening, not done (it would break plug-ins
  that update their own data files).
- **The RAM-backed transport is not implemented on Windows**: the Win32
  `BridgeInstance` rejects it (Windows uses ivshmem). macOS uses it;
  the minimal Windows qemu patch path (below) would use it instead of
  ivshmem.
- **macOS: unsigned build.** The package script emits a tar.gz +
  install.command everywhere and a compressed .dmg on macOS (hdiutil)
  and on Linux (libdmg-hfsplus via tools/make-dmg.sh, round-trip
  verified; still untested on a real Mac). Gatekeeper warns on first
  load of the unsigned bundle (right-click > Open). Also one VM per
  plug-in instance on macOS, like Windows.
- **Windows needs a patched QEMU build: the main open risk.** Verified
  against qemu master: `memory-backend-file` is compiled only for POSIX
  hosts (`system/physmem.c`), so stock Windows builds (e.g.
  qemu.weilnetz.de) have *no* host-visible guest RAM at all;
  ivshmem-plain additionally needs eventfd (qemu gitlab #666, open) and
  virtfs/9p is restricted to Linux/macOS/FreeBSD hosts. The Win32
  host-side transport itself is proven end to end under Wine
  (`./build.sh wintest`, Linux qemu). The minimal path is one contained
  qemu patch: port file-backed RAM to Win32 (MapViewOfFile): combined
  with the RAM-backed transport (cab_shm.ko, no ivshmem/eventfd), a
  per-plug-in initramfs overlay instead of 9p, and the serial wake
  channel (stock virtio-serial). Avoiding the patch entirely means
  rewriting the Windows transport as a pure stream protocol over
  virtio-serial (major rewrite, audio latency risk). Neither is
  implemented; testing on real Windows hardware is still pending.
- **Windows: one VM per plug-in instance.** Each loaded plug-in boots
  its own qemu-system-aarch64 guest (~512 MB, a few seconds on first
  load). A shared multi-instance VM (slot-based shared region) is
  designed-for but not implemented. Testing on real Windows hardware
  is still pending. Each qemu child is assigned to a process-wide job
  object with `KILL_ON_JOB_CLOSE` (created once per front-end module,
  never closed), so a crashed DAW kills its guest VMs; this is
  compile- and transport-tested under Wine, but the kill semantics
  themselves need verification on real Windows (under Wine the qemu
  process tree crosses the Wine/Unix boundary, so a kill test there
  cannot prove them). macOS uses qemu's
  `-run-with exit-with-parent=on`, which needs qemu >= 10.2.
- **Guest panics exit the VM.** All VM launches pass `panic=-1` (kernel
  cmdline) and `-no-reboot`: a guest kernel panic reboots at once and
  qemu exits instead of resetting, because a reset would re-run the
  initramfs and re-carve the shared block under the host's feet. The
  host observes the exit as a dead guest; the launch-race retry (fresh
  wake ports) only applies to guests that died before publishing their
  ready marker, never to a panic or crash mid-command.
- **No GUI extension**: the DAW's generic parameter UI is used.
- **CLAP guests**: first plug-in of a bundle only; one audio port per
  direction (up to 8 channels); note inputs only (no note outputs, no
  plug-in-to-host events); no thread-pool/timer/posix-fd host extensions;
  param module strings dropped; presets travel as DAW state (CLAP has no
  program concept); note expressions and param gestures are not bridged.
- **One audio port** per direction, up to 8 channels, 32-bit float audio only
  (no `data64`). Activation is **refused** for blocks over 16384 frames
  (processing cannot honor them; refusing beats truncating audio).
- **No note output** (VST2 MIDI out is not bridged); one note input port.
  `clap.reset` suspends/resumes the plug-in (clearing DSP state where the
  plug-in supports it) and releases all active notes plus all-notes-off
  (CC 123) on every channel (covers raw-MIDI voices).
- **Parameter changes are applied at block start**, not sample-accurately.
- **A mutex serializes command round trips** between the audio thread and
  the main thread; a lock-free multi-queue protocol is future work.
- **A command timeout kills the bridge process** (reusing the shared block
  while the child still runs would corrupt it); a dead bridge zeroes its
  outputs and `process` returns `CLAP_PROCESS_ERROR`.
- **qemu-user is not hard real-time**: emulation costs roughly 3–10× vs
  native, so use generous buffer sizes. Open MPC engines are written for
  modest MPC SoCs, so a modern x86_64 core usually has headroom.
- Plug-in crash isolation is per-process (the bridge dies, the DAW survives).
- Plug-in-side quirks pass through unchanged: state chunks that don't cover
  all params, non-deterministic chunk bytes, state-dependent display texts
  (e.g. 6W6) limit what any host can guarantee.

## Layout

```
include/vst2_abi.h         minimal VST2 declarations (no Steinberg SDK)
include/bridge_protocol.h  the shared-memory command protocol
include/bridge_sync.h      futex wait/wake helpers
src/bridge/bridge_main.c   the aarch64 bridge process (VST2 host side)
src/host/bridge_instance.* the native host side of the protocol
src/host/bridge_core.*     shared front-end core (settings, VM launch, bridge open)
src/host/clap_entry.cpp    the CLAP front-end plug-in
tests/test_plugin.c        a tiny VST2 gain plug-in (built for both arches)
tests/test_host.cpp        bridge end-to-end test, vs the native build
tests/clap_host_test.cpp   a minimal CLAP host driving the .clap
tests/layout_dump.c        protocol layout dump, diffed across arches
tests/state_tool.cpp       state chunk export/import tool (project transfer)
tests/real-plugins.sh      real plug-in tests (Open MPC + fixture catalogs)
tests/fixtures/            local catalogs + payload extras for real tests
tests/vm-test.sh           system-VM test (qemu-system + ivshmem + 9p share)
tests/ram-test.sh          RAM-backed transport test (guest RAM + cab_shm.ko)
tests/darling-test.sh      RAM-backed test through macOS qemu under Darling
tests/darling-frontend-test.sh  macOS front-end full-stack test under Darling
tests/cab-manager-mac-test.py   cab-manager macOS layout/install test
tests/win-test.sh          Win32 transport test under Wine (MinGW harness)
tests/validate.sh          clap-validator runner
tools/cab_manager.py       the catalog + install CLI (built into build/cab-manager)
tools/build-guest-image.sh builds the aarch64 guest image (kernel + initramfs)
tools/guest/init.c         guest /init: transport setup, 9p mounts, exec bridge
tools/guest/cab_shm.c      guest kernel module: RAM carveout + /dev/cab_shm
tools/guest/Makefile       kbuild makefile for cab_shm.ko
tools/darling/stubs.c      Darling dyld stub for the macOS qemu bottle
packaging/                 RPM/DEB/tarball packaging, man pages, install.sh
packaging/build-windows-zip.sh + packaging/windows/   Windows zip + install.bat
packaging/build-macos-pkg.sh + packaging/macos/       macOS payload + install.command
.github/workflows/ci.yml   CI: build + test + real (bookworm) and the Windows
                           job (MinGW build, Wine transport test, zip)
Containerfile              Debian bookworm build image (podman)
build.sh                   local / podman / manager / windows / macos /
                           wintest / test / real / validate
vendor/clap/               vendored CLAP headers (MIT, see vendor/VENDORED.md)
```

## Licenses and credits

This project's own code is LGPL-3.0-or-later (see LICENSE). The VST2 interface declarations
in `include/vst2_abi.h` are written from the interface's public,
long-documented layout (as reimplemented by VeSTige and FST); Steinberg's VST2
SDK is not used or redistributed. Hosted plug-ins keep their own licenses,
check each one before distributing (most Open MPC engines are
GPL-3.0-compatible). The CLAP headers are MIT, vendored in `vendor/clap/`.

The shared-memory + futex sequence protocol design is inspired by yabridge
(Wine VST bridge) and by the VST2 bridge in Melodee by Kerem Kiliç (Ellic
Studio, AGPL-3.0); this project's implementation is original code.
