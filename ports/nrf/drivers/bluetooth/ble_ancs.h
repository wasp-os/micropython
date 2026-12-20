/*
 * This file is part of the MicroPython project, http://micropython.org/
 *
 * The MIT License (MIT)
 *
 * Copyright (c) 2026 Michiel W. Beijen
 */

#ifndef BLUETOOTH_LE_ANCS_H__
#define BLUETOOTH_LE_ANCS_H__

#include "ble_pair.h"

#if MICROPY_PY_BLE_ANCS
void ble_ancs_init0(void);
void ble_ancs_start(void);
bool ble_ancs_on_ble_evt(ble_evt_t *p_ble_evt);
bool ble_ancs_found(void);
bool ble_ancs_write(const uint8_t *data, size_t len);
int ble_ams_command(uint8_t command);
int ble_ams_fetch(uint8_t entity, uint8_t attribute);
void ble_ancs_status(uint8_t *state, uint16_t *steps, uint16_t *error);
#endif

#endif // BLUETOOTH_LE_ANCS_H__
