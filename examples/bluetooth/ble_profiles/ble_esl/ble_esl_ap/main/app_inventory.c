/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "app_inventory.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "esl_nvs.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "ble_esl_ap.h"
#include "sdkconfig.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"

#ifndef CONFIG_BT_NIMBLE_NVS_PERSIST
#error "ESL AP reboot recovery requires CONFIG_BT_NIMBLE_NVS_PERSIST"
#endif
#ifndef CONFIG_BLE_CONN_MGR_SM_REJECT_STORE_OVERFLOW
#error "ESL AP requires CONFIG_BLE_CONN_MGR_SM_REJECT_STORE_OVERFLOW to protect existing bonds"
#endif

#if CONFIG_BT_NIMBLE_MAX_BONDS < ESL_PRODUCT_MAX_TAGS
#error "CONFIG_BT_NIMBLE_MAX_BONDS must cover every persistent ESL inventory slot"
#endif
#if CONFIG_BLE_ESL_PROFILE_AP_MAX_TAGS < ESL_PRODUCT_MAX_TAGS
#error "CONFIG_BLE_ESL_PROFILE_AP_MAX_TAGS must cover every persistent ESL inventory slot"
#endif

static const char *TAG = "app_inventory";

static esl_product_inventory_t s_inventory;
static esl_product_tag_record_t s_selected_view;
static esl_product_tag_record_t s_find_view;

static esl_ap_orphan_bond_t s_orphan_bonds[ESL_AP_MAX_ORPHAN_BONDS];
static uint8_t s_orphan_count;

#define INVENTORY_CONN_INVALID  ((uint16_t)0xFFFF)

static bool addr_is_zero(const uint8_t addr[ESL_PRODUCT_ADDR_LEN])
{
    static const uint8_t zero[ESL_PRODUCT_ADDR_LEN] = { 0 };

    return memcmp(addr, zero, ESL_PRODUCT_ADDR_LEN) == 0;
}

static bool keys_are_zero(const uint8_t *key, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (key[i] != 0) {
            return false;
        }
    }
    return true;
}

static bool addr_equal(const uint8_t a[ESL_PRODUCT_ADDR_LEN], const uint8_t b[ESL_PRODUCT_ADDR_LEN])
{
    return memcmp(a, b, ESL_PRODUCT_ADDR_LEN) == 0;
}

static void refresh_count(void)
{
    uint8_t count = 0;
    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
        if (s_inventory.blob.tags[i].valid == 1) {
            count++;
        }
    }
    s_inventory.blob.header.count = count;
    s_inventory.count = count;
}

static void clear_runtime_all(void)
{
    memset(s_inventory.runtime, 0, sizeof(s_inventory.runtime));
    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
        s_inventory.runtime[i].conn_handle = INVENTORY_CONN_INVALID;
        s_inventory.runtime[i].esl_runtime_state = BLE_ESL_STATE_UNASSOCIATED;
        s_inventory.runtime[i].product_state = ESL_PRODUCT_STATE_INVALID;
        s_inventory.runtime[i].failure_reason = ESL_AP_FAIL_NONE;
    }
}

static esl_product_tag_record_t *make_view(uint8_t slot, esl_product_tag_record_t *storage)
{
    if (slot >= ESL_PRODUCT_MAX_TAGS || storage == NULL) {
        return NULL;
    }
    storage->wire = &s_inventory.blob.tags[slot];
    storage->rt = &s_inventory.runtime[slot];
    storage->slot = slot;
    return storage;
}

static int find_slot_by_addr(const uint8_t addr[6])
{
    if (addr == NULL) {
        return -1;
    }
    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
        esl_product_tag_wire_t *w = &s_inventory.blob.tags[i];
        if (w->valid == 1 && addr_equal(w->addr, addr)) {
            return (int)i;
        }
    }
    return -1;
}

static int find_slot_by_esl(uint8_t esl_id, uint8_t group_id)
{
    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
        esl_product_tag_wire_t *w = &s_inventory.blob.tags[i];
        if (w->valid == 1 && w->esl_id == esl_id && w->group_id == group_id) {
            return (int)i;
        }
    }
    return -1;
}

static int find_slot_by_esl_addr(uint16_t esl_addr)
{
    uint8_t esl_id = (uint8_t)(esl_addr & 0xFF);
    uint8_t group_id = (uint8_t)((esl_addr >> 8) & 0x7F);
    return find_slot_by_esl(esl_id, group_id);
}

static int find_free_slot(void)
{
    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
        if (s_inventory.blob.tags[i].valid == 0) {
            return (int)i;
        }
    }
    return -1;
}

static uint32_t next_record_generation(uint8_t slot)
{
    uint32_t prev = esl_product_rd_le32(s_inventory.blob.tags[slot].record_generation_le);
    uint32_t next = prev + 1;
    if (next == 0) {
        next = 1;
    }
    return next;
}

static void format_addr_diag(const uint8_t addr[ESL_PRODUCT_ADDR_LEN], char *out, size_t out_len)
{
    snprintf(out, out_len, "%02x:%02x:%02x:%02x:%02x:%02x",
             addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);
}

/* NimBLE restores IRKs from PEER_SEC. The OUR_SEC-based bonded peer list
 * used for reconciliation cannot tell whether a peer distributed an IRK. */
typedef struct {
    unsigned total;
    unsigned inventory;
    unsigned inventory_with_irk;
    unsigned orphan_with_irk;
} peer_sec_counts_t;

static int log_peer_sec(int obj_type, union ble_store_value *value, void *cookie)
{
    (void)obj_type;
    peer_sec_counts_t *counts = cookie;
    const struct ble_store_value_sec *sec = &value->sec;
    int slot = find_slot_by_addr(sec->peer_addr.val);
    if (slot >= 0 && s_inventory.blob.tags[slot].addr_type != sec->peer_addr.type) {
        slot = -1;
    }
    char addr[18];
    format_addr_diag(sec->peer_addr.val, addr, sizeof(addr));
    ESP_LOGI(TAG, "Bond[%u] addr=%s type=%u in_inventory=%d slot=%d ltk_present=%d irk_present=%d sc=%d",
             counts->total, addr, sec->peer_addr.type, slot >= 0, slot,
             sec->ltk_present, sec->irk_present, sec->sc);
    counts->total++;
    if (slot >= 0) {
        counts->inventory++;
        counts->inventory_with_irk += sec->irk_present;
    } else {
        counts->orphan_with_irk += sec->irk_present;
    }
    return 0;
}

static void log_restored_bonds(void)
{
    peer_sec_counts_t counts = {0};
    int rc = ble_store_iterate(BLE_STORE_OBJ_TYPE_PEER_SEC, log_peer_sec, &counts);
    if (rc != 0) {
        ESP_LOGW(TAG, "Bond diagnostics incomplete: PEER_SEC rc=%d read=%u", rc, counts.total);
        return;
    }
    ESP_LOGI(TAG, "Bond summary: total=%u inventory=%u orphan=%u with_irk=%u "
             "inventory_with_irk=%u orphan_with_irk=%u",
             counts.total, counts.inventory, counts.total - counts.inventory,
             counts.inventory_with_irk + counts.orphan_with_irk,
             counts.inventory_with_irk, counts.orphan_with_irk);
}

/* Compare one peer before the ACL and after GATT configuration. No writes
 * or retries here: a missing record must not alter provisioning behavior. */
static void log_provision_bond(const char *stage, const esl_product_tag_wire_t *wire)
{
    char addr[18];
    format_addr_diag(wire->addr, addr, sizeof(addr));
    unsigned slot = wire - s_inventory.blob.tags;
    if (!app_inventory_addr_type_valid(wire->addr_type)) {
        ESP_LOGW(TAG, "Bond %s addr=%s type=%u slot=%u unsupported identity type",
                 stage, addr, wire->addr_type, slot);
        return;
    }
    struct ble_store_key_sec key = { .peer_addr.type = wire->addr_type };
    memcpy(key.peer_addr.val, wire->addr, sizeof(key.peer_addr.val));
    struct ble_store_value_sec sec;
    int rc = ble_store_read_peer_sec(&key, &sec);
    if (rc == BLE_HS_ENOENT) {
        ESP_LOGI(TAG, "Bond %s addr=%s type=%u slot=%u peer_sec=absent", stage, addr, wire->addr_type, slot);
    } else if (rc != 0) {
        ESP_LOGW(TAG, "Bond %s addr=%s type=%u slot=%u PEER_SEC rc=%d", stage, addr, wire->addr_type, slot, rc);
    } else {
        ESP_LOGI(TAG, "Bond %s addr=%s type=%u slot=%u ltk_present=%d irk_present=%d sc=%d",
                 stage, addr, wire->addr_type, slot, sec.ltk_present, sec.irk_present, sec.sc);
    }
}

static const char *phase_str(uint8_t phase)
{
    switch (phase) {
    case ESL_PRODUCT_PHASE_PREPARED: return "prepared";
    case ESL_PRODUCT_PHASE_BONDED: return "bonded";
    case ESL_PRODUCT_PHASE_CONFIGURED: return "configured";
    case ESL_PRODUCT_PHASE_ACTIVE: return "active";
    default: return "invalid";
    }
}

static const char *product_state_str(esl_product_state_t st)
{
    switch (st) {
    case ESL_PRODUCT_STATE_RECOVERING: return "recovering";
    case ESL_PRODUCT_STATE_ONLINE: return "online";
    case ESL_PRODUCT_STATE_RETRY_WAIT: return "retry_wait";
    case ESL_PRODUCT_STATE_OFFLINE: return "offline";
    case ESL_PRODUCT_STATE_QUARANTINED: return "quarantined";
    default: return "invalid";
    }
}

static const char *esl_rt_str(ble_esl_state_t state)
{
    switch (state) {
    case BLE_ESL_STATE_UNASSOCIATED: return "unassociated";
    case BLE_ESL_STATE_CONFIGURING: return "configuring";
    case BLE_ESL_STATE_SYNCHRONIZED: return "synchronized";
    case BLE_ESL_STATE_UPDATING: return "updating";
    case BLE_ESL_STATE_UNSYNCHRONIZED: return "unsynchronized";
    default: return "unknown";
    }
}

bool app_inventory_tag_view(uint8_t slot, esl_product_tag_record_t *out)
{
    if (out == NULL || slot >= ESL_PRODUCT_MAX_TAGS) {
        return false;
    }
    make_view(slot, out);
    return s_inventory.blob.tags[slot].valid == 1;
}

bool app_inventory_runtime_generation_valid(uint8_t slot)
{
    if (slot >= ESL_PRODUCT_MAX_TAGS) {
        return false;
    }
    esl_product_tag_wire_t *w = &s_inventory.blob.tags[slot];
    if (w->valid != 1) {
        return false;
    }
    return s_inventory.runtime[slot].bound_record_generation ==
           esl_product_rd_le32(w->record_generation_le);
}

static void inventory_release_conn(uint16_t conn_handle)
{
    if (conn_handle == INVENTORY_CONN_INVALID) {
        return;
    }

    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
        if (s_inventory.blob.tags[i].valid == 1 &&
                s_inventory.runtime[i].conn_handle == conn_handle) {
            s_inventory.runtime[i].conn_handle = INVENTORY_CONN_INVALID;
        }
    }
}

void app_inventory_dump(const char *reason)
{
    const char *tag = reason != NULL ? reason : "?";

    refresh_count();
    ESP_LOGI(TAG, "INV [%s]: count=%u sel=%u blob_gen=%lu",
             tag, s_inventory.count, s_inventory.selected_index,
             (unsigned long)esl_product_rd_le32(s_inventory.blob.header.generation_le));

    if (s_inventory.count == 0) {
        ESP_LOGI(TAG, "INV [%s]: (count=0, no entries)", tag);
    }

    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
        esl_product_tag_wire_t *w = &s_inventory.blob.tags[i];
        if (w->valid != 1) {
            continue;
        }
        esl_ap_tag_runtime_t *rt = &s_inventory.runtime[i];
        char addr[18];
        format_addr_diag(w->addr, addr, sizeof(addr));
        uint16_t esl_addr = esl_product_wire_esl_addr(w);
        ESP_LOGD(TAG, "INV [%s]: [%u] esl_id=%u group=%u esl_addr=0x%04x phase=%s "
                 "desired=%u q=%u gen=%lu product=%s esl_rt=%s addr=%s",
                 tag, i, w->esl_id, w->group_id, esl_addr, phase_str(w->provision_phase),
                 w->desired_state, w->quarantine_reason,
                 (unsigned long)esl_product_rd_le32(w->record_generation_le),
                 product_state_str(rt->product_state),
                 esl_rt_str(rt->esl_runtime_state), addr);
    }
}

esp_err_t app_inventory_init(void)
{
    memset(&s_inventory, 0, sizeof(s_inventory));
    clear_runtime_all();
    s_orphan_count = 0;
    esl_nvs_blob_prepare_header(&s_inventory.blob, 0);
    refresh_count();
    return ESP_OK;
}

esp_err_t app_inventory_load(void)
{
    esp_err_t ret = esl_nvs_load_inventory(&s_inventory.blob);
    clear_runtime_all();
    s_orphan_count = 0;

    if (ret == ESP_OK) {
        /* Older v2 records claimed every feature on connect and marked slot
         * zero known on sync without recording an actual transfer length. */
        for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; ++i) {
            esl_product_tag_wire_t *w = &s_inventory.blob.tags[i];
            if (!w->valid) {
                continue;
            }
            if (!esl_product_known_capabilities(w)) {
                w->capability_flags = 0;
            }
            if (!w->image_length_le) {
                w->image_known = 0;
            }
        }
        refresh_count();
        ESP_LOGI(TAG, "Loaded inventory count=%u", s_inventory.count);
        app_inventory_dump("after_load");
        return ESP_OK;
    }

    if (ret == ESP_ERR_INVALID_CRC || ret == ESP_ERR_INVALID_STATE ||
            ret == ESP_ERR_INVALID_SIZE) {
        ESP_LOGE(TAG, "Inventory unreadable: %s (NVS preserved)", esp_err_to_name(ret));
        return ret;
    }

    ESP_LOGW(TAG, "Failed to load inventory: %s", esp_err_to_name(ret));
    return ret;
}

esp_err_t app_inventory_save(void)
{
    refresh_count();
    return esl_nvs_save_inventory(&s_inventory.blob);
}

esl_product_inventory_t *app_inventory_get(void)
{
    return &s_inventory;
}

esl_inventory_blob_t *app_inventory_get_blob(void)
{
    return &s_inventory.blob;
}

esl_ap_tag_runtime_t *app_inventory_get_runtime(uint8_t slot)
{
    if (slot >= ESL_PRODUCT_MAX_TAGS) {
        return NULL;
    }
    return &s_inventory.runtime[slot];
}

esl_product_tag_wire_t *app_inventory_selected_wire(void)
{
    refresh_count();
    if (s_inventory.count == 0) {
        return NULL;
    }
    if (s_inventory.selected_index >= ESL_PRODUCT_MAX_TAGS ||
            s_inventory.blob.tags[s_inventory.selected_index].valid != 1) {
        for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
            if (s_inventory.blob.tags[i].valid == 1) {
                s_inventory.selected_index = i;
                break;
            }
        }
    }
    if (s_inventory.blob.tags[s_inventory.selected_index].valid != 1) {
        return NULL;
    }
    return &s_inventory.blob.tags[s_inventory.selected_index];
}

esl_product_tag_record_t *app_inventory_selected_tag(void)
{
    esl_product_tag_wire_t *w = app_inventory_selected_wire();
    if (w == NULL) {
        return NULL;
    }
    return make_view(s_inventory.selected_index, &s_selected_view);
}

static bool provision_phase_incomplete(uint8_t phase)
{
    return phase == ESL_PRODUCT_PHASE_PREPARED ||
           phase == ESL_PRODUCT_PHASE_BONDED ||
           phase == ESL_PRODUCT_PHASE_CONFIGURED;
}

static bool has_unique_response_material(const esl_product_tag_wire_t *w)
{
    if (keys_are_zero(w->resp_key, sizeof(w->resp_key)) || keys_are_zero(w->resp_iv, sizeof(w->resp_iv))) {
        return false;
    }
    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
        const esl_product_tag_wire_t *other = &s_inventory.blob.tags[i];
        if (other != w && other->valid && memcmp(other->resp_key, w->resp_key, sizeof(w->resp_key)) == 0) {
            return false;
        }
    }
    return true;
}

/* Persist before the first GATT write. A retry must send the same material,
 * including after a reboot. Older incomplete records may have no keys yet. */
static esp_err_t save_prepared_tag(esl_product_tag_wire_t *w)
{
    log_provision_bond("before", w);
    if (!has_unique_response_material(w)) {
        esp_fill_random(w->resp_key, sizeof(w->resp_key));
        esp_fill_random(w->resp_iv, sizeof(w->resp_iv));
        if (!has_unique_response_material(w)) {
            ESP_LOGE(TAG, "Failed to generate unique ESL response key material");
            return ESP_FAIL;
        }
    }
    return app_inventory_save();
}

/* Enumerate the complete store, not just the bounded orphan diagnostics.
 * A temporary allocation keeps the main and gateway stacks independent of capacity. */
static esp_err_t read_bonds(ble_addr_t **peers, int *count)
{
    *peers = calloc(CONFIG_BT_NIMBLE_MAX_BONDS, sizeof(**peers));
    if (!*peers) {
        return ESP_ERR_NO_MEM;
    }
    int rc = ble_store_util_bonded_peers(*peers, count, CONFIG_BT_NIMBLE_MAX_BONDS);
    if (rc != 0) {
        ESP_LOGE(TAG, "Cannot enumerate bonds rc=%d", rc);
        free(*peers);
        *peers = NULL;
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t query_peer(const uint8_t addr[6], uint8_t addr_type, bool *bonded, int *count)
{
    ble_addr_t *peers;
    esp_err_t ret = read_bonds(&peers, count);
    if (ret != ESP_OK) {
        return ret;
    }
    *bonded = false;
    for (int i = 0; i < *count; ++i) {
        if (peers[i].type == addr_type && addr_equal(peers[i].val, addr)) {
            *bonded = true;
            break;
        }
    }
    free(peers);
    return ESP_OK;
}

esp_err_t app_inventory_prepare_provision(const uint8_t addr[6], uint8_t addr_type,
                                          uint8_t esl_id, uint8_t group_id)
{
    if (addr == NULL || addr_is_zero(addr) || !app_inventory_addr_type_valid(addr_type) ||
            esl_id == BLE_ESL_BROADCAST_ADDRESS || group_id >= CONFIG_ESL_AP_PAWR_NUM_SUBEVENTS) {
        return ESP_ERR_INVALID_ARG;
    }

    int slot = find_slot_by_addr(addr);
    bool bonded;
    int count;
    esp_err_t ret = query_peer(addr, addr_type, &bonded, &count);
    if (ret != ESP_OK) {
        return ret;
    }
    if (!bonded && count >= CONFIG_BT_NIMBLE_MAX_BONDS) {
        ESP_LOGW(TAG, "Bond store full; release a peer before provisioning");
        return ESP_ERR_NO_MEM;
    }
    if (slot >= 0) {
        esl_product_tag_wire_t *w = &s_inventory.blob.tags[slot];
        if (w->reprovision_pending || !provision_phase_incomplete(w->provision_phase)) {
            return ESP_ERR_INVALID_STATE;
        }
        if (w->esl_id != esl_id || w->group_id != group_id) {
            return ESP_ERR_INVALID_ARG;
        }

        w->addr_type = addr_type;
        w->quarantine_reason = ESL_PRODUCT_QUARANTINE_NONE;
        w->last_failure_reason = ESL_AP_FAIL_NONE;
        ESP_LOGI(TAG, "Resume provision slot=%d esl_id=%u group=%u phase=%s",
                 slot, esl_id, group_id, phase_str(w->provision_phase));
        return save_prepared_tag(w);
    }

    if (find_slot_by_esl(esl_id, group_id) >= 0) {
        return ESP_ERR_INVALID_ARG;
    }

    slot = find_free_slot();
    if (slot < 0) {
        return ESP_ERR_NO_MEM;
    }

    esl_product_tag_wire_t *w = &s_inventory.blob.tags[slot];
    esl_ap_tag_runtime_t *rt = &s_inventory.runtime[slot];
    uint32_t gen = next_record_generation((uint8_t)slot);

    memset(w, 0, sizeof(*w));
    memset(rt, 0, sizeof(*rt));
    memcpy(w->addr, addr, ESL_PRODUCT_ADDR_LEN);
    w->addr_type = addr_type;
    w->esl_id = esl_id;
    w->group_id = group_id;
    w->valid = 1;
    w->provision_phase = ESL_PRODUCT_PHASE_PREPARED;
    w->desired_state = ESL_PRODUCT_DESIRED_ACTIVE;
    w->quarantine_reason = ESL_PRODUCT_QUARANTINE_NONE;
    w->record_generation_le = esl_product_wr_le32(gen);
    w->last_failure_reason = ESL_AP_FAIL_NONE;

    rt->conn_handle = INVENTORY_CONN_INVALID;
    rt->esl_runtime_state = BLE_ESL_STATE_CONFIGURING;
    rt->product_state = ESL_PRODUCT_STATE_RECOVERING;
    rt->bound_record_generation = gen;
    rt->failure_reason = ESL_AP_FAIL_NONE;

    refresh_count();
    ESP_LOGI(TAG, "Prepared provision slot=%d esl_id=%u group=%u", slot, esl_id, group_id);
    return save_prepared_tag(w);
}

esp_err_t app_inventory_prepare_reprovision(const uint8_t addr[6], uint8_t addr_type,
                                            uint8_t esl_id, uint8_t group_id)
{
    if (!addr || addr_is_zero(addr) || !app_inventory_addr_type_valid(addr_type) ||
            esl_id == BLE_ESL_BROADCAST_ADDRESS || group_id >= CONFIG_ESL_AP_PAWR_NUM_SUBEVENTS) {
        return ESP_ERR_INVALID_ARG;
    }
    int slot = find_slot_by_addr(addr);
    if (slot < 0) {
        return ESP_ERR_NOT_FOUND;
    }
    esl_product_tag_wire_t *w = &s_inventory.blob.tags[slot];
    esl_ap_tag_runtime_t *rt = &s_inventory.runtime[slot];
    if (w->addr_type != addr_type || w->esl_id != esl_id || w->group_id != group_id) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!app_inventory_runtime_generation_valid(slot) || w->desired_state != ESL_PRODUCT_DESIRED_ACTIVE ||
            rt->conn_handle != INVENTORY_CONN_INVALID) {
        return ESP_ERR_NOT_ALLOWED;
    }
    if (w->reprovision_pending) {
        /* The peer may already have the new bond and keys. Never rotate on retry. */
        return provision_phase_incomplete(w->provision_phase) && has_unique_response_material(w) ?
               ESP_OK : ESP_ERR_NOT_ALLOWED;
    }
    if (w->provision_phase != ESL_PRODUCT_PHASE_ACTIVE ||
            rt->product_state != ESL_PRODUCT_STATE_QUARANTINED ||
            w->quarantine_reason != ESL_PRODUCT_QUARANTINE_TAG_UNASSOCIATED) {
        return ESP_ERR_NOT_ALLOWED;
    }

    bool bonded;
    int count;
    esp_err_t ret = query_peer(w->addr, w->addr_type, &bonded, &count);
    if (ret != ESP_OK || (!bonded && count >= CONFIG_BT_NIMBLE_MAX_BONDS)) {
        return ret != ESP_OK ? ret : ESP_ERR_NO_MEM;
    }

    esl_product_tag_wire_t next = {
        .valid = 1, .addr_type = w->addr_type, .esl_id = w->esl_id, .group_id = w->group_id,
        .desired_state = ESL_PRODUCT_DESIRED_ACTIVE, .provision_phase = ESL_PRODUCT_PHASE_PREPARED,
        .quarantine_reason = ESL_PRODUCT_QUARANTINE_NONE, .last_failure_reason = ESL_AP_FAIL_NONE,
        .record_generation_le = esl_product_wr_le32(next_record_generation(slot)),
        .reprovision_pending = 1,
    };
    memcpy(next.addr, w->addr, sizeof(next.addr));
    esp_fill_random(next.resp_key, sizeof(next.resp_key));
    esp_fill_random(next.resp_iv, sizeof(next.resp_iv));
    if (!has_unique_response_material(&next)) {
        return ESP_FAIL;
    }

    /* Leave the old quarantined record in place until both releases succeed.
     * Missing Profile slots and already deleted bonds are normal after reboot. */
    ret = ble_esl_ap_forget_tag(esl_id, group_id);
    if (ret != ESP_OK && ret != ESP_ERR_NOT_FOUND) {
        return ret;
    }
    ble_addr_t peer = { .type = w->addr_type };
    memcpy(peer.val, w->addr, sizeof(peer.val));
    int rc = ble_store_util_delete_peer(&peer);
    if (rc != 0) {
        ESP_LOGE(TAG, "Reprovision: bond delete failed rc=%d", rc);
        return ESP_FAIL;
    }

    esl_product_tag_wire_t previous = *w;
    *w = next;
    ret = app_inventory_save();
    if (ret != ESP_OK) {
        *w = previous;
        return ret;
    }
    *rt = (esl_ap_tag_runtime_t) {
        .conn_handle = INVENTORY_CONN_INVALID, .esl_runtime_state = BLE_ESL_STATE_CONFIGURING,
        .product_state = ESL_PRODUCT_STATE_RECOVERING, .failure_reason = ESL_AP_FAIL_NONE,
        .bound_record_generation = esl_product_rd_le32(w->record_generation_le),
    };
    ESP_LOGI(TAG, "Reprovision prepared slot=%d esl_id=%u group=%u", slot, esl_id, group_id);
    return ESP_OK;
}

esp_err_t app_inventory_upsert_from_connection(uint16_t conn_handle, const uint8_t addr[6], uint8_t addr_type)
{
    if (!app_inventory_addr_type_valid(addr_type)) {
        return ESP_ERR_INVALID_ARG;
    }
    inventory_release_conn(conn_handle);

    int slot = find_slot_by_addr(addr);
    if (slot >= 0) {
        esl_product_tag_wire_t *w = &s_inventory.blob.tags[slot];
        esl_ap_tag_runtime_t *rt = &s_inventory.runtime[slot];
        w->addr_type = addr_type;
        rt->conn_handle = conn_handle;
        return ESP_OK; /* conn_handle is RAM-only; no NVS write */
    }

    ESP_LOGW(TAG, "upsert: peer has no prepared inventory transaction");
    return ESP_ERR_NOT_FOUND;
}

esp_err_t app_inventory_update_capabilities(const ble_esl_ap_esl_info_t *info)
{
    if (!info || info->conn_handle == INVENTORY_CONN_INVALID) {
        return ESP_ERR_INVALID_ARG;
    }
    int slot = find_slot_by_addr(info->addr);
    if (slot < 0 || s_inventory.runtime[slot].conn_handle != info->conn_handle) {
        return ESP_ERR_INVALID_STATE;
    }

    esl_product_tag_wire_t *w = &s_inventory.blob.tags[slot];
    uint8_t known = info->known & ESL_PRODUCT_CAP_ALL;
    uint8_t flags = (w->capability_flags & ~known) | (info->supported & known) |
                    (known << ESL_PRODUCT_CAP_KNOWN_SHIFT);
    uint8_t displays = w->num_displays;
    uint8_t max_index = w->max_image_index;
    if (known & ESL_PRODUCT_CAP_DISPLAY) {
        displays = (flags & ESL_PRODUCT_CAP_DISPLAY) ? info->num_displays : 0;
    }
    if (known & ESL_PRODUCT_CAP_IMAGE) {
        max_index = (flags & ESL_PRODUCT_CAP_IMAGE) ? info->max_image_index : 0;
    }
    if (flags == w->capability_flags && displays == w->num_displays && max_index == w->max_image_index) {
        return ESP_OK;
    }
    w->capability_flags = flags;
    w->num_displays = displays;
    w->max_image_index = max_index;
    /* Provisioning commits these fields with the CONFIGURED transaction. */
    return w->provision_phase == ESL_PRODUCT_PHASE_ACTIVE ? app_inventory_save() : ESP_OK;
}

esp_err_t app_inventory_release_conn(uint16_t conn_handle)
{
    inventory_release_conn(conn_handle);
    return ESP_OK;
}

esl_product_tag_wire_t *app_inventory_find_wire_for_conn(uint16_t conn_handle, const uint8_t addr[6])
{
    if (addr != NULL && !addr_is_zero(addr)) {
        int slot = find_slot_by_addr(addr);
        if (slot >= 0) {
            return &s_inventory.blob.tags[slot];
        }
    }

    esl_product_tag_wire_t *match = NULL;
    uint8_t matches = 0;
    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
        if (s_inventory.blob.tags[i].valid == 1 &&
                s_inventory.runtime[i].conn_handle == conn_handle) {
            match = &s_inventory.blob.tags[i];
            matches++;
        }
    }
    return matches == 1 ? match : NULL;
}

esl_product_tag_record_t *app_inventory_find_for_conn(uint16_t conn_handle, const uint8_t addr[6])
{
    esl_product_tag_wire_t *w = app_inventory_find_wire_for_conn(conn_handle, addr);
    if (w == NULL) {
        return NULL;
    }
    uint8_t slot = (uint8_t)(w - s_inventory.blob.tags);
    return make_view(slot, &s_find_view);
}

const esl_product_tag_wire_t *app_inventory_provision_target(uint16_t conn_handle, const uint8_t addr[6])
{
    int slot = find_slot_by_addr(addr);
    if (slot < 0 || conn_handle == INVENTORY_CONN_INVALID ||
            s_inventory.runtime[slot].conn_handle != conn_handle ||
            !provision_phase_incomplete(s_inventory.blob.tags[slot].provision_phase) ||
            !has_unique_response_material(&s_inventory.blob.tags[slot])) {
        return NULL;
    }
    return &s_inventory.blob.tags[slot];
}

esp_err_t app_inventory_set_configured(uint16_t conn_handle, const uint8_t addr[6],
                                       const uint8_t ap_sync_key[16], const uint8_t ap_sync_iv[8])
{
    const esl_product_tag_wire_t *target = app_inventory_provision_target(conn_handle, addr);
    if (!target) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t slot = (uint8_t)(target - s_inventory.blob.tags);
    esl_product_tag_wire_t *w = &s_inventory.blob.tags[slot];
    esl_ap_tag_runtime_t *rt = &s_inventory.runtime[slot];

    log_provision_bond("configured", w);
    esl_product_tag_wire_t previous = *w;
    memcpy(w->ap_sync_key, ap_sync_key, ESL_PRODUCT_KEY_LEN);
    memcpy(w->ap_sync_iv, ap_sync_iv, ESL_PRODUCT_IV_LEN);
    w->provision_phase = ESL_PRODUCT_PHASE_CONFIGURED;
    w->quarantine_reason = ESL_PRODUCT_QUARANTINE_NONE;
    w->associated = 0;
    esp_err_t ret = app_inventory_save();
    if (ret != ESP_OK) {
        *w = previous;
        return ret;
    }
    rt->esl_runtime_state = BLE_ESL_STATE_CONFIGURING;
    rt->product_state = ESL_PRODUCT_STATE_RECOVERING;
    rt->bound_record_generation = esl_product_rd_le32(w->record_generation_le);
    return ESP_OK;
}

esp_err_t app_inventory_set_synchronized(uint16_t esl_addr)
{
    int slot = find_slot_by_esl_addr(esl_addr);
    if (slot < 0) {
        ESP_LOGW(TAG, "set_synchronized: esl_addr=0x%04x not in inventory", esl_addr);
        return ESP_ERR_NOT_FOUND;
    }

    esl_product_tag_wire_t *w = &s_inventory.blob.tags[slot];
    esl_ap_tag_runtime_t *rt = &s_inventory.runtime[slot];

    if (w->reprovision_pending && w->provision_phase != ESL_PRODUCT_PHASE_CONFIGURED) {
        return ESP_ERR_INVALID_STATE;
    }
    esl_product_tag_wire_t previous = *w;
    w->associated = 1;
    w->reprovision_pending = 0;
    w->desired_state = ESL_PRODUCT_DESIRED_ACTIVE;
    w->provision_phase = ESL_PRODUCT_PHASE_ACTIVE;
    w->quarantine_reason = ESL_PRODUCT_QUARANTINE_NONE;

    esp_err_t ret = app_inventory_save();
    if (ret != ESP_OK) {
        *w = previous;
        return ret;
    }

    /* First CONFIGURED→ACTIVE confirmation: product ONLINE (not via recovery). */
    rt->conn_handle = INVENTORY_CONN_INVALID;
    rt->esl_runtime_state = BLE_ESL_STATE_SYNCHRONIZED;
    rt->product_state = ESL_PRODUCT_STATE_ONLINE;
    rt->time_synced = true;
    rt->failure_reason = ESL_AP_FAIL_NONE;
    rt->bound_record_generation = esl_product_rd_le32(w->record_generation_le);

    s_inventory.selected_index = (uint8_t)slot;
    return ESP_OK;
}

esp_err_t app_inventory_select_next(void)
{
    refresh_count();
    if (s_inventory.count == 0) {
        return ESP_ERR_NOT_FOUND;
    }

    uint8_t start = s_inventory.selected_index;
    for (uint8_t step = 1; step <= ESL_PRODUCT_MAX_TAGS; step++) {
        uint8_t idx = (uint8_t)((start + step) % ESL_PRODUCT_MAX_TAGS);
        if (s_inventory.blob.tags[idx].valid == 1) {
            s_inventory.selected_index = idx;
            esl_product_tag_wire_t *w = &s_inventory.blob.tags[idx];
            ESP_LOGI(TAG, "Selected tag esl_id=%u group_id=%u", w->esl_id, w->group_id);
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}

bool app_inventory_has_synchronized_tag(void)
{
    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
        esl_product_tag_wire_t *w = &s_inventory.blob.tags[i];
        esl_ap_tag_runtime_t *rt = &s_inventory.runtime[i];
        if (w->valid != 1) {
            continue;
        }
        if (w->provision_phase == ESL_PRODUCT_PHASE_ACTIVE &&
                rt->product_state == ESL_PRODUCT_STATE_ONLINE &&
                rt->time_synced) {
            return true;
        }
    }
    return false;
}

esl_product_tag_wire_t *app_inventory_find_wire_by_addr(const uint8_t addr[6])
{
    int slot = find_slot_by_addr(addr);
    return slot >= 0 ? &s_inventory.blob.tags[slot] : NULL;
}

esl_product_tag_record_t *app_inventory_find_by_addr(const uint8_t addr[6])
{
    int slot = find_slot_by_addr(addr);
    if (slot < 0) {
        return NULL;
    }
    return make_view((uint8_t)slot, &s_find_view);
}

uint16_t app_inventory_esl_addr_wire(const esl_product_tag_wire_t *wire)
{
    return esl_product_wire_esl_addr(wire);
}

uint16_t app_inventory_esl_addr(const esl_product_tag_record_t *rec)
{
    if (rec == NULL || rec->wire == NULL) {
        return 0;
    }
    return esl_product_wire_esl_addr(rec->wire);
}

esp_err_t app_inventory_restore_runtime(void)
{
    uint8_t restored = 0;
    uint8_t skipped = 0;

    app_inventory_dump("before_restore_runtime");
    log_restored_bonds();
    esp_err_t reconcile = app_inventory_reconcile_bonds();
    if (reconcile != ESP_OK) {
        return reconcile;
    }

    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
        esl_product_tag_wire_t *w = &s_inventory.blob.tags[i];
        esl_ap_tag_runtime_t *rt = &s_inventory.runtime[i];

        memset(rt, 0, sizeof(*rt));
        rt->conn_handle = INVENTORY_CONN_INVALID;
        rt->failure_reason = ESL_AP_FAIL_NONE;

        if (w->valid != 1) {
            rt->esl_runtime_state = BLE_ESL_STATE_UNASSOCIATED;
            rt->product_state = ESL_PRODUCT_STATE_INVALID;
            continue;
        }

        rt->bound_record_generation = esl_product_rd_le32(w->record_generation_le);

        if (w->group_id >= CONFIG_ESL_AP_PAWR_NUM_SUBEVENTS) {
            /* OFFLINE is ACL-retryable. Quarantine only in RAM until the train supports this group. */
            ESP_LOGW(TAG, "PAwR group mismatch: slot=%u group=%u subevents=%u; record preserved",
                     i, w->group_id, CONFIG_ESL_AP_PAWR_NUM_SUBEVENTS);
            rt->esl_runtime_state = BLE_ESL_STATE_UNASSOCIATED;
            rt->product_state = ESL_PRODUCT_STATE_QUARANTINED;
            skipped++;
            continue;
        }

        if (w->quarantine_reason != ESL_PRODUCT_QUARANTINE_NONE &&
                w->quarantine_reason != ESL_PRODUCT_QUARANTINE_INVALID) {
            rt->esl_runtime_state = BLE_ESL_STATE_UNASSOCIATED;
            rt->product_state = ESL_PRODUCT_STATE_QUARANTINED;
            switch (w->quarantine_reason) {
            case ESL_PRODUCT_QUARANTINE_BOND_MISMATCH:
                rt->failure_reason = ESL_AP_FAIL_BOND_MISMATCH;
                break;
            case ESL_PRODUCT_QUARANTINE_KEY_MISSING:
                rt->failure_reason = ESL_AP_FAIL_KEY_MISSING;
                break;
            case ESL_PRODUCT_QUARANTINE_RECORD_CORRUPT:
                rt->failure_reason = ESL_AP_FAIL_RECORD_CORRUPT;
                break;
            case ESL_PRODUCT_QUARANTINE_IDENTITY_UNCERTAIN:
                rt->failure_reason = ESL_AP_FAIL_IDENTITY_UNCERTAIN;
                break;
            case ESL_PRODUCT_QUARANTINE_TAG_UNASSOCIATED:
                rt->failure_reason = ESL_AP_FAIL_ADVERTISING_DETECTED;
                break;
            default:
                rt->failure_reason = ESL_AP_FAIL_BOND_MISMATCH;
                break;
            }
            skipped++;
            ESP_LOGI(TAG, "Restore [%u]: quarantined reason=%u", i, w->quarantine_reason);
            continue;
        }

        /* PREPARED/BONDED/CONFIGURED: first-config path, not recovery coordinator. */
        if (w->provision_phase != ESL_PRODUCT_PHASE_ACTIVE) {
            rt->esl_runtime_state = BLE_ESL_STATE_CONFIGURING;
            rt->product_state = ESL_PRODUCT_STATE_RECOVERING; /* placeholder only */
            skipped++;
            ESP_LOGI(TAG, "Restore skip recovery [%u]: phase=%s", i, phase_str(w->provision_phase));
            continue;
        }

        if (w->desired_state != ESL_PRODUCT_DESIRED_ACTIVE) {
            rt->esl_runtime_state = BLE_ESL_STATE_UNASSOCIATED;
            rt->product_state = ESL_PRODUCT_STATE_OFFLINE;
            skipped++;
            continue;
        }

        if (addr_is_zero(w->addr)) {
            ESP_LOGW(TAG, "Skip restore index=%u: missing BLE addr", i);
            w->quarantine_reason = ESL_PRODUCT_QUARANTINE_RECORD_CORRUPT;
            rt->product_state = ESL_PRODUCT_STATE_QUARANTINED;
            rt->failure_reason = ESL_AP_FAIL_RECORD_CORRUPT;
            skipped++;
            continue;
        }

        /* Do NOT inject default keys — missing keys quarantine the record. */
        if (keys_are_zero(w->ap_sync_key, ESL_PRODUCT_KEY_LEN) ||
                keys_are_zero(w->ap_sync_iv, ESL_PRODUCT_IV_LEN) ||
                keys_are_zero(w->resp_key, ESL_PRODUCT_KEY_LEN) ||
                keys_are_zero(w->resp_iv, ESL_PRODUCT_IV_LEN)) {
            ESP_LOGW(TAG, "Restore [%u]: key material missing -> quarantine", i);
            w->quarantine_reason = ESL_PRODUCT_QUARANTINE_KEY_MISSING;
            rt->product_state = ESL_PRODUCT_STATE_QUARANTINED;
            rt->failure_reason = ESL_AP_FAIL_KEY_MISSING;
            skipped++;
            continue;
        }

        /* An active Tag still has its old material. Never rotate only the AP side. */
        if (!has_unique_response_material(w)) {
            ESP_LOGW(TAG, "Restore [%u]: shared ESL response key; unassociate and reprovision this Tag", i);
        }
        uint16_t esl_addr = esl_product_wire_esl_addr(w);
        ble_esl_ap_persisted_esl_t info = {
            .esl_address = ble_esl_addr_make(w->esl_id, w->group_id),
            .ble_addr_type = w->addr_type,
        };
        memcpy(info.ble_addr, w->addr, ESL_PRODUCT_ADDR_LEN);
        memcpy(info.ap_sync_key.session_key, w->ap_sync_key, ESL_PRODUCT_KEY_LEN);
        memcpy(info.ap_sync_key.iv, w->ap_sync_iv, ESL_PRODUCT_IV_LEN);
        memcpy(info.resp_key.session_key, w->resp_key, ESL_PRODUCT_KEY_LEN);
        memcpy(info.resp_key.iv, w->resp_iv, ESL_PRODUCT_IV_LEN);

        esp_err_t ret = ble_esl_ap_restore_persisted_esl(&info);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Restore tag %u failed: %s", i, esp_err_to_name(ret));
            rt->esl_runtime_state = BLE_ESL_STATE_UNSYNCHRONIZED;
            rt->product_state = ESL_PRODUCT_STATE_RECOVERING;
            continue;
        }

        /* Seed UNSYNCHRONIZED + RECOVERING — never treat NVS as online. */
        rt->esl_runtime_state = BLE_ESL_STATE_UNSYNCHRONIZED;
        rt->product_state = ESL_PRODUCT_STATE_RECOVERING;
        rt->time_synced = false;
        restored++;
        ESP_LOGI(TAG, "Restore ok [%u]: esl_id=%u esl_addr=0x%04x -> RECOVERING",
                 i, w->esl_id, esl_addr);
    }

    ESP_LOGI(TAG, "Restored %u recovering tag(s), skipped %u", restored, skipped);
    app_inventory_dump("after_restore_runtime");
    return ESP_OK;
}

bool app_inventory_has_addr(const uint8_t addr[6])
{
    return find_slot_by_addr(addr) >= 0;
}

bool app_inventory_esl_id_in_use(uint8_t esl_id, uint8_t group_id)
{
    return find_slot_by_esl(esl_id, group_id) >= 0;
}

esp_err_t app_inventory_allocate_esl_id(uint8_t *esl_id, uint8_t *group_id)
{
    if (esl_id == NULL || group_id == NULL || *group_id >= CONFIG_ESL_AP_PAWR_NUM_SUBEVENTS) {
        return ESP_ERR_INVALID_ARG;
    }

    /* *group_id is the preferred group (caller sets default when omitted). */
    for (uint16_t candidate = 0; candidate <= 0xFE; candidate++) {
        if (!app_inventory_esl_id_in_use((uint8_t)candidate, *group_id)) {
            *esl_id = (uint8_t)candidate;
            return ESP_OK;
        }
    }
    return ESP_ERR_NO_MEM;
}

esp_err_t app_inventory_remove(uint8_t esl_id, uint8_t group_id)
{
    int slot = find_slot_by_esl(esl_id, group_id);
    if (slot < 0) {
        return ESP_ERR_NOT_FOUND;
    }

    /* Keep the generation so late replies cannot match the next occupant.
     * Preserve the runtime and selection until the removal is durable. */
    esl_product_tag_wire_t *wire = &s_inventory.blob.tags[slot];
    esl_product_tag_wire_t previous = *wire;
    memset(wire, 0, sizeof(*wire));
    wire->record_generation_le = previous.record_generation_le;
    esp_err_t ret = app_inventory_save();
    if (ret != ESP_OK) {
        *wire = previous;
        refresh_count();
        return ret;
    }

    memset(&s_inventory.runtime[slot], 0, sizeof(s_inventory.runtime[slot]));
    s_inventory.runtime[slot].conn_handle = INVENTORY_CONN_INVALID;

    if (s_inventory.selected_index == (uint8_t)slot) {
        s_inventory.selected_index = 0;
        for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
            if (s_inventory.blob.tags[i].valid == 1) {
                s_inventory.selected_index = i;
                break;
            }
        }
    }

    ESP_LOGI(TAG, "Removed tag esl_id=%u group_id=%u (slot=%d kept)", esl_id, group_id, slot);
    return ESP_OK;
}

esp_err_t app_inventory_cancel_provision(uint8_t esl_id, uint8_t group_id)
{
    int slot = find_slot_by_esl(esl_id, group_id);
    if (slot < 0) {
        return ESP_ERR_NOT_FOUND;
    }

    esl_product_tag_wire_t *w = &s_inventory.blob.tags[slot];
    if (!provision_phase_incomplete(w->provision_phase)) {
        return ESP_ERR_INVALID_STATE;
    }

    bool has_bond = false;
    int count;
    esp_err_t bond_ret = query_peer(w->addr, w->addr_type, &has_bond, &count);
    if (bond_ret != ESP_OK) {
        return bond_ret;
    }
    if (w->reprovision_pending) {
        esp_err_t ret = ble_esl_ap_forget_tag(esl_id, group_id);
        if (ret != ESP_OK && ret != ESP_ERR_NOT_FOUND) {
            return ret;
        }
    }
    if (has_bond) {
        ble_addr_t peer = {
            .type = w->addr_type,
        };
        memcpy(peer.val, w->addr, sizeof(peer.val));
        int rc = ble_store_util_delete_peer(&peer);
        if (rc != 0) {
            ESP_LOGW(TAG, "Cancel provision: bond delete failed rc=%d", rc);
            return ESP_FAIL;
        }
    }

    return app_inventory_remove(esl_id, group_id);
}

esp_err_t app_inventory_reconcile_bonds(void)
{
    s_orphan_count = 0;
    bool wire_changed = false;

    ble_addr_t *peers;
    int num_peers = 0;
    esp_err_t ret = read_bonds(&peers, &num_peers);
    if (ret != ESP_OK) {
        return ret;
    }

    bool matched[CONFIG_BT_NIMBLE_MAX_BONDS] = { 0 };

    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
        esl_product_tag_wire_t *w = &s_inventory.blob.tags[i];
        if (w->valid != 1) {
            continue;
        }

        bool found = false;
        for (int p = 0; p < num_peers; p++) {
            if (peers[p].type == w->addr_type &&
                    memcmp(peers[p].val, w->addr, ESL_PRODUCT_ADDR_LEN) == 0) {
                found = true;
                matched[p] = true;
                break;
            }
        }

        /* A reset Tag may already have lost its AP bond during an interrupted
         * local removal. Retain the reason so the user can retry after reboot. */
        if (w->group_id < CONFIG_ESL_AP_PAWR_NUM_SUBEVENTS && !found &&
                w->quarantine_reason != ESL_PRODUCT_QUARANTINE_TAG_UNASSOCIATED &&
                w->quarantine_reason != ESL_PRODUCT_QUARANTINE_BOND_MISMATCH &&
                (w->provision_phase == ESL_PRODUCT_PHASE_ACTIVE ||
                 w->provision_phase == ESL_PRODUCT_PHASE_CONFIGURED ||
                 w->provision_phase == ESL_PRODUCT_PHASE_BONDED)) {
            ESP_LOGW(TAG, "Bond missing for slot=%u phase=%s -> BOND_MISMATCH",
                     i, phase_str(w->provision_phase));
            w->quarantine_reason = ESL_PRODUCT_QUARANTINE_BOND_MISMATCH;
            w->last_failure_reason = ESL_AP_FAIL_BOND_MISMATCH;
            wire_changed = true;
        }
    }

    int64_t now = esp_timer_get_time();
    for (int p = 0; p < num_peers && s_orphan_count < ESL_AP_MAX_ORPHAN_BONDS; p++) {
        if (matched[p]) {
            continue;
        }
        esl_ap_orphan_bond_t *ob = &s_orphan_bonds[s_orphan_count++];
        memcpy(ob->peer_id_addr, peers[p].val, ESL_PRODUCT_ADDR_LEN);
        ob->addr_type = peers[p].type;
        ob->first_seen_uptime_us = now;
    }
    free(peers);

    if (wire_changed) {
        return app_inventory_save();
    }
    return ESP_OK;
}

const esl_ap_orphan_bond_t *app_inventory_orphan_bonds(uint8_t *out_count)
{
    if (out_count != NULL) {
        *out_count = s_orphan_count;
    }
    return s_orphan_bonds;
}
