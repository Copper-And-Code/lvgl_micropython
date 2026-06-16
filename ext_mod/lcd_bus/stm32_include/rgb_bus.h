// Copyright (c) 2024 - 2025 Kevin G. Schlosser
// Copyright (c) 2026 Nunzio Raciti

// STM32 (LTDC) backend of RGBBus.
//
// In the MIPI display naming convention this repo follows, the STM32 LTDC
// peripheral is the hardware backend of RGBBus (it is NOT a new bus type).
//
// This header is only on the include path for STM32 builds (the lcd_bus
// micropython.mk adds -Istm32_include only when LV_PORT contains "stm32"),
// so when it is reached MP_PORT_STM32 is defined.

#if defined(MP_PORT_STM32)
    // Pulls in the CMSIS device header, which defines `LTDC` (the peripheral
    // instance) on parts that actually have the LCD-TFT controller. Presence
    // of the LTDC peripheral is one of the only two legitimate compile-time
    // facts for this backend (the other being the MCU family).
    #include STM32_HAL_H
#endif

// The LTDC pin->alternate-function table in ltdc_hw.c comes from
// boards/stm32h743_af.csv and is valid only for the STM32H7 single-core
// 480 MHz line (RM0433: H742/H743/H750/H753), which share an identical LTDC
// pin/AF map. Other LTDC-capable STM32 parts (F4/F7, H7A3/H7B3, H72x/H73x, the
// dual-core H74x/H75x) map LTDC onto different alternate functions, so the
// backend must NOT activate there with this table — it would mis-route LTDC
// signals to the wrong AFs (some pins fail loud via ltdc_lookup_af()==-1, but a
// pin present in this table with a different AF on another part would be
// silently wrong). Such parts fall through to the common stub
// (NotImplementedError) below. To add a family, verify its datasheet LTDC AF
// table matches (or add a per-family table). Only STM32H743xx is bench-
// validated; the siblings share the same die / datasheet AF mapping.
#if defined(STM32H742xx) || defined(STM32H743xx) || \
    defined(STM32H750xx) || defined(STM32H753xx)
    #define MP_LCD_STM32_LTDC_AF_VALID (1)
#endif

#if defined(MP_PORT_STM32) && defined(LTDC) && defined(MP_LCD_STM32_LTDC_AF_VALID)
    #ifndef _STM32_RGB_BUS_H_
        #define _STM32_RGB_BUS_H_

        #define MP_LCD_STM32_HAS_LTDC (1)

        // local includes
        #include "lcd_types.h"
        #include "ltdc_hw.h"

        // micropython includes
        #include "py/obj.h"
        #include "py/objarray.h"

        // Max dirty rectangles tracked per frame for the PARTIAL dirty-area
        // resync. A frame with more areas than this falls back to a full-screen
        // resync (correct, just unoptimized). 16 covers typical LVGL frames.
        #define STM32_RGB_DIRTY_MAX (16)

        // The LTDC pin mux + timings + PLL3 live in ltdc_hw_config_t
        // (ltdc_hw.h), filled by the constructor from MicroPython Pin objects
        // and timing/PLL kwargs. Per-board values come from Python board
        // helpers; the AF for each pin is hardware-fixed and
        // resolved internally by ltdc_hw, so it is not part of the Python API.

        // IMPORTANT: the leading members up to and including
        // panel_io_handle MUST match mp_lcd_bus_obj_t (lcd_types.h), because
        // the generic lcd_panel_io_* wrappers in lcd_types.c cast a bus
        // object to mp_lcd_bus_obj_t. Keep this prefix in sync.
        typedef struct _mp_lcd_rgb_bus_obj_t {
            mp_obj_base_t base;

            mp_obj_t callback;

            void *buf1;
            void *buf2;
            uint32_t buffer_flags;

            bool trans_done;
            bool rgb565_byte_swap;

            lcd_panel_io_t panel_io_handle;

            // ---- STM32-specific below this line ----

            ltdc_hw_config_t ltdc_cfg;

            // memoryviews over the reserved-SDRAM buffers the user allocated
            // (allocate_framebuffer). In DIRECT mode these ARE the full-screen
            // scan-out framebuffers; in PARTIAL mode these are the small
            // user-facing partial buffers LVGL renders dirty areas into.
            mp_obj_array_t *view1;
            mp_obj_array_t *view2;

            // The framebuffer the LTDC is currently scanning out. In DIRECT
            // mode it is one of view1/view2; in PARTIAL mode it is one of the
            // internal full framebuffers below.
            void *active_fb;

            uint16_t width;
            uint16_t height;
            uint8_t bytes_per_pixel;
            uint8_t rgb565_dither;

            // ---- PARTIAL-pipeline state ----
            //
            // Selected at init() when the user-allocated buffers are smaller
            // than one full screen (partial render mode). LVGL renders dirty
            // areas into the partials (view1/view2); DMA2D (rotation 0) or the
            // interim CPU rotation (90/180/270) moves each area into the idle
            // full framebuffer; the two fulls swap at the vertical-blanking
            // reload, then a DMA2D full-frame copy resyncs the pair.
            //
            // The two internal full framebuffers are allocated by init() from
            // reserved SDRAM (NOT via allocate_framebuffer; they are never
            // exposed to Python) and freed by del(). active_fb (above) is the
            // live one; idle_full is the assembly target.
            bool partial_mode;
            void *full_fb0;
            void *full_fb1;
            void *idle_full;

            // ---- Dirty-area resync accumulator (PARTIAL, all rotations) ----
            // After the VSYNC swap the new idle must be made equal to the new
            // active again. Instead of copying the whole screen every frame,
            // copy only the PHYSICAL framebuffer rectangles updated this frame.
            // Each per-call area is mapped through the active rotation
            // (partial_dest_rect, rgb_bus.c) to the region actually written
            // into idle, so this works at 0/90/180/270. The rects are
            // accumulated here per frame and replayed in the post-swap resync,
            // then the count is reset.
            //   dirty_force_full: set when the rect cap overflowed; the resync
            //   then copies the whole screen (correct at any angle). Never drops
            //   a rect silently.
            uint16_t dirty_count;
            bool dirty_force_full;
            struct { uint16_t x, y, w, h; } dirty_rects[STM32_RGB_DIRTY_MAX];
        } mp_lcd_rgb_bus_obj_t;

        extern const mp_obj_type_t mp_lcd_rgb_bus_type;

    #endif /* _STM32_RGB_BUS_H_ */
#else
    // STM32 part without an LTDC peripheral, or with an LTDC whose AF map this
    // backend does not cover (see MP_LCD_STM32_LTDC_AF_VALID above): fall back
    // to the common stub, which raises NotImplementedError on construction.
    #include "../common_include/rgb_bus.h"

#endif /* MP_PORT_STM32 && LTDC && MP_LCD_STM32_LTDC_AF_VALID */
