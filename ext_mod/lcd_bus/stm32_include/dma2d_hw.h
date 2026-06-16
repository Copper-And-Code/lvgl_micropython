// Copyright (c) 2024 - 2025 Kevin G. Schlosser
// Copyright (c) 2026 Nunzio Raciti

// STM32 DMA2D (ChromArt) hardware layer for the RGBBus PARTIAL pipeline.
//
// DMA2D is used here ONLY as a memory-to-memory copy engine for the
// partial-render pipeline:
//   - copy a packed partial buffer into a windowed rectangle of an idle
//     full framebuffer (rotation 0 / linear runs), and
//   - resync the two full framebuffers after a vertical-blanking swap.
//
// It is NOT a rotation engine: DMA2D has no transpose/axis-swap mode, so
// 90/180/270 rotation stays a CPU operation on the small partial (sw_rotate).
//
// Threading model: the ESP32 in-ISR
// Python-callback pattern does NOT port to the stm32 MicroPython port
// (MICROPY_PY_THREAD is 0, so mp_thread_set_state and friends do not exist,
// and an ISR runs reentrantly on the main MSP stack). So this layer never
// calls into Python: the transfer-complete IRQ only sets a completion flag,
// and the caller (rgb_bus.c, on the main thread) waits on it via WFI and then
// makes the flush-ready call synchronously — mirroring the known-good LTDC
// reload-IRQ + WFI model.
//
// All framebuffers live in the non-cacheable reserved-SDRAM region
// (fb_alloc.c), so no cache clean/invalidate is required around a transfer.
//
// Hardware reference: RM0433 (DMA2D), AN4943.

#ifndef _STM32_DMA2D_HW_H_
    #define _STM32_DMA2D_HW_H_

    #include <stdint.h>
    #include <stdbool.h>

    // Enable the DMA2D peripheral clock and its NVIC line. Idempotent; called
    // from rgb_bus.c init() only when the PARTIAL pipeline is selected.
    void dma2d_hw_init(void);

    // Disable the DMA2D NVIC line and peripheral clock. Idempotent.
    void dma2d_hw_deinit(void);

    // Start an asynchronous memory-to-memory copy of a packed source image
    // into a windowed rectangle of a destination framebuffer:
    //   - `src` is tightly packed at a stride of `w` pixels (line offset 0),
    //     exactly as LVGL hands a partial buffer up.
    //   - the rectangle lands at (x, y) inside a `dst_width`-pixel-wide
    //     destination; the destination line offset is `dst_width - w`.
    //   - `bytes_per_pixel` selects the DMA2D colour mode (2 = RGB565,
    //     3 = RGB888, 4 = ARGB8888).
    // Arms the transfer-complete interrupt and sets the START bit, then
    // returns immediately. Pair with dma2d_hw_wait().
    void dma2d_hw_copy_start(void *dst, const void *src, uint16_t dst_width,
                             uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                             uint8_t bytes_per_pixel);

    // Start an asynchronous memory-to-memory copy of one rectangle between two
    // full-width framebuffers, where BOTH source and destination are windows at
    // the SAME (x, y) inside `buf_width`-pixel-wide buffers (so both carry a
    // line offset of `buf_width - w`). Used by the PARTIAL dirty-area resync
    // (framebuffer -> framebuffer), unlike dma2d_hw_copy_start whose source is
    // packed. Arms the transfer-complete interrupt and START, then returns;
    // pair with dma2d_hw_wait().
    void dma2d_hw_copy_rect(void *dst, const void *src, uint16_t buf_width,
                            uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                            uint8_t bytes_per_pixel);

    // Sleep (WFI) until the transfer started by dma2d_hw_copy_start completes,
    // bounded by `timeout_ms`. Returns true when the transfer-complete flag
    // was observed, false on timeout (a mis-programmed transfer / stalled
    // peripheral) so the caller can surface the fault instead of hanging.
    bool dma2d_hw_wait(uint32_t timeout_ms);

#endif /* _STM32_DMA2D_HW_H_ */
