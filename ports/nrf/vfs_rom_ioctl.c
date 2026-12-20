/*
 * This file is part of the MicroPython project, http://micropython.org/
 *
 * The MIT License (MIT)
 *
 * Copyright (c) 2026 Michiel W. Beijen
 *
 * vfs.rom_ioctl() for a ROMFS partition in internal flash, placed by the
 * linker script (_micropy_hw_romfs_part0_start/size, see boards/memory.ld).
 * Writing goes through the SoftDevice when it is enabled, so an image can
 * be written over Bluetooth.
 */

#include <string.h>
#include "py/obj.h"
#include "py/objarray.h"
#include "py/mperrno.h"
#include "extmod/vfs.h"
#include "drivers/flash.h"

#if MICROPY_VFS_ROM && MICROPY_VFS_ROM_IOCTL

extern uint8_t _micropy_hw_romfs_part0_start;
extern uint8_t _micropy_hw_romfs_part0_size;

static const MP_DEFINE_MEMORYVIEW_OBJ(romfs0_obj, 'B', 0,
    (uintptr_t)&_micropy_hw_romfs_part0_size, (void *)&_micropy_hw_romfs_part0_start);

mp_obj_t mp_vfs_rom_ioctl(size_t n_args, const mp_obj_t *args) {
    uint32_t base = (uint32_t)&_micropy_hw_romfs_part0_start;
    uint32_t len = (uint32_t)&_micropy_hw_romfs_part0_size;
    mp_int_t cmd = mp_obj_get_int(args[0]);

    if (len == 0) {
        return MP_OBJ_NEW_SMALL_INT(-MP_EINVAL);
    }
    if (cmd == MP_VFS_ROM_IOCTL_GET_NUMBER_OF_SEGMENTS) {
        return MP_OBJ_NEW_SMALL_INT(1);
    }
    if (n_args < 2 || mp_obj_get_int(args[1]) != 0) {
        return MP_OBJ_NEW_SMALL_INT(-MP_EINVAL);
    }

    switch (cmd) {
        case MP_VFS_ROM_IOCTL_GET_SEGMENT:
            return MP_OBJ_FROM_PTR(&romfs0_obj);

        case MP_VFS_ROM_IOCTL_GET_MIN_PREPARE:
            return MP_OBJ_NEW_SMALL_INT(FLASH_PAGESIZE);

        case MP_VFS_ROM_IOCTL_WRITE_PREPARE: {
            // Erase the pages of (offset and) length; answer the write unit
            if (n_args < 3) {
                return MP_OBJ_NEW_SMALL_INT(-MP_EINVAL);
            }
            uint32_t dest = base;
            uint32_t dest_max;
            if (n_args == 3) {
                dest_max = dest + mp_obj_get_int(args[2]);
            } else {
                dest += mp_obj_get_int(args[2]);
                dest_max = dest + mp_obj_get_int(args[3]);
            }
            if (!FLASH_IS_PAGE_ALIGNED(dest) || dest_max > base + len) {
                return MP_OBJ_NEW_SMALL_INT(-MP_EINVAL);
            }
            for (; dest < dest_max; dest += FLASH_PAGESIZE) {
                flash_page_erase(dest);
            }
            return MP_OBJ_NEW_SMALL_INT(4);
        }

        case MP_VFS_ROM_IOCTL_WRITE: {
            if (n_args < 4) {
                return MP_OBJ_NEW_SMALL_INT(-MP_EINVAL);
            }
            uint32_t dest = base + mp_obj_get_int(args[2]);
            mp_buffer_info_t bufinfo;
            mp_get_buffer_raise(args[3], &bufinfo, MP_BUFFER_READ);
            if ((dest & 3) || (bufinfo.len & 3) || dest + bufinfo.len > base + len) {
                return MP_OBJ_NEW_SMALL_INT(-MP_EINVAL);
            }
            // The SoftDevice reads words: copy through an aligned buffer
            const uint8_t *src = bufinfo.buf;
            uint32_t words[32];
            for (size_t done = 0; done < bufinfo.len; ) {
                size_t n = bufinfo.len - done;
                if (n > sizeof(words)) {
                    n = sizeof(words);
                }
                memcpy(words, src + done, n);
                flash_write_words(dest + done, words, n / 4);
                done += n;
            }
            return MP_OBJ_NEW_SMALL_INT(0);
        }

        case MP_VFS_ROM_IOCTL_WRITE_COMPLETE:
            return MP_OBJ_NEW_SMALL_INT(0);

        default:
            return MP_OBJ_NEW_SMALL_INT(-MP_EINVAL);
    }
}

#endif // MICROPY_VFS_ROM && MICROPY_VFS_ROM_IOCTL
