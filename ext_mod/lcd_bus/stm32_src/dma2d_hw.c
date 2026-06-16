// Copyright (c) 2024 - 2025 Kevin G. Schlosser
// Copyright (c) 2026 Nunzio Raciti

// STM32 DMA2D (ChromArt) hardware layer — see dma2d_hw.h.
//
// Register-level memory-to-memory copy used by the RGBBus PARTIAL pipeline.
// Only the M2M mode is used (no PFC/blend): source and destination share the
// same pixel format, DMA2D just moves rectangles with source/destination line
// offsets. The transfer-complete IRQ sets a completion flag the main thread
// waits on; this layer never calls into Python (see dma2d_hw.h for why).

#include "rgb_bus.h"  // defines MP_LCD_STM32_HAS_LTDC for parts that have LTDC

#if defined(MP_LCD_STM32_HAS_LTDC)

    #include "dma2d_hw.h"
    #include STM32_HAL_H  // CMSIS register defs + RCC
    #include "irq.h"      // IRQ_PRI_TIMX
    #include "py/mphal.h" // mp_hal_ticks_ms

    // DMA2D colour mode (FGPFCCR/OPFCCR CM field) from bytes-per-pixel.
    //   2 -> RGB565 (0b0010), 3 -> RGB888 (0b0001), 4 -> ARGB8888 (0b0000)
    static uint32_t dma2d_color_mode(uint8_t bytes_per_pixel)
    {
        switch (bytes_per_pixel) {
            case 4:  return 0x0U;  // ARGB8888
            case 3:  return 0x1U;  // RGB888
            case 2:
            default: return 0x2U;  // RGB565
        }
    }

    // Set by DMA2D_IRQHandler on transfer-complete, polled on the thread side
    // (via WFI) in dma2d_hw_wait. volatile: written in IRQ, read on the thread.
    static volatile bool dma2d_done = false;

    // True once the DMA2D clock/NVIC have been enabled this session.
    static bool dma2d_initialized = false;

    void dma2d_hw_init(void)
    {
        if (dma2d_initialized) {
            return;
        }

        volatile uint32_t tmp;
        RCC->AHB3ENR |= RCC_AHB3ENR_DMA2DEN;
        tmp = RCC->AHB3ENR;
        (void)tmp;

        dma2d_done = false;

        // Same priority as the LTDC reload IRQ and the MicroPython timer IRQs.
        NVIC_SetPriority(DMA2D_IRQn, IRQ_PRI_TIMX);
        NVIC_EnableIRQ(DMA2D_IRQn);

        dma2d_initialized = true;
    }

    void dma2d_hw_deinit(void)
    {
        NVIC_DisableIRQ(DMA2D_IRQn);

        if (dma2d_initialized) {
            RCC->AHB3ENR &= ~RCC_AHB3ENR_DMA2DEN;
            dma2d_initialized = false;
        }

        dma2d_done = false;
    }

    void dma2d_hw_copy_start(void *dst, const void *src, uint16_t dst_width,
                             uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                             uint8_t bytes_per_pixel)
    {
        uint32_t cm = dma2d_color_mode(bytes_per_pixel);

        // Foreground = source: packed, so line offset 0.
        DMA2D->FGMAR   = (uint32_t)(uintptr_t)src;
        DMA2D->FGOR    = 0U;
        DMA2D->FGPFCCR = cm << DMA2D_FGPFCCR_CM_Pos;

        // Output = destination window at (x, y) inside a dst_width-wide buffer.
        uint32_t dst_offset_px = (uint32_t)y * dst_width + x;
        DMA2D->OMAR    = (uint32_t)(uintptr_t)dst +
                         dst_offset_px * bytes_per_pixel;
        DMA2D->OOR     = (uint32_t)(dst_width - w);
        DMA2D->OPFCCR  = cm << DMA2D_OPFCCR_CM_Pos;

        // Rectangle geometry: PL = pixels per line, NL = number of lines.
        DMA2D->NLR     = ((uint32_t)w << DMA2D_NLR_PL_Pos) |
                         ((uint32_t)h << DMA2D_NLR_NL_Pos);

        dma2d_done = false;

        // Mode 0b00 = memory-to-memory (no PFC), arm transfer-complete IRQ,
        // then start. Writing START last kicks the transfer.
        DMA2D->IFCR = DMA2D_IFCR_CTCIF;   // clear any stale TC flag
        DMA2D->CR   = (0x0U << DMA2D_CR_MODE_Pos) | DMA2D_CR_TCIE;
        DMA2D->CR  |= DMA2D_CR_START;
    }

    void dma2d_hw_copy_rect(void *dst, const void *src, uint16_t buf_width,
                            uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                            uint8_t bytes_per_pixel)
    {
        uint32_t cm = dma2d_color_mode(bytes_per_pixel);

        // Both source and destination are the SAME window inside a buf_width-
        // wide buffer, so both carry the same start offset and line offset.
        uint32_t off = ((uint32_t)y * buf_width + x) * bytes_per_pixel;
        uint32_t line_off = (uint32_t)(buf_width - w);

        DMA2D->FGMAR   = (uint32_t)(uintptr_t)src + off;
        DMA2D->FGOR    = line_off;
        DMA2D->FGPFCCR = cm << DMA2D_FGPFCCR_CM_Pos;

        DMA2D->OMAR    = (uint32_t)(uintptr_t)dst + off;
        DMA2D->OOR     = line_off;
        DMA2D->OPFCCR  = cm << DMA2D_OPFCCR_CM_Pos;

        DMA2D->NLR     = ((uint32_t)w << DMA2D_NLR_PL_Pos) |
                         ((uint32_t)h << DMA2D_NLR_NL_Pos);

        dma2d_done = false;

        DMA2D->IFCR = DMA2D_IFCR_CTCIF;   // clear any stale TC flag
        DMA2D->CR   = (0x0U << DMA2D_CR_MODE_Pos) | DMA2D_CR_TCIE;
        DMA2D->CR  |= DMA2D_CR_START;
    }

    bool dma2d_hw_wait(uint32_t timeout_ms)
    {
        uint32_t start = mp_hal_ticks_ms();
        while (!*(volatile bool *)&dma2d_done) {
            __WFI();   // sleep until the TC IRQ (or the 1 ms SysTick); re-check
            if ((mp_hal_ticks_ms() - start) >= timeout_ms) {
                // Stop the transfer so a stalled peripheral does not keep
                // reading/writing SDRAM behind the caller's back.
                DMA2D->CR &= ~DMA2D_CR_START;
                return false;
            }
        }
        return true;
    }

    // DMA2D global interrupt. Fires on transfer-complete; only clears the flag
    // and signals the waiting thread. Overrides the weak startup handler.
    void DMA2D_IRQHandler(void)
    {
        if (DMA2D->ISR & DMA2D_ISR_TCIF) {
            DMA2D->IFCR = DMA2D_IFCR_CTCIF;
            dma2d_done = true;
        }
    }

#endif /* MP_LCD_STM32_HAS_LTDC */
