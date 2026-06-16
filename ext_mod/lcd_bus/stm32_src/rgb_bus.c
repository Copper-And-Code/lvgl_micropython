// Copyright (c) 2024 - 2025 Kevin G. Schlosser
// Copyright (c) 2026 Nunzio Raciti

// STM32 (LTDC) backend of RGBBus.
//
// Constructor takes the LTDC pins as MicroPython Pin objects (resolved via
// pin_find to gpio/port/pin; the LTDC alternate function is resolved
// internally by ltdc_hw), explicit r0..r7 / g0..g7 / b0..b7 colour lines
// (up to RGB888), panel timings, signal polarities, and the PLL3 pixel-clock
// parameters supplied by the Python board helper. Only the constructor
// differs from the ESP32 RGB backend; all methods come from the
// shared mp_lcd_bus_locals_dict.
//
// Framebuffers live in reserved SDRAM (fb_alloc.c, off the GC heap) and
// are scanned out directly by the LTDC, so for full-screen buffers LVGL
// renders straight into the scan-out buffer and tx_color only reports
// flush-ready (single buffer) or swaps on vertical blanking (double buffer).

#include "rgb_bus.h"

#if defined(MP_LCD_STM32_HAS_LTDC)

    // local includes
    #include "lcd_types.h"
    #include "modlcd_bus.h"
    #include "fb_alloc.h"
    #include "ltdc_hw.h"
    #include "dma2d_hw.h"           // PARTIAL pipeline copy engine
    #include "sw_rotate_interim.h"  // PARTIAL pipeline rotation (interim, §3.4)
    #include "ltdc_dbg.h"           // bench instrumentation (no-op unless LTDC_BENCH_DEBUG)

    // micropython / port includes
    #include "py/obj.h"
    #include "py/runtime.h"
    #include "py/objarray.h"
    #include "py/binary.h"
    #include "py/mphal.h"   // mp_hal_ticks_ms
    #include "pin.h"   // machine_pin_obj_t, pin_find

    // stdlib includes
    #include <string.h>

    // Upper bound on the double-buffer vertical-blanking swap wait. The reload
    // IRQ normally fires within one frame (~16 ms @60 Hz). This bound is large
    // enough never to false-trigger on a real panel (~60 frames @60 Hz, ~10
    // @10 Hz) yet rescues the main thread quickly if the reload never completes
    // (mis-programmed LTDC, wrong pixel clock, masked IRQ, stopped panel).
    #define LTDC_SWAP_TIMEOUT_MS 1000

    // PARTIAL post-swap resync strategy. 1 = dirty-area resync (copy only the
    // rectangles updated this frame, at any rotation via partial_dest_rect;
    // falls back to a full copy only on rect-cap overflow). 0 = always
    // full-screen resync (the original, self-healing path) — kept as a fallback
    // until the dirty-area path is bench-verified. See
    // docs/stm32_ltdc/AGENT_TASK_resync_dirty_area.md.
    #ifndef STM32_RGB_DIRTY_RESYNC
    #define STM32_RGB_DIRTY_RESYNC 1
    #endif

    mp_lcd_err_t stm32_rgb_del(mp_obj_t obj);
    mp_lcd_err_t stm32_rgb_init(mp_obj_t obj, uint16_t width, uint16_t height, uint8_t bpp, uint32_t buffer_size, bool rgb565_byte_swap, uint8_t cmd_bits, uint8_t param_bits);
    mp_lcd_err_t stm32_rgb_get_lane_count(mp_obj_t obj, uint8_t *lane_count);
    mp_lcd_err_t stm32_rgb_rx_param(mp_obj_t obj, int lcd_cmd, void *param, size_t param_size);
    mp_lcd_err_t stm32_rgb_tx_param(mp_obj_t obj, int lcd_cmd, void *param, size_t param_size);
    mp_lcd_err_t stm32_rgb_tx_color(mp_obj_t obj, int lcd_cmd, void *color, size_t color_size, int x_start, int y_start, int x_end, int y_end, uint8_t rotation, bool last_update);
    mp_obj_t stm32_rgb_allocate_framebuffer(mp_obj_t obj, uint32_t size, uint32_t caps);
    mp_obj_t stm32_rgb_free_framebuffer(mp_obj_t obj, mp_obj_t buf);

    // Resolve a MicroPython Pin object into an ltdc_hw_pin_t. mp_const_none
    // marks an unused line (present = false).
    static void stm32_rgb_resolve_pin(mp_obj_t pin_obj, ltdc_hw_pin_t *out)
    {
        if (pin_obj == mp_const_none) {
            out->gpio = NULL;
            out->port = 0;
            out->pin = 0;
            out->present = false;
            return;
        }

        const machine_pin_obj_t *p = pin_find(pin_obj);
        out->gpio = (void *)p->gpio;
        out->port = (uint8_t)p->port;
        out->pin = (uint8_t)p->pin;
        out->present = true;
    }


    mp_obj_t mp_lcd_rgb_bus_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *all_args)
    {
        enum {
            ARG_hsync, ARG_vsync, ARG_de, ARG_pclk,
            ARG_r0, ARG_r1, ARG_r2, ARG_r3, ARG_r4, ARG_r5, ARG_r6, ARG_r7,
            ARG_g0, ARG_g1, ARG_g2, ARG_g3, ARG_g4, ARG_g5, ARG_g6, ARG_g7,
            ARG_b0, ARG_b1, ARG_b2, ARG_b3, ARG_b4, ARG_b5, ARG_b6, ARG_b7,
            ARG_pll3_m, ARG_pll3_n, ARG_pll3_p, ARG_pll3_q, ARG_pll3_r,
            ARG_hsync_pulse_width, ARG_hsync_back_porch, ARG_hsync_front_porch,
            ARG_vsync_pulse_width, ARG_vsync_back_porch, ARG_vsync_front_porch,
            ARG_hsync_idle_low, ARG_vsync_idle_low, ARG_de_idle_high,
            ARG_pclk_active_low, ARG_rgb565_dither
        };

        const mp_arg_t allowed_args[] = {
            { MP_QSTR_hsync, MP_ARG_OBJ | MP_ARG_KW_ONLY | MP_ARG_REQUIRED },
            { MP_QSTR_vsync, MP_ARG_OBJ | MP_ARG_KW_ONLY | MP_ARG_REQUIRED },
            { MP_QSTR_de,    MP_ARG_OBJ | MP_ARG_KW_ONLY | MP_ARG_REQUIRED },
            { MP_QSTR_pclk,  MP_ARG_OBJ | MP_ARG_KW_ONLY | MP_ARG_REQUIRED },
            { MP_QSTR_r0, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_r1, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_r2, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_r3, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_r4, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_r5, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_r6, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_r7, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_g0, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_g1, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_g2, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_g3, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_g4, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_g5, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_g6, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_g7, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_b0, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_b1, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_b2, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_b3, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_b4, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_b5, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_b6, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_b7, MP_ARG_OBJ | MP_ARG_KW_ONLY, { .u_obj = mp_const_none } },
            { MP_QSTR_pll3_m, MP_ARG_INT | MP_ARG_KW_ONLY, { .u_int = 5  } },
            { MP_QSTR_pll3_n, MP_ARG_INT | MP_ARG_KW_ONLY, { .u_int = 40 } },
            { MP_QSTR_pll3_p, MP_ARG_INT | MP_ARG_KW_ONLY, { .u_int = 2  } },
            { MP_QSTR_pll3_q, MP_ARG_INT | MP_ARG_KW_ONLY, { .u_int = 4  } },
            { MP_QSTR_pll3_r, MP_ARG_INT | MP_ARG_KW_ONLY, { .u_int = 4  } },
            { MP_QSTR_hsync_pulse_width, MP_ARG_INT | MP_ARG_KW_ONLY, { .u_int = 1 } },
            { MP_QSTR_hsync_back_porch,  MP_ARG_INT | MP_ARG_KW_ONLY, { .u_int = 0 } },
            { MP_QSTR_hsync_front_porch, MP_ARG_INT | MP_ARG_KW_ONLY, { .u_int = 0 } },
            { MP_QSTR_vsync_pulse_width, MP_ARG_INT | MP_ARG_KW_ONLY, { .u_int = 1 } },
            { MP_QSTR_vsync_back_porch,  MP_ARG_INT | MP_ARG_KW_ONLY, { .u_int = 0 } },
            { MP_QSTR_vsync_front_porch, MP_ARG_INT | MP_ARG_KW_ONLY, { .u_int = 0 } },
            { MP_QSTR_hsync_idle_low,  MP_ARG_BOOL | MP_ARG_KW_ONLY, { .u_bool = false } },
            { MP_QSTR_vsync_idle_low,  MP_ARG_BOOL | MP_ARG_KW_ONLY, { .u_bool = false } },
            { MP_QSTR_de_idle_high,    MP_ARG_BOOL | MP_ARG_KW_ONLY, { .u_bool = false } },
            { MP_QSTR_pclk_active_low, MP_ARG_BOOL | MP_ARG_KW_ONLY, { .u_bool = false } },
            { MP_QSTR_rgb565_dither,   MP_ARG_BOOL | MP_ARG_KW_ONLY, { .u_bool = false } },
        };

        mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
        mp_arg_parse_all_kw_array(n_args, n_kw, all_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

        // m_new0 forces zero-init of every field regardless of the
        // MICROPY_GC_CONSERVATIVE_CLEAR build option. m_new_obj() maps to
        // m_malloc (not m_malloc0): it only zeroes the whole block when
        // MICROPY_GC_CONSERVATIVE_CLEAR is set (the default, = MICROPY_ENABLE_GC),
        // so relying on it would leave view1/view2/buffer_flags/etc. holding
        // garbage if that option were ever disabled.
        mp_lcd_rgb_bus_obj_t *self = m_new0(mp_lcd_rgb_bus_obj_t, 1);
        self->base.type = &mp_lcd_rgb_bus_type;
        self->callback = mp_const_none;
        self->rgb565_dither = (uint8_t)args[ARG_rgb565_dither].u_bool;

        ltdc_hw_config_t *cfg = &self->ltdc_cfg;

        stm32_rgb_resolve_pin(args[ARG_hsync].u_obj, &cfg->hsync);
        stm32_rgb_resolve_pin(args[ARG_vsync].u_obj, &cfg->vsync);
        stm32_rgb_resolve_pin(args[ARG_de].u_obj,    &cfg->de);
        stm32_rgb_resolve_pin(args[ARG_pclk].u_obj,  &cfg->pclk);

        // Resolve r/g/b lines; counts are the number of contiguous present
        // lines starting at index 0.
        for (uint8_t i = 0; i < 8; i++) {
            stm32_rgb_resolve_pin(args[ARG_r0 + i].u_obj, &cfg->r[i]);
            stm32_rgb_resolve_pin(args[ARG_g0 + i].u_obj, &cfg->g[i]);
            stm32_rgb_resolve_pin(args[ARG_b0 + i].u_obj, &cfg->b[i]);
        }
        // Count present lines (lane-count info only). An RGB565 panel wires
        // the high LTDC colour bits (e.g. R3..R7), so present lines are not
        // necessarily contiguous from index 0 — count all 8.
        cfg->r_count = 0; cfg->g_count = 0; cfg->b_count = 0;
        for (uint8_t i = 0; i < 8; i++) {
            if (cfg->r[i].present) cfg->r_count++;
            if (cfg->g[i].present) cfg->g_count++;
            if (cfg->b[i].present) cfg->b_count++;
        }

        cfg->pll3.m = (uint16_t)args[ARG_pll3_m].u_int;
        cfg->pll3.n = (uint16_t)args[ARG_pll3_n].u_int;
        cfg->pll3.p = (uint16_t)args[ARG_pll3_p].u_int;
        cfg->pll3.q = (uint16_t)args[ARG_pll3_q].u_int;
        cfg->pll3.r = (uint16_t)args[ARG_pll3_r].u_int;

        cfg->hsync_pulse_width = (uint16_t)args[ARG_hsync_pulse_width].u_int;
        cfg->hsync_back_porch  = (uint16_t)args[ARG_hsync_back_porch].u_int;
        cfg->hsync_front_porch = (uint16_t)args[ARG_hsync_front_porch].u_int;
        cfg->vsync_pulse_width = (uint16_t)args[ARG_vsync_pulse_width].u_int;
        cfg->vsync_back_porch  = (uint16_t)args[ARG_vsync_back_porch].u_int;
        cfg->vsync_front_porch = (uint16_t)args[ARG_vsync_front_porch].u_int;

        cfg->hsync_idle_low  = (bool)args[ARG_hsync_idle_low].u_bool;
        cfg->vsync_idle_low  = (bool)args[ARG_vsync_idle_low].u_bool;
        cfg->de_idle_high    = (bool)args[ARG_de_idle_high].u_bool;
        cfg->pclk_active_low = (bool)args[ARG_pclk_active_low].u_bool;

        self->panel_io_handle.get_lane_count       = &stm32_rgb_get_lane_count;
        self->panel_io_handle.del                  = &stm32_rgb_del;
        self->panel_io_handle.rx_param             = &stm32_rgb_rx_param;
        self->panel_io_handle.tx_param             = &stm32_rgb_tx_param;
        self->panel_io_handle.tx_color             = &stm32_rgb_tx_color;
        self->panel_io_handle.init                 = &stm32_rgb_init;
        self->panel_io_handle.allocate_framebuffer = &stm32_rgb_allocate_framebuffer;
        self->panel_io_handle.free_framebuffer     = &stm32_rgb_free_framebuffer;

        return MP_OBJ_FROM_PTR(self);
    }


    mp_lcd_err_t stm32_rgb_get_lane_count(mp_obj_t obj, uint8_t *lane_count)
    {
        mp_lcd_rgb_bus_obj_t *self = (mp_lcd_rgb_bus_obj_t *)obj;
        *lane_count = (uint8_t)(self->ltdc_cfg.r_count + self->ltdc_cfg.g_count + self->ltdc_cfg.b_count);
        return LCD_OK;
    }


    // RGB panels have no command channel; tx_param/rx_param are no-ops.
    mp_lcd_err_t stm32_rgb_tx_param(mp_obj_t obj, int lcd_cmd, void *param, size_t param_size)
    {
        LCD_UNUSED(obj); LCD_UNUSED(lcd_cmd); LCD_UNUSED(param); LCD_UNUSED(param_size);
        return LCD_OK;
    }

    mp_lcd_err_t stm32_rgb_rx_param(mp_obj_t obj, int lcd_cmd, void *param, size_t param_size)
    {
        LCD_UNUSED(obj); LCD_UNUSED(lcd_cmd); LCD_UNUSED(param); LCD_UNUSED(param_size);
        return LCD_OK;
    }


    // Allocate a framebuffer from the linker-reserved, MPU-non-cacheable
    // SDRAM region (fb_alloc.c). caps is defined-but-unused on
    // STM32 (all SDRAM is reachable by LTDC/DMA2D).
    mp_obj_t stm32_rgb_allocate_framebuffer(mp_obj_t obj, uint32_t size, uint32_t caps)
    {
        mp_lcd_rgb_bus_obj_t *self = (mp_lcd_rgb_bus_obj_t *)obj;

        void *buf = mp_lcd_stm32_fb_alloc(size);
        if (buf == NULL) {
            mp_raise_msg_varg(&mp_type_MemoryError, MP_ERROR_TEXT("Not enough framebuffer SDRAM available (%d)"), size);
            return mp_const_none;
        }

        memset(buf, 0, size);

        mp_obj_array_t *view = MP_OBJ_TO_PTR(mp_obj_new_memoryview(BYTEARRAY_TYPECODE, size, buf));
        view->typecode |= 0x80;  // writable

        if (self->view1 == NULL) {
            self->view1 = view;
            self->buffer_flags = caps;
        } else if (self->buffer_flags != caps) {
            mp_lcd_stm32_fb_free(buf);
            mp_raise_msg(&mp_type_MemoryError, MP_ERROR_TEXT("allocation flags must be the same for both buffers"));
            return mp_const_none;
        } else if (self->view2 == NULL) {
            self->view2 = view;
        } else {
            mp_lcd_stm32_fb_free(buf);
            mp_raise_msg(&mp_type_MemoryError, MP_ERROR_TEXT("There is a maximum of 2 frame buffers allowed"));
            return mp_const_none;
        }

        return MP_OBJ_FROM_PTR(view);
    }


    mp_obj_t stm32_rgb_free_framebuffer(mp_obj_t obj, mp_obj_t buf)
    {
        mp_lcd_rgb_bus_obj_t *self = (mp_lcd_rgb_bus_obj_t *)obj;

        // Our framebuffers are memoryviews (allocate_framebuffer returns
        // mp_obj_new_memoryview). Validate before the cast: a non-memoryview
        // arg (e.g. an int) would make MP_OBJ_TO_PTR()->items dereference
        // arbitrary memory before the view1/view2 match could reject it.
        if (!mp_obj_is_type(buf, &mp_type_memoryview)) {
            mp_raise_msg(&mp_type_TypeError,
                MP_ERROR_TEXT("free_framebuffer expects a framebuffer memoryview"));
        }

        mp_obj_array_t *array_buf = (mp_obj_array_t *)MP_OBJ_TO_PTR(buf);
        void *item_buf = array_buf->items;

        if (item_buf == NULL) {
            return mp_const_none;
        }

        if (array_buf == self->view1) {
            mp_lcd_stm32_fb_free(item_buf);
            array_buf->items = NULL;
            array_buf->len = 0;
            self->view1 = NULL;
        } else if (array_buf == self->view2) {
            mp_lcd_stm32_fb_free(item_buf);
            array_buf->items = NULL;
            array_buf->len = 0;
            self->view2 = NULL;
        } else {
            mp_raise_msg(&mp_type_MemoryError, MP_ERROR_TEXT("No matching buffer found"));
        }

        return mp_const_none;
    }


    // LTDC reload-IRQ callback (double buffer). Runs in IRQ context after the
    // vertical-blanking swap completes. It ONLY sets the completion flag; the
    // Python flush-ready call is made synchronously by stm32_rgb_tx_color,
    // which waits on this flag. Earlier this deferred the call via
    // mp_sched_schedule, but under back-to-back flushes that async delivery
    // hung the board; the synchronous model mirrors the (known-good) single-
    // buffer path. trans_done is polled on the thread side, hence volatile.
    static void stm32_rgb_ltdc_vsync_cb(void *arg)
    {
        mp_lcd_rgb_bus_obj_t *self = (mp_lcd_rgb_bus_obj_t *)arg;
        *(volatile bool *)&self->trans_done = true;
    }


    mp_lcd_err_t stm32_rgb_init(mp_obj_t obj, uint16_t width, uint16_t height, uint8_t bpp, uint32_t buffer_size, bool rgb565_byte_swap, uint8_t cmd_bits, uint8_t param_bits)
    {
        LCD_UNUSED(rgb565_byte_swap);  // LTDC consumes RGB565 natively; no swap
        LCD_UNUSED(cmd_bits);
        LCD_UNUSED(param_bits);

        mp_lcd_rgb_bus_obj_t *self = (mp_lcd_rgb_bus_obj_t *)obj;

        if (self->view1 == NULL) {
            return LCD_ERR_INVALID_STATE;  // no framebuffer allocated
        }

        self->width = width;
        self->height = height;
        self->bytes_per_pixel = (uint8_t)(bpp / 8);
        self->rgb565_byte_swap = false;

        self->ltdc_cfg.width = width;
        self->ltdc_cfg.height = height;
        self->ltdc_cfg.bpp = bpp;

        // DIRECT vs PARTIAL is decided by the buffer size (the Python framework
        // sizes the buffers and picks lv render mode the same way, see
        // display_driver_framework._init_bus). buffer_size == len(view1).
        //   full-screen buffer  -> DIRECT: the user buffer IS the scan-out
        //       framebuffer; LTDC reads it directly, tx_color only swaps/reports
        //       flush-ready (zero-copy). Known-good path, unchanged below.
        //   smaller buffer      -> PARTIAL: the user buffers are small partials
        //       LVGL renders dirty areas into; we keep two internal full
        //       framebuffers and assemble/scan-out those.
        uint32_t full_screen = (uint32_t)width * (uint32_t)height * (uint32_t)(bpp / 8);

        if (buffer_size >= full_screen) {
            // ---- DIRECT mode ----
            self->partial_mode = false;
            // The LTDC scans out the first framebuffer; LVGL renders into it.
            self->active_fb = self->view1->items;
        } else {
            // ---- PARTIAL mode ----
            // Two partials are required for the pipeline (the second is what
            // lets LVGL keep rendering; a single-partial degraded fallback is
            // future work, §3.3).
            if (self->view2 == NULL) {
                mp_raise_msg(&mp_type_ValueError,
                    MP_ERROR_TEXT("STM32 RGBBus partial mode requires two "
                                  "partial buffers"));
            }

            // Allocate the two internal full framebuffers from reserved SDRAM.
            // They are never exposed to Python (not memoryviews); del() frees
            // them. Zeroed so the first frame starts from black.
            self->full_fb0 = mp_lcd_stm32_fb_alloc(full_screen);
            self->full_fb1 = mp_lcd_stm32_fb_alloc(full_screen);
            if (self->full_fb0 == NULL || self->full_fb1 == NULL) {
                if (self->full_fb0 != NULL) mp_lcd_stm32_fb_free(self->full_fb0);
                if (self->full_fb1 != NULL) mp_lcd_stm32_fb_free(self->full_fb1);
                self->full_fb0 = NULL;
                self->full_fb1 = NULL;
                // Report the full budget vs the reserved region so the cause is
                // obvious: PARTIAL needs two internal full framebuffers on top of
                // the two partials the user already allocated. The dominant cost
                // is the two fulls (2*full_screen), which at RGB888 caps the panel
                // size for a 4 MB region around 1024x600 (see docs/stm32_ltdc/
                // 04_partial_pipeline.md). The fix is reduce resolution, use
                // RGB565, or enlarge _framebuffer_size in the board linker script.
                uint32_t total_need = 2u * full_screen + 2u * (uint32_t)buffer_size;
                mp_raise_msg_varg(&mp_type_MemoryError,
                    MP_ERROR_TEXT("PARTIAL needs 2 full (%u B) + 2 partial (%u B) = "
                                  "%u B, but the reserved framebuffer region is only "
                                  "%u B; reduce resolution, use RGB565, or enlarge "
                                  "_framebuffer_size"),
                    (unsigned int)full_screen, (unsigned int)buffer_size,
                    (unsigned int)total_need,
                    (unsigned int)mp_lcd_stm32_fb_region_size());
            }
            memset(self->full_fb0, 0, full_screen);
            memset(self->full_fb1, 0, full_screen);

            self->partial_mode = true;
            self->active_fb = self->full_fb0;   // scanned out
            self->idle_full = self->full_fb1;   // assembly target

            // Dirty-area resync starts empty. Both fulls were just zeroed, so
            // idle == active holds before frame 1 (the resync invariant).
            self->dirty_count = 0;
            self->dirty_force_full = false;

            dma2d_hw_init();
        }

        // The vsync callback drives flush-ready for the double-buffer swap
        // (single buffer reports flush-ready synchronously from tx_color).
        return ltdc_hw_init(&self->ltdc_cfg, self->active_fb, &stm32_rgb_ltdc_vsync_cb, self);
    }


#if STM32_RGB_DIRTY_RESYNC
    // Map an LVGL partial area (logical, inclusive [x_start..x_end] x
    // [y_start..y_end]) to the PHYSICAL framebuffer rectangle that the move into
    // `idle` actually writes, so the post-swap dirty-area resync copies exactly
    // that region at ANY rotation. fb_w/fb_h are the physical framebuffer
    // dimensions (self->width/height).
    //
    // At rotation 0 the written region is the area itself. At 90/180/270 it is
    // the area mapped through sw_rotate_interim: this mirrors that function's
    // clamp (note y_end is bumped by 1 there; its loops are half-open — y in
    // [ys,ye), x in [xs,xe)) and its destination index math, so the rectangle is
    // EXACT (the rotation of an axis-aligned rectangle is an axis-aligned
    // rectangle — no pixel missed, none wasted). Returns false if the mapped
    // rectangle is empty (the clamp removed it; nothing was written).
    static bool partial_dest_rect(uint8_t rotation,
                                  uint16_t x_start, uint16_t y_start,
                                  uint16_t x_end, uint16_t y_end,
                                  uint16_t fb_w, uint16_t fb_h,
                                  uint16_t *px, uint16_t *py,
                                  uint16_t *pw, uint16_t *ph)
    {
        if (rotation == SW_ROTATE_0) {
            *px = x_start;
            *py = y_start;
            *pw = (uint16_t)(x_end - x_start + 1);
            *ph = (uint16_t)(y_end - y_start + 1);
            return true;
        }

        uint32_t xs = x_start, xe = x_end, ys = y_start, ye = (uint32_t)y_end + 1u;
        if (rotation == SW_ROTATE_90 || rotation == SW_ROTATE_270) {
            if (xs > fb_h) xs = fb_h;
            if (xe > fb_h) xe = fb_h;
            if (ys > fb_w) ys = fb_w;
            if (ye > fb_w) ye = fb_w;
        } else {  // SW_ROTATE_180
            if (xs > fb_w) xs = fb_w;
            if (xe > fb_w) xe = fb_w;
            if (ys > fb_h) ys = fb_h;
            if (ye > fb_h) ye = fb_h;
        }
        if (xe <= xs || ye <= ys) {
            return false;  // clamped to empty: nothing written
        }

        switch (rotation) {
            case SW_ROTATE_90:   // dst col = y, dst row = fb_h-1-x
                *px = (uint16_t)ys;
                *pw = (uint16_t)(ye - ys);
                *py = (uint16_t)(fb_h - xe);
                *ph = (uint16_t)(xe - xs);
                break;
            case SW_ROTATE_270:  // dst col = fb_w-1-y, dst row = x
                *px = (uint16_t)(fb_w - ye);
                *pw = (uint16_t)(ye - ys);
                *py = (uint16_t)xs;
                *ph = (uint16_t)(xe - xs);
                break;
            case SW_ROTATE_180:  // dst col = fb_w-1-x, dst row = fb_h-1-y
            default:
                *px = (uint16_t)(fb_w - xe);
                *pw = (uint16_t)(xe - xs);
                *py = (uint16_t)(fb_h - ye);
                *ph = (uint16_t)(ye - ys);
                break;
        }
        return true;
    }
#endif

    mp_lcd_err_t stm32_rgb_tx_color(mp_obj_t obj, int lcd_cmd, void *color, size_t color_size, int x_start, int y_start, int x_end, int y_end, uint8_t rotation, bool last_update)
    {
        // MEASUREMENT_PLAN.md — the one measurement: a single GPIO pulse around
        // the whole synchronous tx_color (HI on entry, LO before every return).
        // One pulse width captures both the per-partial rotation+copy cost and
        // the synchronous flush stall, at 0/90/180. No-op unless LTDC_BENCH_DEBUG.
        DBG_A_HI();

        LCD_UNUSED(lcd_cmd);
        LCD_UNUSED(color_size);

        mp_lcd_rgb_bus_obj_t *self = (mp_lcd_rgb_bus_obj_t *)obj;

        if (self->partial_mode) {
            // ---- PARTIAL pipeline  ----
            // `color` is the small partial buffer LVGL rendered the dirty area
            // into (packed at the area width). Move it into the idle full
            // framebuffer, report flush-ready, and on the last area of the
            // frame swap the fulls at VSYNC and resync the pair.
            uint8_t bpp = self->bytes_per_pixel;
            void *idle = self->idle_full;

            // 1) Move the partial area into the idle full framebuffer.
            //    rotation 0 is a linear windowed copy -> DMA2D (async, CPU
            //    sleeps in WFI). 90/180/270 is a transpose -> CPU (interim
            //    sw_rotate; DMA2D cannot transpose, §3.4/§4B).
            if (rotation == 0) {
                uint16_t w = (uint16_t)(x_end - x_start + 1);
                uint16_t h = (uint16_t)(y_end - y_start + 1);
                dma2d_hw_copy_start(idle, color, self->width,
                                    (uint16_t)x_start, (uint16_t)y_start, w, h, bpp);
                if (!dma2d_hw_wait(LTDC_SWAP_TIMEOUT_MS)) {
                    mp_raise_msg_varg(&mp_type_RuntimeError,
                        MP_ERROR_TEXT("DMA2D partial copy timed out (%u ms)"),
                        (unsigned int)LTDC_SWAP_TIMEOUT_MS);
                }
            } else {
                // DBG_B brackets the CPU transpose only, to measure the
                // per-partial rotation cost (90 vs 180 is the deciding number:
                // equal => 180 is treated as a generic transpose and separating
                // it is a win). Runs only at rotation != 0.
                DBG_B_HI();
                sw_rotate_interim(idle, color,
                                  (uint32_t)x_start, (uint32_t)y_start,
                                  (uint32_t)x_end, (uint32_t)y_end,
                                  self->width, self->height, bpp, rotation);
                DBG_B_LO();
            }

#if STM32_RGB_DIRTY_RESYNC
            // 1b) Record the PHYSICAL framebuffer rectangle this area wrote into
            //     idle, for the post-swap dirty-area resync. partial_dest_rect
            //     maps the LVGL area through the active rotation, so this works
            //     at 0/90/180/270 (no rotation fallback). On cap overflow, fall
            //     back to a full resync — never drop a rect (that would leave a
            //     stale area). An empty mapped rect means nothing was written.
            {
                uint16_t px, py, pw, ph;
                if (partial_dest_rect(rotation,
                                      (uint16_t)x_start, (uint16_t)y_start,
                                      (uint16_t)x_end, (uint16_t)y_end,
                                      self->width, self->height,
                                      &px, &py, &pw, &ph)) {
                    if (self->dirty_count < STM32_RGB_DIRTY_MAX) {
                        self->dirty_rects[self->dirty_count].x = px;
                        self->dirty_rects[self->dirty_count].y = py;
                        self->dirty_rects[self->dirty_count].w = pw;
                        self->dirty_rects[self->dirty_count].h = ph;
                        self->dirty_count++;
                    } else {
                        self->dirty_force_full = true;
                    }
                }
            }
#endif

            // 2) flush-ready: the partial buffer is free for LVGL to reuse.
            //    Synchronous, on the main thread (the in-ISR call of §3.7 "a"
            //    does not port to the stm32 port; see dma2d_hw.h).
            if (self->callback != mp_const_none && mp_obj_is_callable(self->callback)) {
                mp_call_function_n_kw(self->callback, 0, 0, NULL);
            }

            // 3) Present the assembled frame on the LAST area of the refresh.
            if (last_update) {
                void *prev_fb = self->active_fb;
                self->trans_done = false;
                ltdc_hw_set_pending_fb(idle);   // tear-free swap on next VSYNC

                uint32_t start = mp_hal_ticks_ms();
                while (!*(volatile bool *)&self->trans_done) {
                    __WFI();
                    if ((mp_hal_ticks_ms() - start) >= LTDC_SWAP_TIMEOUT_MS) {
                        // Reload IRQ never arrived (see DIRECT path below for the
                        // full rationale): abort the swap, leave the roles
                        // unchanged (no swap happened yet) and surface the fault.
                        ltdc_hw_cancel_pending_swap();
                        mp_raise_msg_varg(&mp_type_RuntimeError,
                            MP_ERROR_TEXT("LTDC framebuffer swap timed out (%u ms): "
                                          "check panel timings / pixel clock"),
                            (unsigned int)LTDC_SWAP_TIMEOUT_MS);
                    }
                }

                // The assembled buffer is now live; the previously-live one
                // becomes the idle assembly target.
                self->active_fb = idle;
                self->idle_full = prev_fb;

                // Resync the new idle with the now-live content so the next
                // frame's partial accumulation starts from what is on screen.
#if STM32_RGB_DIRTY_RESYNC
                if (self->dirty_force_full || self->dirty_count == 0) {
                    // Full-screen resync: rect-cap overflow, or (a belt-and-
                    // suspenders guard) a frame that recorded no rect. A full
                    // active->idle copy is rotation-independent, so it is a
                    // correct fallback at any angle.
                    dma2d_hw_copy_start(self->idle_full, self->active_fb,
                                        self->width, 0, 0,
                                        self->width, self->height, bpp);
                    if (!dma2d_hw_wait(LTDC_SWAP_TIMEOUT_MS)) {
                        mp_raise_msg_varg(&mp_type_RuntimeError,
                            MP_ERROR_TEXT("DMA2D framebuffer resync timed out (%u ms)"),
                            (unsigned int)LTDC_SWAP_TIMEOUT_MS);
                    }
                } else {
                    // Dirty-area resync: copy only this frame's rectangles from
                    // the now-live buffer into the new idle. Restores
                    // idle == active (the pipeline invariant) at minimal cost.
                    for (uint16_t i = 0; i < self->dirty_count; i++) {
                        dma2d_hw_copy_rect(self->idle_full, self->active_fb,
                                           self->width,
                                           self->dirty_rects[i].x,
                                           self->dirty_rects[i].y,
                                           self->dirty_rects[i].w,
                                           self->dirty_rects[i].h, bpp);
                        if (!dma2d_hw_wait(LTDC_SWAP_TIMEOUT_MS)) {
                            mp_raise_msg_varg(&mp_type_RuntimeError,
                                MP_ERROR_TEXT("DMA2D framebuffer resync timed out (%u ms)"),
                                (unsigned int)LTDC_SWAP_TIMEOUT_MS);
                        }
                    }
                }
                // Reset the accumulator for the next frame.
                self->dirty_count = 0;
                self->dirty_force_full = false;
#else
                dma2d_hw_copy_start(self->idle_full, self->active_fb, self->width,
                                    0, 0, self->width, self->height, bpp);
                if (!dma2d_hw_wait(LTDC_SWAP_TIMEOUT_MS)) {
                    mp_raise_msg_varg(&mp_type_RuntimeError,
                        MP_ERROR_TEXT("DMA2D framebuffer resync timed out (%u ms)"),
                        (unsigned int)LTDC_SWAP_TIMEOUT_MS);
                }
#endif
            }

            DBG_A_LO();   // measurement end (PARTIAL path)
            return LCD_OK;
        }

        // ---- DIRECT mode (full-screen buffers; unchanged, known-good) ----
        // LVGL rendered straight into `color`, which is one of our SDRAM
        // framebuffers.
        LCD_UNUSED(x_start); LCD_UNUSED(y_start); LCD_UNUSED(x_end); LCD_UNUSED(y_end);
        LCD_UNUSED(rotation);
        if (self->view2 != NULL) {
            // Double buffer. Present (swap) only on the LAST flush of the frame.
            // In DIRECT render mode LVGL renders the dirty areas into the back
            // buffer and calls tx_color once per area, last_update=true only on
            // the final one; we must swap once, after the last. In FULL mode
            // LVGL calls tx_color once for the whole screen with
            // last_update=true, so this path is unchanged there.
            if (last_update) {
                // Make the just-rendered buffer the scan-out buffer (tear-free
                // swap on the next vertical blanking), wait for the swap to go
                // live, then report flush-ready SYNCHRONOUSLY below. We are on
                // the main thread (lv.task_handler runs via
                // micropython.schedule), so a synchronous call is safe and
                // mirrors the single-buffer path. The wait is bounded by the
                // panel refresh (~16 ms): the reload IRQ sets trans_done. __WFI
                // sleeps until any IRQ (the reload, or the 1 ms SysTick) and we
                // re-check — no busy spin, no lost-wakeup deadlock. (Replaces
                // the old async mp_sched_schedule delivery, which hung under
                // back-to-back flushes.)
                void *prev_fb = self->active_fb;
                self->active_fb = color;
                self->trans_done = false;

                ltdc_hw_set_pending_fb(color);

                uint32_t start = mp_hal_ticks_ms();
                while (!*(volatile bool *)&self->trans_done) {
                    __WFI();
                    if ((mp_hal_ticks_ms() - start) >= LTDC_SWAP_TIMEOUT_MS) {
                        // Reload IRQ never arrived: the LTDC stalled (bad
                        // timings/pixel clock, masked IRQ, lost reload flag,
                        // stopped panel). Abort the swap so the main thread/REPL
                        // is not blocked forever; the previously-live buffer
                        // stays on screen. Raising surfaces the fault instead of
                        // hanging — invaluable during board bring-up.
                        ltdc_hw_cancel_pending_swap();
                        self->active_fb = prev_fb;
                        mp_raise_msg_varg(&mp_type_RuntimeError,
                            MP_ERROR_TEXT("LTDC framebuffer swap timed out (%u ms): "
                                          "check panel timings / pixel clock"),
                            (unsigned int)LTDC_SWAP_TIMEOUT_MS);
                    }
                }
            }

            // flush-ready for every tx_color call: intermediate DIRECT-mode
            // areas are already rendered into the back buffer, so just let LVGL
            // proceed; the last call has additionally presented the buffer.
            if (self->callback != mp_const_none && mp_obj_is_callable(self->callback)) {
                mp_call_function_n_kw(self->callback, 0, 0, NULL);
            }
        } else {
            // Single buffer: `color` is already the live scan-out buffer, so
            // report flush-ready synchronously (we are on the LVGL flush path,
            // i.e. the main thread).
            self->trans_done = true;
            if (self->callback != mp_const_none && mp_obj_is_callable(self->callback)) {
                mp_call_function_n_kw(self->callback, 0, 0, NULL);
            }
        }

        DBG_A_LO();   // measurement end (DIRECT path)
        return LCD_OK;
    }


    mp_lcd_err_t stm32_rgb_del(mp_obj_t obj)
    {
        mp_lcd_rgb_bus_obj_t *self = (mp_lcd_rgb_bus_obj_t *)obj;

        ltdc_hw_deinit();

        // PARTIAL mode: stop DMA2D and free the two internal full framebuffers
        // (allocated by init(), never exposed to Python).
        if (self->partial_mode) {
            dma2d_hw_deinit();
            if (self->full_fb0 != NULL) {
                mp_lcd_stm32_fb_free(self->full_fb0);
                self->full_fb0 = NULL;
            }
            if (self->full_fb1 != NULL) {
                mp_lcd_stm32_fb_free(self->full_fb1);
                self->full_fb1 = NULL;
            }
            self->idle_full = NULL;
            self->active_fb = NULL;
            self->partial_mode = false;
        }

        if (self->view1 != NULL) {
            mp_lcd_stm32_fb_free(self->view1->items);
            self->view1->items = NULL;
            self->view1->len = 0;
            self->view1 = NULL;
        }
        if (self->view2 != NULL) {
            mp_lcd_stm32_fb_free(self->view2->items);
            self->view2->items = NULL;
            self->view2->len = 0;
            self->view2 = NULL;
        }

        return LCD_OK;
    }


    MP_DEFINE_CONST_OBJ_TYPE(
        mp_lcd_rgb_bus_type,
        MP_QSTR_RGBBus,
        MP_TYPE_FLAG_NONE,
        make_new, mp_lcd_rgb_bus_make_new,
        locals_dict, (mp_obj_dict_t *)&mp_lcd_bus_locals_dict
    );

#else
    // STM32 part without an LTDC peripheral, or with an LTDC whose AF map this
    // backend does not cover (see MP_LCD_STM32_LTDC_AF_VALID in rgb_bus.h): use
    // the common stub backend.
    #include "../common_src/rgb_bus.c"

#endif /* MP_LCD_STM32_HAS_LTDC */
