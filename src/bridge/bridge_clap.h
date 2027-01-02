/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 and CLAP plug-ins on a foreign-arch host.
 *
 * Interface between the bridge main loop (bridge_main.c) and the CLAP
 * guest host (bridge_clap.c). The shared guest-side state below is
 * defined in bridge_main.c; the CLAP host reuses the same transport
 * helpers (bounce buffers for device-memory blocks, text fields). */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "bridge_protocol.h"

/* Defined in bridge_main.c. */
extern BridgeShared* sh;
extern int poll_transport; /* --map mode: poll sequence words, no futexes */
extern float sampleRate;
extern int32_t blockSize;
extern double samplePos;
extern double ppqPos;
extern int ppqValid;
extern double tempo;
extern int playing;
extern char bounceText[BRIDGE_MAX_TEXT] __attribute__((aligned(4)));
extern uint8_t bounceData[BRIDGE_MAX_DATA];
extern float bounceIn[BRIDGE_MAX_CHANNELS][BRIDGE_MAX_FRAMES];
extern float bounceOut[BRIDGE_MAX_CHANNELS][BRIDGE_MAX_FRAMES];
void shm_read(void* dst, const volatile void* src, size_t bytes);
void shm_write(volatile void* dst, const void* src, size_t bytes);
const char* sh_text_in(void);
void sh_text_out(const char* s);

/* clap_open: host the dlopened image as a CLAP plug-in. Fills the OPEN
 * reply fields (i0..i6, text) on success. Returns 0 ok, -1 failed
 * (the caller dlcloses the library). */
int clap_open(void* library, const char* path);

/* clap_command: dispatch one bridge command in CLAP mode. Returns the
 * command result code (stored in sh->result by the caller). */
int clap_command(uint32_t cmd);

/* Pending BridgeHostRequest bits accumulated by the CLAP host
 * callbacks during the last command; the caller publishes them with
 * the reply. Returns 0 outside CLAP mode. */
uint32_t clap_take_requests(void);

/* clap_describe: print the CLAP descriptor(s) of an already-dlopened
 * image (the --describe PLUGIN mode). Returns 0 ok, -1 failed. */
int clap_describe(void* library, const char* path);

/* --describe output helpers, defined in bridge_main.c: the metadata
 * fd (stdout duplicated before dlopen, fd 1 pointed at stderr so
 * plug-in printf cannot forge lines) and the key printers with \xHH
 * escaping. */
extern int describeFd;
void describeKey(const char* key, const char* value);
void describeInt(const char* key, long long value);
