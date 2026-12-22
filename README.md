# clap-arm64-bridge

Run **aarch64 (ARM64) Linux VST2 plug-ins — such as the Open MPC plug-ins
built for Akai MPC OS standalones — on an x86_64 Linux host**, inside any
CLAP-capable DAW (Bitwig, Reaper, Ardour, …) or CLAP host, the way
[yabridge](https://github.com/robbert-vdh/yabridge) runs Windows VSTs under
Wine: a native plug-in on the host side, the real plug-in in a separate
process, audio and control over shared memory.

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

The DAW only ever sees a native x86_64 CLAP plug-in. The aarch64 plug-in runs
under `qemu-aarch64` user-mode emulation; both processes map the same memfd,
so the kernel keys the shared futexes on the file page and a wake on one side
reaches the other, across the emulation boundary.

**Second transport (system VM, the Windows path).** Where qemu-user does not
exist (Windows), the same protocol runs inside `qemu-system-aarch64`: a minimal
aarch64 Linux guest boots the same `bridge_aarch64` binary, and the shared
block lives in an ivshmem PCI BAR backed by a host file both sides map.
Futexes cannot cross that boundary, so both sides **poll** the sequence words
(`bridge_aarch64 --map PATH` on the guest, the polling transport in
`BridgeInstance` on the host). The BAR maps as device memory on arm64, so the
guest bounces bulk data through normal-memory buffers. The protocol struct is
identical; only the transport differs. `tests/vm-test.sh` proves this path end
to end on Linux before any Windows code exists.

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
- The protocol struct layout is verified identical on x86_64 and aarch64 at
  build time (`tests/layout_dump.c`, diffed by `build.sh`).
- `cab-manager`: browse the Open MPC catalog and install aarch64 plug-ins
  into `~/.clap`, yabridgectl-style (below).

### clap-validator results (current upstream source)

| Plug-in | Result | Notes |
|---|---|---|
| test gain (fixture) | 39 passed, 0 failed | 5 skips: unimplemented extensions (audio-ports-config, double processing, …) |
| Grit In 0.2.1 | 39 passed, 0 failed | real Open MPC plug-in, incl. presets |
| Arena 100 1.0.0 | 39 passed, 0 failed | real Open MPC plug-in, incl. presets |
| 6W6 1.3.2 (89 params) | 35 passed, 3 failed | the 3 failures are 6W6's own state chunk: it does not store all params and its chunk bytes/size are non-deterministic between runs (verified by direct bridge debugging) |
| Daemon Listen 1.0.1 | 34 passed, 5 failed | plug-in has no state chunk at all |

> **Note on the prebuilt clap-validator 0.4.1 binary**: it has a self-deadlock
> in `begin_preset` (the `result` mutex guard is held across `flush_preset()`,
> which locks it again) — any plug-in declaring **more than one** container
> preset hangs its preset-discovery tests for 45 s. Fixed upstream (the lock is
> now scoped); build from source to get the fix:
> `git clone https://github.com/free-audio/clap-validator && cd clap-validator && cargo build --release`
> (or `podman run --rm -v $PWD/clap-validator:/src -w /src docker.io/library/rust:1-bookworm cargo build --release`, run from the parent directory of the clone).
> Run validations **sequentially** — concurrent runs starve each other's
> emulated plug-ins and cause spurious timeouts.

## Build

Requires: a C++ compiler, an aarch64 cross compiler with its libc, and
`qemu-aarch64` — or just **podman**, which this project uses by default:

```sh
./build.sh          # auto: podman (Debian bookworm image) when the local
                    # aarch64 sysroot is missing, else a local build
./build.sh podman  # force the container build (bookworm + gcc-aarch64-linux-gnu)
./build.sh local   # build with the machine's own compilers
./build.sh test    # end-to-end tests with the fixture plug-in
./build.sh real    # tests with real Open MPC plug-ins (network; cached)
./build.sh validate # clap-validator over the built/installed plug-ins
./build.sh manager # build the cab-manager CLI
```

The podman build also exports the container's aarch64 sysroot to
`build/aarch64-sysroot/`, trimmed to the runtime set (ELF loader +
versioned shared libraries, ~6 MB; no headers, binaries or static libs),
so `./build.sh test` runs the bridged binaries against the same libraries
they were built with, on any host with qemu-user.

## Testing

- `./build.sh test` — bridge end-to-end (bridged output vs the native x86_64
  build, bit for bit) over **both** transports (memfd+futex and the polling
  transport), the CLAP front-end host test, the protocol layout diff, and a
  state round trip. Everything must print `RESULT: ALL PASS`.
- `tests/vm-test.sh GUEST_IMAGE_DIR` — the system-VM path: boots an aarch64
  guest under qemu-system-aarch64 with an ivshmem shared region and runs the
  same bridge test suite through the polling transport. The guest image
  (kernel + initramfs with the bridge, a plug-in and the trimmed runtime
  libraries) is built outside the repo; the directory needs `vmlinuz`,
  `initramfs.cpio.gz` and `size.txt` (power-of-two region size).
- `./build.sh real [plugin-id ...]` — installs real Open MPC aarch64
  plug-ins **through cab-manager itself** into `build/real-root/` (downloads
  cached there; default set `poli-shhhhh` + `sinwarp`, override with
  `CAB_REAL_PLUGINS` or arguments), then runs against each installed
  front-end: the CLAP host smoke test, parameter enumeration, a state
  save/load round trip, and a chunk byte-reproducibility check
  (`state_tool repro`: save+save and save+load+save must be identical).
  clap-validator also runs when available; its failures on real plug-ins
  are reported, not fatal — real plug-ins have their own chunk quirks (a
  validator crash/timeout is fatal).
- `./build.sh validate [extra .clap ...]` — clap-validator over the built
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
| `build/aarch64/test_gain.so` | the aarch64 test plug-in |

## Use

### Easy path: cab-manager (one CLI for catalog + installs)

`./build.sh manager` produces `build/cab-manager`, a single-file executable
CLI (python zipapp, stdlib only) that covers both browsing the Open MPC
catalog and yabridgectl-style install/update:

```sh
./build/cab-manager available                   # list everything in the catalog
./build/cab-manager available --arch aarch64   # ...only what the bridge can run
./build/cab-manager search 606                 # browse the catalog
./build/cab-manager info tr-6w6                # versions, aarch64 availability
./build/cab-manager install tr-6w6             # download + install into ~/.clap
./build/cab-manager update                     # bring everything up to date
./build/cab-manager list                       # installed + source + updates
./build/cab-manager remove tr-6w6
./build/cab-manager runtime --from "$PWD/build" # optional: manually (re)install
                                                # the runtime (automatic on first install)
```

`list` shows each installed plug-in's **source**: `openmpc` (installed from
the Open MPC catalog), `local file` (installed from a `--catalog file://...`
catalog), or `manual` (a front-end in `~/.clap` that cab-manager did not
install — its sidecar conf is read for name/uid when present). Legacy
installs without a recorded source are inferred from catalog membership.

On the first `install`/`update`, the runtime (bridge, aarch64 sysroot,
front-end) is copied **automatically** into `~/.local/share/clap-arm64-bridge`
— from the packaged location `/usr/lib/clap-arm64-bridge` (RPM/DEB), a
prefix/tarball install, or the project build dir. `cab-manager runtime`
re-runs this manually, e.g. after upgrading the package (it also refreshes
installed front-ends, whose protocol may have changed).

How an install works: the manager reads the catalog
(`https://open-mpc.github.io/catalog.json`), picks the newest stable version
with an `aarch64` asset, downloads the release zip, verifies its sha256,
unpacks the **whole plug-in folder** (engines find their data next to the
`.so`), and registers a per-plug-in front-end in `~/.clap`: a copy of
`clap-arm64-bridge.clap` plus a `<name>.clap.conf` sidecar. The CLAP plug-in
id carries the plug-in's **real VST2 uid** from the aarch64 build's manifest
(e.g. `dev.clap-arm64-bridge.4772496e` for Grit In), so the host plug-in
keeps the MPC plug-in's identity and projects transfer. Rescan the DAW's
plug-in list after installing.

### State and project transfer (x86_64 host ↔ arm64 MPC)

The `clap.state` blob **is the plug-in's raw VST2 chunk**, passed through
verbatim in both directions, for plug-ins with VST2 chunk support.
Chunk-less plug-ins fall back to a bridge-specific parameter/program blob
(CABP magic) that is host-only and not MPC-transferable. Because the host runs the *same aarch64 binary*
that runs on the MPC (emulated), the chunk bytes are identical on both sides:
a state saved on the host loads on the MPC and vice versa. Parameter ids are
the VST2 indices and values are normalized 0..1 on both sides, so automation
maps 1:1 as well. DAW projects wrap the blob in their own format — extract it
with `state_tool`:

```sh
./build/x86_64/state_tool ~/.clap/Grit-In.clap params            # list params
./build/x86_64/state_tool ~/.clap/Grit-In.clap save /tmp/grit.state
./build/x86_64/state_tool ~/.clap/Grit-In.clap load /tmp/grit.state
./build/x86_64/state_tool ~/.clap/Grit-In.clap roundtrip          # self-test
```

Caveat: the chunk's *contents* are the plug-in's own serialization — plug-ins
that don't store all params in their chunk (e.g. 6W6) behave the same on the
MPC and the host. Plug-ins with **no chunk at all** fall back to a host-side
blob (magic `CABP`: program index + all parameter values), so their state
still persists through the DAW.

### Manual path: environment variables

Point the front-end at the aarch64 VST2 `.so` to host, through environment
variables (a bridged plug-in has no GUI of its own yet):

```sh
export CAB_PLUGIN=/path/to/openmpc-plugin.aarch64.so   # required
export CAB_QEMU=qemu-aarch64                            # default
export CAB_SYSROOT=$PWD/build/aarch64-sysroot           # default: /usr/aarch64-linux-gnu
export CAB_BRIDGE=$PWD/build/x86_64/bridge_aarch64      # default: next to the .clap
```

Then install `clap-arm64-bridge.clap` into the DAW's CLAP path
(`~/.clap/` for Bitwig) and rescan. The DAW shows the bridged plug-in's
parameters in its generic plug-in UI.

For a real Open MPC plug-in, use an **aarch64 (Gen2) build** and a sysroot
with a glibc new enough for it — the bookworm sysroot exported by the build
works for plug-ins built against glibc ≤ 2.36. Plug-ins that need MPC OS
specifics (the MPC screen skin, Q-Link display updates) lose those here; the
audio engine, parameters and state chunks carry over.

## Packages

`packaging/build-packages.sh [rpm|deb|tar|all]` builds installable packages
in podman containers. The x86_64 front-end is compiled **inside each target
image**, so every package gets that distro's glibc baseline:

| Package | Built on | glibc baseline | Install |
|---|---|---|---|
| `dist/*.rpm` | Rocky Linux 8 | 2.28 — EL8/EL9, Fedora, recent openSUSE | `sudo dnf install dist/*.rpm` |
| `dist/*.deb` | Debian bookworm | 2.36 | `sudo apt install ./dist/*.deb` |
| `dist/*-linux-x86_64.tar.gz` | bookworm | 2.36 | extract, then `./install.sh [PREFIX]` (default `~/.local`) |

All three carry the same payload: the CLAP front-end, `bridge_aarch64`, the
aarch64 sysroot (trimmed), `cab-manager`, man pages (`cab-manager(1)`,
`clap-arm64-bridge(7)`) and the README/LICENSE. Requirements: `qemu-user`
(qemu-aarch64) and python3 (3.6+ — cab-manager is compatible with EL8's
stock interpreter). The per-user runtime is provisioned
automatically on the first `cab-manager install` (from
`/usr/lib/clap-arm64-bridge`); run `cab-manager runtime` manually to refresh
it after a package upgrade.

Notes: minimal container images (docker library fedora/debian)
strip man pages at install time (`tsflags=nodocs`, dpkg path-excludes); normal
systems keep them. The RPM excludes the bundled aarch64 sysroot from
rpm's automatic dependency generator — it is a private qemu runtime, not
system libraries.

## Known limitations

- **Linux host only so far.** The production front-end targets qemu-user;
  the system-VM transport (qemu-system + ivshmem, polling) is proven end to
  end on Linux (`tests/vm-test.sh`) and is the base for the planned Windows
  host side (MinGW front-end + qemu-system-aarch64 for Windows).
- **No GUI extension** — the DAW's generic parameter UI is used.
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
src/host/clap_entry.cpp    the CLAP front-end plug-in
tests/test_plugin.c        a tiny VST2 gain plug-in (built for both arches)
tests/test_host.cpp        bridge end-to-end test, vs the native build
tests/clap_host_test.cpp   a minimal CLAP host driving the .clap
tests/layout_dump.c        protocol layout dump, diffed across arches
tests/state_tool.cpp       state chunk export/import tool (project transfer)
tests/real-plugins.sh      real Open MPC plug-in tests (installs via cab-manager)
tests/vm-test.sh           system-VM test (qemu-system + ivshmem, polling)
tests/validate.sh          clap-validator runner
tools/cab_manager.py       the catalog + install CLI (built into build/cab-manager)
packaging/                 RPM/DEB/tarball packaging, man pages, install.sh
.github/workflows/ci.yml   CI: build + test + real in a bookworm container
Containerfile              Debian bookworm build image (podman)
build.sh                   local / podman / manager / test / real / validate
vendor/clap/               vendored CLAP headers (MIT, see vendor/VENDORED.md)
```

## Licenses and credits

This project's own code is LGPL-3.0-or-later (see LICENSE). The VST2 interface declarations
in `include/vst2_abi.h` are written from the interface's public,
long-documented layout (as reimplemented by VeSTige and FST); Steinberg's VST2
SDK is not used or redistributed. Hosted plug-ins keep their own licenses —
check each one before distributing (most Open MPC engines are
GPL-3.0-compatible). The CLAP headers are MIT, vendored in `vendor/clap/`.

The shared-memory + futex sequence protocol design is inspired by yabridge
(Wine VST bridge) and by the VST2 bridge in Melodee by Kerem Kiliç (Ellic
Studio, AGPL-3.0); this project's implementation is original code.
