/*
 * This file is part of the MicroPython project, http://micropython.org/
 *
 * The MIT License (MIT)
 *
 * Copyright (c) 2016 Glenn Ruben Bakke
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include <stdio.h>
#include <stdint.h>
#include "py/runtime.h"

#if MICROPY_PY_BLE

#include "led.h"
#include "mpconfigboard.h"
#include "ble_drv.h"
#if MICROPY_PY_BLE_NUS
#include "ble_uart.h"
#include "ble_ancs.h"
#endif

/// \method enable()
/// Enable BLE softdevice.
mp_obj_t ble_obj_enable(void) {
    printf("SoftDevice enabled\n");
    uint32_t err_code = ble_drv_stack_enable();
    if (err_code < 0) {
        // TODO: raise exception.
    }
    return mp_const_none;
}

/// \method disable()
/// Disable BLE softdevice.
mp_obj_t ble_obj_disable(void) {
    ble_drv_stack_disable();
    return mp_const_none;
}

/// \method enabled()
/// Get state of whether the softdevice is enabled or not.
mp_obj_t ble_obj_enabled(void) {
    uint8_t is_enabled = ble_drv_stack_enabled();
    mp_int_t enabled = is_enabled;
    return MP_OBJ_NEW_SMALL_INT(enabled);
}

/// \method address()
/// Return device address as text string.
mp_obj_t ble_obj_address(void) {
    ble_drv_addr_t local_addr;
    ble_drv_address_get(&local_addr);

    vstr_t vstr;
    vstr_init(&vstr, 17);

    vstr_printf(&vstr, ""HEX2_FMT":"HEX2_FMT":"HEX2_FMT":" \
                         HEX2_FMT":"HEX2_FMT":"HEX2_FMT"",
                local_addr.addr[5], local_addr.addr[4], local_addr.addr[3],
                local_addr.addr[2], local_addr.addr[1], local_addr.addr[0]);

    mp_obj_t mac_str = mp_obj_new_str(vstr.buf, vstr.len);

    vstr_clear(&vstr);

    return mac_str;
}

#if MICROPY_PY_BLE_NUS
/// \method repl_advertise([on])
/// Get or set whether the BLE REPL advertises, so hosts can find it.
static mp_obj_t ble_obj_repl_advertise(size_t n_args, const mp_obj_t *args) {
    if (n_args == 0) {
        return mp_obj_new_bool(ble_uart_advertising());
    }
    ble_uart_advertising_set(mp_obj_is_true(args[0]));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(ble_obj_repl_advertise_obj, 0, 1, ble_obj_repl_advertise);

#if MICROPY_PY_BLE_PAIR
/// \method pair(callback, queue, bonds)
/// Queue what a host sends in the bytearray queue, and call callback(None)
/// as scheduled code to take it with pair_read(). bonds is a bytearray of
/// 52 bytes a bond, kept up to date for Python to store.
static mp_obj_t ble_obj_pair(mp_obj_t callback, mp_obj_t queue, mp_obj_t bonds) {
    ble_pair_callback_set(callback, queue, bonds);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_3(ble_obj_pair_obj, ble_obj_pair);

/// \method pair_read()
/// Take the records queued since the last call, as bytes.
static mp_obj_t ble_obj_pair_read(void) {
    return ble_pair_read();
}
static MP_DEFINE_CONST_FUN_OBJ_0(ble_obj_pair_read_obj, ble_obj_pair_read);

/// \method pair_cancel()
/// Hang up on a host that is pairing; False if none is.
static mp_obj_t ble_obj_pair_cancel(void) {
    return mp_obj_new_bool(ble_pair_cancel());
}
static MP_DEFINE_CONST_FUN_OBJ_0(ble_obj_pair_cancel_obj, ble_obj_pair_cancel);
#endif

#if MICROPY_PY_BLE_ANCS
/// \method ancs_write(command)
/// Write a Control Point command; False if not ready or still busy.
static mp_obj_t ble_obj_ancs_write(mp_obj_t command) {
    mp_buffer_info_t bufinfo;
    mp_get_buffer_raise(command, &bufinfo, MP_BUFFER_READ);
    return mp_obj_new_bool(ble_ancs_write(bufinfo.buf, bufinfo.len));
}
static MP_DEFINE_CONST_FUN_OBJ_1(ble_obj_ancs_write_obj, ble_obj_ancs_write);

// None without AMS, else whether it went out (False: busy, try again)
static mp_obj_t ams_result(int r) {
    return r < 0 ? mp_const_none : mp_obj_new_bool(r);
}

/// \method ams_command(command)
/// Send an Apple Media Service Remote Command (0 play, 1 pause, 3 next,
/// 4 previous, 5 volume up, 6 volume down, ...).
static mp_obj_t ble_obj_ams_command(mp_obj_t command) {
    return ams_result(ble_ams_command(mp_obj_get_int(command)));
}
static MP_DEFINE_CONST_FUN_OBJ_1(ble_obj_ams_command_obj, ble_obj_ams_command);

/// \method ams_fetch(entity, attribute)
/// Ask for the whole value of an attribute that came cut short.
static mp_obj_t ble_obj_ams_fetch(mp_obj_t entity, mp_obj_t attribute) {
    return ams_result(ble_ams_fetch(mp_obj_get_int(entity), mp_obj_get_int(attribute)));
}
static MP_DEFINE_CONST_FUN_OBJ_2(ble_obj_ams_fetch_obj, ble_obj_ams_fetch);

/// \method ancs_status()
/// How far setting up ANCS, the time and AMS got: (state, steps, error),
/// for finding out why something does not work.
static mp_obj_t ble_obj_ancs_status(void) {
    uint8_t state;
    uint16_t steps, error;
    ble_ancs_status(&state, &steps, &error);
    mp_obj_t t[3] = { MP_OBJ_NEW_SMALL_INT(state), MP_OBJ_NEW_SMALL_INT(steps),
                      MP_OBJ_NEW_SMALL_INT(error) };
    return mp_obj_new_tuple(3, t);
}
static MP_DEFINE_CONST_FUN_OBJ_0(ble_obj_ancs_status_obj, ble_obj_ancs_status);
#endif

/// \method mtu()
/// The ATT MTU: (agreed on this connection, the most this build takes,
/// the RAM start the SoftDevice asked for).
static mp_obj_t ble_obj_mtu(void) {
    mp_obj_t t[3] = { MP_OBJ_NEW_SMALL_INT(ble_drv_att_mtu_now), MP_OBJ_NEW_SMALL_INT(ble_drv_att_mtu),
                      mp_obj_new_int_from_uint(ble_drv_ram_needed) };
    return mp_obj_new_tuple(3, t);
}
static MP_DEFINE_CONST_FUN_OBJ_0(ble_obj_mtu_obj, ble_obj_mtu);

/// \method repl_disconnect()
/// Disconnect a host connected to the BLE REPL.
static mp_obj_t ble_obj_repl_disconnect(void) {
    ble_uart_disconnect();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(ble_obj_repl_disconnect_obj, ble_obj_repl_disconnect);

/// \method repl_connected()
/// Get whether a host is connected to the BLE REPL.
static mp_obj_t ble_obj_repl_connected(void) {
    return mp_obj_new_bool(ble_uart_connected());
}
static MP_DEFINE_CONST_FUN_OBJ_0(ble_obj_repl_connected_obj, ble_obj_repl_connected);
#endif

static MP_DEFINE_CONST_FUN_OBJ_0(ble_obj_enable_obj, ble_obj_enable);
static MP_DEFINE_CONST_FUN_OBJ_0(ble_obj_disable_obj, ble_obj_disable);
static MP_DEFINE_CONST_FUN_OBJ_0(ble_obj_enabled_obj, ble_obj_enabled);
static MP_DEFINE_CONST_FUN_OBJ_0(ble_obj_address_obj, ble_obj_address);

static const mp_rom_map_elem_t ble_module_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_ble) },
    { MP_ROM_QSTR(MP_QSTR_enable),   MP_ROM_PTR(&ble_obj_enable_obj) },
    { MP_ROM_QSTR(MP_QSTR_disable),  MP_ROM_PTR(&ble_obj_disable_obj) },
    { MP_ROM_QSTR(MP_QSTR_enabled),  MP_ROM_PTR(&ble_obj_enabled_obj) },
    { MP_ROM_QSTR(MP_QSTR_address),  MP_ROM_PTR(&ble_obj_address_obj) },
    #if MICROPY_PY_BLE_NUS
    { MP_ROM_QSTR(MP_QSTR_repl_advertise), MP_ROM_PTR(&ble_obj_repl_advertise_obj) },
    { MP_ROM_QSTR(MP_QSTR_mtu), MP_ROM_PTR(&ble_obj_mtu_obj) },
    #if MICROPY_PY_BLE_PAIR
    { MP_ROM_QSTR(MP_QSTR_pair), MP_ROM_PTR(&ble_obj_pair_obj) },
    { MP_ROM_QSTR(MP_QSTR_pair_read), MP_ROM_PTR(&ble_obj_pair_read_obj) },
    { MP_ROM_QSTR(MP_QSTR_pair_cancel), MP_ROM_PTR(&ble_obj_pair_cancel_obj) },
    #endif
    #if MICROPY_PY_BLE_ANCS
    { MP_ROM_QSTR(MP_QSTR_ancs_write), MP_ROM_PTR(&ble_obj_ancs_write_obj) },
    { MP_ROM_QSTR(MP_QSTR_ams_command), MP_ROM_PTR(&ble_obj_ams_command_obj) },
    { MP_ROM_QSTR(MP_QSTR_ams_fetch), MP_ROM_PTR(&ble_obj_ams_fetch_obj) },
    { MP_ROM_QSTR(MP_QSTR_ancs_status), MP_ROM_PTR(&ble_obj_ancs_status_obj) },
    #endif
    { MP_ROM_QSTR(MP_QSTR_repl_disconnect), MP_ROM_PTR(&ble_obj_repl_disconnect_obj) },
    { MP_ROM_QSTR(MP_QSTR_repl_connected), MP_ROM_PTR(&ble_obj_repl_connected_obj) },
    #endif
};


static MP_DEFINE_CONST_DICT(ble_module_globals, ble_module_globals_table);

const mp_obj_module_t ble_module = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t*)&ble_module_globals,
};

MP_REGISTER_MODULE(MP_QSTR_ble, ble_module);

#endif // MICROPY_PY_BLE
