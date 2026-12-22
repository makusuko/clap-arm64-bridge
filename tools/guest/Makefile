# SPDX-License-Identifier: LGPL-3.0-or-later
# cab_shm.ko -- RAM-backed shared-memory carveout for the guest.
# Build against the exact guest kernel's headers, e.g.:
#   make -C /lib/modules/$(uname -r)/build M=$PWD modules
# CAB_SHM_REGION overrides the default carveout size (bytes); the
# default must stay >= sizeof(BridgeShared) (tools/build-guest-image.sh
# passes the size.txt value explicitly).
CAB_SHM_REGION ?= 4194304
obj-m += cab_shm.o
ccflags-y += -DCAB_SHM_REGION=$(CAB_SHM_REGION)
