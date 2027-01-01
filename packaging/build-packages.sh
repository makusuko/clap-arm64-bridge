#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# Build RPM, DEB and a plain tarball of clap-arm64-bridge + cab-manager.
#
# The x86_64 front-end is compiled inside the target distro container so
# each package gets the right glibc baseline:
#   RPM  -> Rocky Linux 8   (glibc 2.28; EL8/EL9, Fedora, recent openSUSE)
#   DEB  -> Debian bookworm (glibc 2.36)
# The aarch64 and armv7 bridges and sysroots come from ./build.sh podman
# (bookworm cross toolchain; guest code runs under qemu-user, host glibc
# does not matter for it).
#
# Usage: packaging/build-packages.sh [rpm|deb|tar|all]   (default: all)
# Output: dist/*.rpm, dist/*.deb, dist/*-linux-x86_64.tar.gz

set -euo pipefail
cd "$(dirname "$0")/.."
ROOT=$PWD
DIST=$ROOT/dist
VERSION=0.8.2
TARGET=${1:-all}

need() { command -v "$1" >/dev/null || { echo "error: '$1' not found" >&2; exit 1; }; }
need podman

have() { [ -e "$1" ]; }

# --- prerequisites: bridges, sysroots, cab-manager -------------------------
# Rebuild the bridges when missing OR stale (sources newer than the
# binary), so a package never mixes components from different revisions.
if ! have build/aarch64/bridge_aarch64 || ! have build/aarch64-sysroot/lib || \
   ! have build/armv7/bridge_armv7 || ! have build/armv7-sysroot/lib || \
   [ -n "$(find src include tests/test_plugin.c -newer build/aarch64/bridge_aarch64 -print -quit 2>/dev/null)" ] || \
   [ -n "$(find src include tests/test_plugin.c -newer build/armv7/bridge_armv7 -print -quit 2>/dev/null)" ]; then
  echo "== building aarch64 + armv7 bridges + sysroots (podman, bookworm) =="
  ./build.sh podman
fi
# Always rebuild: the zipapp is instant and must pick up tools/cab_manager.py
# edits (a stale zipapp once shipped without the /usr/lib runtime lookup).
echo "== building cab-manager =="
./build.sh manager

TRIM_EXCLUDE=(
  '*.a' '*.o' 'gconv' 'libasan*' 'libc_malloc_debug*' 'libtsan*' 'libubsan*' 'libhwasan*'
)

stage_payload() { # $1 = stage dir
  local st=$1
  rm -rf "$st"
  mkdir -p "$st/usr/lib/clap-arm64-bridge/sysroot" \
           "$st/usr/lib/clap-arm64-bridge/sysroot-armhf" \
           "$st/usr/bin" \
           "$st/usr/share/man/man1" "$st/usr/share/man/man7" \
           "$st/usr/share/doc/clap-arm64-bridge"
  cp build/aarch64/bridge_aarch64 build/armv7/bridge_armv7 \
     "$st/usr/lib/clap-arm64-bridge/"
  (cd build/aarch64-sysroot && tar cf - --exclude='*.a' --exclude='*.o' \
     --exclude='gconv' --exclude='libasan*' --exclude='libc_malloc_debug*' \
     --exclude='libtsan*' --exclude='libubsan*' --exclude='libhwasan*' lib) \
    | (cd "$st/usr/lib/clap-arm64-bridge/sysroot" && tar xf -)
  (cd build/armv7-sysroot && tar cf - --exclude='*.a' --exclude='*.o' \
     --exclude='gconv' --exclude='libasan*' --exclude='libc_malloc_debug*' \
     --exclude='libtsan*' --exclude='libubsan*' --exclude='libhwasan*' lib) \
    | (cd "$st/usr/lib/clap-arm64-bridge/sysroot-armhf" && tar xf -)
  cp build/cab-manager "$st/usr/bin/cab-manager"
  gzip -9cn packaging/cab-manager.1        > "$st/usr/share/man/man1/cab-manager.1.gz"
  gzip -9cn packaging/clap-arm64-bridge.7  > "$st/usr/share/man/man7/clap-arm64-bridge.7.gz"
  cp README.md LICENSE "$st/usr/share/doc/clap-arm64-bridge/"
}

# Compile the x86_64 CLAP front-end inside the target container so it
# links against that distro's glibc. $1 = image, $2 = stage dir.
compile_frontend() {
  podman run --rm -v "$ROOT:/src:Z" -w /src "$1" \
    g++ -O2 -std=c++17 -fPIC -shared -fvisibility=hidden \
      -Iinclude -Isrc/host -Ivendor/clap/include \
      -o "dist/$2/usr/lib/clap-arm64-bridge/clap-arm64-bridge.clap" \
      src/host/clap_entry.cpp src/host/bridge_core.cpp src/host/bridge_instance.cpp \
      -ldl -lpthread
}

# --- RPM -------------------------------------------------------------------
build_rpm() {
  echo "== RPM (rockylinux:8, glibc 2.28 baseline) =="
  local img=localhost/clap-arm64-bridge-rpmbuild
  podman build -q -t "$img" -f packaging/Containerfile.rpm . >/dev/null
  stage_payload dist/stage-rpm
  compile_frontend "$img" stage-rpm
  rm -rf dist/rpmbuild dist/x86_64
  mkdir -p dist/rpmbuild/{BUILD,BUILDROOT,RPMS,SOURCES,SPECS,SRPMS}
  podman run --rm -v "$ROOT:/src:Z" -w /src "$img" \
    rpmbuild -bb packaging/clap-arm64-bridge.spec \
      --define "_topdir /src/dist/rpmbuild"
  cp dist/rpmbuild/RPMS/x86_64/*.rpm dist/
  ls -la dist/*.rpm
}

# --- DEB -------------------------------------------------------------------
build_deb() {
  echo "== DEB (bookworm, glibc 2.36 baseline) =="
  local img=localhost/clap-arm64-bridge-debbuild
  podman build -q -t "$img" -f packaging/Containerfile.deb . >/dev/null
  stage_payload dist/stage-deb
  compile_frontend "$img" stage-deb
  mkdir -p dist/stage-deb/DEBIAN
  cp packaging/deb/control dist/stage-deb/DEBIAN/control
  podman run --rm -v "$ROOT:/src:Z" -w /src "$img" \
    dpkg-deb --root-owner-group --build dist/stage-deb \
      "dist/clap-arm64-bridge_${VERSION}_amd64.deb"
  ls -la dist/*.deb
}

# --- tarball ---------------------------------------------------------------
build_tar() {
  echo "== tarball (generic x86_64 linux) =="
  stage_payload dist/stage-tar
  # Front-end compiled on the bookworm build image for a modern-but-not-
  # bleeding-edge glibc baseline.
  local img=localhost/clap-arm64-bridge-build
  if ! podman image exists "$img"; then
    podman build -q -t "$img" -f Containerfile . >/dev/null
  fi
  compile_frontend "$img" stage-tar
  local name=clap-arm64-bridge-$VERSION-linux-x86_64
  rm -rf "dist/$name"
  mkdir -p "dist/$name"
  cp -a dist/stage-tar/usr "dist/$name/"
  cp README.md LICENSE packaging/install.sh "dist/$name/"
  # Root ownership in the archive headers: never record the local
  # username of whoever built the tarball.
  tar --owner=0 --group=0 --numeric-owner -czf "dist/$name.tar.gz" -C dist "$name"
  rm -rf "dist/$name"
  ls -la "dist/$name.tar.gz"
}

case "$TARGET" in
  rpm) build_rpm ;;
  deb) build_deb ;;
  tar) build_tar ;;
  all) build_rpm; build_deb; build_tar ;;
  *) echo "usage: $0 [rpm|deb|tar|all]" >&2; exit 2 ;;
esac
echo "== done =="
