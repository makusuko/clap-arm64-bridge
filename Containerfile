# SPDX-License-Identifier: LGPL-3.0-or-later
# Build environment for clap-arm64-bridge: Debian bookworm with the
# aarch64 and armv7 (armhf) cross toolchains and qemu-user. The repo is
# mounted in at run time, so the image itself carries no source:
#
#   podman build -t localhost/clap-arm64-bridge-build -f Containerfile .
#   podman run --rm -v "$PWD":/src:Z -w /src localhost/clap-arm64-bridge-build ./build.sh local
FROM docker.io/library/debian:bookworm-slim
RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      g++ \
      gcc-aarch64-linux-gnu \
      libc6-dev-arm64-cross \
      gcc-arm-linux-gnueabihf \
      libc6-dev-armhf-cross \
      qemu-user \
      cpio \
      curl \
      ca-certificates \
      xz-utils \
      make \
 && rm -rf /var/lib/apt/lists/*
