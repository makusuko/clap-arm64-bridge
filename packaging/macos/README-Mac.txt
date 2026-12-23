clap-arm64-bridge for macOS
===========================

Runs aarch64 Linux VST2 plug-ins (Open MPC plug-ins for Akai MPC OS) on
Intel or Apple Silicon Macs inside CLAP-capable DAWs. The plug-in runs
in a qemu-system-aarch64 guest; the host front-end is a universal2
(x86_64 + arm64) CLAP bundle. Shared memory is RAM-backed: the guest
RAM is a host file and a small guest kernel module (cab_shm.ko) carves
the shared block out of it (macOS qemu has no ivshmem).

Install
-------
1. Extract the tar.gz (or mount the .dmg when built on a Mac).
2. Run install.command (double-click, or: bash install.command).
   It copies the runtime and cab-manager to
   ~/Library/Application Support/ClapARMBridge -- per user, no admin.
3. qemu: the installer copies qemu-system-aarch64 from the payload or
   from Homebrew. Without either, install it first:
       brew install qemu
   Homebrew uses fixed prefixes, so this is zero-configuration: the
   installer finds qemu at /opt/homebrew/bin (Apple Silicon) or
   /usr/local/bin (Intel Macs) automatically, per-user install, no
   admin rights needed. MacPorts (/opt/local/bin, system-wide) is
   auto-detected too. Re-run install.command after installing qemu
   (or copy the binary into
   ~/Library/Application Support/ClapARMBridge/runtime/).
   Manual qemu builds in non-standard locations are not auto-detected:
   copy qemu-system-aarch64 into the runtime dir above, or rebuild the
   payload with QEMU_MAC_DIR pointing at a self-contained qemu (a
   Homebrew bottle is NOT self-contained -- its dylibs reference the
   Cellar by absolute path).
   On Apple Silicon, qemu runs the aarch64 guest accelerated (HVF)
   when the qemu build supports it; otherwise TCG emulation.
4. Install plug-ins from the Open MPC catalog:
       ~/Library/Application\ Support/ClapARMBridge/cab-manager search <name>
       ~/Library/Application\ Support/ClapARMBridge/cab-manager install <id>
   Wrappers land in ~/Library/Audio/Plug-Ins/CLAP as .clap bundles.
   Rescan plug-ins in your DAW afterwards.

Notes
-----
- Unsigned build: macOS Gatekeeper may warn on first load
  (right-click > Open, or allow in System Settings > Privacy).
- Each loaded plug-in boots its own guest (~512 MB backing file,
  sparse; a few seconds on first load under TCG).
- Project/state transfer with the MPC works: the wrapper's CLAP id
  derives from the plug-in's real VST2 uniqueId, and state chunks are
  byte-identical across architectures.
- Most Open MPC plug-ins are headless (their MPC "skins" are JSON +
  PNG data rendered by MPC OS itself); use the DAW's generic parameter
  UI. A host-side skin renderer is future work.
