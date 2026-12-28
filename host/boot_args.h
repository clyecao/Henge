#ifndef HENGEVM_BOOT_ARGS_H
#define HENGEVM_BOOT_ARGS_H

#include <stdint.h>

#include "vmapple.h"

/* The boot screen, as vm.c reads it from the guest's boot_args. The guest's CPUs may write them at any time, so each
   field is loaded once and only that value is checked and used. */

/* Widths and heights a boot screen may have, and the bytes a row may have beyond its pixels: a 16 KB page, more
   than any alignment iBoot gives a row. */
#define HV_BOOT_SCREEN_MAX 8192
#define HV_BOOT_ROW_SLACK 0x4000

typedef struct HvBootScreen {
    uint64_t offset; /* of the pixels, in RAM */
    uint32_t width, height, stride;
} HvBootScreen;

/* The Video part of the boot_args at `args`: 0 if it is a 32-bit screen that lies in RAM, or -1. */
static inline int hv_boot_screen(const uint8_t *args, uint64_t ram_size, HvBootScreen *s) {
    const volatile uint64_t *q = (const volatile uint64_t *)args;
    uint64_t base = q[5], row = q[7], w = q[8], h = q[9], depth = q[10];
    if (w < 320 || w > HV_BOOT_SCREEN_MAX || h < 200 || h > HV_BOOT_SCREEN_MAX || (depth & 0xff) != 32) return -1;
    if (row < w * 4 || row > w * 4 + HV_BOOT_ROW_SLACK || base < VMAPPLE_MEM) return -1;
    uint64_t offset = base - VMAPPLE_MEM, bytes = row * h;
    if (bytes > ram_size || offset > ram_size - bytes) return -1;
    *s = (HvBootScreen){.offset = offset, .width = (uint32_t)w, .height = (uint32_t)h, .stride = (uint32_t)row};
    return 0;
}

#endif
