// Copyright (c) 2024 - 2025 Kevin G. Schlosser
// Copyright (c) 2026 Nunzio Raciti

// Framebuffer allocator for the STM32 (LTDC) RGBBus backend.
//
// Framebuffers must NOT live on the MicroPython GC heap or the stack:
// once a framebuffer memoryview reaches LVGL the raw C
// pointer is extracted and reference counting ends, so the buffer must sit
// at a fixed address for the display's lifetime. This allocator hands out
// blocks from a dedicated external-SDRAM region that is:
//   - reserved by the board linker script (symbols _framebuffer_start /
//     _framebuffer_end), OUTSIDE the GC heap, and
//   - covered by a non-cacheable MPU region (so LTDC/DMA2D scan-out never
//     sees stale CPU-cached pixels).

#ifndef _STM32_FB_ALLOC_H_
    #define _STM32_FB_ALLOC_H_

    #include <stdint.h>
    #include <stdbool.h>
    #include <stddef.h>

    // Allocate `size` bytes (rounded up to a cache line) from the reserved
    // SDRAM framebuffer region. Returns NULL if there is no room or the
    // small block table is full. Memory is NOT zeroed (the caller does it).
    void *mp_lcd_stm32_fb_alloc(uint32_t size);

    // Free a block previously returned by mp_lcd_stm32_fb_alloc. Returns
    // true if `ptr` matched a live block.
    bool mp_lcd_stm32_fb_free(void *ptr);

    // Total size of the reserved framebuffer region, in bytes.
    uint32_t mp_lcd_stm32_fb_region_size(void);

    // Drop all live blocks (does not touch the memory itself). Called from the
    // board soft-reset hook so the static block table does not survive a soft
    // reset and starve the next run. See mp_lcd_stm32_soft_reset (ltdc_hw.c).
    void mp_lcd_stm32_fb_reset(void);

#endif /* _STM32_FB_ALLOC_H_ */
