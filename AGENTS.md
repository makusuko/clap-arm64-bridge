# clap-arm64-bridge

Run aarch64 and armv7 (32-bit) Linux VST2 and CLAP plug-ins (e.g. Open MPC
plug-ins for Akai MPC OS, or CLAP plug-ins like melodee-modules) on an
x86_64 Linux, Windows or macOS host inside CLAP-capable DAWs: a native CLAP
front-end, the real plug-in in a qemu-user process (Linux: qemu-aarch64 or
qemu-arm) or a qemu-system-aarch64 guest (Windows/macOS, aarch64 only),
shared memory between them. See README.md for the architecture.

- **armv7 support** (0.8.0, Linux only): the protocol struct lays out
  identically on armv7 (verified by the build's layout diff); shared
  futexes cross the qemu-arm boundary like for qemu-aarch64. cab-manager
  prefers aarch64 assets, falls back to `assets.armv7` (VST2 zips; no
  armv7 CLAP assets exist), keeps the installed arch across updates
  when the new version still offers it (otherwise announces the
  switch; the uid identity is unchanged), and
  refuses armv7 installs on Windows/macOS (their VM guest is aarch64; a
  qemu-system-arm armhf guest would be needed). The front-end picks the
  arch from the config key `arch` (written by cab-manager) or the
  plug-in's ELF header (e_machine EM_ARM=40/EM_AARCH64=183); defaults:
  qemu-arm + bridge_armv7 + /usr/arm-linux-gnueabihf (runtime
  sysroot-armhf/) for armv7. The description marker is `[arm32] ` for
  armv7, `[arm64] ` for aarch64. Runtime/packages carry both bridges and
  sysroots; the armv7 pair is optional in runtime sources (all-or-nothing:
  half a pair fails the install).
- Build: `./build.sh` (auto: podman/Debian bookworm when the local aarch64
  sysroot is missing), `./build.sh podman`, `./build.sh local`. The
  podman image (Containerfile) carries both cross toolchains
  (gcc-aarch64-linux-gnu, gcc-arm-linux-gnueabihf) and exports both
  sysroots (build/aarch64-sysroot, build/armv7-sysroot); the armv7 build
  is skipped locally when arm-linux-gnueabihf-gcc is missing.
  Windows cross-build: `./build.sh windows` (MinGW; front-end DLL +
  win-test.exe + layout dump; static libgcc/libstdc++ so no MinGW runtime
  DLLs are needed). `./build.sh windows` also diffs the MinGW layout dump
  (run under Wine) against the native one.
  macOS cross-build: `./build.sh macos` (zig + llvm-lipo; universal2 .clap
  bundle + clap_host_test).
- Test: `./build.sh test`: bridge end-to-end + CLAP front-end tests on the
  host, in both guest formats (VST2 `test_gain.so` and CLAP
  `test_gain.clap` from `tests/clap_test_plugin.c`; `test_host_clap` mirrors
  `test_host`'s argv layout: [REF_PLUGIN] [SHM_PATH], ref unused); all must
  print `RESULT: ALL PASS`. `./build.sh real` additionally
  installs real plug-ins via cab-manager into `build/real-root/`
  (network, cached) and smoke/params/state-tests them: the Open MPC
  catalog defaults plus local fixture catalogs under
  `tests/fixtures/*/catalog.json` (currently `melodee-modules`, a real
  aarch64 CLAP plug-in whose release ships no `.mmod` synths; the
  fixture's `payload-extra/` tree is merged into the release zip next to
  the payload file before install (so the install-time `--describe` run
  sees the complete payload),
  and `tests/clap_host_test.cpp` derives the expected descriptor id from
  the wrapper's config file). `./build.sh validate` runs clap-validator
  when available. CI (`.github/workflows/ci.yml`) runs build + test + real
  in bookworm plus a `windows` job (MinGW build, Wine transport test, zip
  packaging) and a `macos-dmg` job (Fedora container: DMG creation via
  libdmg-hfsplus; bookworm has no mkfs.hfsplus, so the test skips there).
- System-VM tests: `tools/build-guest-image.sh [OUTDIR]` builds the guest
  image (default `build/guest-image/`; downloads the Debian arm64 kernel
  over HTTPS with a pinned sha256: override both via CAB_KERNEL_DEB_URL /
  CAB_KERNEL_DEB_SHA256 when bumping the kernel, and the matching
  linux-headers/linux-kbuild debs via CAB_HEADERS_*_DEB_URL /
  CAB_KBUILD_DEB_URL: `cab_shm.ko` is built against those exact
  headers, vermagic and modversions must match the booted kernel);
  `tests/vm-test.sh DIR` (ivshmem, Linux host side), `tests/ram-test.sh DIR`
  (RAM-backed transport) and `./build.sh wintest DIR` (Win32 side under
  Wine) run the full bridge suite against it. `tests/darling-test.sh DIR`
  runs the RAM-backed suite with the guest on macOS qemu under Darling
  (prerequisites in the script header). All stage the test plug-in into a
  host directory shared read-write over 9p at `/plugins` (the plug-in's
  own payload tree): the same path the Windows front-end uses for
  installed plug-ins: so the tests exercise the production plug-in path. The Wine harness needs two helpers
  (built by win-test.sh): a stay-alive PE launcher (Wine gives shebang-script children
  a handle that signals immediately, which would make the bridge's
  child-dead check misfire) and a `Z:\`→Unix path-translating script (Wine
  cannot CreateProcess a Unix ELF). On real Windows the front-end launches
  qemu-system-aarch64.exe directly. Wine file-mapping write-back is lazy:
  keep the process alive after writing the shared block (the spin does).
- Win32 transport (`#ifdef _WIN32` in bridge_instance.cpp/bridge_core.cpp):
  CreateFileMapping/MapViewOfFile for the shared block, CreateProcess for
  the guest, spin on the reply word with SwitchToThread. Command lines are
  built with MSVCRT-compatible quoting (quoteArg: backslashes double before
  quotes and the closing quote). The front-end allocates the backing file
  exclusively (CREATE_NEW + retry: each installed .clap is its own DLL
  with its own counter, so names must not collide across wrappers in one
  DAW process), pre-sizes it to the power-of-two ivshmem region in the temp
  dir and deletes it on unload (after waiting out TerminateProcess).
  **Open risk:** stock Windows qemu cannot run this transport: verified
  against qemu master: memory-backend-file is POSIX-only
  (system/physmem.c), so Win32 builds have no file-backed guest RAM;
  ivshmem-plain also needs eventfd (qemu#666, open) and virtfs/9p is
  Linux/macOS/FreeBSD-only. Minimal path: one contained qemu patch
  (Win32 file-backed RAM via MapViewOfFile) + RAM-backed transport
  (cab_shm, no ivshmem) + per-plugin initramfs overlay instead of 9p
  + the serial wake channel (stock virtio-serial). Alternative: a
  stream-transport rewrite (no patch, major rewrite). Documented in
  README Known limitations.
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
  on x86_64, aarch64, armv7 **and Windows (MinGW)**; `build.sh` verifies this by
  diffing `tests/layout_dump.c` output across architectures (the MinGW dump
  runs under Wine in `./build.sh windows`). Only fixed-width fields in that
  struct, ever. Protocol is at v3 (magic 'CAB3'): bump the magic whenever
  the struct or command semantics change, so mixed-version host/guest pairs
  fail cleanly on the magic check instead of corrupting the block. Fields
  before `text` keep their v1 offsets forever (the mismatch marker lives
  there: on a bad magic the guest writes its own magic into i4 and 'BADM'
  into i5, fixed offsets 72/76, and exits; the host honors it only on a
  pre-ready death and never retries). Fields after `data` move when the
  state area grows; the magic bump covers that.
- **Protocol v3 (VST2-wrapper support)**: BRIDGE_MAX_DATA 2 MiB
  (survey: catalog max 276 KiB; sized so sizeof stays under 4 MiB -- the
  cab_shm carve-out is one alloc_pages_exact and order 10 is the maximum
  on the pinned kernel). GET_STATE/SET_STATE honor i0 (0 = bank, 1 =
  program, VST2 effGetChunk semantics; the host writes i0 explicitly).
  OPEN's u0 carries the effect flags (VST2 mode). New commands:
  INFO_STRING/INFO_INT (static identity), SET_PARAM_TEXT (effString2-
  Parameter that SETS; i1 = NULL-query, answered by the guest without
  calling the plug-in -- forwarding NULL crashes plug-ins that
  dereference it), SET_PROGRAM_NAME (raw return carried; name clamped
  to 24 bytes incl NUL guest-side). PROGRAM_NAME i0 = -1 asks for the
  current program name; the empty-buffer fallback applies only when the
  plug-in wrote nothing (op 5 returns 0 while writing a real name).
  PROCESS gains d3 (direct sample position, BRIDGE_TI_SAMPLEPOS_DIRECT),
  d4 (bar start), i8 (BRIDGE_TI_* flags; 0 = v2 behavior), i9 (packed
  time signature; a zero numerator/denominator is ignored). The host
  writes them through BridgeInstance::TimeInfo (process' last
  argument); the CLAP front-end fills bar start and time signature
  from the CLAP transport. New
  hostRequest bits: AUTOMATE, IO_CHANGED, UPDATE_DISPLAY, BEGIN_EDIT,
  END_EDIT; automation values and edit gestures ride the guest->host
  ring (ring[64] + ringCount, kind bits in the high 8 bits of
  indexAndKind; the host exchanges ringCount to 0 after each reply).
  Ring rules: entry + request bit are pushed and published under one
  lock (they always land in the same reply); consecutive automates of
  the same index coalesce; suppressAutomate (atomic flag, command-loop
  thread only) covers automation AND gestures during host-initiated
  sets and OPEN, so host actions never echo back as phantom automation
  or orphan gestures; the host harvests into a fixed array (no
  audio-thread allocation) and takeRingEntries(out, cap) copies out.
  The CLAP front-end publishes ring entries as CLAP_PARAM_VALUE /
  PARAM_GESTURE events on out_events (tracking open gestures and
  closing them when an overflow rescan arrives) -- AUTOMATE is NOT a
  rescan trigger (a rescan would cost one bridge command per parameter
  on the main thread); IO_CHANGED with an unchanged latency does
  nothing, with a changed latency while active maps to request_restart
  (CLAP allows latency changes only while being activated). Bits
  needing main-thread work imply CALLBACK guest-side. The mismatch
  marker is written after a page-0 magic check, before the full-block
  mmap (a sysfs ivshmem BAR refuses an oversized mmap with EINVAL).
  Guest string buffers are >= 256 bytes
  with a forced NUL (JUCE plug-ins write 65 bytes into 64-byte buffers).
- **CLAP guest mode** (protocol v2, unchanged in v3): the guest detects the plug-in format by
  entry symbol (`clap_entry` vs `VSTPluginMain`, CLAP wins when both) and
  reports it in OPEN's i6 (`BridgeFormat`). CLAP mode adds commands
  (CLAP_PARAM_*, ACTIVATE/DEACTIVATE/START/STOP_PROCESS, RESET,
  NOTE_PORT_*, PLUGIN_ID), a lossless event carrier (`BridgeClapEvent`
  slots in `clapEvents[]`: note ids, double velocities, param ids and
  opaque 64-bit cookies) and a `hostRequests` word: the guest accumulates
  `BridgeHostRequest` bits during a command and publishes them with the
  reply; the host harvests them (atomic exchange) after every reply.
  Guest CLAP host lives in `src/bridge/bridge_clap.c` (vendored CLAP
  headers, MIT, `vendor/clap`): first plug-in of a bundle, ≤1 audio port
  per direction ≤8 channels, note inputs only, no plug-in→host events, no
  thread-pool/timer/posix-fd host extensions; plug-ins without clap.state
  get a guest-synthesized parameter dump (magic 'CABCLAP1'). Param cookies
  travel as opaque bits (u0 in CLAP_PARAM_INFO, BridgeClapEvent.cookie):
  only the guest dereferences them. CLAP param values are set through the
  plug-in's params flush (events), never a setter. The front-end
  (clap_entry.cpp) switches on `info.format`: real ids/ranges/flags, direct
  value_to_text/text_to_value, processClap event pass-through, real
  activate/start/stop/reset commands; VST2 mode keeps the normalized
  params + MIDI translation + probe/textmap machinery. Shared host-side
  machinery (settings/config/env, tracing, runtime freshness, VM launch,
  bridge open with retry) lives in `src/host/bridge_core.{h,cpp}`
  (namespace `cab`, explicit `const Settings&`, no global Settings) so
  further format front-ends reuse it; the CLAP descriptor, params,
  probes, presets and callbacks stay in clap_entry.cpp. Config key
  `clap_id` (env CAB_CLAP_ID) makes the front-end id the guest's own CLAP
  id verbatim. `bridge_aarch64 --describe PLUGIN` prints
  format+identity+description inside `--cab-describe-begin v1` /
  `--cab-describe-end` markers (one `--cab-describe-record` separator
  between CLAP descriptors), values \xHH-escaped (control chars, '#',
  backslash, bytes >= 0x80), written to a stdout duplicate made before
  dlopen with fd 1 pointed at stderr so plug-in printf cannot forge
  lines. VST2 records also carry vendor/product, versions, category,
  flags, channel/param/program counts, delay, chunk sizes and
  param_defaults (4 bytes LE per parameter, capped at 4096). Descriptor marker: the description carries
  a "[arm64] " prefix with the guest's own description (config key
  `description`, extracted by cab-manager at install time via
  `bridge_aarch64 --describe`, Linux only, opt-out CAB_DESCRIBE=0; the
  descriptor is static, so no live query; dropped when equal to the
  name), else "[arm64] <name>, bridged, <kind>" (config key `type`), else
  "[arm64] <name>, bridged by clap-arm64-bridge <version>". Safe: no
  project format resolves by description. The id, display name and file
  names stay 1:1 on purpose: .flp and .dawproject imports resolve
  plug-ins by name (README).
- **VST2 front-end** (`src/host/vst2_entry.cpp`, built as
  `build/x86_64/cab-vst2.so`, tested by `tests/vst2_host_test.cpp` in
  `./build.sh test`): a native VST2 plug-in (VSTPluginMain) hosting one
  VST2 guest. VSTPluginMain fills the AEffect from the install-time
  metadata config (`<wrapper>.so.conf`: meta_version, uid, vendor,
  product, effect_name, versions, category, flags, ins/outs/params/
  programs, delay, param_defaults, cando.<string>) and starts no guest
  (lazy); the guest starts on the first opcode that needs live state --
  mains-off and program selection before start only record and replay
  at start (Ardour suspends, JUCE selects program 0 while scanning) --
  and processReplacing before start outputs silence instead of
  starting. Without
  complete metadata the start is eager at load with a warning. canDo is
  a fixed table (cabBridged=1, receive* from config normalized to 1/0,
  everything else 0); setParameter queues lock-free and flushes before
  PROCESS and synchronous commands; getParameter is served from a cache
  prefilled from param_defaults. Flags: HAS_EDITOR and
  CAN_DOUBLE_REPLACING cleared, CAN_REPLACING forced, PROGRAM_CHUNKS and
  IS_SYNTH pass through; processDoubleReplacing NULL, processAccumulating
  a replace-plus-add shim. The product string carries the "[arm64] "
  ("[arm32] " armv7) marker; the effect name is never empty (effect_name
  -> name -> file basename). uniqueId mismatch at start fails and stays
  failed; count/string mismatches warn. cab-manager does not install
  this wrapper yet (VST2 payloads still get CLAP front-ends).
- `tools/cab_manager.py` also installs CLAP payloads: catalog versions
  with `assets.clap` (zip holding an aarch64 .clap) + `clap_id` (release
  manifest `clap_id`/`clap` fields or catalog version key; validated: no
  control chars); VST2 `assets.aarch64` wins when both exist. armv7
  payloads come from `assets.armv7` (VST2 only). Registry entries carry
  `format` + `clap_id` + `arch`; `list` shows format and identity.
  `elf_arch()` classifies payload ELFs (EM_AARCH64/ELF64 vs EM_ARM/ELF32);
  `payload_format()` parses both ELF64 and ELF32 dynamic symbol tables.
  Table output goes through `render_table` + `parse_columns`:
  `search`/`available` default to id,name,kind,version,arch (license
  opt-in) and offer author/description (catalog summary, truncated);
  `list` defaults to id,name,version,fmt,ident,source and offers arch
  (registry) and description (config file).
- FUTEX_WAIT blocks while the word *equals* the expected value: wait on the
  value just read, never on the value being waited for.
- The shared futexes must stay shared (non-PRIVATE): both processes map the
  same memfd and the kernel keys the futex on the file page, which is what
  lets wakes cross the qemu-user boundary.
- **Write confinement (all platforms)**: a bridged plug-in may write only
  inside its own payload directory tree. VM transports export exactly that
  directory read-write over 9p at `/plugins` (resolveGuestPlugin always
  shares the payload parent dir; init.c mounts it without MS_RDONLY).
  Linux qemu-user confines the bridge child with Landlock
  (setupWriteSandbox in bridge_instance.cpp, `sandboxDir` constructor
  arg = payload parent dir; write-class rights only, reads and exec
  unrestricted; UAPI constants defined locally because EL8 headers lack
  linux/landlock.h; bit values verified against the kernel header and
  empirically; REFER gated on ABI >= 2, TRUNCATE on ABI >= 3 so ruleset
  creation does not fail with EINVAL on older kernels; ENOSYS on old
  kernels and any setup failure degrade to no sandbox with a stderr
  warning; CAB_SANDBOX=0/no/false/off disables). Host-side, not
  guest-side: qemu-user before ~8.x does not pass Landlock syscalls
  through (verified: bookworm qemu-user 7.2 returns ENOSYS), which would
  silently disable a guest-side sandbox. The ruleset is built in the
  parent before fork (setupWriteSandbox); the fork child only does
  prctl + restrict_self + close_range (raw syscalls, async-signal-safe
  in a multithreaded DAW) and drops every inherited fd except the memfd
  (Landlock mediates open-time lookups only; writes through an
  inherited DAW fd would bypass it). Rules on regular files are accepted
  when they grant only file rights (verified), so the polling
  transport's shared file gets its own WRITE_FILE|TRUNCATE rule instead
  of widening the tree to its parent directory; /dev/null gets a
  best-effort WRITE_FILE rule (popen redirects). Boundaries: the
  confined tree is the payload's PARENT directory, so an ad-hoc
  CAB_PLUGIN inside a shared directory exposes sibling files to writes
  (cab-manager installs are per-plug-in dirs); install-time
  `bridge_aarch64 --describe` runs unconfined (same trust level as the
  installer); on the VM transports a plug-in cannot see sibling
  plug-ins' directories at all (catalog `depends` chains that read a
  dependency's files need the ro-root + rw-overlay share design, see
  .local/design-shared-vm.md). Shipped files stay writable inside the
  tree; read-only shipped files are possible hardening, not done.
  Verified end to end by tests/sandbox-test.sh (probe exec'd as the
  bridge child; skips on kernels without Landlock).
- **Phase 0 measurement infra**: `CAB_TRACE` / config key `trace`
  (bridge_core.cpp traceEvent; off by default; 1/true/on/yes = default
  path `<tmp>/cab-trace-<pid>.log`, other values = path; never called
  from audio-thread callbacks, mutex-serialized for indexer threads;
  single write() per line with O_APPEND, 8 MiB cap, file created 0600
  with O_NOFOLLOW, home-dir redaction with path-boundary check; events:
  module-init, instance-create/init-start/init-ok/init-fail/init-retry
  with guest death cause, destroy, activate/deactivate,
  provider-create/metadata/destroy).
  Windows qemu children are assigned to a per-module job object with
  KILL_ON_JOB_CLOSE (bridge_instance.cpp killJobHandle, created once,
  never closed; best-effort assignment) so a crashed DAW leaves no
  orphan VMs; kill semantics need real-Windows verification (under
  Wine the process tree crosses the Wine/Unix boundary).
  `tests/measure-cost.sh` + `tests/multi_instance_test.cpp`: N
  instances in one host process through the front-end .clap, per-instance
  init ms, host/children RSS (/proc), idle CPU; Linux qemu-user only
  (the front-end VM path is Win/mac-only).
- Second transport (system VM / Windows path): `bridge_aarch64 --map PATH`
  mmaps the shared block from a file (an ivshmem BAR via sysfs
  `resource2` under qemu-system, or a plain file) and **polls** the sequence
  words; the host side is `BridgeInstance` with `shmPath` (polling) or
  `launchCmd` (qemu-system launch). No futexes cross that boundary: never
  add any. **Serial wake (optional)**: a virtconsole (`/dev/hvc0`,
  virtio_console.ko in the initramfs) whose chardev is a UDP socket on
  localhost lets the guest block on `read()` instead of spinning: the
  host sends one-byte datagrams after each request publish and every
  ~10 ms while spinning on the reply word (idle VM: ~100% → ~0.4% CPU
  under TCG, measured). Two ports are required: qemu binds wakePort
  (localport) and **connects** to readyPort (remote): a connected UDP
  socket only accepts datagrams from that peer, so the host binds its
  wake socket to readyPort and sends to wakePort. The guest waits with
  poll(…, 1 s) and re-checks the request word after every wake and
  timeout, so a lost datagram or a host that never sends wakes degrades
  to ≤1 s extra latency instead of a deadlock; without the channel (or
  if the tty open/config fails) the guest polls as before. Front-ends
  pick both ports via `BridgeInstance::pickUdpPort()` and retry the
  launch with a fresh pair on a bind race: including when qemu dies at
  startup (wakePort race: `BridgeInstance::guestDied()` distinguishes
  it from plug-in errors and our own timeouts; pluginInit/ensureOpen
  retry open() only on observed guest death before the guest's ready
  marker, VM transports only). The guest publishes `BRIDGE_GUEST_READY`
  in the spare i7 word once its magic check passed (bridge_main.c); a
  death after that marker is a panic/crash mid-command and is never
  retried. All VM launches (front-end + the four VM test scripts) pass
  `panic=-1` + `-no-reboot`: a guest kernel panic exits qemu instead of
  resetting, because a reset would re-run the initramfs and re-carve
  the shared block under the host's feet. macOS additionally uses
  `-run-with exit-with-parent=on` (qemu >= 10.2) since Darwin has no
  PR_SET_PDEATHSIG.
  Tests pass the ports via CAB_WAKE_PORT/CAB_READY_PORT, with a helper
  holding them bound until just before launch. ivshmem facts: BAR2 is the shared memory, BAR0 is a 256-byte
  register block; the guest kernel needs the default highmem machine
  layout (mem64 window) to assign the 64-bit BAR, and maps it via
  `/sys/bus/pci/devices/*/resource2` with no driver. Because no driver
  binds the device, the guest must enable PCI memory decode first
  (pwrite 0x0006 at config offset 0x04) or every BAR read returns
  0xffffffff. The BAR maps as **device memory** on arm64: wide, unaligned
  or SIMD accesses fault, so no pointer into the block may escape to
  libc/plug-in code in --map mode: bulk data bounces through
  normal-memory buffers with aligned 32-bit copies (shm_read/shm_write
  in bridge_main.c). Scalar field accesses stay direct. `tests/vm-test.sh`
  runs the full bridge suite against a qemu-system guest this way.
  The guest image (`tools/build-guest-image.sh` + `tools/guest/init.c`)
  boots the Debian arm64 kernel, loads the 9p module chain
  (netfs, fscache, 9pnet, 9p, virtio_pci_legacy_dev, virtio_pci_modern_dev,
  virtio_pci, 9pnet_virtio: order follows the kernel build's depends)
  with finit_module and mounts the host plug-in share read-write at
  `/plugins` before exec'ing the bridge; a failed mount is a warning, not
  fatal (the baked-in test plug-in still runs). The share is always the
  plug-in's own payload directory (resolveGuestPlugin in bridge_core.cpp),
  so guest writes stay inside that tree on the host.
- Third transport (RAM-backed, for qemu without ivshmem: macOS): the
  whole guest RAM is a host-visible backing file
  (`-machine virt,memory-backend=mem` + `memory-backend-file,share=on`).
  `/dev/mem` cannot map System RAM on arm64 (strict devmem refuses it,
  `iomem=relaxed` does not help) and `memmap=` is not parsed there, so
  `tools/guest/cab_shm.c` (cab_shm.ko, in the initramfs) carves the block
  out of the guest RAM itself: `alloc_pages_exact` (physically contiguous,
  every page refcounted: plain high-order `alloc_pages` refcounts only
  the head page and `vm_insert_page` then fails with EINVAL on the tails)
  plus a `/dev/cab_shm` misc device whose mmap `vm_insert_page`s the
  pages cacheable. The guest init (cmdline token `cab_shm`; `/proc/cmdline`
  ends with a newline: parse token boundaries with isspace) reads the
  block's physical address from the device, writes it to the rw `cabctl`
  9p share (tmp file + rename, so the host never reads a partial write),
  then acquire-polls the magic word; the host (`BridgeInstance` with
  `ramBase` + `shmAddrFile`) polls the share, maps the block at
  phys − ramBase inside the backing file and release-stores the magic
  after the memset. The mapping is normal cacheable memory (unlike the
  ivshmem BAR), but the shm_read/shm_write bounce path stays: it is
  shared with --map mode. Not implemented on the Win32 side (Windows
  keeps ivshmem). The transport is host-arch independent (works on
  Apple Silicon); for acceleration, query `qemu-system-aarch64 -accel
  help` and pass `-machine accel=hvf:tcg` when hvf is listed (the Homebrew
  macOS bottle is TCG-only): tests/ram-test.sh and tests/vm-test.sh do
  this detection; a future macOS front-end must do the same.
- The exported `build/aarch64-sysroot` and `build/armv7-sysroot` are
  **runtime** prefixes, trimmed by `trim_sysroot <dir>` in build.sh to the
  ELF loader + versioned shared libraries (~6 MB each): no headers,
  binaries, static libs or sanitizers. Keep them that small: guest images
  and packages copy them.
- Sequence words (`request`/`reply`) are published with `__ATOMIC_RELEASE`
  and observed with `__ATOMIC_ACQUIRE` on both sides; payload fields are
  ordered against them. A command timeout kills the bridge child: never
  reuse the shared block while the child may still be running.
- Text-conversion probes are single atomic bridge commands
  (`PROBE_TEXT`/`PROBE_PARSE`: set, read, restore child-side): never split
  them into separate host-side commands, or automation can interleave.
- `cab-manager runtime` refreshes installed front-ends: protocol/command
  changes invalidate stale .clap copies.
- Activation refuses blocks over `BRIDGE_MAX_FRAMES`; processing must never
  silently truncate audio.
- LGPL-3.0-or-later licensed own code; never vendor Steinberg's VST2 SDK: the ABI
  declarations in `include/vst2_abi.h` are written from the public layout.
- `tools/cab_manager.py` is the catalog + install CLI (stdlib only; built
  into the single-file `build/cab-manager` zipapp by `./build.sh manager`,
  python 3.6-compatible). Test it with `--root <tmp>` and
  `--catalog file://...` so nothing touches the real ~/.clap. The config file's
  `uid` must be the plug-in's real VST2 uniqueId (hex, from the release
  manifest, catalog manifest as fallback): the CLAP id derives from it so
  host and MPC identities match; reject installs without a valid uid.
  Installs stage into a temp dir and swap, so a failed reinstall keeps the
  previous files. A parent's `--version` never propagates to dependencies.
  Installs auto-provision the per-user runtime on first use (from
  /usr/lib/clap-arm64-bridge, a prefix install, or a project build dir)
  and auto-refresh it when the source's core components hash
  differently (Linux: bridges + front-end; Windows: qemu.exe + guest
  image + front-end; macOS: guest image + front-end; sysroots
  excluded): the
  runtime keeps a .runtime-source marker (conf-style: source, root,
  manager, manager_arg, hash = sha256 of the core components AS
  INSTALLED, so a source that changed mid-copy reads as stale on the
  next check), and a mismatch reinstalls runtime + all front-ends in
  one transaction. A marker naming another source (manual --from) is
  left alone; legacy runtimes without a marker are adopted by direct
  hash comparison, else refreshed once with an announcement.
  `cab-manager update` with no arguments refreshes a stale runtime even
  with no plug-ins installed (never provisions one there); with plug-in
  arguments it updates only those. `runtime --if-stale` (the front-end's
  spawn) refreshes only a runtime that already carries this source's
  marker: never provisions, never adopts a legacy runtime, never touches
  another source's runtime. The Linux front-end (bridge_core.cpp,
  checkRuntimeFreshness) repeats the hash comparison once per plug-in
  module at init (each wrapper is its own dlopen'ed module) and, when
  stale, spawns `cab-manager [--root R] runtime --if-stale --from
  <source>` double-forked (argv built pre-fork; the grandchild setsid's,
  redirects stdio to /dev/null, close_ranges inherited fds, execv's an
  absolute path: async-signal-safe only; the transaction stays in
  python; concurrent spawns serialize on the root lock). The marker is
  trusted only when owned by the euid and not group/other-writable;
  manager must be an absolute executable (manager_arg: the script when
  the marker was written by `python3 tools/cab_manager.py`).
  src/host/sha256.h must match cab_manager.runtime_core_hash (both read
  a file fully before feeding it), verified by
  tests/runtime-autorefresh-test.sh (incl. an end-to-end case running
  the real cab-manager through the spawn).
  Windows layout (`platform_layout("nt")`): wrappers into
  `%LOCALAPPDATA%\Programs\Common\CLAP`, everything else under
  `%LOCALAPPDATA%\ClapARMBridge` (runtime\, plugins\, cache\,
  installed.json, .cab-manager.lock). The nt root lock uses
  msvcrt.locking on byte 0 (fcntl/msvcrt are imported only inside their own
  branch: neither exists on the other platform); `rename_with_retry`
  retries locked-file renames on Windows only (a DAW maps loaded .clap
  files); the nt runtime install copies the whole source dir flat (a
  Windows qemu build needs its DLLs next to the .exe) after validating the
  four core files, and config files carry `runtime = <dir>` with empty
  bridge/sysroot/qemu keys.
- macOS: `./build.sh macos` cross-builds the front-end with **zig**
  (x86_64-macos + aarch64-macos slices, `llvm-lipo` -> universal2) into
  `build/macos/clap-arm64-bridge.clap` (Contents/MacOS binary +
  Contents/Info.plist) plus a universal2 clap_host_test. Builds strip at
  link time (`-Wl,-s`): the symbol table (which embeds builder
  home/cache/install paths) is removed before zig ad-hoc signs the
  arm64 slice, so the signature covers the final bytes (verified: no
  builder strings in the artifacts; the arm64 slice keeps
  LC_CODE_SIGNATURE). Zig caches live in gitignored build/.zig-cache
  (persistent, warm). Residual risk, unverified without a Mac: whether
  llvm-lipo preserves signature validity in the universal binary; if a
  real Mac rejects it, re-sign ad hoc after lipo (rcodesign). The `__APPLE__`
  path in bridge_core.cpp launches qemu with the RAM-backed transport
  (`-machine virt,accel=hvf:tcg,memory-backend=mem`, `-cpu max`, per-instance
  mkdtemp dir with guestram.bin + ctl share, removed via removeVmTemp when
  the bridge dies); bridge_instance.cpp compiles out memfd_create/prctl/
  futexes on Darwin (qemu-user mode throws there). cab_manager detects
  macOS via sys.platform == "darwin" -> platform "mac"
  (`platform_layout("mac")`: wrappers as .clap **bundles** into
  ~/Library/Audio/Plug-Ins/CLAP, data under
  ~/Library/Application Support/ClapARMBridge); the front-end falls back
  to the bundle-level `<Name>.clap.conf` config file when the host passes the
  Mach-O path inside the bundle. `packaging/build-macos-pkg.sh` ships
  payload + tar.gz + install.command everywhere and a .dmg via hdiutil
  on a Mac or via `tools/make-dmg.sh` on Linux (mkfs.hfsplus +
  libdmg-hfsplus, pinned by `tools/build-libdmg.sh` with
  CAB_LIBDMG_URL/CAB_LIBDMG_SHA256 overrides; zlib/UDZO block type;
  every image round-trip-verified: fsck + dmg extract + extractall +
  diff of content and modes; `-s fail` rejects payload symlinks).
  Test: `tests/macos-dmg-test.sh` (wired into `./build.sh test`,
  skips without mkfs.hfsplus/libdmg; CAB_DMG_TEST_REQUIRED=1 turns
  skips into failures, set by the CI macos-dmg job). Note: with
  mkfs.hfsplus present, `./build.sh test` downloads and builds
  libdmg-hfsplus on first run (network; cached in build/libdmg), the
  only network touch outside `./build.sh real`). Tests:
  `tests/darling-frontend-test.sh` (full macOS stack under Darling:
  installer + installed bundle + VM + plug-in),
  `python3 tests/cab-manager-mac-test.py` and
  `python3 tests/cab-manager-clap-test.py` (CLAP payload install from a
  local file:// catalog under a temp root).
- Four-space indentation. Conventional Commits.
