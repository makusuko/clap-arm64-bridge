/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 plug-ins on a foreign-arch host.
 *
 * Futex wait/wake on the protocol's sequence words. Shared (not
 * PRIVATE) futexes: both processes map the same memfd, so the kernel
 * keys the futex on the file page and a wake from the native host
 * reaches the qemu-user bridge and vice versa. qemu-user passes
 * shared futex operations through to the host kernel.
 *
 * Both waiters loop on the sequence word with a timeout, so a lost
 * wake costs a timeout slice, never a hang. */
#pragma once

#include <stdint.h>
#include <sys/syscall.h>
#include <linux/futex.h>
#include <time.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline void bridge_futex_wake(volatile uint32_t* word)
{
    syscall(SYS_futex, (uint32_t*)word, FUTEX_WAKE, 1, NULL, NULL, 0);
}

/* Waits while *word == expected, at most timeoutMs. Returns like the
 * raw syscall: 0 woken, -1/EAGAIN when the value already changed,
 * -1/ETIMEDOUT on timeout. The caller always re-checks the word. */
static inline int bridge_futex_wait(volatile uint32_t* word, uint32_t expected, long timeoutMs)
{
    struct timespec ts = { timeoutMs / 1000, (timeoutMs % 1000) * 1000000L };
    return (int)syscall(SYS_futex, (uint32_t*)word, FUTEX_WAIT, expected, &ts, NULL, 0);
}

#ifdef __cplusplus
}
#endif
