/*
 * This file is part of the MicroPython project, http://micropython.org/
 *
 * The MIT License (MIT)
 *
 * Copyright (c) 2026 Michiel W. Beijen
 *
 * Pairing, bonds and the event queue Python reads.
 *
 * Pairing shows a PIN on the watch, which the host types in, and bonds.
 * With MICROPY_PY_BLE_LESC it uses LE Secure Connections where the host
 * can, so that a recording of the pairing does not give away the key.
 *
 * Records are a tag, a length and that many bytes:
 *   'P' PIN to show (6 ASCII digits)
 *   'A' pairing done (status byte, 0 for success: then store the bonds;
 *       0xff if the link dropped or pairing was cancelled; then 1 if LE
 *       Secure Connections were used)
 * and those ble_ancs.c adds.
 */

#if BLUETOOTH_SD

#include <string.h>
#include "py/runtime.h"
#include "ble_pair.h"
#include "ble_ancs.h"

#if MICROPY_PY_BLE_PAIR

#include "ble_gap.h"
#include "nrf_nvic.h"
#include "nrf_soc.h"
#if MICROPY_PY_BLE_LESC
#include "uECC.h"
#endif

MP_REGISTER_ROOT_POINTER(mp_obj_t ble_pair_callback);
// The queue: a bytearray from Python, as RAM outside the heap is all used
MP_REGISTER_ROOT_POINTER(mp_obj_t ble_pair_queue);
// The bonds, as a bytearray Python loads and stores
MP_REGISTER_ROOT_POINTER(mp_obj_t ble_pair_bonds);
// Pairing state (pairing_t), on the heap too
MP_REGISTER_ROOT_POINTER(void *ble_pair_state);

static const ble_gap_sec_params_t m_sec_params = {
    .bond = 1,
    .mitm = 1,
    .io_caps = BLE_GAP_IO_CAPS_DISPLAY_ONLY,
    .min_key_size = 7,
    .max_key_size = 16,
    .kdist_own = { .enc = 1 },
    // The host's identity key finds its bond again under a new address
    .kdist_peer = { .id = 1 },
};

// A bonded host: the key it encrypts with (for LE Secure Connections,
// without EDIV and rand) and its identity key and address
typedef struct {
    ble_gap_enc_key_t key;
    ble_gap_id_key_t id;
} bond_t;
_Static_assert(sizeof(bond_t) == 52, "pairing.py stores bonds in 52-byte slots");

typedef struct {
    #if MICROPY_PY_BLE_LESC
    // micro-ecc reads these as words, so they come first, aligned
    uint8_t priv[32] __attribute__((aligned(4)));
    ble_gap_lesc_p256_pk_t own_pk __attribute__((aligned(4)));
    ble_gap_lesc_p256_pk_t peer_pk __attribute__((aligned(4)));
    ble_gap_lesc_dhkey_t dhkey __attribute__((aligned(4)));
    bool key_ready;
    #endif
    ble_gap_addr_t peer_addr;   // Whoever is connected
    bond_t new_bond;            // Filled in while pairing
    uint16_t conn;              // The link pairing runs on, or none
} pairing_t;

// Bonded hosts, oldest first; an empty slot is zero
static bond_t *m_bonds;
static uint8_t m_bonds_count;
static pairing_t *m_pairing;

static uint8_t *m_fifo;
static uint16_t m_fifo_size;
static volatile uint16_t m_fifo_len;
static volatile bool m_scheduled;

void ble_pair_init0(void) {
    MP_STATE_PORT(ble_pair_callback) = mp_const_none;
    MP_STATE_PORT(ble_pair_queue) = mp_const_none;
    MP_STATE_PORT(ble_pair_bonds) = mp_const_none;
    MP_STATE_PORT(ble_pair_state) = NULL;
    m_pairing = NULL;
    m_bonds = NULL;
    m_bonds_count = 0;
    m_fifo = NULL;
    m_fifo_size = 0;
    m_fifo_len = 0;
    m_scheduled = false;
}

#if MICROPY_PY_BLE_LESC
static int rng(uint8_t *dest, unsigned size) {
    while (size) {
        uint8_t n = 0;
        if (sd_rand_application_bytes_available_get(&n) != NRF_SUCCESS) {
            return 0;
        }
        if (n > size) {
            n = size;
        }
        if (n && sd_rand_application_vector_get(dest, n) == NRF_SUCCESS) {
            dest += n;
            size -= n;
        }
    }
    return 1;
}

// A fresh key pair for the next pairing; without one, pair the old way
static void make_key(void) {
    m_pairing->key_ready = uECC_make_key(m_pairing->own_pk.pk, m_pairing->priv, uECC_secp256r1());
}
#endif

// Called with the stack enabled, before advertising starts
void ble_pair_start(void) {
    if (m_pairing == NULL) {
        m_pairing = m_new0(pairing_t, 1);
        MP_STATE_PORT(ble_pair_state) = m_pairing;
        m_pairing->conn = BLE_CONN_HANDLE_INVALID;
    }
    #if MICROPY_PY_BLE_LESC
    uECC_set_rng(rng);
    make_key();
    #endif
}

// Queue a record for Python; called from the SoftDevice event handler
void ble_pair_push(uint8_t tag, const uint8_t *data, uint8_t len) {
    if (m_fifo_len + 2 + len > m_fifo_size) {
        return;
    }
    uint8_t *p = &m_fifo[m_fifo_len];
    p[0] = tag;
    p[1] = len;
    memcpy(&p[2], data, len);
    m_fifo_len += 2 + len;

    mp_obj_t callback = MP_STATE_PORT(ble_pair_callback);
    if (!m_scheduled && callback != mp_const_none) {
        m_scheduled = mp_sched_schedule(callback, mp_const_none);
    }
}

void ble_pair_callback_set(mp_obj_t callback, mp_obj_t queue, mp_obj_t bonds) {
    mp_buffer_info_t bufinfo, bondinfo;
    mp_get_buffer_raise(queue, &bufinfo, MP_BUFFER_WRITE);
    mp_get_buffer_raise(bonds, &bondinfo, MP_BUFFER_WRITE);
    uint8_t nested;
    sd_nvic_critical_region_enter(&nested);
    MP_STATE_PORT(ble_pair_callback) = callback;
    MP_STATE_PORT(ble_pair_queue) = queue;
    MP_STATE_PORT(ble_pair_bonds) = bonds;
    m_bonds = bondinfo.buf;
    m_bonds_count = bondinfo.len / sizeof(bond_t);
    m_fifo = bufinfo.buf;
    m_fifo_size = bufinfo.len;
    m_fifo_len = 0;
    sd_nvic_critical_region_exit(nested);
}

// Take what is queued; more may come in while the bytes are allocated
mp_obj_t ble_pair_read(void) {
    size_t n = m_fifo_len;
    vstr_t vstr;
    vstr_init_len(&vstr, n);
    uint8_t nested;
    sd_nvic_critical_region_enter(&nested);
    memcpy(vstr.buf, m_fifo, n);
    memmove(m_fifo, m_fifo + n, m_fifo_len - n);
    m_fifo_len -= n;
    m_scheduled = false;
    mp_obj_t callback = MP_STATE_PORT(ble_pair_callback);
    if (m_fifo_len && callback != mp_const_none) {
        m_scheduled = mp_sched_schedule(callback, mp_const_none);
    }
    sd_nvic_critical_region_exit(nested);
    return mp_obj_new_bytes_from_vstr(&vstr);
}

// Whether a resolvable private address comes from this identity key: its
// lower half is a hash of the upper half (Nordic's peer manager does the same)
static bool addr_resolves(const ble_gap_addr_t *addr, const ble_gap_irk_t *irk) {
    nrf_ecb_hal_data_t ecb;
    memset(&ecb, 0, sizeof(ecb));
    for (int i = 0; i < SOC_ECB_KEY_LENGTH; i++) {
        ecb.key[i] = irk->irk[SOC_ECB_KEY_LENGTH - 1 - i];
    }
    for (int i = 0; i < 3; i++) {
        ecb.cleartext[SOC_ECB_KEY_LENGTH - 1 - i] = addr->addr[3 + i];
    }
    if (sd_ecb_block_encrypt(&ecb) != NRF_SUCCESS) {
        return false;
    }
    for (int i = 0; i < 3; i++) {
        if (ecb.ciphertext[SOC_ECB_KEY_LENGTH - 1 - i] != addr->addr[i]) {
            return false;
        }
    }
    return true;
}

static bool is_zero(const uint8_t *p, size_t len) {
    while (len--) {
        if (*p++) {
            return false;
        }
    }
    return true;
}

// A bond from the old way of pairing is found by its EDIV and rand; one from
// LE Secure Connections has neither, so by the host's address. Newest first,
// as older firmware kept a bond for each time a host paired.
static ble_gap_enc_info_t *bond_find(const ble_gap_evt_sec_info_request_t *req) {
    const ble_gap_master_id_t *id = &req->master_id;
    const ble_gap_addr_t *addr = &req->peer_addr;
    for (int i = m_bonds_count - 1; i >= 0; i--) {
        bond_t *b = &m_bonds[i];
        if (!b->key.enc_info.ltk_len) {
            continue;
        }
        if (!b->key.enc_info.lesc) {
            if (b->key.master_id.ediv == id->ediv &&
                memcmp(b->key.master_id.rand, id->rand, sizeof(id->rand)) == 0) {
                return &b->key.enc_info;
            }
        } else if (id->ediv == 0 && is_zero(id->rand, sizeof(id->rand))) {
            if (addr->addr_type == BLE_GAP_ADDR_TYPE_RANDOM_PRIVATE_RESOLVABLE) {
                if (!is_zero(b->id.id_info.irk, sizeof(b->id.id_info.irk)) &&
                    addr_resolves(addr, &b->id.id_info)) {
                    return &b->key.enc_info;
                }
            } else if (addr->addr_type == b->id.id_addr_info.addr_type &&
                       memcmp(addr->addr, b->id.id_addr_info.addr, BLE_GAP_ADDR_LEN) == 0) {
                return &b->key.enc_info;
            }
        }
    }
    return NULL;
}

// Whether two bonds are of the same host: by its identity key, else by
// its identity address
static bool same_host(const bond_t *a, const bond_t *b) {
    if (!is_zero(a->id.id_info.irk, sizeof(a->id.id_info.irk))) {
        return memcmp(a->id.id_info.irk, b->id.id_info.irk, sizeof(a->id.id_info.irk)) == 0;
    }
    return a->id.id_addr_info.addr_type == b->id.id_addr_info.addr_type &&
           memcmp(a->id.id_addr_info.addr, b->id.id_addr_info.addr, BLE_GAP_ADDR_LEN) == 0;
}

// Keep a new bond in the first empty slot, else drop the oldest. A host
// that pairs again drops its old bonds first, so that it does not push out
// the other hosts.
static void bond_add(void) {
    if (m_bonds_count == 0) {
        return;
    }
    int n = 0;
    for (int j = 0; j < m_bonds_count; j++) {
        bond_t *b = &m_bonds[j];
        if (b->key.enc_info.ltk_len && !same_host(&m_pairing->new_bond, b)) {
            m_bonds[n++] = *b;
        }
    }
    for (int j = n; j < m_bonds_count; j++) {
        memset(&m_bonds[j], 0, sizeof(bond_t));
    }
    int i = 0;
    while (i < m_bonds_count && m_bonds[i].key.enc_info.ltk_len) {
        i++;
    }
    if (i == m_bonds_count) {
        i--;
        memmove(&m_bonds[0], &m_bonds[1], i * sizeof(bond_t));
    }
    m_bonds[i] = m_pairing->new_bond;
}

// Hang up on a host that is pairing; false if none is
bool ble_pair_cancel(void) {
    if (m_pairing == NULL || m_pairing->conn == BLE_CONN_HANDLE_INVALID) {
        return false;
    }
    (void)sd_ble_gap_disconnect(m_pairing->conn,
                                BLE_HCI_REMOTE_USER_TERMINATED_CONNECTION);
    return true;
}

static void sec_params(ble_gap_sec_params_t *params) {
    *params = m_sec_params;
    #if MICROPY_PY_BLE_LESC
    params->lesc = m_pairing && m_pairing->key_ready;
    #endif
}

// Ask the host to pair or, if bonded, to encrypt
void ble_pair_authenticate(uint16_t conn) {
    ble_gap_sec_params_t params;
    sec_params(&params);
    (void)sd_ble_gap_authenticate(conn, &params);
}

// Handle the pairing events; true if nothing else should see it
bool ble_pair_on_ble_evt(ble_evt_t *p_ble_evt) {
    uint16_t conn = p_ble_evt->evt.gap_evt.conn_handle;

    switch (p_ble_evt->header.evt_id) {
        case BLE_GAP_EVT_CONNECTED:
            if (m_pairing) {
                m_pairing->peer_addr = p_ble_evt->evt.gap_evt.params.connected.peer_addr;
            }
            return false;

        case BLE_GAP_EVT_DISCONNECTED:
            // The link dropped while pairing: the SoftDevice may not say
            // that pairing ended, so that the PIN would stay on the screen
            if (m_pairing && m_pairing->conn == conn) {
                m_pairing->conn = BLE_CONN_HANDLE_INVALID;
                uint8_t status[2] = { 0xff, 0 };
                ble_pair_push('A', status, sizeof(status));
            }
            return false;

        case BLE_GAP_EVT_SEC_PARAMS_REQUEST: {
            bool refuse = m_pairing == NULL;
            #if !MICROPY_HW_NUS_SECURE
            // Without a secured console, pair only with a phone that has
            // ANCS (or may have: iOS can ask before the search is done)
            refuse = refuse || !ble_ancs_found();
            #endif
            if (refuse) {
                (void)sd_ble_gap_sec_params_reply(conn,
                    BLE_GAP_SEC_STATUS_PAIRING_NOT_SUPP, NULL, NULL);
                return true;
            }
            // The SoftDevice fills these in as pairing goes on
            memset(&m_pairing->new_bond, 0, sizeof(m_pairing->new_bond));
            ble_gap_sec_keyset_t keyset = {
                .keys_own = { .p_enc_key = &m_pairing->new_bond.key },
                .keys_peer = { .p_id_key = &m_pairing->new_bond.id },
            };
            #if MICROPY_PY_BLE_LESC
            keyset.keys_own.p_pk = &m_pairing->own_pk;
            keyset.keys_peer.p_pk = &m_pairing->peer_pk;
            #endif
            ble_gap_sec_params_t params;
            sec_params(&params);
            if (sd_ble_gap_sec_params_reply(conn, BLE_GAP_SEC_STATUS_SUCCESS,
                    &params, &keyset) == NRF_SUCCESS) {
                m_pairing->conn = conn;
            }
            return true;
        }

        case BLE_GAP_EVT_SEC_INFO_REQUEST: {
            (void)sd_ble_gap_sec_info_reply(conn,
                bond_find(&p_ble_evt->evt.gap_evt.params.sec_info_request),
                NULL, NULL);
            return true;
        }

        #if MICROPY_PY_BLE_LESC
        case BLE_GAP_EVT_LESC_DHKEY_REQUEST: {
            if (m_pairing == NULL) {
                return true;
            }
            const uint8_t *peer_pk = p_ble_evt->evt.gap_evt.params.lesc_dhkey_request.p_pk_peer->pk;
            uint8_t *dhkey = m_pairing->dhkey.key;
            // A key off the curve could leak the private key (CVE-2018-5383):
            // answer with a random DHKey instead, which fails the pairing
            if (!uECC_valid_public_key(peer_pk, uECC_secp256r1()) ||
                !uECC_shared_secret(peer_pk, m_pairing->priv, dhkey, uECC_secp256r1())) {
                (void)rng(dhkey, sizeof(m_pairing->dhkey.key));
            }
            (void)sd_ble_gap_lesc_dhkey_reply(conn, &m_pairing->dhkey);
            return true;
        }
        #endif

        case BLE_GAP_EVT_PASSKEY_DISPLAY:
            ble_pair_push('P', p_ble_evt->evt.gap_evt.params.passkey_display.passkey, BLE_GAP_PASSKEY_LEN);
            return true;

        case BLE_GAP_EVT_AUTH_STATUS: {
            ble_gap_evt_auth_status_t *auth = &p_ble_evt->evt.gap_evt.params.auth_status;
            if (auth->auth_status == BLE_GAP_SEC_STATUS_SUCCESS && auth->bonded && m_pairing) {
                bond_t *b = &m_pairing->new_bond;
                if (!auth->kdist_peer.id) {
                    // No identity key: know the host by the address it used
                    memset(&b->id, 0, sizeof(b->id));
                    b->id.id_addr_info = m_pairing->peer_addr;
                }
                bond_add();
            }
            if (m_pairing) {
                m_pairing->conn = BLE_CONN_HANDLE_INVALID;
            }
            uint8_t status[2] = { auth->auth_status, auth->lesc };
            ble_pair_push('A', status, sizeof(status));
            #if MICROPY_PY_BLE_LESC
            // Never use a key pair for two pairings
            if (m_pairing) {
                make_key();
            }
            #endif
            return true;
        }

        default:
            return false;
    }
}

#endif // MICROPY_PY_BLE_PAIR

#endif // BLUETOOTH_SD
