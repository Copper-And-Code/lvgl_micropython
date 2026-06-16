// Copyright (c) 2024 - 2025 Kevin G. Schlosser
// Copyright (c) 2026 Nunzio Raciti
//
// DEV190806042 board early init.
//
// Marks the reserved LTDC framebuffer region (top of external SDRAM, see
// stm32h743.ld: _framebuffer_start/_framebuffer_end) as non-cacheable via a
// dedicated MPU region. The Cortex-M7 D-cache is not snooped by the
// LTDC/DMA2D AHB masters, so without this a CPU-composited framebuffer would
// be scanned out stale. Same mechanism as the STM32H7_CORE board.
//
// This runs from MICROPY_BOARD_EARLY_INIT, before sdram_init(). That is fine:
// the MPU attribute is set on the address range regardless of SDRAM
// controller init, and sdram_init() only (re)writes MPU regions 4/5
// (SDRAM1/SDRAM2), leaving this higher-numbered region intact. A higher
// region number also means it wins over the cacheable SDRAM2 region (5) on
// the overlapping address range.

#include "py/mphal.h"
#include "py/mpstate.h"   // MP_STATE_VM (LVGL root pointer reset on soft reset)
#include "mpu.h"
#include "boardctrl.h"

extern uint8_t _framebuffer_start[];
// Linker symbol: its ADDRESS is the framebuffer region size in bytes
// (stm32h743.ld: _framebuffer_size). The MPU region size below is derived from
// it so the linker stays the single source of truth (the .ld ASSERTs it is a
// power of two, which the log2 derivation requires).
extern uint8_t _framebuffer_size[];

// Defined by the LTDC RGBBus backend (ext_mod/lcd_bus/stm32_src/ltdc_hw.c),
// only when that module is built with LTDC support. Declared weak so a build
// without it still links (the call is then skipped).
extern void mp_lcd_stm32_soft_reset(void) __attribute__((weak));

// LVGL teardown for a soft reset. lv_global (LVGL's global state: the display
// and input-device lists, the "inited" flag) is allocated on the GC heap once
// and kept behind a static guard, so it does NOT survive a soft reset: after
// the heap is wiped, a fresh lv_init() sees the stale inited=true and early-
// returns, leaving the display/indev lists dangling -> crash on the next run
// (observed as an alternating crash on re-import of an LVGL app). Calling
// lv_deinit() here, while the heap is still valid, resets that so the next
// lv_init() rebuilds cleanly. The weak attribute plus the runtime guard below
// only make the lv_deinit()/lv_is_initialized() CALLS link- and run-safe; see
// the note on the MP_STATE_VM() access below for why the block as a whole still
// requires the LVGL binding at compile time.
extern void lv_deinit(void) __attribute__((weak));
extern bool lv_is_initialized(void) __attribute__((weak));

// LVGL's global state pointer: the LV_GLOBAL_CUSTOM() standalone global from
// lv_mpy.c, mirrored by the GC root pointer MP_STATE_VM(mp_lv_roots). Both are
// cleared on soft reset (below) so the binding re-allocates lv_global in the
// fresh heap (see mp_lv_init_gc). NOTE: this weak attribute only makes the
// standalone global link-safe. The MP_STATE_VM(mp_lv_roots) access below is a
// COMPILE-time dependency on the LVGL binding registering that root pointer
// (MP_REGISTER_ROOT_POINTER), so it is NOT weak-protected: a build without the
// LVGL module would fail to compile here, not merely fail to link. That is fine
// in this repo, where the LVGL module is always part of the build.
extern void *mp_lv_roots __attribute__((weak));

void dev190806042_early_init(void) {
    #if defined(STM32H7) && !defined(MP_LCD_FB_NO_MPU)
    // MPU region number: on single-core STM32H743 MPU_REGION_LAST_USED is
    // NUMBER7 (mpu.h: SDRAM1/2 = regions 4/5, DMA-uncached = 6/7). NUMBER8 is
    // OpenAMP, used only on dual-core parts. We take NUMBER9 — above LAST_USED
    // and past 8 — so it stays free even on a future dual-core H7 port. The
    // Cortex-M7 has 16 MPU regions, so 9 is valid.
    //
    // Region size is DERIVED from the linker symbol _framebuffer_size (single
    // source of truth) rather than a hardcoded MPU_REGION_SIZE_*: the MPU SIZE
    // field is log2(bytes) - 1. _framebuffer_size is a power of two and
    // _framebuffer_start is aligned to it (both ASSERTed in stm32h743.ld), so
    // the region is exact. For the current 4 MB this yields 21, i.e. HAL's
    // MPU_REGION_SIZE_4MB.
    uint32_t fb_bytes = (uint32_t)(uintptr_t)_framebuffer_size;
    uint32_t mpu_size = 30u - (uint32_t)__builtin_clz(fb_bytes);
    uint32_t irq_state = mpu_config_start();
    mpu_config_region(
        MPU_REGION_NUMBER9,
        (uint32_t)(uintptr_t)_framebuffer_start,
        MPU_CONFIG_UNCACHED(mpu_size)
    );
    mpu_config_end(irq_state);
    #endif
    (void)_framebuffer_start;
    (void)_framebuffer_size;
}

// Soft-reset hook (MICROPY_BOARD_START_SOFT_RESET). Runs at session teardown,
// before the GC heap is reset for the next run. Overrides the default
// boardctrl_start_soft_reset, so it must preserve its one side effect
// (log_soft_reset = true) and then quiet the LTDC / reset the framebuffer
// allocator, which otherwise leak across a soft reset (stale reload IRQ into
// freed memory; block table reporting the region as full -> MemoryError on
// the next allocate_framebuffer). `state` is a boardctrl_state_t *.
void dev190806042_start_soft_reset(void *state) {
    ((boardctrl_state_t *)state)->log_soft_reset = true;
    // Reset LVGL first (heap and bus still valid so display/indev teardown is
    // clean), then stop the LTDC and free the framebuffer allocator.
    if (lv_is_initialized != NULL && lv_deinit != NULL && lv_is_initialized()) {
        lv_deinit();
        // Drop the stale lv_global pointer so the binding re-allocates it in
        // the fresh heap on the next lv_init() (mp_lv_init_gc keys off the
        // root pointer). Clearing the root pointer too keeps the GC from
        // tracing the dangling lv_global between now and the next run. Reached
        // only when LVGL is initialized, so both symbols are defined here.
        MP_STATE_VM(mp_lv_roots) = NULL;
        mp_lv_roots = NULL;
    }
    if (mp_lcd_stm32_soft_reset != NULL) {
        mp_lcd_stm32_soft_reset();
    }
}
