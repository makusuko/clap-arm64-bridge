/* SPDX-License-Identifier: LGPL-3.0-or-later
 * Darling missing-symbol stub for the macOS qemu bottle.
 *
 * The Homebrew qemu build imports _vmnet_copy_shared_interface_list
 * from vmnet.framework, which Darling's vmnet.framework does not
 * provide; dyld then refuses to launch qemu at all. This stub provides
 * the symbol (returning NULL: no shared interfaces, which is fine --
 * the bridge uses no networking). Darling's dyld also enforces
 * two-level namespaces, so qemu must run with
 * DYLD_FORCE_FLAT_NAMESPACE=1 and DYLD_INSERT_LIBRARIES pointing at
 * this library.
 *
 * Build (zig, on the Linux host):
 *   zig c++ -target x86_64-macos -dynamiclib -O1 -o /tmp/stubs.dylib stubs.c
 * /tmp inside Darwin is the prefix's private/tmp, so also copy it
 * there, or point DYLD_INSERT_LIBRARIES at
 * /Volumes/SystemRoot/tmp/stubs.dylib (the host path, as
 * tests/darling-test.sh does). */
void *vmnet_copy_shared_interface_list(void) { return (void *)0; }
