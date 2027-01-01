Name:           clap-arm64-bridge
Version:        0.8.2
Release:        1%{?dist}
Summary:        Run aarch64 and armv7 VST2/CLAP plug-ins on x86_64 Linux hosts (qemu-user bridge)
License:        LGPLv3+
BuildArch:      x86_64
Requires:       python3
Requires:       (qemu-user or qemu-linux-user or qemu-user-static)

# The bundled sysroots and bridge binaries are a private qemu-user
# runtime, not system libraries: keep rpm's automatic dependency generator
# away from them (their sonames would be unsatisfiable or wrongly provided).
# The x86_64 front-end .clap keeps its automatic dependencies.
%global __provides_exclude_from ^/usr/lib/clap-arm64-bridge/(sysroot.*/.*|bridge_aarch64|bridge_armv7)$
%global __requires_exclude_from ^/usr/lib/clap-arm64-bridge/(sysroot.*/.*|bridge_aarch64|bridge_armv7)$

%description
clap-arm64-bridge hosts one aarch64 or armv7 (32-bit) VST2 plug-in
(e.g. Open MPC plug-ins for Akai MPC OS standalones) inside CLAP-capable
DAWs on x86_64 Linux. A native CLAP front-end talks over shared memory
to the real plug-in running in a qemu-user process (qemu-aarch64 or
qemu-arm). cab-manager installs plug-ins from the Open MPC catalog
into ~/.clap.

Built on EL8 (glibc 2.28 baseline) for wide compatibility.

# Payload is staged by packaging/build-packages.sh, which mounts the repo
# at /src and the staged tree at /src/dist/stage-rpm inside the build
# container. The x86_64 front-end is compiled there against EL8 glibc.

%prep
:

%build
:

%install
rm -rf %{buildroot}
mkdir -p %{buildroot}
cp -a /src/dist/stage-rpm/. %{buildroot}/

%files
/usr/lib/clap-arm64-bridge/
/usr/bin/cab-manager
/usr/share/man/man1/cab-manager.1.gz
/usr/share/man/man7/clap-arm64-bridge.7.gz
/usr/share/doc/clap-arm64-bridge/

%changelog
* Fri Jan 01 2027 makusuko <30700548+makusuko@users.noreply.github.com> - 0.8.2-1
- 0.8.2: macOS DMG built on Linux via libdmg-hfsplus (tools/make-dmg.sh,
  round-trip verified); macOS front-end strips at link time so no builder
  paths ship; runtime refresh docs corrected per platform; cab-manager
  runtime --if-stale without a source reports it instead of claiming
  up to date
* Fri Jan 01 2027 makusuko <30700548+makusuko@users.noreply.github.com> - 0.8.1-1
- 0.8.1: cab-manager refreshes a stale runtime automatically (source hash
  marker; update with no arguments refreshes even with no plug-ins
  installed, without provisioning one); the Linux front-end checks runtime
  freshness at load and spawns cab-manager runtime --if-stale when stale
* Fri Jan 01 2027 makusuko <30700548+makusuko@users.noreply.github.com> - 0.8.0-1
- 0.8.0: bridge armv7 (32-bit armhf) VST2 plug-ins on Linux via qemu-arm;
  cab-manager installs armv7 catalog assets when no aarch64 build exists,
  runtime and packages carry bridge_armv7 + the armhf sysroot
* Fri Jan 01 2027 makusuko <30700548+makusuko@users.noreply.github.com> - 0.7.0-1
- 0.7.0: descriptor description carries a "[arm64] " marker prefix with
  the guest's own description (config file, via bridge_aarch64 --describe at
  install), else generic name/kind/bridge text; id, display name and file
  names stay 1:1 with the device
* Wed Dec 30 2026 makusuko <30700548+makusuko@users.noreply.github.com> - 0.6.0-1
- 0.6.0: bridge aarch64 Linux CLAP plug-ins as well as VST2 (protocol v2,
  CLAP guest host, lossless CLAP event carrier, cab-manager CLAP payloads)
* Tue Dec 22 2026 makusuko <30700548+makusuko@users.noreply.github.com> - 0.5.0-1
- 0.5.0: auto-provisioned runtime on first install, plug-in source tracking
  in cab-manager list, available command, atomic text-conversion probes,
  state fallback for chunk-less plug-ins
* Tue Dec 22 2026 makusuko <30700548+makusuko@users.noreply.github.com> - 0.1.0-1
- Initial package
