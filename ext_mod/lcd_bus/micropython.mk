# Copyright (c) 2024 - 2025 Kevin G. Schlosser

################################################################################
# lcd_bus build rules

MOD_DIR := $(USERMOD_DIR)
LVGL_BINDING_DIR = $(subst /ext_mod/lcd_bus,,$(MOD_DIR))

CFLAGS_USERMOD += -I$(MOD_DIR)

# STM32 (LTDC) backend selection. stm32_include must precede common_include
# so that `#include "rgb_bus.h"` resolves to the STM32 header (which falls
# back to common_include/rgb_bus.h on STM32 parts without an LTDC).
ifneq (,$(findstring stm32, $(LV_PORT)))
    CFLAGS_USERMOD += -DMP_PORT_STM32=1
    CFLAGS_USERMOD += -I$(MOD_DIR)/stm32_include
    # SPIBus is temporarily excluded on STM32: the bus/device SPI model in
    # micropy_updates/stm32/machine_spi.c is not yet migrated to the current
    # mp_spi_common.h. STM32H7_CORE (LTDC + GT911 I2C) does not need SPI.
    # Remove this once machine_spi.c is updated.
    CFLAGS_USERMOD += -DMP_LCD_BUS_NO_SPI=1
endif

CFLAGS_USERMOD += -I$(MOD_DIR)/common_include
CFLAGS_USERMOD += -I$(MOD_DIR)/sdl_bus

ifneq (,$(findstring -Wno-missing-field-initializers, $(CFLAGS_USERMOD)))
    CFLAGS_USERMOD += -Wno-missing-field-initializers
endif

SRC_USERMOD_C += $(MOD_DIR)/modlcd_bus.c
SRC_USERMOD_C += $(MOD_DIR)/lcd_types.c
SRC_USERMOD_C += $(MOD_DIR)/common_src/i2c_bus.c
SRC_USERMOD_C += $(MOD_DIR)/common_src/i80_bus.c
SRC_USERMOD_C += $(MOD_DIR)/sdl_bus/sdl_bus.c

# RGBBus backend: STM32 (LTDC) when building for stm32, otherwise the
# common stub (which raises NotImplementedError). The common SPI bus driver
# is excluded on STM32 (see MP_LCD_BUS_NO_SPI above).
ifneq (,$(findstring stm32, $(LV_PORT)))
    SRC_USERMOD_C += $(MOD_DIR)/stm32_src/rgb_bus.c
    SRC_USERMOD_C += $(MOD_DIR)/stm32_src/fb_alloc.c
    SRC_USERMOD_C += $(MOD_DIR)/stm32_src/ltdc_hw.c
    SRC_USERMOD_C += $(MOD_DIR)/stm32_src/dma2d_hw.c
    # Interim software rotation for the PARTIAL pipeline; removed when
    # kdschlosser's shared sw_rotate module lands.
    SRC_USERMOD_C += $(MOD_DIR)/stm32_src/sw_rotate_interim.c
else
    SRC_USERMOD_C += $(MOD_DIR)/common_src/rgb_bus.c
    SRC_USERMOD_C += $(MOD_DIR)/common_src/spi_bus.c
endif

ifneq (,$(findstring unix, $(LV_PORT)))
    CFLAGS_USERMOD += -DMP_PORT_UNIX=1
    CFLAGS_USERMOD += -I$(BUILD)/SDL/include/SDL2
    CFLAGS_USERMOD += -I$(BUILD)/SDL/include-config-release/SDL2
    CFLAGS_USERMOD += -Wno-discarded-qualifiers
    LDFLAGS_USERMOD += -L$(BUILD)/SDL
    LDFLAGS_USERMOD += -lSDL2
else
    ifneq (,$(findstring macOS, $(LV_PORT)))
        # -F/Library/Frameworks -framework SDL2
        CFLAGS_USERMOD += -DMP_PORT_UNIX=1
        CFLAGS_USERMOD += -Wno-incompatible-pointer-types-discards-qualifiers
        CFLAGS_USERMOD += -I/Library/Frameworks/SDL2.framework/Headers/SDL2
        CFLAGS_USERMOD += $(shell sdl2-config --cflags)
    	LDFLAGS_USERMOD += $(shell sdl2-config --libs)
    endif
endif
