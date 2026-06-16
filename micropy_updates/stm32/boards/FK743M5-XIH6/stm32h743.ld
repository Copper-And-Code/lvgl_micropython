/*
    GNU linker script for STM32H743
*/

/* Specify the memory areas */
MEMORY
{
    FLASH (rx)      : ORIGIN = 0x08000000, LENGTH = 2M      /* sectors (0-15)  */
    FLASH_APP  (rx) : ORIGIN = 0x08020000, LENGTH = 1920K   /* sectors (1-15)  */
    DTCM (xrw)      : ORIGIN = 0x20000000, LENGTH = 128K    /* Used for storage cache */
    RAM (xrw)       : ORIGIN = 0x24000000, LENGTH = 512K    /* AXI SRAM */
    RAM_D2 (xrw)    : ORIGIN = 0x30000000, LENGTH = 288K
    SDRAM (xrw)     : ORIGIN = 0xC0000000, LENGTH = 32M     /* external SDRAM */
}

/* produce a link error if there is not this amount of RAM for these sections */
_minimum_stack_size = 2K;
_minimum_heap_size = 16K;

/* Define the stack.  The stack is full descending so begins just above last byte
   of RAM.  Note that EABI requires the stack to be 8-byte aligned for a call. */
_estack = ORIGIN(RAM) + LENGTH(RAM) - _estack_reserve;
_sstack = _estack - 16K; /* tunable */

/* RAM extents for the garbage collector */
_ram_start = ORIGIN(RAM);
_ram_end = ORIGIN(RAM) + LENGTH(RAM);
_heap_start = _ebss; /* heap starts just after statically allocated memory */
_heap_end = _sstack;

/* Location of filesystem RAM cache */
_micropy_hw_internal_flash_storage_ram_cache_start = ORIGIN(DTCM);
_micropy_hw_internal_flash_storage_ram_cache_end = ORIGIN(DTCM) + LENGTH(DTCM);

/* LTDC framebuffer region: reserved at the top of external SDRAM, OUTSIDE
   the MicroPython GC heap (see mpconfigboard.h: MICROPY_HEAP_END stops at
   _framebuffer_start) and covered by a non-cacheable MPU region (see
   board_init.c). The C allocator ext_mod/lcd_bus/stm32_src/fb_alloc.c hands
   out framebuffers from [_framebuffer_start, _framebuffer_end).
   Must stay a power-of-two size, power-of-two aligned, so the MPU region is
   exact. Keep _framebuffer_size in sync with the MPU region size in
   board_init.c (4M -> MPU_REGION_SIZE_4MB).
   At 1024x600 this fits RGB888 double-buffered (3.52 MB) or ARGB8888
   single-buffered (2.34 MB); ARGB8888 double-buffered (4.69 MB) does not. */
_framebuffer_size  = 4M;
_framebuffer_start = ORIGIN(SDRAM) + LENGTH(SDRAM) - _framebuffer_size; /* 0xC1C00000 */
_framebuffer_end   = ORIGIN(SDRAM) + LENGTH(SDRAM);                     /* 0xC2000000 */

/* MPU invariants for the framebuffer region: board_init.c derives the MPU
   region size from _framebuffer_size and programs a single MPU region over
   [_framebuffer_start, _framebuffer_end). The MPU requires a power-of-two size
   and a size-aligned base, so enforce both at link time — a change here then
   fails loud instead of silently leaving part of the region cacheable. */
ASSERT((_framebuffer_size & (_framebuffer_size - 1)) == 0,
    "LTDC framebuffer region must be a power-of-two size (MPU region requirement)")
ASSERT((_framebuffer_start & (_framebuffer_size - 1)) == 0,
    "LTDC framebuffer region must be aligned to its size (MPU region requirement)")

/* Define output sections */
SECTIONS
{
    .sdram_pool (NOLOAD) :
    {
       . = ALIGN(32);
       _sdram_pool_start = .;
    } > SDRAM

    /* The usable SDRAM pool ends where the framebuffer region begins. */
    _sdram_pool_end = _framebuffer_start;

    .eth_buffers (NOLOAD) : {
        . = ABSOLUTE(0x30040000);
        *eth.o*(.bss.eth_dma)
    } >RAM_D2
}
