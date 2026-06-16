// Copyright (c) 2024 - 2025 Kevin G. Schlosser
// Copyright (c) 2026 Nunzio Raciti

// STM32 LTDC hardware layer for the RGBBus backend (Step 3).
//
// This is the board-agnostic, register-level LTDC driver used by
// stm32_src/rgb_bus.c. It:
//   - configures the LTDC pixel clock (PLL3, params supplied by the caller),
//   - muxes the LTDC GPIO pins to their alternate function (AF resolved from
//     an internal STM32H7 (port,pin)->LTDC-AF table, since MicroPython's pin
//     AF table does not carry LTDC/LCD),
//   - programs the LTDC timing registers and layer 0,
//   - scans out a single layer (layer 0 only),
//   - swaps the active framebuffer on the vertical-blanking reload and
//     invokes a flush-ready callback after the reload IRQ.
//
// Hardware reference: PR #407 (st_ltdc.c +
// STM32H7_CORE/bsp_ltdc.c). Register sequences per RM0433 / AN4861.

#ifndef _STM32_LTDC_HW_H_
    #define _STM32_LTDC_HW_H_

    #include <stdint.h>
    #include <stdbool.h>

    #include "lcd_types.h"

    // One LTDC signal's GPIO location, resolved in rgb_bus.c from a
    // MicroPython Pin via pin_find() (machine_pin_obj_t .gpio/.port/.pin).
    // The LTDC alternate-function number is resolved internally by ltdc_hw
    // from `port`/`pin`. `gpio` is a GPIO_TypeDef* (kept void* so this header
    // stays free of CMSIS includes). `present` is false for unused lines.
    typedef struct _ltdc_hw_pin_t {
        void   *gpio;   // GPIO_TypeDef*
        uint8_t port;   // 0 = GPIOA, 1 = GPIOB, ...
        uint8_t pin;    // 0..15
        bool    present;
    } ltdc_hw_pin_t;

    // PLL3 configuration for the LTDC pixel clock (RCC_PeriphCLKInitTypeDef
    // PLL3 fields). Supplied by the Python board helper; the board knows HSE
    // and the panel's required pixel clock. (No freq->PLL solver for now.)
    typedef struct _ltdc_hw_pll3_t {
        uint16_t m;     // PLL3M  (HSE prescaler)
        uint16_t n;     // PLL3N  (multiplier)
        uint16_t p;     // PLL3P
        uint16_t q;     // PLL3Q
        uint16_t r;     // PLL3R  -> LTDC pixel clock
    } ltdc_hw_pll3_t;

    typedef struct _ltdc_hw_config_t {
        // Sync / control pins
        ltdc_hw_pin_t hsync;
        ltdc_hw_pin_t vsync;
        ltdc_hw_pin_t de;
        ltdc_hw_pin_t pclk;

        // RGB data lines. Unused lines have .present == false. The number of
        // present r/g/b lines must match the pixel format (e.g. RGB565 =
        // 5/6/5, RGB888 = 8/8/8).
        ltdc_hw_pin_t r[8];
        ltdc_hw_pin_t g[8];
        ltdc_hw_pin_t b[8];
        uint8_t r_count;
        uint8_t g_count;
        uint8_t b_count;

        // Pixel clock
        ltdc_hw_pll3_t pll3;

        // Active area
        uint16_t width;
        uint16_t height;
        uint8_t  bpp;   // 16 (RGB565), 24 (RGB888), 32 (ARGB8888)

        // Panel timings (in pixels / lines)
        uint16_t hsync_pulse_width;
        uint16_t hsync_back_porch;
        uint16_t hsync_front_porch;
        uint16_t vsync_pulse_width;
        uint16_t vsync_back_porch;
        uint16_t vsync_front_porch;

        // Signal polarities (LTDC GCR bits)
        bool hsync_idle_low;
        bool vsync_idle_low;
        bool de_idle_high;
        bool pclk_active_low;
    } ltdc_hw_config_t;

    // Invoked from the LTDC reload IRQ context (scheduled to the MP main
    // thread by ltdc_hw) once the framebuffer set via ltdc_hw_set_pending_fb
    // has become live.
    typedef void (*ltdc_hw_vsync_cb_t)(void *arg);

    // Bring up LTDC: PLL3, GPIO AF, timings, layer 0 pointing at `fb`, enable
    // scan-out. `cb`/`cb_arg` receive the flush-ready notification.
    mp_lcd_err_t ltdc_hw_init(const ltdc_hw_config_t *cfg, void *fb,
                              ltdc_hw_vsync_cb_t cb, void *cb_arg);

    // Arm a framebuffer swap: program layer 0's start address to `fb` and
    // request a reload on the next vertical blanking (tear-free). The vsync
    // callback fires after the reload completes.
    void ltdc_hw_set_pending_fb(void *fb);

    // Abort a pending swap whose reload IRQ never completed: disarm the reload
    // interrupt and drop the pending state, leaving the current framebuffer
    // live and the bus usable (no teardown). Used by the tx_color swap timeout.
    void ltdc_hw_cancel_pending_swap(void);

    // Stop scan-out, disable the LTDC IRQ/clock, release GPIO.
    void ltdc_hw_deinit(void);

    // Session-teardown cleanup for a soft reset: quiet the LTDC reload IRQ
    // (so a stale flush-ready callback into freed memory cannot fire) and
    // reset the framebuffer allocator (so the next run is not starved). Wire
    // it to the board's MICROPY_BOARD_START_SOFT_RESET hook.
    void mp_lcd_stm32_soft_reset(void);

#endif /* _STM32_LTDC_HW_H_ */
