# Copyright (c) 2024 - 2025 Kevin G. Schlosser
# Copyright (c) 2026 Nunzio Raciti

# Board helper for the FK743M5-XIH6 board: builds an RGBBus (LTDC) + RGBDisplay
# and the GT911 touch from the board pin map and per-panel timing tables, so
# end-user code never sees raw pins.
#
# Usage:
#     import fk743m5
#     import task_handler
#     disp = fk743m5.make_display(panel='RGB043M2')
#     touch = fk743m5.make_touch()
#     th = task_handler.TaskHandler()
#     # ... build LVGL UI ...
#
# The FK743M5-XIH6 (STM32H743XIH6, TFBGA240) wires the FULL 24-bit RGB888
# colour bus, but with MIXED alternate functions: most lines are on ports
# I/J/K at AF14, while G3=PG10 and G5=PH4 are at AF9 and G4=PH15 at AF14.
# ltdc_hw.c resolves each (port,pin,signal) to its AF internally, so this is
# invisible here. The external SDRAM is a 16-bit FMC bus (D0-D15); the LTDC
# pins sit clear of it. Pin map from PR #407 bsp_ltdc.c, verified against the
# (port,pin,signal)->AF table in ltdc_hw.c.

import lcd_bus
import lvgl as lv  # NOQA
import rgb_display
import rgb_panels
import i2c
import gt911
from machine import Pin


# Pixel formats (rgb_panels.FMT) and panel timings (rgb_panels.PANELS) come from
# the shared rgb_panels catalog, so the same panels attach to any board with a
# compatible connector. This board wires the full 24-bit colour bus (all of
# 0-7), so every format in the catalog is available.

# LTDC pin map (CPU pin names). FK743M5-XIH6 has a single hardware revision and
# wires the full 24-bit colour bus. index = LTDC colour bit (0 = LSB .. 7 = MSB).
# Mixed AFs (resolved internally by ltdc_hw.c): G3=PG10@AF9, G4=PH15@AF14,
# G5=PH4@AF9; everything else is on ports I/J/K at AF14.
_BOARD = dict(
    sync=dict(hsync='I12', vsync='I13', de='K7', pclk='I14'),
    r={0: 'I15', 1: 'J0', 2: 'J1', 3: 'J2', 4: 'J3', 5: 'J4', 6: 'J5', 7: 'J6'},
    g={0: 'J7', 1: 'J8', 2: 'J9', 3: 'G10', 4: 'H15', 5: 'H4', 6: 'K1', 7: 'K2'},
    b={0: 'J12', 1: 'J13', 2: 'J14', 3: 'J15', 4: 'K3', 5: 'K4', 6: 'K5', 7: 'K6'},
    # No dedicated panel reset line on this board (RST tied/unused).
    rst=None, bl='H6',
    tp_i2c=0, tp_scl='G3', tp_sda='G7', tp_rst='I10', tp_int='I11',
)

# References kept alive (control pins / driver instances must not be GC'd).
_keep = {}


def _pin(name):
    return getattr(Pin.cpu, name)


def _rgb_lines(fmt):
    # Select the LTDC R/G/B line pins for `fmt` from the board wiring map.
    # A channel of depth N uses the top N bits, i.e. indices (8 - N) .. 7.
    _, depths = rgb_panels.FMT[fmt]
    kw = {}
    for ch, depth in zip(('r', 'g', 'b'), depths):
        m = _BOARD[ch]
        for idx in range(8 - depth, 8):
            kw['%s%d' % (ch, idx)] = _pin(m[idx])
    return kw


def make_rgb_bus(panel='RGB043M2', fmt='RGB888'):
    p = rgb_panels.PANELS[panel]

    kw = {k: _pin(v) for k, v in _BOARD['sync'].items()}
    kw.update(_rgb_lines(fmt))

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


def make_display(panel='RGB043M2', fmt='RGB888',
                 double_buffer=True, partial=False, partial_div=10):
    p = rgb_panels.PANELS[panel]
    color_space, _ = rgb_panels.FMT[fmt]

    # This board has no dedicated panel reset line. The backlight is handed to
    # the display driver below (backlight_pin), not driven here.
    if _BOARD['rst'] is not None:
        _keep['rst'] = Pin(_pin(_BOARD['rst']), Pin.OUT, value=1)

    bus = make_rgb_bus(panel, fmt)
    _keep['bus'] = bus

    # Framebuffer byte size from the LVGL format (RGB565=2, RGB888=3,
    # ARGB8888=4). The reserved SDRAM region is 4 MB; at 800x480 every format
    # fits double-buffered. A too-large buffer raises MemoryError from the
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
        # stay lit over a torn-down framebuffer.
        backlight_pin=Pin(_pin(_BOARD['bl']), Pin.OUT),
        backlight_on_state=rgb_display.STATE_HIGH,
    )
    disp.init()
    disp.set_backlight(100)
    _keep['display'] = disp
    return disp


def make_touch(debug=False):
    # boards.py convention: tp_i2c == 0 selects a software I2C on the given
    # scl/sda pins. i2c.py's SoftI2C fallback triggers on host -1/None.
    host = _BOARD['tp_i2c']
    if host == 0:
        host = -1

    bus = i2c.I2C.Bus(
        host=host, scl=_pin(_BOARD['tp_scl']), sda=_pin(_BOARD['tp_sda']),
        freq=400000
    )
    dev = i2c.I2C.Device(bus, 0x5D, reg_bits=16)
    touch = gt911.GT911(
        dev,
        reset_pin=Pin(_pin(_BOARD['tp_rst']), Pin.OUT),
        interrupt_pin=Pin(_pin(_BOARD['tp_int']), Pin.OUT),
        debug=debug,
    )
    _keep['touch'] = touch
    return touch
