// Copyright (c) 2024 - 2025 Kevin G. Schlosser
// Copyright (c) 2026 Nunzio Raciti

// See fb_alloc.h for the contract and rationale.

#include "rgb_bus.h"  // defines MP_LCD_STM32_HAS_LTDC for parts that have LTDC

#if defined(MP_LCD_STM32_HAS_LTDC)

    #include "fb_alloc.h"
    #include <string.h>

    // Provided by the board linker script. The region lives in external
    // SDRAM, outside the GC heap, under a non-cacheable MPU region.
    extern uint8_t _framebuffer_start[];
    extern uint8_t _framebuffer_end[];

    // Cortex-M7 cache line. Blocks are aligned to this so a non-cacheable
    // MPU region and any future DMA2D use stay clean.
    #define FB_ALIGN       (32u)

    // Live blocks: up to two in DIRECT (single/double full-screen buffer), and
    // up to four in PARTIAL (two user partials + two internal full
    // framebuffers). Keep extra slots so the framework's free-then-realloc
    // retry (display_driver_framework) cannot get stuck.
    #define FB_MAX_BLOCKS  (6)

    typedef struct _fb_block_t {
        uint8_t *ptr;
        uint32_t size;
        bool used;
    } fb_block_t;

    static fb_block_t s_blocks[FB_MAX_BLOCKS];

    static inline uintptr_t fb_align_up(uintptr_t v, uintptr_t a)
    {
        return (v + a - 1) & ~(a - 1);
    }

    uint32_t mp_lcd_stm32_fb_region_size(void)
    {
        return (uint32_t)((uintptr_t)_framebuffer_end - (uintptr_t)_framebuffer_start);
    }

    void *mp_lcd_stm32_fb_alloc(uint32_t size)
    {
        if (size == 0) {
            return NULL;
        }

        uint32_t asize = (uint32_t)fb_align_up(size, FB_ALIGN);
        uintptr_t region_start = fb_align_up((uintptr_t)_framebuffer_start, FB_ALIGN);
        uintptr_t region_end = (uintptr_t)_framebuffer_end;

        // First-fit by address: start at the bottom of the region and push
        // the candidate past every live block it would overlap until stable.
        uintptr_t cand = region_start;
        bool moved = true;
        while (moved) {
            moved = false;
            for (uint8_t i = 0; i < FB_MAX_BLOCKS; i++) {
                if (!s_blocks[i].used) {
                    continue;
                }
                uintptr_t b = (uintptr_t)s_blocks[i].ptr;
                uintptr_t e = fb_align_up(b + s_blocks[i].size, FB_ALIGN);
                if (cand < e && (cand + asize) > b) {
                    cand = e;
                    moved = true;
                }
            }
        }

        if (cand + asize > region_end) {
            return NULL;  // not enough room
        }

        for (uint8_t i = 0; i < FB_MAX_BLOCKS; i++) {
            if (!s_blocks[i].used) {
                s_blocks[i].ptr = (uint8_t *)cand;
                s_blocks[i].size = asize;
                s_blocks[i].used = true;
                return (void *)cand;
            }
        }

        return NULL;  // block table full
    }

    void mp_lcd_stm32_fb_reset(void)
    {
        // Drop the whole block table. Used by the soft-reset hook: the
        // previous run's framebuffers are abandoned (their memoryviews are
        // freed when the GC heap is reset), but this static table is NOT
        // reset by a soft reset, so without this the next run would see the
        // region as still fully allocated and fail (MemoryError).
        memset(s_blocks, 0, sizeof(s_blocks));
    }

    bool mp_lcd_stm32_fb_free(void *ptr)
    {
        for (uint8_t i = 0; i < FB_MAX_BLOCKS; i++) {
            if (s_blocks[i].used && s_blocks[i].ptr == (uint8_t *)ptr) {
                s_blocks[i].used = false;
                s_blocks[i].ptr = NULL;
                s_blocks[i].size = 0;
                return true;
            }
        }
        return false;
    }

#endif /* MP_LCD_STM32_HAS_LTDC */
