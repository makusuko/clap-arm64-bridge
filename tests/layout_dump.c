/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 plug-ins on a foreign-arch host.
 *
 * Prints the protocol struct layout. build.sh compiles this for both
 * x86_64 and aarch64, runs both (the aarch64 one under qemu-user) and
 * diffs the outputs: the shared block must lay out identically on
 * both architectures. */
#include <stddef.h>
#include <stdio.h>

#include "bridge_protocol.h"

#define P(field) printf("offsetof(%s)=%zu\n", #field, offsetof(BridgeShared, field))

int main(void)
{
    printf("sizeof(BridgeMidiEvent)=%zu\n", sizeof(BridgeMidiEvent));
    printf("sizeof(BridgeClapEvent)=%zu\n", sizeof(BridgeClapEvent));
    printf("sizeof(BridgeRingEntry)=%zu\n", sizeof(BridgeRingEntry));
    printf("sizeof(BridgeShared)=%zu\n", sizeof(BridgeShared));
    P(magic); P(request); P(reply); P(command); P(result);
    P(f0); P(f1); P(d0); P(d1); P(d2);
    P(i0); P(i1); P(i2); P(i3); P(i4); P(i5);
    P(frames); P(numEvents); P(dataSize); P(text); P(events);
    P(inputs); P(outputs); P(data);
    P(hostRequests); P(i6); P(i7); P(u0); P(u1); P(clapEvents);
    P(d3); P(d4); P(i8); P(i9); P(ring); P(ringCount);
    return 0;
}
