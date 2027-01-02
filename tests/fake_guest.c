/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 and CLAP plug-ins on a foreign-arch host.
 *
 * Test double for the protocol-mismatch marker, host side. Mimics a
 * NEWER-generation guest (magic 'CAB4') launched by a CAB3 host: it
 * maps page 0 of the shared block, finds the host's magic foreign,
 * writes its own magic into i4 and BRIDGE_MISMATCH_MARKER into i5
 * (the frozen pre-text offsets 72/76) and exits 1 -- exactly what a
 * future bridge_aarch64 will do when the block outgrows its
 * generation. Used by tests/mismatch_test.cpp phase 2.
 *
 * Built for aarch64 and launched through the normal qemu-user exec:
 *   qemu-aarch64 -L SYSROOT fake_guest FD */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

#include "bridge_protocol.h"

#define FAKE_GUEST_MAGIC 0x34414243u /* 'CAB4' */

int main(int argc, char** argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: fake_guest FD\n");
        return 2;
    }
    int fd = atoi(argv[1]);
    /* Page 0 carries the magic and the marker words. */
    volatile BridgeShared* sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (sh == MAP_FAILED) {
        perror("fake_guest: mmap");
        return 1;
    }
    if (sh->magic == FAKE_GUEST_MAGIC) {
        fprintf(stderr, "fake_guest: unexpected matching magic\n");
        return 1;
    }
    fprintf(stderr, "fake_guest: protocol mismatch (guest %08x, block %08x)\n",
            FAKE_GUEST_MAGIC, sh->magic);
    sh->i4 = (int32_t)FAKE_GUEST_MAGIC;
    sh->i5 = (int32_t)BRIDGE_MISMATCH_MARKER;
    return 1;
}
