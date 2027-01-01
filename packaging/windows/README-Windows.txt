clap-arm64-bridge -- Windows x86_64
=====================================

Run aarch64 (Open MPC) VST2 plug-ins in Windows CLAP DAWs: a native CLAP
front-end on the host, the real plug-in inside a qemu-system-aarch64
guest, audio and control over an ivshmem shared memory region. The way
yabridge runs Windows VSTs under Wine, in reverse.

Requirements
------------
- Windows 10/11 x86_64
- Python 3.8+ from python.org (the py launcher) for cab-manager
- A CLAP-capable DAW (Bitwig, Reaper with CLAP, ...)
- a Windows qemu-system-aarch64.exe build that provides ALL of:
    * -object memory-backend-file,...,share=on
    * -device ivshmem-plain
    * -virtfs (virtio-9p) for the plug-in share
  WARNING: upstream QEMU restricts virtfs to Linux/macOS hosts and
  ivshmem-plain has open non-Linux host issues (qemu gitlab #666), so
  stock Windows builds (e.g. qemu.weilnetz.de) will likely NOT work.
  Check a build before installing:
      qemu-system-aarch64.exe -object help        (lists memory-backend-file)
      qemu-system-aarch64.exe -device help        (lists ivshmem-plain)
      qemu-system-aarch64.exe -virtfs local,path=.,mount_tag=t,readonly=on \
          -display none -S                        (accepted = 9p present)
  A build with the Windows virtfs/ivshmem patches applied is required;
  without it the front-end cannot start the guest. This is the main open
  risk of the Windows port -- the host-side transport itself is proven
  (see the project README, "./build.sh wintest" under Wine).

Install
-------
1. Run install.bat
   Provisions %LOCALAPPDATA%\ClapARMBridge\runtime: the CLAP front-end,
   the guest kernel + initramfs (bridge, runtime libs, 9p modules) and
   qemu when bundled.
2. cab-manager.bat install <plugin-id>
   Downloads from the Open MPC catalog and installs a per-plug-in
   front-end + config file into %LOCALAPPDATA%\Programs\Common\CLAP.
   Other commands: search / available / info / list / update / remove /
   runtime. Run cab-manager.bat <command> --help for details.
3. Rescan the plug-in list in the DAW.

The first plug-in load boots the guest (a few seconds); each plug-in
instance runs its own VM. The guest mounts the installed plug-ins
read-only over 9p at /plugins.

If qemu was not bundled
-----------------------
Copy qemu-system-aarch64.exe and its DLLs from a Windows qemu build
(that provides memory-backend-file, ivshmem-plain and virtfs -- see
Requirements) into the runtime\ folder next to install.bat, then re-run
install.bat (it re-copies runtime\ into %LOCALAPPDATA%\ClapARMBridge).

Layout
------
%LOCALAPPDATA%\ClapARMBridge\runtime\    qemu, kernel, initramfs, front-end
%LOCALAPPDATA%\ClapARMBridge\plugins\    installed aarch64 plug-ins
%LOCALAPPDATA%\ClapARMBridge\cache\      catalog + download cache
%LOCALAPPDATA%\Programs\Common\CLAP\     per-plug-in .clap + .conf files

Notes
-----
- State chunks are the plug-in's raw VST2 chunk, passed through
  verbatim, for plug-ins WITH chunk support: DAW projects transfer
  between the host and the MPC. Chunk-less plug-ins fall back to a
  host-only blob (magic CABP) that does not transfer to the MPC.
- The CLAP plug-in id carries the plug-in's real VST2 uid, so host and
  MPC identities match.
- Uninstall: delete %LOCALAPPDATA%\ClapARMBridge and the plug-in's
  .clap/.conf files from %LOCALAPPDATA%\Programs\Common\CLAP.
