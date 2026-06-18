# Copyright (c) 2024 - 2025 Kevin G. Schlosser
# Copyright (c) 2026 Nunzio Raciti

# Board helper for the STM32H7_CORE board: builds an RGBBus (LTDC) + RGBDisplay
# and the GT911 touch from per-board pin maps and per-panel timing tables, so
# end-user code never sees raw pins.
#
# Usage:
#     import stm32h7_core
#     import task_handler
#     disp = stm32h7_core.make_display(panel='IPS1024x600')
#     touch = stm32h7_core.make_touch()
#     th = task_handler.TaskHandler()
#     # ... build LVGL UI ...
#
# Pin maps / timings are from PR #407 (bsp_ltdc.c / panels.py), verified on
# V10 hardware. V13 differs and is not yet included (untested).

import lcd_bus
import lvgl as lv  # NOQA
import rgb_display
import rgb_panels
import i2c
import gt911
import time
from machine import Pin


# Pixel formats (rgb_panels.FMT) and panel timings (rgb_panels.PANELS) come from
# the shared rgb_panels catalog, so the same panels attach to any board with a
# compatible connector. The bit depth selects how many of the wired LTDC colour
# lines are used: a channel of depth N uses the top N LTDC bits, i.e. line
# indices (8 - N) .. 7 (RGB565 -> R3-7 / G2-7 / B3-7; RGB888 -> all of 0-7).

# Per-variant LTDC pin map (CPU pin names) + control / touch pins.
# RGB565 panel wired to the high LTDC colour bits: R3-7 / G2-7 / B3-7.
_BOARDS = {
    'V10': dict(
        sync=dict(hsync='I10', vsync='I9', de='F10', pclk='G7'),
        r={3: 'H9', 4: 'H10', 5: 'H11', 6: 'H12', 7: 'G6'},
        g={2: 'H13', 3: 'G10', 4: 'H15', 5: 'I0', 6: 'I1', 7: 'I2'},
        b={3: 'A8', 4: 'G12', 5: 'I5', 6: 'I6', 7: 'I7'},
        rst='E2', bl='H6',
        tp_i2c=4, tp_scl='D12', tp_sda='D13', tp_rst='H7', tp_int='E3',
    ),
    # V13 wires the full 24-bit colour bus (RGB888) at the panel connector.
    # index = LTDC colour bit (0 = LSB .. 7 = MSB). RGB565 uses only the high
    # bits (R3-7 / G2-7 / B3-7, selected by _rgb_lines); RGB888 uses all of
    # 0-7. The low lines (R0=G13, R1=A2, G0=E5, G1=E6, B0=G14, B1=G12, B2=D6)
    # are bench-confirmed wired and were chosen clear of the FMC/SDRAM bus
    # (e.g. R0 is PG13, not PH2 which is FMC_SDCKE0). Decoded against the
    # (port,pin,signal)->AF table in ltdc_hw.c (note PG12 = LTDC B1 on AF14).
    # On V13 LTDC_G4 is silicon-routed to both PH4 and PH15; PH15 is used here
    # (matches V10), PH4 omitted. Both paths bench-validated on V13 hardware
    # (IPS1024x600): RGB565 and RGB888 (R/G/B correct byte order, smooth
    # black->white gradient confirming all 24 colour lines reach the panel).
    'V13': dict(
        sync=dict(hsync='I10', vsync='I9', de='F10', pclk='G7'),
        r={0: 'G13', 1: 'A2', 2: 'H8', 3: 'H9', 4: 'H10', 5: 'H11', 6: 'H12', 7: 'G6'},
        g={0: 'E5', 1: 'E6', 2: 'H13', 3: 'H14', 4: 'H15', 5: 'I0', 6: 'I1', 7: 'I2'},
        b={0: 'G14', 1: 'G12', 2: 'D6', 3: 'A8', 4: 'I4', 5: 'I5', 6: 'I6', 7: 'I7'},
        rst='D11', bl='D12',
        tp_i2c=0, tp_scl='B12', tp_sda='B13', tp_rst='B14', tp_int='H7',
    ),
}

# References kept alive (control pins / driver instances must not be GC'd).
_keep = {}


def _pin(name):
    return getattr(Pin.cpu, name)


def _rgb_lines(b, fmt):
    # Select the LTDC R/G/B line pins for `fmt` from the board's wiring map.
    # A channel of depth N uses the top N bits, i.e. indices (8 - N) .. 7.
    # Raises if the board map is missing a line the format requires (e.g.
    # asking for RGB888 on a variant that only wires the high RGB565 bits).
    _, depths = rgb_panels.FMT[fmt]
    kw = {}
    for ch, depth in zip(('r', 'g', 'b'), depths):
        m = b[ch]
        for idx in range(8 - depth, 8):
            if idx not in m:
                raise ValueError(
                    'variant has no %s%d line wired (required for %s)'
                    % (ch, idx, fmt)
                )
            kw['%s%d' % (ch, idx)] = _pin(m[idx])
    return kw


def make_rgb_bus(variant='V10', panel='IPS1024x600', fmt='RGB565'):
    b = _BOARDS[variant]
    p = rgb_panels.PANELS[panel]

    kw = {k: _pin(v) for k, v in b['sync'].items()}
    kw.update(_rgb_lines(b, fmt))

    kw['hsync_pulse_width'] = p['hpw']
    kw['hsync_back_porch'] = p['hbp']
    kw['hsync_front_porch'] = p['hfp']
    kw['vsync_pulse_width'] = p['vpw']
    kw['vsync_back_porch'] = p['vbp']
    kw['vsync_front_porch'] = p['vfp']
    kw['de_idle_high'] = p['de_idle_high']
    kw['pclk_active_low'] = p['pclk_active_low']

    pll3 = p['pll3']
    kw['pll3_m'] = pll3['m']
    kw['pll3_n'] = pll3['n']
    kw['pll3_p'] = pll3['p']
    kw['pll3_q'] = pll3['q']
    kw['pll3_r'] = pll3['r']

    return lcd_bus.RGBBus(**kw)


def make_display(variant='V10', panel='IPS1024x600', fmt='RGB565',
                 double_buffer=True, partial=False, partial_div=10):
    b = _BOARDS[variant]
    p = rgb_panels.PANELS[panel]
    color_space, _ = rgb_panels.FMT[fmt]

    # Panel reset: a real LOW pulse, not just "released high". A soft reset
    # (Ctrl-D / machine.soft_reset) does NOT power-cycle the panel, so without an
    # explicit pulse the panel TCON keeps its previous-session state and can come
    # up mis-synced — an intermittent diagonal/sheared image seen only after a
    # soft reset, never after a hard reset (which power-cycles the panel). The
    # pulse makes a soft-reset bring-up identical to a cold boot. Timings are
    # generous; tune to the panel datasheet if needed.
    rst = Pin(_pin(b['rst']), Pin.OUT, value=0)
    time.sleep_ms(10)
    rst.value(1)
    time.sleep_ms(120)
    _keep['rst'] = rst
    # The backlight is handed to the display driver below (backlight_pin),
    # not driven here.

    bus = make_rgb_bus(variant, panel, fmt)
    _keep['bus'] = bus

    # Framebuffer byte size from the LVGL format (RGB565=2, RGB888=3,
    # ARGB8888=4). The reserved SDRAM region is 4 MB: at 1024x600 RGB888
    # fits double-buffered (3.69 MB) but ARGB8888 only single-buffered
    # (2.46 MB); a too-large second buffer raises MemoryError from the
    # allocator.
    size = p['width'] * p['height'] * lv.color_format_get_size(color_space)

    if partial:
        # PARTIAL pipeline: two small partial buffers
        # (the bus keeps two internal full framebuffers itself). The smaller
        # size makes the framework pick lv PARTIAL render mode and the bus take
        # the DMA2D-copy / sw-rotate path. partial_div sizes the partial as a
        # fraction of the full screen; two are always allocated (the pipeline
        # requires a second partial so LVGL can keep rendering).
        #
        # Guard partial_div: a bad value otherwise produces a degenerate
        # buffer and a hard-to-diagnose crash/corruption. Bounds:
        #   * int >= 2 — a divisor < 2 makes the "partial" full-screen-sized,
        #     which the bus treats as DIRECT (buffer_size >= full_screen),
        #     silently defeating PARTIAL; 0 divides by zero, negatives give a
        #     bogus size.
        #   * <= panel height — beyond that each partial would be smaller than
        #     one scanline (size // div < width*bpp) and LVGL cannot render
        #     into it.
        # The opposite memory bound (a too-small divisor making the two
        # partials plus the two internal full framebuffers overflow the
        # reserved SDRAM region) is enforced by the C allocator, which raises a
        # descriptive MemoryError.
        if not isinstance(partial_div, int) or isinstance(partial_div, bool) \
                or partial_div < 2:
            raise ValueError(
                'partial_div must be an int >= 2 (got %r)' % (partial_div,)
            )
        if partial_div > p['height']:
            raise ValueError(
                'partial_div %d too large: each partial would be under one '
                'scanline; max for this %dx%d panel is %d'
                % (partial_div, p['width'], p['height'], p['height'])
            )
        psize = size // partial_div
        fb1 = bus.allocate_framebuffer(psize, 0)
        fb2 = bus.allocate_framebuffer(psize, 0)
    else:
        fb1 = bus.allocate_framebuffer(size, 0)
        fb2 = bus.allocate_framebuffer(size, 0) if double_buffer else None

    disp = rgb_display.RGBDisplay(
        data_bus=bus,
        display_width=p['width'],
        display_height=p['height'],
        frame_buffer1=fb1,
        frame_buffer2=fb2,
        color_space=color_space,
        rgb565_byte_swap=False,
        # Hand the backlight to the display driver (matches the ESP32 RGB
        # model: the bus stays unaware of it). The driver leaves it OFF after
        # construction; we turn it on below once the panel is up. On soft reset
        # the framework's LV_EVENT.DELETE handler drives it back off, because
        # the STM32 port does not reset GPIOs and the panel would otherwise
        # stay lit over a torn-down framebuffer. b['bl'] is the per-variant pin
        # (V10=H6, V13=D12).
        backlight_pin=Pin(_pin(b['bl']), Pin.OUT),
        backlight_on_state=rgb_display.STATE_HIGH,
    )
    disp.init()
    disp.set_backlight(100)
    _keep['display'] = disp
    return disp


def make_touch(variant='V10'):
    b = _BOARDS[variant]

    # boards.py convention: tp_i2c == 0 selects a software I2C on the given
    # scl/sda pins. i2c.py's SoftI2C fallback triggers on host -1/None.
    host = b['tp_i2c']
    if host == 0:
        host = -1

    bus = i2c.I2C.Bus(
        host=host, scl=_pin(b['tp_scl']), sda=_pin(b['tp_sda']),
        freq=400000
    )
    dev = i2c.I2C.Device(bus, 0x5D, reg_bits=16)
    touch = gt911.GT911(
        dev,
        reset_pin=Pin(_pin(b['tp_rst']), Pin.OUT),
        interrupt_pin=Pin(_pin(b['tp_int']), Pin.OUT),
    )
    _keep['touch'] = touch
    return touch
