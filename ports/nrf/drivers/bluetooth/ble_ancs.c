/*
 * This file is part of the MicroPython project, http://micropython.org/
 *
 * The MIT License (MIT)
 *
 * Copyright (c) 2026 Michiel W. Beijen
 *
 * Clients for an iPhone: the Apple Notification Center Service, the time
 * from the Current Time Service and music from the Apple Media Service.
 *
 * When an iPhone connects, find ANCS on it, pair or encrypt (see
 * ble_pair.c), and subscribe to its Notification Source and Data Source.
 * Then read the Current Time and subscribe to it, so the clock follows the
 * phone. Then find AMS and ask it for what is playing. What the phone sends
 * is queued as records for Python, which parses it and asks for the details
 * through ancs_write() and ams_fetch().
 *
 * Records, next to the pairing ones, are a tag, a length and that many bytes:
 *   'N' Notification Source (8 bytes)  'D' Data Source fragment
 *   'W' Control Point write status (2 bytes, little endian)
 *   'T' Current Time (10 bytes: year (little endian), month, day, hours,
 *       minutes, seconds, weekday, 1/256 seconds, why it changed)
 *   'U' AMS Entity Update (entity, attribute, flags, value; 1 in flags:
 *       the value is cut short, ams_fetch() gets the rest)
 *   'L' part of what ams_fetch() asked for  'M' its last part
 *   'C' Remote Command write status (2 bytes, little endian)
 *   'S' the Remote Commands the phone supports now (one byte each)
 *   'R' subscribed to ANCS (1 byte: 1 if AMS was found)
 */

#if BLUETOOTH_SD

#include <string.h>
#include "py/runtime.h"
#include "ble_ancs.h"

#if MICROPY_PY_BLE_ANCS

#include "ble_gap.h"
#include "ble_gattc.h"
#include "ble_drv.h"

// Apple's UUIDs, least significant byte first
static const ble_uuid128_t m_uuid128[] = {
    // 7905F431-B5CE-4E99-A40F-4B1E122D00D0 ANCS
    {{0xD0, 0x00, 0x2D, 0x12, 0x1E, 0x4B, 0x0F, 0xA4, 0x99, 0x4E, 0xCE, 0xB5, 0x31, 0xF4, 0x05, 0x79}},
    // 9FBF120D-6301-42D9-8C58-25E699A21DBD Notification Source
    {{0xBD, 0x1D, 0xA2, 0x99, 0xE6, 0x25, 0x58, 0x8C, 0xD9, 0x42, 0x01, 0x63, 0x0D, 0x12, 0xBF, 0x9F}},
    // 69D1D8F3-45E1-49A8-9821-9BBDFDAAD9D9 Control Point
    {{0xD9, 0xD9, 0xAA, 0xFD, 0xBD, 0x9B, 0x21, 0x98, 0xA8, 0x49, 0xE1, 0x45, 0xF3, 0xD8, 0xD1, 0x69}},
    // 22EAC6E9-24D6-4BB5-BE44-B36ACE7C7BFB Data Source
    {{0xFB, 0x7B, 0x7C, 0xCE, 0x6A, 0xB3, 0x44, 0xBE, 0xB5, 0x4B, 0xD6, 0x24, 0xE9, 0xC6, 0xEA, 0x22}},
    // 89D3502B-0F36-433A-8EF4-C502AD55F8DC AMS
    {{0xDC, 0xF8, 0x55, 0xAD, 0x02, 0xC5, 0xF4, 0x8E, 0x3A, 0x43, 0x36, 0x0F, 0x2B, 0x50, 0xD3, 0x89}},
    // 9B3C81D8-57B1-4A8A-B8DF-0E56F7CA51C2 Remote Command
    {{0xC2, 0x51, 0xCA, 0xF7, 0x56, 0x0E, 0xDF, 0xB8, 0x8A, 0x4A, 0xB1, 0x57, 0xD8, 0x81, 0x3C, 0x9B}},
    // 2F7CABCE-808D-411F-9A0C-BB92BA96C102 Entity Update
    {{0x02, 0xC1, 0x96, 0xBA, 0x92, 0xBB, 0x0C, 0x9A, 0x1F, 0x41, 0x8D, 0x80, 0xCE, 0xAB, 0x7C, 0x2F}},
    // C6B2F38C-23AB-46D8-A6AB-A3A870BBD5D7 Entity Attribute
    {{0xD7, 0xD5, 0xBB, 0x70, 0xA8, 0xA3, 0xAB, 0xA6, 0xD8, 0x46, 0xAB, 0x23, 0x8C, 0xF3, 0xB2, 0xC6}},
};
enum {
    SERVICE, NOTIFICATION_SOURCE, CONTROL_POINT, DATA_SOURCE,
    AMS, REMOTE_COMMAND, ENTITY_UPDATE, ENTITY_ATTRIBUTE, UUID_COUNT
};
static uint8_t m_uuid_type[UUID_COUNT];

enum {
    IDLE, DISCOVER_SERVICE, DISCOVER_CHARS, WAIT_SECURITY, SUBSCRIBE,
    TIME, TIME_SUBSCRIBE, AMS_SERVICE, AMS_CHARS, AMS_DESCS, AMS_SUBSCRIBE_COMMANDS,
    AMS_SUBSCRIBE, AMS_PLAYER, AMS_TRACK, READY
};
static volatile uint8_t m_state;
static uint16_t m_conn = BLE_CONN_HANDLE_INVALID;
static bool m_encrypted;
static ble_gattc_handle_range_t m_range;
// Value handles, by the UUID enum above (SERVICE and AMS unused)
static uint16_t m_handle[UUID_COUNT];
// Current Time value handle; its CCCD follows it, as in ANCS
static uint16_t m_time;
// The CCCDs of AMS Remote Command and Entity Update: looked up, as iOS
// does not always put them straight after the value
static uint16_t m_ams_cccd[2];
// How far setting up got on this connection (TRACE_ bits), and the last
// GATT status that went wrong, for ble.ancs_status()
enum {
    TRACE_ANCS = 1, TRACE_TIME = 2, TRACE_TIME_NOTIFY = 4, TRACE_AMS = 8,
    TRACE_AMS_CHARS = 16, TRACE_AMS_NOTIFY = 32, TRACE_AMS_PLAYER = 64, TRACE_AMS_TRACK = 128,
    TRACE_AMS_COMMANDS = 256, TRACE_AMS_DESCS = 512
};
static uint16_t m_trace;
static uint16_t m_error;

// The first error is kept: the steps after it tend to fail because of it
static void trace(uint16_t step, uint16_t gatt_status) {
    if (gatt_status == BLE_GATT_STATUS_SUCCESS) {
        m_trace |= step;
    } else if (!m_error) {
        m_error = gatt_status;
    }
}

void ble_ancs_status(uint8_t *state, uint16_t *steps, uint16_t *error) {
    *state = m_state;
    *steps = m_trace;
    *error = m_error;
}

// GATT client write buffers must stay valid until the write completes
static uint8_t m_cccd[2] = { BLE_GATT_HVX_NOTIFICATION, 0 };
static uint8_t m_command[32];
static uint8_t m_remote[1];
static uint8_t m_attribute[2];
// Player: playback state; track: artist and title
static const uint8_t m_player[] = { 0, 1 };
static const uint8_t m_track[] = { 2, 0, 2 };
static uint16_t m_offset;
// The first part of a long read: iOS ignores the offset of the reads
// after it and sends the same part again, so that ends the value
static uint8_t m_first[BLE_GATT_ATT_MTU_DEFAULT - 1];
// A request from Python is out: the buffer above must not change yet
static volatile bool m_busy;

static uint8_t m_scan_rsp[18];

void ble_ancs_init0(void) {
    m_state = IDLE;
    m_conn = BLE_CONN_HANDLE_INVALID;
    m_busy = false;
}

// Called with the stack enabled, before advertising starts
void ble_ancs_start(void) {
    for (int i = 0; i < UUID_COUNT; i++) {
        if (sd_ble_uuid_vs_add(&m_uuid128[i], &m_uuid_type[i]) != 0) {
            mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("can't add Vendor Specific 128-bit UUID"));
        }
    }
    // Solicit ANCS in the scan response, so iOS lists the watch in its
    // Bluetooth settings
    m_scan_rsp[0] = 17;
    m_scan_rsp[1] = BLE_GAP_AD_TYPE_SOLICITED_SERVICE_UUIDS_128BIT;
    memcpy(&m_scan_rsp[2], m_uuid128[SERVICE].uuid128, 16);
    ble_drv_scan_rsp_set(m_scan_rsp, sizeof(m_scan_rsp));
}

static uint32_t gattc_write(uint16_t handle, const uint8_t *data, uint16_t len) {
    ble_gattc_write_params_t params = {
        .write_op = BLE_GATT_OP_WRITE_REQ,
        .handle = handle,
        .len = len,
        .p_value = data,
    };
    return sd_ble_gattc_write(m_conn, &params);
}

// Write a request from Python, unless one is still out
static bool request(uint16_t handle, uint8_t *buf, const uint8_t *data, size_t len) {
    if (m_busy) {
        return false;
    }
    memcpy(buf, data, len);
    m_busy = gattc_write(handle, buf, len) == NRF_SUCCESS;
    return m_busy;
}

// Write a Control Point command; false if not subscribed or still busy
bool ble_ancs_write(const uint8_t *data, size_t len) {
    if (m_state != READY || len > sizeof(m_command)) {
        return false;
    }
    return request(m_handle[CONTROL_POINT], m_command, data, len);
}

// Send an AMS Remote Command: -1 without AMS, 0 if busy, 1 if sent
int ble_ams_command(uint8_t command) {
    if (m_state != READY || !m_handle[REMOTE_COMMAND]) {
        return -1;
    }
    return request(m_handle[REMOTE_COMMAND], m_remote, &command, 1);
}

// Ask for the whole value of an entity's attribute, which comes as 'L'
// and 'M' records: -1 without AMS, 0 if busy, 1 if asked
int ble_ams_fetch(uint8_t entity, uint8_t attribute) {
    if (m_state != READY || !m_handle[ENTITY_ATTRIBUTE]) {
        return -1;
    }
    uint8_t data[2] = { entity, attribute };
    return request(m_handle[ENTITY_ATTRIBUTE], m_attribute, data, 2);
}

static void ready(void) {
    uint8_t ams = m_handle[ENTITY_UPDATE] != 0;
    m_state = READY;
    m_busy = false;
    ble_pair_push('R', &ams, 1);
}

static void discover_service(uint8_t service) {
    ble_uuid_t uuid = {
        .uuid = m_uuid128[service].uuid128[12] | m_uuid128[service].uuid128[13] << 8,
        .type = m_uuid_type[service],
    };
    if (sd_ble_gattc_primary_services_discover(m_conn, 1, &uuid) != NRF_SUCCESS) {
        m_state = service == SERVICE ? IDLE : READY;
    }
}

// AMS next: what is playing, and buttons for it
static void discover_ams(void) {
    m_state = AMS_SERVICE;
    discover_service(AMS);
    if (m_state == READY) {
        ready();
    }
}

// Subscribe to Remote Command, then to Entity Update, at the CCCDs found
// (or, not found, straight after the value as in ANCS)
static void ams_subscribe(void) {
    for (int i = 0; i < 2; i++) {
        if (!m_ams_cccd[i]) {
            m_ams_cccd[i] = m_handle[i ? ENTITY_UPDATE : REMOTE_COMMAND] + 1;
        }
    }
    m_state = AMS_SUBSCRIBE_COMMANDS;
    if (gattc_write(m_ams_cccd[0], m_cccd, sizeof(m_cccd)) == NRF_SUCCESS) {
        return;
    }
    m_state = AMS_SUBSCRIBE;
    if (gattc_write(m_ams_cccd[1], m_cccd, sizeof(m_cccd)) == NRF_SUCCESS) {
        return;
    }
    ready();
}

static void ams_found(void) {
    if (!m_handle[REMOTE_COMMAND] || !m_handle[ENTITY_UPDATE] || !m_handle[ENTITY_ATTRIBUTE]) {
        if (!m_error) {
            m_error = 0x100 | (m_handle[REMOTE_COMMAND] ? 0 : 1) |
                      (m_handle[ENTITY_UPDATE] ? 0 : 2) | (m_handle[ENTITY_ATTRIBUTE] ? 0 : 4);
        }
        m_handle[ENTITY_UPDATE] = 0;
        m_handle[REMOTE_COMMAND] = 0;
        m_handle[ENTITY_ATTRIBUTE] = 0;
        ready();
        return;
    }
    m_trace |= TRACE_AMS_CHARS;
    // The descriptors, from the first value to the end of the service
    m_ams_cccd[0] = m_ams_cccd[1] = 0;
    uint16_t first = m_handle[REMOTE_COMMAND];
    for (int k = ENTITY_UPDATE; k <= ENTITY_ATTRIBUTE; k++) {
        if (m_handle[k] < first) {
            first = m_handle[k];
        }
    }
    m_range.start_handle = first + 1;
    m_state = AMS_DESCS;
    if (m_range.start_handle > m_range.end_handle ||
        sd_ble_gattc_descriptors_discover(m_conn, &m_range) != NRF_SUCCESS) {
        ams_subscribe();
    }
}

// The iPhone's Current Time Service, if it has one: read the time without
// searching for the service first
static void read_time(void) {
    static const ble_uuid_t uuid = { .uuid = 0x2A2B, .type = BLE_UUID_TYPE_BLE };
    static const ble_gattc_handle_range_t all = { .start_handle = 1, .end_handle = 0xFFFF };
    m_state = TIME;
    if (sd_ble_gattc_char_value_by_uuid_read(m_conn, &uuid, &all) != NRF_SUCCESS) {
        discover_ams();
    }
}

// Found ANCS, or still looking
bool ble_ancs_found(void) {
    return m_state != IDLE;
}

// Subscribe to Data Source first, as Apple asks; Notification Source
// follows when that write completes. ANCS puts each CCCD straight after
// its value.
static void subscribe(void) {
    m_state = SUBSCRIBE;
    (void)gattc_write(m_handle[DATA_SOURCE] + 1, m_cccd, sizeof(m_cccd));
}

static void chars_found(void) {
    if (!m_handle[NOTIFICATION_SOURCE] || !m_handle[CONTROL_POINT] || !m_handle[DATA_SOURCE]) {
        m_state = IDLE;
    } else if (m_encrypted) {
        subscribe();
    } else {
        // Ask the phone to pair or, if bonded, to encrypt
        m_state = WAIT_SECURITY;
        ble_pair_authenticate(m_conn);
    }
}

// Handle the events ANCS needs; true if nothing else should see it
bool ble_ancs_on_ble_evt(ble_evt_t *p_ble_evt) {
    // conn_handle comes first in the GAP, GATTC and GATTS events alike
    uint16_t conn = p_ble_evt->evt.gap_evt.conn_handle;
    ble_gattc_evt_t *gattc = &p_ble_evt->evt.gattc_evt;

    switch (p_ble_evt->header.evt_id) {
        case BLE_GAP_EVT_CONNECTED: {
            m_conn = conn;
            m_encrypted = false;
            memset(m_handle, 0, sizeof(m_handle));
            m_time = 0;
            m_busy = false;
            m_state = DISCOVER_SERVICE;
            discover_service(SERVICE);
            return false;
        }

        case BLE_GAP_EVT_DISCONNECTED:
            m_conn = BLE_CONN_HANDLE_INVALID;
            m_state = IDLE;
            return false;

        case BLE_GAP_EVT_CONN_SEC_UPDATE:
            m_encrypted = p_ble_evt->evt.gap_evt.params.conn_sec_update.conn_sec.sec_mode.lv >= 2;
            if (m_encrypted && m_state == WAIT_SECURITY) {
                subscribe();
            }
            return true;

        case BLE_GATTC_EVT_PRIM_SRVC_DISC_RSP: {
            if (m_state != DISCOVER_SERVICE && m_state != AMS_SERVICE) {
                return true;
            }
            bool ams = m_state == AMS_SERVICE;
            if (ams) {
                trace(TRACE_AMS, gattc->params.prim_srvc_disc_rsp.count > 0 ?
                      gattc->gatt_status : BLE_GATT_STATUS_ATTERR_ATTRIBUTE_NOT_FOUND);
            }
            if (gattc->gatt_status == BLE_GATT_STATUS_SUCCESS &&
                gattc->params.prim_srvc_disc_rsp.count > 0) {
                m_range = gattc->params.prim_srvc_disc_rsp.services[0].handle_range;
                if (!ams) {
                    // An iPhone: start a new trace. Other connections, such
                    // as wasptool reading it, leave the last one alone.
                    m_trace = 0;
                    m_error = 0;
                }
                m_state = ams ? AMS_CHARS : DISCOVER_CHARS;
                (void)sd_ble_gattc_characteristics_discover(conn, &m_range);
            } else if (ams) {
                ready();         // An iPhone without AMS
            } else {
                m_state = IDLE;  // No ANCS: not an iPhone
            }
            return true;
        }

        case BLE_GATTC_EVT_CHAR_DISC_RSP:
            if (m_state != DISCOVER_CHARS && m_state != AMS_CHARS) {
                return true;
            }
            if (gattc->gatt_status == BLE_GATT_STATUS_SUCCESS) {
                uint16_t count = gattc->params.char_disc_rsp.count;
                int first = m_state == AMS_CHARS ? REMOTE_COMMAND : NOTIFICATION_SOURCE;
                for (uint16_t i = 0; i < count; i++) {
                    ble_gattc_char_t *c = &gattc->params.char_disc_rsp.chars[i];
                    for (int k = first; k < first + 3; k++) {
                        if (c->uuid.type == m_uuid_type[k] &&
                            c->uuid.uuid == (m_uuid128[k].uuid128[12] | m_uuid128[k].uuid128[13] << 8)) {
                            m_handle[k] = c->handle_value;
                        }
                    }
                }
                // Carry on after the last one found, until the end
                if (count > 0 && gattc->params.char_disc_rsp.chars[count - 1].handle_value < m_range.end_handle) {
                    m_range.start_handle = gattc->params.char_disc_rsp.chars[count - 1].handle_value + 1;
                    (void)sd_ble_gattc_characteristics_discover(conn, &m_range);
                    return true;
                }
            }
            if (m_state == AMS_CHARS) {
                ams_found();
            } else {
                chars_found();
            }
            return true;

        case BLE_GATTC_EVT_DESC_DISC_RSP:
            if (m_state != AMS_DESCS) {
                return true;
            }
            if (gattc->gatt_status == BLE_GATT_STATUS_SUCCESS) {
                uint16_t count = gattc->params.desc_disc_rsp.count;
                for (uint16_t i = 0; i < count; i++) {
                    ble_gattc_desc_t *d = &gattc->params.desc_disc_rsp.descs[i];
                    if (d->uuid.type != BLE_UUID_TYPE_BLE || d->uuid.uuid != BLE_UUID_DESCRIPTOR_CLIENT_CHAR_CONFIG) {
                        continue;
                    }
                    // A CCCD belongs to the characteristic whose value
                    // comes last before it
                    int owner = -1;
                    for (int k = REMOTE_COMMAND; k <= ENTITY_ATTRIBUTE; k++) {
                        if (m_handle[k] < d->handle && (owner < 0 || m_handle[k] > m_handle[owner])) {
                            owner = k;
                        }
                    }
                    if (owner == REMOTE_COMMAND) {
                        m_ams_cccd[0] = d->handle;
                    } else if (owner == ENTITY_UPDATE) {
                        m_ams_cccd[1] = d->handle;
                    }
                }
                uint16_t last = count ? gattc->params.desc_disc_rsp.descs[count - 1].handle : m_range.end_handle;
                if (last < m_range.end_handle) {
                    m_range.start_handle = last + 1;
                    if (sd_ble_gattc_descriptors_discover(conn, &m_range) == NRF_SUCCESS) {
                        return true;
                    }
                }
            }
            if (m_ams_cccd[0] && m_ams_cccd[1]) {
                m_trace |= TRACE_AMS_DESCS;
            }
            ams_subscribe();
            return true;

        case BLE_GATTC_EVT_WRITE_RSP: {
            uint16_t handle = gattc->params.write_rsp.handle;
            if (m_state == SUBSCRIBE) {
                if (gattc->gatt_status == BLE_GATT_STATUS_ATTERR_INSUF_AUTHENTICATION ||
                    gattc->gatt_status == BLE_GATT_STATUS_ATTERR_INSUF_ENCRYPTION) {
                    m_state = WAIT_SECURITY;
                    ble_pair_authenticate(m_conn);
                } else if (handle == m_handle[DATA_SOURCE] + 1) {
                    (void)gattc_write(m_handle[NOTIFICATION_SOURCE] + 1, m_cccd, sizeof(m_cccd));
                } else if (handle == m_handle[NOTIFICATION_SOURCE] + 1) {
                    trace(TRACE_ANCS, gattc->gatt_status);
                    read_time();
                }
            } else if (m_state == TIME_SUBSCRIBE) {
                trace(TRACE_TIME_NOTIFY, gattc->gatt_status);
                discover_ams();
            } else if (m_state == AMS_SUBSCRIBE_COMMANDS) {
                trace(TRACE_AMS_COMMANDS, gattc->gatt_status);
                m_state = AMS_SUBSCRIBE;
                if (gattc_write(m_ams_cccd[1], m_cccd, sizeof(m_cccd)) != NRF_SUCCESS) {
                    ready();
                }
            } else if (m_state == AMS_SUBSCRIBE) {
                trace(TRACE_AMS_NOTIFY, gattc->gatt_status);
                m_state = AMS_PLAYER;
                if (gattc_write(m_handle[ENTITY_UPDATE], m_player, sizeof(m_player)) != NRF_SUCCESS) {
                    ready();
                }
            } else if (m_state == AMS_PLAYER) {
                trace(TRACE_AMS_PLAYER, gattc->gatt_status);
                m_state = AMS_TRACK;
                if (gattc_write(m_handle[ENTITY_UPDATE], m_track, sizeof(m_track)) != NRF_SUCCESS) {
                    ready();
                }
            } else if (m_state == AMS_TRACK) {
                trace(TRACE_AMS_TRACK, gattc->gatt_status);
                ready();
            } else if (handle == m_handle[ENTITY_ATTRIBUTE] && m_busy) {
                // Now read what was asked for, in parts
                m_offset = 0;
                if (gattc->gatt_status != BLE_GATT_STATUS_SUCCESS ||
                    sd_ble_gattc_read(conn, handle, 0) != NRF_SUCCESS) {
                    m_busy = false;
                    ble_pair_push('M', NULL, 0);
                }
            } else {
                m_busy = false;
                // Each request ends in a record, so Python sends the next
                ble_pair_push(handle == m_handle[CONTROL_POINT] ? 'W' : 'C',
                    (const uint8_t *)&gattc->gatt_status, 2);
            }
            return true;
        }

        case BLE_GATTC_EVT_READ_RSP: {
            ble_gattc_evt_read_rsp_t *rsp = &gattc->params.read_rsp;
            if (rsp->handle != m_handle[ENTITY_ATTRIBUTE] || !m_busy) {
                return true;
            }
            uint16_t len = gattc->gatt_status == BLE_GATT_STATUS_SUCCESS ? rsp->len : 0;
            uint16_t full = ble_drv_att_mtu_now - 1;
            if (m_offset && len >= sizeof(m_first) && memcmp(rsp->data, m_first, sizeof(m_first)) == 0) {
                len = 0;    // The first part again: that was all
            } else if (!m_offset && len >= sizeof(m_first)) {
                memcpy(m_first, rsp->data, sizeof(m_first));
            }
            // A full part (the ATT MTU less one) means there may be more,
            // up to 8 parts: the screen shows far less
            if (len == full && m_offset < 7 * len) {
                ble_pair_push('L', rsp->data, len);
                m_offset += len;
                if (sd_ble_gattc_read(conn, rsp->handle, m_offset) == NRF_SUCCESS) {
                    return true;
                }
                len = 0;
            }
            m_busy = false;
            ble_pair_push('M', rsp->data, len);
            return true;
        }

        case BLE_GATTC_EVT_CHAR_VAL_BY_UUID_READ_RSP: {
            if (m_state != TIME) {
                return true;
            }
            ble_gattc_handle_value_t iter = { 0 };
            if (gattc->gatt_status == BLE_GATT_STATUS_SUCCESS &&
                sd_ble_gattc_evt_char_val_by_uuid_read_rsp_iter(gattc, &iter) == NRF_SUCCESS &&
                gattc->params.char_val_by_uuid_read_rsp.value_len >= 10) {
                ble_pair_push('T', iter.p_value, 10);
                m_trace |= TRACE_TIME;
                m_time = iter.handle;
                m_state = TIME_SUBSCRIBE;
                if (gattc_write(m_time + 1, m_cccd, sizeof(m_cccd)) == NRF_SUCCESS) {
                    return true;
                }
            } else {
                m_error = gattc->gatt_status ? gattc->gatt_status : 0x200;
            }
            // No time from this phone: on to AMS all the same
            discover_ams();
            return true;
        }

        case BLE_GATTC_EVT_HVX: {
            uint16_t handle = gattc->params.hvx.handle;
            uint16_t len = gattc->params.hvx.len;
            if (len > 255) {
                len = 255;
            }
            if (handle == m_handle[NOTIFICATION_SOURCE]) {
                ble_pair_push('N', gattc->params.hvx.data, len);
            } else if (handle == m_handle[DATA_SOURCE]) {
                ble_pair_push('D', gattc->params.hvx.data, len);
            } else if (handle == m_time && m_time && len >= 10) {
                ble_pair_push('T', gattc->params.hvx.data, 10);
            } else if (handle == m_handle[REMOTE_COMMAND] && m_handle[REMOTE_COMMAND]) {
                ble_pair_push('S', gattc->params.hvx.data, len);
            } else if (handle == m_handle[ENTITY_UPDATE] && m_handle[ENTITY_UPDATE] && len >= 3) {
                ble_pair_push('U', gattc->params.hvx.data, len);
            }
            return true;
        }

        default:
            // No other GATT client is built in, so take its events too
            return p_ble_evt->header.evt_id >= BLE_GATTC_EVT_BASE &&
                   p_ble_evt->header.evt_id <= BLE_GATTC_EVT_LAST;
    }
}

#endif // MICROPY_PY_BLE_ANCS

#endif // BLUETOOTH_SD
