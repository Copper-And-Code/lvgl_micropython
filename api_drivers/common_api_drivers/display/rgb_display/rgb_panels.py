# Copyright (c) 2024 - 2025 Kevin G. Schlosser
# Copyright (c) 2026 Nunzio Raciti

# Shared RGB/LTDC panel catalog. A panel's resolution, timings, signal
# polarities and pixel clock are properties of the PANEL, not of the board that
# drives it, so any board whose connector is wired for a given panel can reuse
# the same entry. The per-board helpers (stm32h7_core.py, fk743m5.py,
# dev190806042.py) own only the LTDC pin map and pull panels/formats from here.
#
# IMPORTANT: pll3 (the LTDC pixel-clock PLL3 dividers m/n/p/q/r) is computed for
# a 25 MHz HSE, which every current STM32H743 board uses. A board with a
# different HSE crystal would need to override pll3 (longer term the catalog
# could instead carry a target pixel clock in Hz and let each board derive pll3
# from its own HSE).
#
#   pclk_MHz = 25 / m * n / r
#   refresh  = pclk / ((width+hpw+hbp+hfp) * (height+vpw+vbp+vfp))
# Each pll3 line below is annotated with its resulting pixel clock, refresh
# rate, and total (H x V) blanking-inclusive dimensions, so the trade-off is
# visible without recomputing. Lowering the clock (raising r) trades refresh
# for less SDRAM-bandwidth contention / better signal integrity 
# 50 -> 40 MHz on the 1024x600 panel.

import lvgl as lv  # NOQA


# Framebuffer pixel formats: LVGL color format + per-channel bit depth (R, G, B).
# A channel of depth N uses the top N LTDC colour lines, i.e. line indices
# (8 - N) .. 7 (RGB565 -> R3-7 / G2-7 / B3-7; RGB888 -> all of 0-7). The
# framebuffer byte size is derived from the LVGL format, not hard-coded.
FMT = {
    'RGB565':   (lv.COLOR_FORMAT.RGB565,   (5, 6, 5)),  # NOQA
    'RGB888':   (lv.COLOR_FORMAT.RGB888,   (8, 8, 8)),  # NOQA
    'ARGB8888': (lv.COLOR_FORMAT.ARGB8888, (8, 8, 8)),  # NOQA
}


# Per-panel timings. de_idle_high True => LTDC DEPOL=0 (DE active-low).
PANELS = {
    'IPS1024x600': dict(
        width=1024, height=600,
        hpw=7, hbp=164, hfp=149, vpw=5, vbp=22, vfp=11,
        de_idle_high=True, pclk_active_low=False,
        pll3=dict(m=5, n=40, p=2, q=4, r=5),  # 40 MHz -> ~46.6 Hz (1344x638 total; was r=4: 50 MHz/~58 Hz)
    ),
    'RGB043M2': dict(
        width=800, height=480,
        # Horizontal position bench-tuned: with hbp=40 the active window sat
        # ~36 px too far right (black strip on the left, last columns clipped off
        # the right). Moving 36 pixel-clocks from the back porch to the front
        # porch (hbp 40->4, hfp 40->76) shifts the image left so it fills the
        # panel edge-to-edge. The 884-wide horizontal total is unchanged, so the
        # 27 MHz pixel clock and ~59.9 Hz refresh are unaffected. This alignment
        # is a property of this panel; verify per panel model.
        hpw=4, hbp=4, hfp=76, vpw=4, vbp=13, vfp=13,
        de_idle_high=False, pclk_active_low=True,
        pll3=dict(m=5, n=54, p=2, q=4, r=10),  # 27 MHz -> ~59.9 Hz (884x510 total)
    ),
}
