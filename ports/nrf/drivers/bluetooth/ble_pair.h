/*
 * This file is part of the MicroPython project, http://micropython.org/
 *
 * The MIT License (MIT)
 *
 * Copyright (c) 2026 Michiel W. Beijen
 */

#ifndef BLUETOOTH_LE_PAIR_H__
#define BLUETOOTH_LE_PAIR_H__

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifndef MICROPY_HW_NUS_SECURE
#define MICROPY_HW_NUS_SECURE (0)
#endif

#ifndef MICROPY_PY_BLE_ANCS
#define MICROPY_PY_BLE_ANCS (0)
#endif

// Pairing with a PIN, bonds and the event queue: for a secured console
// or for ANCS, which an iPhone only offers to a paired watch
#ifndef MICROPY_PY_BLE_PAIR
#define MICROPY_PY_BLE_PAIR (MICROPY_HW_NUS_SECURE || MICROPY_PY_BLE_ANCS)
#endif

#if MICROPY_PY_BLE_ANCS && !MICROPY_PY_BLE_PAIR
#error "MICROPY_PY_BLE_ANCS needs MICROPY_PY_BLE_PAIR"
#endif

// LE Secure Connections pairing; the Makefile sets it with MICROPY_BLE_LESC=1
#ifndef MICROPY_PY_BLE_LESC
#define MICROPY_PY_BLE_LESC (0)
#endif

#if MICROPY_PY_BLE_PAIR
#include "ble.h"

void ble_pair_init0(void);
void ble_pair_start(void);
bool ble_pair_on_ble_evt(ble_evt_t *p_ble_evt);
void ble_pair_push(uint8_t tag, const uint8_t *data, uint8_t len);
void ble_pair_authenticate(uint16_t conn);
bool ble_pair_cancel(void);

#include "py/obj.h"
void ble_pair_callback_set(mp_obj_t callback, mp_obj_t queue, mp_obj_t bonds);
mp_obj_t ble_pair_read(void);
#endif

#endif // BLUETOOTH_LE_PAIR_H__
