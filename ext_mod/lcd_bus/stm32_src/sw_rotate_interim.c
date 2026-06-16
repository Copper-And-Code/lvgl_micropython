// Copyright (c) 2024 - 2025 Kevin G. Schlosser  (rotation algorithm, ESP32 RGB backend)
// Copyright (c) 2026 Nunzio Raciti              (interim STM32 extraction)

// INTERIM software-rotation — see sw_rotate_interim.h. Faithful, no-dither
// copy of the rotate_8/16/24/32bpp routines from the ESP32 backend
// (ext_mod/lcd_bus/esp32_src/rgb_bus_rotation.c), renamed bus-agnostic. To be
// deleted when kdschlosser's shared sw_rotate module lands.

#include "rgb_bus.h"  // defines MP_LCD_STM32_HAS_LTDC for parts that have LTDC

#if defined(MP_LCD_STM32_HAS_LTDC)

    #include "sw_rotate_interim.h"

    #ifndef MIN
        #define MIN(a, b) (((a) < (b)) ? (a) : (b))
    #endif

    __attribute__((always_inline))
    static inline void copy_8bpp(const uint8_t *from, uint8_t *to)
    {
        *to = *from;
    }

    __attribute__((always_inline))
    static inline void copy_16bpp(const uint16_t *from, uint16_t *to)
    {
        *to = *from;
    }

    __attribute__((always_inline))
    static inline void copy_24bpp(const uint8_t *from, uint8_t *to)
    {
        to[0] = from[0];
        to[1] = from[1];
        to[2] = from[2];
    }

    __attribute__((always_inline))
    static inline void copy_32bpp(const uint32_t *from, uint32_t *to)
    {
        *to = *from;
    }


    static void rotate_8bpp(const uint8_t *src, uint8_t *dst,
                            uint32_t x_start, uint32_t y_start,
                            uint32_t x_end, uint32_t y_end,
                            uint32_t dst_width, uint32_t dst_height, uint8_t rotate)
    {
        uint32_t i;
        uint32_t j;
        uint32_t src_bytes_per_line = x_end - x_start + 1;
        uint32_t offset = y_start * src_bytes_per_line + x_start;

        switch (rotate) {
            case SW_ROTATE_90:
                for (uint32_t y = y_start; y < y_end; y++) {
                    for (uint32_t x = x_start; x < x_end; x++) {
                        i = y * src_bytes_per_line + x - offset;
                        j = (dst_height - 1 - x) * dst_width + y;
                        copy_8bpp(src + i, dst + j);
                    }
                }
                break;

            case SW_ROTATE_180:
                for (uint32_t y = y_start; y < y_end; y++) {
                    i = (dst_height - 1 - y) * dst_width + (dst_width - 1 - x_start);
                    for (uint32_t x = x_start; x < x_end; x++) {
                        copy_8bpp(src, dst + i);
                        src++;
                        i--;
                    }
                    src++;
                }
                break;

            case SW_ROTATE_270:
                for (uint32_t y = y_start; y < y_end; y++) {
                    for (uint32_t x = x_start; x < x_end; x++) {
                        i = y * src_bytes_per_line + x - offset;
                        j = x * dst_width + dst_width - 1 - y;
                        copy_8bpp(src + i, dst + j);
                    }
                }
                break;

            default:
                break;
        }
    }


    static void rotate_16bpp(const uint16_t *src, uint16_t *dst,
                             uint32_t x_start, uint32_t y_start,
                             uint32_t x_end, uint32_t y_end,
                             uint32_t dst_width, uint32_t dst_height, uint8_t rotate)
    {
        uint32_t i;
        uint32_t j;
        uint32_t src_bytes_per_line = x_end - x_start + 1;
        uint32_t offset = y_start * src_bytes_per_line + x_start;

        switch (rotate) {
            case SW_ROTATE_90:
                for (uint32_t y = y_start; y < y_end; y++) {
                    for (uint32_t x = x_start; x < x_end; x++) {
                        i = y * src_bytes_per_line + x - offset;
                        j = (dst_height - 1 - x) * dst_width + y;
                        copy_16bpp(src + i, dst + j);
                    }
                }
                break;

            case SW_ROTATE_180:
                for (uint32_t y = y_start; y < y_end; y++) {
                    i = (dst_height - 1 - y) * dst_width + (dst_width - 1 - x_start);
                    for (uint32_t x = x_start; x < x_end; x++) {
                        copy_16bpp(src, dst + i);
                        src++;
                        i--;
                    }
                    src++;
                }
                break;

            case SW_ROTATE_270:
                for (uint32_t y = y_start; y < y_end; y++) {
                    for (uint32_t x = x_start; x < x_end; x++) {
                        i = y * src_bytes_per_line + x - offset;
                        j = x * dst_width + dst_width - 1 - y;
                        copy_16bpp(src + i, dst + j);
                    }
                }
                break;

            default:
                break;
        }
    }


    static void rotate_24bpp(const uint8_t *src, uint8_t *dst,
                             uint32_t x_start, uint32_t y_start,
                             uint32_t x_end, uint32_t y_end,
                             uint32_t dst_width, uint32_t dst_height, uint8_t rotate)
    {
        uint32_t i;
        uint32_t j;
        uint32_t src_bytes_per_line = (x_end - x_start + 1) * 3;
        uint32_t offset = y_start * src_bytes_per_line + x_start * 3;

        switch (rotate) {
            case SW_ROTATE_90:
                for (uint32_t y = y_start; y < y_end; y++) {
                    for (uint32_t x = x_start; x < x_end; x++) {
                        i = y * src_bytes_per_line + x * 3 - offset;
                        j = ((dst_height - 1 - x) * dst_width + y) * 3;
                        copy_24bpp(src + i, dst + j);
                    }
                }
                break;

            case SW_ROTATE_180:
                for (uint32_t y = y_start; y < y_end; y++) {
                    i = ((dst_height - 1 - y) * dst_width + (dst_width - 1 - x_start)) * 3;
                    for (uint32_t x = x_start; x < x_end; x++) {
                        copy_24bpp(src, dst + i);
                        src += 3;
                        i -= 3;
                    }
                    // Advance to the next packed source row. NOTE: diverges
                    // from the ESP32 original, which does `src++` (1 byte) here
                    // and so under-advances the 24bpp/180 source row by 2 bytes
                    // (apparent upstream bug). Kept correct in this interim copy.
                    src += 3;
                }
                break;

            case SW_ROTATE_270:
                for (uint32_t y = y_start; y < y_end; y++) {
                    for (uint32_t x = x_start; x < x_end; x++) {
                        i = y * src_bytes_per_line + x * 3 - offset;
                        j = (x * dst_width + dst_width - 1 - y) * 3;
                        copy_24bpp(src + i, dst + j);
                    }
                }
                break;

            default:
                break;
        }
    }


    static void rotate_32bpp(const uint32_t *src, uint32_t *dst,
                             uint32_t x_start, uint32_t y_start,
                             uint32_t x_end, uint32_t y_end,
                             uint32_t dst_width, uint32_t dst_height, uint8_t rotate)
    {
        uint32_t i;
        uint32_t j;
        uint32_t src_bytes_per_line = x_end - x_start + 1;
        uint32_t offset = y_start * src_bytes_per_line + x_start;

        switch (rotate) {
            case SW_ROTATE_90:
                for (uint32_t y = y_start; y < y_end; y++) {
                    for (uint32_t x = x_start; x < x_end; x++) {
                        i = y * src_bytes_per_line + x - offset;
                        j = (dst_height - 1 - x) * dst_width + y;
                        copy_32bpp(src + i, dst + j);
                    }
                }
                break;

            case SW_ROTATE_180:
                for (uint32_t y = y_start; y < y_end; y++) {
                    i = (dst_height - 1 - y) * dst_width + (dst_width - 1 - x_start);
                    for (uint32_t x = x_start; x < x_end; x++) {
                        copy_32bpp(src, dst + i);
                        src++;
                        i--;
                    }
                    src++;
                }
                break;

            case SW_ROTATE_270:
                for (uint32_t y = y_start; y < y_end; y++) {
                    for (uint32_t x = x_start; x < x_end; x++) {
                        i = y * src_bytes_per_line + x - offset;
                        j = x * dst_width + dst_width - 1 - y;
                        copy_32bpp(src + i, dst + j);
                    }
                }
                break;

            default:
                break;
        }
    }


    void sw_rotate_interim(void *dst, const void *src,
                           uint32_t x_start, uint32_t y_start,
                           uint32_t x_end, uint32_t y_end,
                           uint32_t dst_width, uint32_t dst_height,
                           uint8_t bytes_per_pixel, uint8_t rotate)
    {
        if (rotate == SW_ROTATE_0) {
            return;  // 0-degree linear copy is the caller's DMA2D fast path
        }

        // Clamp the area to the destination, mirroring the ESP32 copy_pixels
        // dispatcher. y_end is bumped by one to remove black seams between
        // adjacent blocks. At 90/270 the destination axes are swapped.
        y_end += 1;
        if (rotate == SW_ROTATE_90 || rotate == SW_ROTATE_270) {
            x_start = MIN(x_start, dst_height);
            x_end   = MIN(x_end, dst_height);
            y_start = MIN(y_start, dst_width);
            y_end   = MIN(y_end, dst_width);
        } else {
            x_start = MIN(x_start, dst_width);
            x_end   = MIN(x_end, dst_width);
            y_start = MIN(y_start, dst_height);
            y_end   = MIN(y_end, dst_height);
        }

        switch (bytes_per_pixel) {
            case 1:
                rotate_8bpp(src, dst, x_start, y_start, x_end, y_end,
                            dst_width, dst_height, rotate);
                break;
            case 2:
                rotate_16bpp(src, dst, x_start, y_start, x_end, y_end,
                             dst_width, dst_height, rotate);
                break;
            case 3:
                rotate_24bpp(src, dst, x_start, y_start, x_end, y_end,
                             dst_width, dst_height, rotate);
                break;
            case 4:
                rotate_32bpp(src, dst, x_start, y_start, x_end, y_end,
                             dst_width, dst_height, rotate);
                break;
            default:
                break;
        }
    }

#endif /* MP_LCD_STM32_HAS_LTDC */
