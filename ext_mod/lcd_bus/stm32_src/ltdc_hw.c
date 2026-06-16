// Copyright (c) 2024 - 2025 Kevin G. Schlosser
// Copyright (c) 2026 Nunzio Raciti

// STM32 LTDC hardware layer — see ltdc_hw.h.
//
// Contains the STM32H743 (port,pin,signal)->LTDC-AF table, the pixel-clock
// (PLL3) + GPIO alternate-function setup, the LTDC register programming/init,
// the framebuffer swap, and the register-reload IRQ. rgb_bus.c (the RGBBus
// backend) is the only caller.

#include "rgb_bus.h"  // defines MP_LCD_STM32_HAS_LTDC for parts that have LTDC

#if defined(MP_LCD_STM32_HAS_LTDC)

    #include "ltdc_hw.h"
    #include "fb_alloc.h"  // mp_lcd_stm32_fb_reset (soft-reset hook)
    #include "dma2d_hw.h"  // dma2d_hw_deinit (soft-reset hook)
    #include STM32_HAL_H  // CMSIS register defs + HAL RCC/GPIO
    #include "irq.h"      // IRQ_PRI_TIMX
    #include "ltdc_dbg.h" // bench instrumentation (no-op unless LTDC_BENCH_DEBUG)

    #include <stddef.h>

    // GPIO port index. Matches MicroPython machine_pin_obj_t.port (0 = GPIOA)
    // and the AF table below.
    enum {
        LTDC_PORT_A, LTDC_PORT_B, LTDC_PORT_C, LTDC_PORT_D, LTDC_PORT_E,
        LTDC_PORT_F, LTDC_PORT_G, LTDC_PORT_H, LTDC_PORT_I, LTDC_PORT_J,
        LTDC_PORT_K
    };

    // LTDC signal (role). Order is referenced by ltdc_sig_for_* helpers.
    typedef enum {
        LTDC_SIG_HSYNC, LTDC_SIG_VSYNC, LTDC_SIG_DE, LTDC_SIG_CLK,
        LTDC_SIG_R0, LTDC_SIG_R1, LTDC_SIG_R2, LTDC_SIG_R3,
        LTDC_SIG_R4, LTDC_SIG_R5, LTDC_SIG_R6, LTDC_SIG_R7,
        LTDC_SIG_G0, LTDC_SIG_G1, LTDC_SIG_G2, LTDC_SIG_G3,
        LTDC_SIG_G4, LTDC_SIG_G5, LTDC_SIG_G6, LTDC_SIG_G7,
        LTDC_SIG_B0, LTDC_SIG_B1, LTDC_SIG_B2, LTDC_SIG_B3,
        LTDC_SIG_B4, LTDC_SIG_B5, LTDC_SIG_B6, LTDC_SIG_B7
    } ltdc_sig_t;

    typedef struct _ltdc_af_entry_t {
        uint8_t port;
        uint8_t pin;
        uint8_t sig;   // ltdc_sig_t
        uint8_t af;    // alternate-function index (GPIO AFR nibble)
    } ltdc_af_entry_t;

    // STM32H743 LTDC pin alternate functions, generated from the datasheet
    // alternate-function table (MicroPython's boards/stm32h743_af.csv, "LCD"
    // entries). A pin may carry different LTDC signals on different AFs, so
    // the key is (port, pin, signal). MicroPython's own pin AF table does not
    // include LTDC, hence this dedicated table.
    static const ltdc_af_entry_t ltdc_af_table[] = {
        { LTDC_PORT_A,  1, LTDC_SIG_R2  , 14 },
        { LTDC_PORT_A,  2, LTDC_SIG_R1  , 14 },
        { LTDC_PORT_A,  3, LTDC_SIG_B2  ,  9 },
        { LTDC_PORT_A,  3, LTDC_SIG_B5  , 14 },
        { LTDC_PORT_A,  4, LTDC_SIG_VSYNC, 14 },
        { LTDC_PORT_A,  5, LTDC_SIG_R4  , 14 },
        { LTDC_PORT_A,  6, LTDC_SIG_G2  , 14 },
        { LTDC_PORT_A,  8, LTDC_SIG_B3  , 13 },
        { LTDC_PORT_A,  8, LTDC_SIG_R6  , 14 },
        { LTDC_PORT_A,  9, LTDC_SIG_R5  , 14 },
        { LTDC_PORT_A, 10, LTDC_SIG_B4  , 12 },
        { LTDC_PORT_A, 10, LTDC_SIG_B1  , 14 },
        { LTDC_PORT_A, 11, LTDC_SIG_R4  , 14 },
        { LTDC_PORT_A, 12, LTDC_SIG_R5  , 14 },
        { LTDC_PORT_B,  0, LTDC_SIG_R3  ,  9 },
        { LTDC_PORT_B,  0, LTDC_SIG_G1  , 14 },
        { LTDC_PORT_B,  1, LTDC_SIG_R6  ,  9 },
        { LTDC_PORT_B,  1, LTDC_SIG_G0  , 14 },
        { LTDC_PORT_B,  8, LTDC_SIG_B6  , 14 },
        { LTDC_PORT_B,  9, LTDC_SIG_B7  , 14 },
        { LTDC_PORT_B, 10, LTDC_SIG_G4  , 14 },
        { LTDC_PORT_B, 11, LTDC_SIG_G5  , 14 },
        { LTDC_PORT_C,  0, LTDC_SIG_R5  , 14 },
        { LTDC_PORT_C,  6, LTDC_SIG_HSYNC, 14 },
        { LTDC_PORT_C,  7, LTDC_SIG_G6  , 14 },
        { LTDC_PORT_C,  9, LTDC_SIG_G3  , 10 },
        { LTDC_PORT_C,  9, LTDC_SIG_B2  , 14 },
        { LTDC_PORT_C, 10, LTDC_SIG_R2  , 14 },
        { LTDC_PORT_D,  3, LTDC_SIG_G7  , 14 },
        { LTDC_PORT_D,  6, LTDC_SIG_B2  , 14 },
        { LTDC_PORT_D, 10, LTDC_SIG_B3  , 14 },
        { LTDC_PORT_E,  4, LTDC_SIG_B0  , 14 },
        { LTDC_PORT_E,  5, LTDC_SIG_G0  , 14 },
        { LTDC_PORT_E,  6, LTDC_SIG_G1  , 14 },
        { LTDC_PORT_E, 11, LTDC_SIG_G3  , 14 },
        { LTDC_PORT_E, 12, LTDC_SIG_B4  , 14 },
        { LTDC_PORT_E, 13, LTDC_SIG_DE  , 14 },
        { LTDC_PORT_E, 14, LTDC_SIG_CLK , 14 },
        { LTDC_PORT_E, 15, LTDC_SIG_R7  , 14 },
        { LTDC_PORT_F, 10, LTDC_SIG_DE  , 14 },
        { LTDC_PORT_G,  6, LTDC_SIG_R7  , 14 },
        { LTDC_PORT_G,  7, LTDC_SIG_CLK , 14 },
        { LTDC_PORT_G,  8, LTDC_SIG_G7  , 14 },
        { LTDC_PORT_G, 10, LTDC_SIG_G3  ,  9 },
        { LTDC_PORT_G, 10, LTDC_SIG_B2  , 14 },
        { LTDC_PORT_G, 11, LTDC_SIG_B3  , 14 },
        { LTDC_PORT_G, 12, LTDC_SIG_B4  ,  9 },
        { LTDC_PORT_G, 12, LTDC_SIG_B1  , 14 },
        { LTDC_PORT_G, 13, LTDC_SIG_R0  , 14 },
        { LTDC_PORT_G, 14, LTDC_SIG_B0  , 14 },
        { LTDC_PORT_H,  2, LTDC_SIG_R0  , 14 },
        { LTDC_PORT_H,  3, LTDC_SIG_R1  , 14 },
        { LTDC_PORT_H,  4, LTDC_SIG_G5  ,  9 },
        { LTDC_PORT_H,  4, LTDC_SIG_G4  , 14 },
        { LTDC_PORT_H,  8, LTDC_SIG_R2  , 14 },
        { LTDC_PORT_H,  9, LTDC_SIG_R3  , 14 },
        { LTDC_PORT_H, 10, LTDC_SIG_R4  , 14 },
        { LTDC_PORT_H, 11, LTDC_SIG_R5  , 14 },
        { LTDC_PORT_H, 12, LTDC_SIG_R6  , 14 },
        { LTDC_PORT_H, 13, LTDC_SIG_G2  , 14 },
        { LTDC_PORT_H, 14, LTDC_SIG_G3  , 14 },
        { LTDC_PORT_H, 15, LTDC_SIG_G4  , 14 },
        { LTDC_PORT_I,  0, LTDC_SIG_G5  , 14 },
        { LTDC_PORT_I,  1, LTDC_SIG_G6  , 14 },
        { LTDC_PORT_I,  2, LTDC_SIG_G7  , 14 },
        { LTDC_PORT_I,  4, LTDC_SIG_B4  , 14 },
        { LTDC_PORT_I,  5, LTDC_SIG_B5  , 14 },
        { LTDC_PORT_I,  6, LTDC_SIG_B6  , 14 },
        { LTDC_PORT_I,  7, LTDC_SIG_B7  , 14 },
        { LTDC_PORT_I,  9, LTDC_SIG_VSYNC, 14 },
        { LTDC_PORT_I, 10, LTDC_SIG_HSYNC, 14 },
        { LTDC_PORT_I, 11, LTDC_SIG_G6  ,  9 },
        { LTDC_PORT_I, 12, LTDC_SIG_HSYNC, 14 },
        { LTDC_PORT_I, 13, LTDC_SIG_VSYNC, 14 },
        { LTDC_PORT_I, 14, LTDC_SIG_CLK , 14 },
        { LTDC_PORT_I, 15, LTDC_SIG_G2  ,  9 },
        { LTDC_PORT_I, 15, LTDC_SIG_R0  , 14 },
        { LTDC_PORT_J,  0, LTDC_SIG_R7  ,  9 },
        { LTDC_PORT_J,  0, LTDC_SIG_R1  , 14 },
        { LTDC_PORT_J,  1, LTDC_SIG_R2  , 14 },
        { LTDC_PORT_J,  2, LTDC_SIG_R3  , 14 },
        { LTDC_PORT_J,  3, LTDC_SIG_R4  , 14 },
        { LTDC_PORT_J,  4, LTDC_SIG_R5  , 14 },
        { LTDC_PORT_J,  5, LTDC_SIG_R6  , 14 },
        { LTDC_PORT_J,  6, LTDC_SIG_R7  , 14 },
        { LTDC_PORT_J,  7, LTDC_SIG_G0  , 14 },
        { LTDC_PORT_J,  8, LTDC_SIG_G1  , 14 },
        { LTDC_PORT_J,  9, LTDC_SIG_G2  , 14 },
        { LTDC_PORT_J, 10, LTDC_SIG_G3  , 14 },
        { LTDC_PORT_J, 11, LTDC_SIG_G4  , 14 },
        { LTDC_PORT_J, 12, LTDC_SIG_G3  ,  9 },
        { LTDC_PORT_J, 12, LTDC_SIG_B0  , 14 },
        { LTDC_PORT_J, 13, LTDC_SIG_B4  ,  9 },
        { LTDC_PORT_J, 13, LTDC_SIG_B1  , 14 },
        { LTDC_PORT_J, 14, LTDC_SIG_B2  , 14 },
        { LTDC_PORT_J, 15, LTDC_SIG_B3  , 14 },
        { LTDC_PORT_K,  0, LTDC_SIG_G5  , 14 },
        { LTDC_PORT_K,  1, LTDC_SIG_G6  , 14 },
        { LTDC_PORT_K,  2, LTDC_SIG_G7  , 14 },
        { LTDC_PORT_K,  3, LTDC_SIG_B4  , 14 },
        { LTDC_PORT_K,  4, LTDC_SIG_B5  , 14 },
        { LTDC_PORT_K,  5, LTDC_SIG_B6  , 14 },
        { LTDC_PORT_K,  6, LTDC_SIG_B7  , 14 },
        { LTDC_PORT_K,  7, LTDC_SIG_DE  , 14 },
    };

    #define LTDC_AF_TABLE_LEN (sizeof(ltdc_af_table) / sizeof(ltdc_af_table[0]))

    // Resolve the LTDC alternate-function for (port, pin) carrying `sig`.
    // Returns the AF index, or -1 if that pin cannot carry that LTDC signal.
    static int ltdc_lookup_af(uint8_t port, uint8_t pin, ltdc_sig_t sig)
    {
        for (size_t i = 0; i < LTDC_AF_TABLE_LEN; i++) {
            const ltdc_af_entry_t *e = &ltdc_af_table[i];
            if (e->port == port && e->pin == pin && e->sig == (uint8_t)sig) {
                return (int)e->af;
            }
        }
        return -1;
    }

    // Enable the GPIO bank clock for `port` (RCC AHB4ENR GPIOxEN bits are
    // contiguous from GPIOAEN). A read-back ensures the clock is live before
    // the bank is configured.
    static void ltdc_gpio_clk_enable(uint8_t port)
    {
        volatile uint32_t tmp;
        RCC->AHB4ENR |= (RCC_AHB4ENR_GPIOAEN << port);
        tmp = RCC->AHB4ENR;
        (void)tmp;
    }

    // Configure one resolved LTDC pin: enable its bank clock and switch it to
    // the LTDC alternate function (push-pull, very-high speed, no pull).
    // Register-level GPIO config (MODER/OTYPER/OSPEEDR/PUPDR/AFR), so it does
    // not depend on the HAL GPIO driver. Returns LCD_FAIL if the pin has no
    // LTDC AF for `sig`.
    static mp_lcd_err_t ltdc_cfg_pin(const ltdc_hw_pin_t *p, ltdc_sig_t sig)
    {
        if (!p->present) {
            return LCD_OK;
        }

        int af = ltdc_lookup_af(p->port, p->pin, sig);
        if (af < 0) {
            return LCD_FAIL;
        }

        ltdc_gpio_clk_enable(p->port);

        GPIO_TypeDef *g = (GPIO_TypeDef *)p->gpio;
        uint32_t pin = (uint32_t)p->pin;

        // MODER: alternate function (0b10)
        g->MODER = (g->MODER & ~(0x3UL << (pin * 2))) | (0x2UL << (pin * 2));
        // OTYPER: push-pull (0)
        g->OTYPER &= ~(0x1UL << pin);
        // OSPEEDR: very high speed (0b11)
        g->OSPEEDR |= (0x3UL << (pin * 2));
        // PUPDR: no pull-up/down (0)
        g->PUPDR &= ~(0x3UL << (pin * 2));
        // AFR[0] for pins 0-7, AFR[1] for pins 8-15
        uint32_t idx = pin >> 3;
        uint32_t shift = (pin & 0x7) * 4;
        g->AFR[idx] = (g->AFR[idx] & ~(0xFUL << shift)) | ((uint32_t)af << shift);

        return LCD_OK;
    }

    // Configure PLL3 to feed the LTDC pixel clock (PLL3R). M/N/P/Q/R come from
    // the caller (the Python board helper, which knows HSE + the panel pixel
    // clock). VCO range/select track the reference (PR #407) for the typical
    // ~1-5 MHz PLL3 input produced by these M dividers.
    static mp_lcd_err_t ltdc_cfg_pll3(const ltdc_hw_pll3_t *pll3)
    {
        RCC_PeriphCLKInitTypeDef pc = {0};
        pc.PeriphClockSelection = RCC_PERIPHCLK_LTDC;
        pc.PLL3.PLL3M = pll3->m;
        pc.PLL3.PLL3N = pll3->n;
        pc.PLL3.PLL3P = pll3->p;
        pc.PLL3.PLL3Q = pll3->q;
        pc.PLL3.PLL3R = pll3->r;
        pc.PLL3.PLL3RGE = RCC_PLL3VCIRANGE_2;
        pc.PLL3.PLL3VCOSEL = RCC_PLL3VCOWIDE;
        pc.PLL3.PLL3FRACN = 0;

        if (HAL_RCCEx_PeriphCLKConfig(&pc) != HAL_OK) {
            return LCD_FAIL;
        }
        return LCD_OK;
    }

    // Configure every present pin in `cfg` to its LTDC alternate function.
    // Used by ltdc_hw_init (part 2). Returns LCD_FAIL on the first pin that
    // cannot carry its LTDC signal.
    static mp_lcd_err_t ltdc_cfg_all_pins(const ltdc_hw_config_t *cfg)
    {
        mp_lcd_err_t ret;
        if ((ret = ltdc_cfg_pin(&cfg->hsync, LTDC_SIG_HSYNC)) != LCD_OK) return ret;
        if ((ret = ltdc_cfg_pin(&cfg->vsync, LTDC_SIG_VSYNC)) != LCD_OK) return ret;
        if ((ret = ltdc_cfg_pin(&cfg->de,    LTDC_SIG_DE))    != LCD_OK) return ret;
        if ((ret = ltdc_cfg_pin(&cfg->pclk,  LTDC_SIG_CLK))   != LCD_OK) return ret;

        // Iterate all 8 indices, not just a contiguous count: an RGB565 panel
        // is wired to the high LTDC colour bits (e.g. R3..R7, G2..G7, B3..B7),
        // so r[i]/g[i]/b[i] index i IS the LTDC R<i>/G<i>/B<i> signal and the
        // low indices may be absent. ltdc_cfg_pin skips absent (.present)
        // lines.
        for (uint8_t i = 0; i < 8; i++) {
            if ((ret = ltdc_cfg_pin(&cfg->r[i], (ltdc_sig_t)(LTDC_SIG_R0 + i))) != LCD_OK) return ret;
            if ((ret = ltdc_cfg_pin(&cfg->g[i], (ltdc_sig_t)(LTDC_SIG_G0 + i))) != LCD_OK) return ret;
            if ((ret = ltdc_cfg_pin(&cfg->b[i], (ltdc_sig_t)(LTDC_SIG_B0 + i))) != LCD_OK) return ret;
        }
        return LCD_OK;
    }

    // ---------------------------------------------------------------------
    // LTDC register programming + init. The framebuffer swap and the
    // register-reload IRQ are below.
    // ---------------------------------------------------------------------

    // File-static LTDC state, needed by the swap/IRQ path (part 3).
    // volatile: written by LTDC_IRQHandler and read on the thread side; keeps
    // the compiler from caching values across the ISR boundary.
    static volatile struct {
        ltdc_hw_vsync_cb_t cb;
        void *cb_arg;
        void *pending_fb;
        bool  swap_pending;
        uint16_t width;
        uint16_t height;
        uint8_t  bytes_per_pixel;
    } ltdc_state;

    // True once ltdc_hw_init has enabled the LTDC clock/peripheral this
    // session. Read by mp_lcd_stm32_soft_reset to know the LTDC registers are
    // safe to touch (clock on). Like ltdc_state it survives a soft reset,
    // which is exactly what lets the soft-reset hook quiet a still-running
    // LTDC from the previous run.
    static bool ltdc_initialized = false;

    // LTDC layer-0 pixel format (LTDC_LxPFCR PF field) from bpp.
    static uint32_t ltdc_pixel_format(uint8_t bpp)
    {
        switch (bpp) {
            case 32: return 0;  // ARGB8888
            case 24: return 1;  // RGB888
            case 16:
            default: return 2;  // RGB565
        }
    }

    // Point layer 0 at `fb` and (re)program its line geometry. Does NOT reload
    // the shadow registers — the caller chooses immediate (init) or
    // vertical-blanking (swap) reload via LTDC->SRCR.
    static void ltdc_layer0_set_fb(void *fb, uint16_t width, uint16_t height, uint8_t bytes_per_pixel)
    {
        uint32_t line_bytes = (uint32_t)width * bytes_per_pixel;

        LTDC_Layer1->CFBAR = (uint32_t)(uintptr_t)fb;
        LTDC_Layer1->CFBLR = ((line_bytes) << LTDC_LxCFBLR_CFBP_Pos) |
                             ((line_bytes + 3U) << LTDC_LxCFBLR_CFBLL_Pos);
        LTDC_Layer1->CFBLNR = (uint32_t)height << LTDC_LxCFBLNR_CFBLNBR_Pos;
    }

    mp_lcd_err_t ltdc_hw_init(const ltdc_hw_config_t *cfg, void *fb,
                              ltdc_hw_vsync_cb_t cb, void *cb_arg)
    {
        mp_lcd_err_t ret;

        ltdc_state.cb = cb;
        ltdc_state.cb_arg = cb_arg;
        ltdc_state.pending_fb = NULL;
        ltdc_state.swap_pending = false;
        ltdc_state.width = cfg->width;
        ltdc_state.height = cfg->height;
        ltdc_state.bytes_per_pixel = (uint8_t)(cfg->bpp / 8);

        // 1) Pixel clock (PLL3 -> LTDC) and the LTDC peripheral clock.
        if ((ret = ltdc_cfg_pll3(&cfg->pll3)) != LCD_OK) {
            return ret;
        }

        volatile uint32_t tmp;
        RCC->APB3ENR |= RCC_APB3ENR_LTDCEN;
        tmp = RCC->APB3ENR;
        (void)tmp;

        // 2) GPIO alternate functions for all present LTDC pins.
        if ((ret = ltdc_cfg_all_pins(cfg)) != LCD_OK) {
            return ret;
        }

        // 3) Timing registers (RM0433; all fields are "value - 1" accumulated).
        uint32_t hsw    = (uint32_t)cfg->hsync_pulse_width - 1U;
        uint32_t ahbp   = (uint32_t)cfg->hsync_pulse_width + cfg->hsync_back_porch - 1U;
        uint32_t aaw    = ahbp + cfg->width;
        uint32_t totalw = aaw + cfg->hsync_front_porch;

        uint32_t vsh    = (uint32_t)cfg->vsync_pulse_width - 1U;
        uint32_t avbp   = (uint32_t)cfg->vsync_pulse_width + cfg->vsync_back_porch - 1U;
        uint32_t aah    = avbp + cfg->height;
        uint32_t totalh = aah + cfg->vsync_front_porch;

        LTDC->SSCR = (hsw    << LTDC_SSCR_HSW_Pos)    | (vsh    << LTDC_SSCR_VSH_Pos);
        LTDC->BPCR = (ahbp   << LTDC_BPCR_AHBP_Pos)   | (avbp   << LTDC_BPCR_AVBP_Pos);
        LTDC->AWCR = (aaw    << LTDC_AWCR_AAW_Pos)    | (aah    << LTDC_AWCR_AAH_Pos);
        LTDC->TWCR = (totalw << LTDC_TWCR_TOTALW_Pos) | (totalh << LTDC_TWCR_TOTALH_Pos);

        // 4) Signal polarities (GCR). ESP-style flags -> LTDC GCR bits:
        //   hsync/vsync_idle_low -> sync pulse active high -> HSPOL/VSPOL = 1
        //   de_idle_high         -> DE active low          -> DEPOL = 0
        //   pclk_active_low      -> latch on falling edge   -> PCPOL = 1
        uint32_t gcr = LTDC->GCR;
        gcr &= ~(LTDC_GCR_HSPOL | LTDC_GCR_VSPOL | LTDC_GCR_DEPOL | LTDC_GCR_PCPOL);
        if (cfg->hsync_idle_low)  gcr |= LTDC_GCR_HSPOL;
        if (cfg->vsync_idle_low)  gcr |= LTDC_GCR_VSPOL;
        if (!cfg->de_idle_high)   gcr |= LTDC_GCR_DEPOL;
        if (cfg->pclk_active_low) gcr |= LTDC_GCR_PCPOL;
        LTDC->GCR = gcr;

        // 5) Background color (black).
        LTDC->BCCR = 0;

        // 6) Layer 0 window = the full active area.
        uint32_t whstpos = ahbp + 1U;   // first active column
        uint32_t whsppos = aaw;         // last active column
        uint32_t wvstpos = avbp + 1U;   // first active line
        uint32_t wvsppos = aah;         // last active line

        LTDC_Layer1->WHPCR = (whsppos << LTDC_LxWHPCR_WHSPPOS_Pos) |
                             (whstpos << LTDC_LxWHPCR_WHSTPOS_Pos);
        LTDC_Layer1->WVPCR = (wvsppos << LTDC_LxWVPCR_WVSPPOS_Pos) |
                             (wvstpos << LTDC_LxWVPCR_WVSTPOS_Pos);

        LTDC_Layer1->PFCR = ltdc_pixel_format(cfg->bpp);

        // Single opaque layer: constant alpha 255, default color black,
        // blend = CA / (1 - CA).
        LTDC_Layer1->CACR = 0xFF;
        LTDC_Layer1->DCCR = 0;
        LTDC_Layer1->BFCR = (0x4U << LTDC_LxBFCR_BF1_Pos) |
                            (0x5U << LTDC_LxBFCR_BF2_Pos);

        ltdc_layer0_set_fb(fb, cfg->width, cfg->height, ltdc_state.bytes_per_pixel);

        // Enable layer 0.
        LTDC_Layer1->CR |= LTDC_LxCR_LEN;

        // 7) Load shadow registers immediately, then enable the controller.
        LTDC->SRCR = LTDC_SRCR_IMR;
        LTDC->GCR |= LTDC_GCR_LTDCEN;

        // The register-reload interrupt signals that a double-buffer swap has
        // gone live (enabled per-swap via IER in ltdc_hw_set_pending_fb); its
        // handler only sets the trans_done flag the main thread waits on. Wire
        // the NVIC at the same priority as the MicroPython timer IRQs.
        NVIC_SetPriority(LTDC_IRQn, IRQ_PRI_TIMX);
        NVIC_EnableIRQ(LTDC_IRQn);

        ltdc_dbg_init();  // configure the PE2 (DBG_A) debug pin (no-op in production)

        ltdc_initialized = true;
        return LCD_OK;
    }


    // LTDC global interrupt. Fires on register-reload completion (the
    // vertical-blanking swap requested by ltdc_hw_set_pending_fb). Overrides
    // the weak handler in the startup vector table.
    void LTDC_IRQHandler(void)
    {
        if (LTDC->ISR & LTDC_ISR_RRIF) {
            LTDC->ICR = LTDC_ICR_CRRIF;     // clear the reload flag
            LTDC->IER &= ~LTDC_IER_RRIE;    // one-shot: re-armed per swap
            if (ltdc_state.swap_pending) {
                ltdc_state.swap_pending = false;
                if (ltdc_state.cb != NULL) {
                    // Runs in IRQ context; the callback (rgb_bus.c) only sets
                    // the trans_done flag. The main thread is waiting on it in
                    // stm32_rgb_tx_color and makes the Python flush-ready call
                    // there, synchronously.
                    ltdc_state.cb(ltdc_state.cb_arg);
                }
            }
        }
    }

    // ---------------------------------------------------------------------
    // Framebuffer swap + teardown.
    //
    // Single buffer: the caller composites directly into the live framebuffer
    // and reports flush-ready synchronously; ltdc_hw_set_pending_fb is not
    // used. Double buffer: ltdc_hw_set_pending_fb swaps tear-free on the next
    // vertical blanking; the register-reload IRQ then sets the trans_done flag
    // via ltdc_state.cb, and stm32_rgb_tx_color (waiting on it) makes the
    // Python flush-ready call synchronously.
    // ---------------------------------------------------------------------

    void ltdc_hw_set_pending_fb(void *fb)
    {
        ltdc_state.pending_fb = fb;
        ltdc_state.swap_pending = true;

        // Program the new framebuffer into layer 0's shadow registers, arm the
        // register-reload interrupt, and request a reload at the next vertical
        // blanking (tear-free). LTDC_IRQHandler fires when the swap is live.
        ltdc_layer0_set_fb(fb, ltdc_state.width, ltdc_state.height,
                           ltdc_state.bytes_per_pixel);
        LTDC->ICR = LTDC_ICR_CRRIF;     // clear any stale reload flag
        LTDC->IER |= LTDC_IER_RRIE;     // enable register-reload interrupt
        LTDC->SRCR = LTDC_SRCR_VBR;     // reload on next vertical blanking
    }

    void ltdc_hw_cancel_pending_swap(void)
    {
        // Abort a swap requested via ltdc_hw_set_pending_fb whose reload IRQ
        // never completed (see the timeout in stm32_rgb_tx_color). Disarm the
        // register-reload interrupt, clear any pending reload flag, and drop the
        // software pending state. The controller keeps scanning the
        // previously-live framebuffer; no teardown, so the bus stays usable.
        LTDC->IER &= ~LTDC_IER_RRIE;
        LTDC->ICR = LTDC_ICR_CRRIF;
        ltdc_state.swap_pending = false;
        ltdc_state.pending_fb = NULL;
    }

    void ltdc_hw_deinit(void)
    {
        // Idempotent: safe to call more than once and in any state. On a soft
        // reset this runs twice — once from the board soft-reset hook
        // (mp_lcd_stm32_soft_reset) and again from the RGBBus finalizer via
        // gc_sweep_all (stm32_rgb_del). The register accesses below need the
        // LTDC clock, so they are gated on ltdc_initialized; the second call
        // (clock already off) only clears the software state.
        NVIC_DisableIRQ(LTDC_IRQn);

        if (ltdc_initialized) {
            // Stop the reload IRQ, disable layer 0, reload, then stop the
            // controller and its clock. Stopping the controller halts the
            // LTDC AHB DMA — important during soft-reset teardown, before the
            // rest of main.c deinits timers/clocks/PLLs out from under it.
            LTDC->IER &= ~LTDC_IER_RRIE;
            LTDC_Layer1->CR &= ~LTDC_LxCR_LEN;
            LTDC->SRCR = LTDC_SRCR_IMR;
            LTDC->GCR &= ~LTDC_GCR_LTDCEN;
            RCC->APB3ENR &= ~RCC_APB3ENR_LTDCEN;

            // Park PLL3 (the LTDC pixel-clock source — exclusive to LTDC on
            // these boards; USB uses HSI48, SDMMC uses PLL1Q) so the NEXT run
            // reconfigures it from a stopped state, exactly as after a cold
            // boot. A soft reset otherwise leaves PLL3 locked and spinning;
            // re-locking it from a running state can settle to a marginally
            // wrong/unstable pixel clock, producing an intermittent diagonal /
            // sheared image on the first frames (only ever seen after a soft
            // reset, never after a hard reset — the proof it is residual clock
            // state). The LTDC clock is already off above, so nothing consumes
            // PLL3 here. Bounded busy wait: PLL3 releases lock in microseconds.
            RCC->CR &= ~RCC_CR_PLL3ON;
            for (volatile uint32_t i = 0;
                 (RCC->CR & RCC_CR_PLL3RDY) && i < 100000U; i++) {
            }

            ltdc_initialized = false;
        }

        ltdc_state.cb = NULL;
        ltdc_state.cb_arg = NULL;
        ltdc_state.pending_fb = NULL;
        ltdc_state.swap_pending = false;
    }

    // Soft-reset hook (called from the board's MICROPY_BOARD_START_SOFT_RESET,
    // i.e. at session teardown before the rest of main.c deinits the system
    // and the GC heap is reset for the next run).
    //
    // On a soft reset (Ctrl-D / machine.soft_reset) this file's static state
    // (ltdc_state, ltdc_initialized), the DMA2D layer's static state
    // (dma2d_initialized) and the framebuffer allocator's block table survive,
    // while the RGBBus object that owns them is about to be freed. Three things
    // must be undone:
    //   1. Fully stop the LTDC — not just quiet its IRQ. Leaving the
    //      controller scanning means its AHB DMA keeps reading SDRAM while the
    //      subsequent soft-reset deinits tear down timers/clocks/PLLs, which
    //      faults the bus and hard-resets the MCU. ltdc_hw_deinit halts the
    //      controller (and is idempotent, so the later finalizer call from
    //      gc_sweep_all is a safe no-op).
    //   2. Fully stop the DMA2D — symmetrically with the LTDC. The PARTIAL
    //      pipeline leaves DMA2D clocked and its NVIC line enabled, and
    //      dma2d_hw_init() early-returns when dma2d_initialized is still set,
    //      so without this the NEXT run inherits the peripheral half-configured
    //      (clock on, stale CR/NVIC, dma2d_done possibly latched) instead of a
    //      clean re-init. dma2d_hw_deinit clears the clock, NVIC and the static
    //      flag (idempotent, so the later finalizer call is a safe no-op).
    //   3. Reset the framebuffer allocator so the next run is not starved
    //      (otherwise allocate_framebuffer fails with MemoryError).
    void mp_lcd_stm32_soft_reset(void)
    {
        ltdc_hw_deinit();
        dma2d_hw_deinit();
        mp_lcd_stm32_fb_reset();
    }

#endif /* MP_LCD_STM32_HAS_LTDC */
