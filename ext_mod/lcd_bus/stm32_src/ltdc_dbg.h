// Bench instrumentation ONLY. Gated on LTDC_BENCH_DEBUG. Do NOT commit / not in
// the deliverable patch. PE2/PE4 are on GPIOE, free on all three boards (not
// FMC, not in any LTDC pin map, QSPI is on B/F). Verified against the schematics.
//
// Two-channel plan (MEASUREMENT_PLAN.md + AGENT_TASK_resync_dirty_area.md):
//   C1 = DBG_A (PE4): the whole tx_color (HI on entry, LO before every return)
//                     -> stm32_rgb_tx_color (rgb_bus.c). Pulse width = the
//                        per-partial rotation+copy cost AND the sync flush stall.
//   C2 = DBG_B (PE2): the CPU transpose only (the sw_rotate_interim call in
//                     tx_color; runs only at rotation != 0). Per-partial
//                     rotation cost — 90 vs 180 is the deciding number.
//   (panel VSYNC, ~16.6 ms frame reference, is clipped on the LTDC_VSYNC pin —
//    no code; use a third scope channel for it.)
//
// Measured at 0/90/180, during chart animation (small dirty area) and a tab
// change (full-screen dirty).
//
// Enable with -DLTDC_BENCH_DEBUG from do.sh (NOT builder/stm32.py). With the
// flag absent every macro below is a no-op, so the production path is unchanged.

#ifndef LTDC_DBG_H
#define LTDC_DBG_H

#ifdef LTDC_BENCH_DEBUG
    #include STM32_HAL_H

    #define DBG_PORT GPIOE
    #define DBG_A    GPIO_PIN_4   // C1: the whole tx_color pulse
    #define DBG_B    GPIO_PIN_2   // C2: the post-swap resync only (dirty-area task)

    static inline void ltdc_dbg_init(void)
    {
        __HAL_RCC_GPIOE_CLK_ENABLE();
        GPIO_InitTypeDef g = {0};
        g.Pin   = DBG_A | DBG_B;
        g.Mode  = GPIO_MODE_OUTPUT_PP;
        g.Pull  = GPIO_NOPULL;
        g.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
        HAL_GPIO_Init(DBG_PORT, &g);
    }

    #define DBG_A_HI() (DBG_PORT->BSRR = DBG_A)
    #define DBG_A_LO() (DBG_PORT->BSRR = (uint32_t)DBG_A << 16)
    #define DBG_B_HI() (DBG_PORT->BSRR = DBG_B)
    #define DBG_B_LO() (DBG_PORT->BSRR = (uint32_t)DBG_B << 16)

#else
    #define ltdc_dbg_init() ((void)0)
    #define DBG_A_HI() ((void)0)
    #define DBG_A_LO() ((void)0)
    #define DBG_B_HI() ((void)0)
    #define DBG_B_LO() ((void)0)

#endif /* LTDC_BENCH_DEBUG */

#endif /* LTDC_DBG_H */
