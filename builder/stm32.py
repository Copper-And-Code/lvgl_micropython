# Copyright (c) 2024 - 2025 Kevin G. Schlosser

import os
import sys
from . import spawn
from . import generate_manifest
from . import update_mphalport

board = None
board_variant = None


def parse_args(extra_args, lv_cflags, brd):
    global board
    board = brd

    return extra_args, lv_cflags, board


mpy_cross_cmd = ['make', '-C', 'lib/micropython/mpy-cross']
stm32_cmd = [
    'make',
    '',
    f'-j {os.cpu_count()}',
    '-C',
    'lib/micropython/ports/stm32',
    'LV_PORT=stm32'
]

clean_cmd = []
compile_cmd = []
submodules_cmd = []


def build_commands(_, extra_args, script_dir, lv_cflags, brd):

    # Disable LVGL's TinyTTF on STM32. Use the MICROPY_TINY_TTF knob (which
    # lv_conf.h honours via `#ifndef MICROPY_TINY_TTF`) rather than defining
    # LV_USE_TINY_TTF directly: lv_conf.h unconditionally does
    # `#define LV_USE_TINY_TTF MICROPY_TINY_TTF`, so a command-line
    # `-DLV_USE_TINY_TTF=0` collides with it and fails under -Werror.
    #
    # The STM32 port compiles with a strict `-Werror -Wall ...` set. The
    # auto-generated LVGL binding (lv_mpy.c) emits unused static wrapper
    # functions (e.g. font/glyph callbacks when TinyTTF/FreeType is off),
    # which would fail under -Werror=unused-function. It also emits unused
    # const function objects (e.g. the lv_animimg_* method mpobjs, which the
    # generator defines but does not attach to the animimg object), which would
    # fail under -Werror=unused-const-variable. Relax just those two warnings
    # for the LVGL-flagged usermod sources (matches what other ports tolerate).
    stm32_lv_cflags = (
        '-DMICROPY_TINY_TTF=0 -Wno-unused-function -Wno-unused-const-variable'
    )
    if lv_cflags:
        lv_cflags += ' ' + stm32_lv_cflags
    else:
        lv_cflags = stm32_lv_cflags

    stm32_cmd.append(f'USER_C_MODULES="{script_dir}/ext_mod"')

    # stm32_cmd.extend(extra_args)

    if lv_cflags:
        stm32_cmd.insert(6, f'LV_CFLAGS="{lv_cflags}"')

    if board is not None:
        if lv_cflags:
            stm32_cmd.insert(7, f'BOARD={brd}')
        else:
            stm32_cmd.insert(6, f'BOARD={brd}')

    clean_cmd.extend(stm32_cmd[:])
    clean_cmd[1] = 'clean'

    compile_cmd.extend(stm32_cmd[:])
    compile_cmd.pop(1)

    submodules_cmd.extend(stm32_cmd[:])
    submodules_cmd[1] = 'submodules'
    return extra_args


def build_manifest(
    target,
    script_dir,
    lvgl_api,
    displays,
    indevs,
    expanders,
    imus,
    frozen_manifest
):
    update_mphalport(target)
    
    manifest_path = 'lib/micropython/ports/stm32/boards/manifest.py'

    generate_manifest(script_dir, lvgl_api, manifest_path, displays,
                      indevs, expanders, imus, frozen_manifest)


def force_clean(clean_mpy_cross):
    if clean_mpy_cross:
        cross_clean = mpy_cross_cmd[:]
        cross_clean.insert(1, 'clean')
        spawn(cross_clean)

    spawn(clean_cmd)


def clean():
    force_clean(False)


def submodules():
    stm32lib_path = 'lib/micropython/lib/stm32lib'
    if not os.path.exists(os.path.join(stm32lib_path, 'CMSIS')):
        print()
        print('collecting STM32 lib')

        ret_code, _ = spawn(
            [
                ['cd', stm32lib_path],
                ['git', 'submodule', 'update', '--init']
            ]
        )
        if ret_code != 0:
            sys.exit(ret_code)

        return_code, _ = spawn(submodules_cmd)
        if return_code != 0:
            sys.exit(return_code)


def compile(*args):  # NOQA
    import shutil

    global board_variant

    # Pick up BOARD_VARIANT=... (e.g. STM32H7_CORE V10/V13). MicroPython's
    # stm32 Makefile consumes it from the appended args; we also need it here
    # to locate the per-variant build output (build-<board>_<variant>).
    for a in args:
        if str(a).startswith('BOARD_VARIANT='):
            board_variant = str(a).split('=', 1)[1].strip().strip('"').strip("'")
            break

    src_path = 'micropy_updates/stm32'
    dst_path = 'lib/micropython/ports/stm32'

    # Files NOT to deploy into the submodule tree (kept in micropy_updates
    # as work-in-progress, but not used by the build yet).
    #   machine_spi.c: its bus/device SPI model is not yet migrated to the
    #   current mp_spi_common.h, so it does not compile. SPIBus is excluded
    #   on STM32 for now (see ext_mod/lcd_bus/micropython.mk:MP_LCD_BUS_NO_SPI);
    #   the stock submodule machine_spi.c is
    #   used instead. Remove from this set once machine_spi.c is updated.
    skip_deploy = {'machine_spi.c'}

    # Mirror micropy_updates/stm32 into the (read-only) submodule tree:
    #   - flat files overwrite their counterparts
    #   - subdirectories (e.g. boards/STM32H7_CORE/) are copied recursively
    #     into ports/stm32/boards/... so board BSPs land in place.
    for entry in os.listdir(src_path):
        if entry in skip_deploy:
            continue
        src_entry = os.path.join(src_path, entry)
        dst_entry = os.path.join(dst_path, entry)
        if os.path.isdir(src_entry):
            shutil.copytree(src_entry, dst_entry, dirs_exist_ok=True)
        else:
            shutil.copyfile(src_entry, dst_entry)

    cmd_ = compile_cmd[:]
    cmd_.extend(list(args))

    return_code, _ = spawn(cmd_, cmpl=True)
    if return_code != 0:
        sys.exit(return_code)

    os.remove('build/lvgl_header.h')

    for f in os.listdir('build'):
        if f.startswith('lvgl'):
            continue

        os.remove(os.path.join('build', f))

    if board_variant:
        # MicroPython names the per-variant build dir build-<board>-<variant>
        # (hyphen between board and variant), not an underscore.
        src_dir = f'lib/micropython/ports/stm32/build-{board}-{board_variant}'
        dst_stem = f'build/lvgl_micropy_{board}_{board_variant}'
    else:
        src_dir = f'lib/micropython/ports/stm32/build-{board}'
        dst_stem = f'build/lvgl_micropy_{board}'

    src = f'{src_dir}/firmware.dfu'
    dst = f'{dst_stem}.dfu'
    shutil.copyfile(src, dst)

    # Also publish the .hex next to the .dfu. STM32CubeProgrammer consumes the
    # .hex (absolute addresses, no offset needed), which is the path for boards
    # whose BOOT pin only enters the system bootloader over UART (where
    # dfu-util is not an option). The MicroPython stm32 make always emits it.
    hex_src = f'{src_dir}/firmware.hex'
    if os.path.exists(hex_src):
        shutil.copyfile(hex_src, f'{dst_stem}.hex')

    print(f'compiled binary is {os.path.abspath(dst)}')


def mpy_cross():
    return_code, _ = spawn(mpy_cross_cmd, cmpl=True)
    if return_code != 0:
        sys.exit(return_code)
