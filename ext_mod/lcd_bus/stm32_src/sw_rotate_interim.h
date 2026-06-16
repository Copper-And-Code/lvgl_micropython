// Copyright (c) 2024 - 2025 Kevin G. Schlosser  (rotation algorithm, ESP32 RGB backend)
// Copyright (c) 2026 Nunzio Raciti              (interim STM32 extraction)

// INTERIM software-rotation for the STM32 RGBBus PARTIAL pipeline.
//
// IMPORTANT — this is a TEMPORARY, isolated copy.
// The rotation/dither/byte-swap algorithms are kdschlosser's to peel out
// of the ESP32 RGB backend into a shared, bus-agnostic `sw_rotate` module
// (its own PR). Until that lands, the STM32 PARTIAL path carries this minimal
// copy so it can rotate the small partial buffer into the full framebuffer.
// When the shared module arrives this whole file is deleted and the single
// call site in rgb_bus.c switches to it. Do NOT grow this file (no dither, no
// extra formats) — it is scheduled for removal. Tracked in REVIEW_FINDINGS.md.
//
// The algorithm is the no-dither path of rgb_bus_rotation.c (rotate_8/16/24/32
// bpp), renamed bus-agnostic. Rotation 0 is intentionally NOT here: the caller
// uses DMA2D for the linear 0-degree copy (dma2d_hw.c).

#ifndef _STM32_SW_ROTATE_INTERIM_H_
    #define _STM32_SW_ROTATE_INTERIM_H_

    #include <stdint.h>

    // Rotation codes — match the ESP32 backend / LVGL rotation ordering.
    #define SW_ROTATE_0    (0)
    #define SW_ROTATE_90   (1)
    #define SW_ROTATE_180  (2)
    #define SW_ROTATE_270  (3)

    // Rotate the packed source rectangle [x_start..x_end] x [y_start..y_end]
    // (source stride = x_end - x_start + 1 pixels) into the destination full
    // framebuffer of dst_width x dst_height pixels, applying `rotate`
    // (SW_ROTATE_90 / _180 / _270). bytes_per_pixel is 1/2/3/4.
    //
    // CPU operation: the transpose at 90/270 has no hardware acceleration on
    // STM32 (DMA2D cannot transpose). The performance comes from the partial
    // being a small fraction of the full frame, not from acceleration.
    // SW_ROTATE_0 is not handled here (the caller uses DMA2D); passing it is a
    // no-op.
    void sw_rotate_interim(void *dst, const void *src,
                           uint32_t x_start, uint32_t y_start,
                           uint32_t x_end, uint32_t y_end,
                           uint32_t dst_width, uint32_t dst_height,
                           uint8_t bytes_per_pixel, uint8_t rotate);

#endif /* _STM32_SW_ROTATE_INTERIM_H_ */
