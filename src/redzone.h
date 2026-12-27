// SPDX-License-Identifier: GPL-2.0-or-later
// bbport-windows: protection of the game's stack red zones from Windows exception dispatch.
// ucport: from dw8xl-pc-port daa76bf (src/redzone.h); names and the UC_RED_ZONE switch changed.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The loader's segment record (probe.c Segment): image offset, size, flags (1 = executable). */
typedef struct {
    uint64_t address, size, flags;
} UcRedZoneSegment;

/* Reroutes the faultable memory accesses of the game's functions whose red zone holds data
 * through trampolines that move the stack pointer below it first (src/redzone.cpp). Reads
 * the function starts from functions.bin next to boot_file (scripts/function_starts.py); call it
 * after relocation and every load-time patch of the game's code, while the image is still
 * writable. Only with UC_RED_ZONE=1; UC_RED_ZONE=probe reports whether this Windows build writes
 * exception records into the red zone and patches nothing. */
void ucport_red_zone_protect(const char* boot_file, unsigned char* image, uint64_t image_size,
                             const UcRedZoneSegment* segments, uint64_t segment_count);

/* Set before ucport_red_zone_protect when the ISA rewrite will run: instructions it rewrites
 * (MOVBE, LZCNT, BMI1, F16C) are never copied into trampolines; their accesses stay in place.
 * This tree has no ISA rewrite, so nothing sets it. */
extern int ucport_red_zone_keep_isa;

#ifdef __cplusplus
}
#endif
