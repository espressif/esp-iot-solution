/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * IDF-like ESL AP façade over esp_ble_eslp_ap + ble_conn_mgr.
 */

#include "ble_esl_ap.h"

#include <string.h>
#include <inttypes.h>
#include <stdatomic.h>

#include "freertos/FreeRTOS.h"
#include "esp_bt.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_esl.h"
#include "host/ble_gap.h"
#include "sdkconfig.h"

static const char *TAG = "ble_esl_ap_facade";

#ifndef CONFIG_BLE_ESL_PROFILE_AP_MAX_TAGS
#define CONFIG_BLE_ESL_PROFILE_AP_MAX_TAGS 8
#endif

/* ATT header (3) + ESL key material (24). Default MTU 23 cannot carry AP Sync Key. */
#define FACADE_MIN_ATT_MTU  27
#define FACADE_PREF_ATT_MTU 247
/* Tag waits up to 1.5 s for a late SYNC_LOST before closing the image ACL. */
#define FACADE_IMAGE_KEEP_SYNC_GRACE_US 2500000ULL
#define FACADE_PAST_RETRY_INTERVAL_US 200000ULL
/* A few set_info cover the Update Complete race. Further repeats restart the
 * controller's wait for the first subevent. */
#define FACADE_PAST_RETRY_MAX_ATTEMPTS 3
/* After the last set_info, wait two intervals plus 5 s for the Tag to drop ACL. */
#define FACADE_PAI_US BLE_ESL_AP_PAI_US
#define FACADE_PAST_CONFIRM_GRACE_US BLE_ESL_AP_PAST_CONFIRM_US
/* Cap one-shot requeues when esp_event_post(ticks_to_wait=0) fails (queue full). */
#define FACADE_PAST_POST_RETRY_MAX 30
#define FACADE_INTERNAL_PAST_RETRY_EVENT 0x7f000001

/* Low-power ACL parameters while waiting for the next AUX_SYNC_IND after PAST.
 * 1.0 s interval with latency 7 gives an 8.0 s Tag idle wakeup while still
 * allowing the Tag to send LL_TERMINATE_IND within 1 s after sync.
 * Supervision timeout 30 s satisfies 30 s > 2 * (1 + 7) * 1 s = 16 s. */
#define FACADE_PAST_WAIT_CONN_ITVL_MIN      800u    /* 1000 ms (1.25 ms units) */
#define FACADE_PAST_WAIT_CONN_ITVL_MAX      800u    /* 1000 ms (1.25 ms units) */
#define FACADE_PAST_WAIT_CONN_LATENCY       9u      /* 10 s effective idle period */
#define FACADE_PAST_WAIT_SUPERVISION_TO     3000u   /* 30000 ms (10 ms units) */

typedef struct {
    bool used;
    bool announced;
    bool disc_done;
    bool enc_done;
    bool mtu_done;
    bool image_transferred;
    uint16_t conn_handle;
    uint32_t attempt_id;
    uint8_t ble_addr[6];
    uint8_t ble_addr_type;
    ble_esl_address_t esl_addr;
    bool has_esl_addr;
} facade_tag_t;

static ble_esl_ap_callback_t s_cb;
static ble_esl_ap_pawr_params_t s_pawr;
static bool s_inited;
static bool s_sync_in_progress;
static uint16_t s_sync_conn = BLE_CONN_HANDLE_INVALID;
static bool s_sync_has_addr;
static ble_esl_address_t s_sync_esl_addr;
static esp_timer_handle_t s_sync_retry_timer;
static _Atomic uint32_t s_sync_retry_epoch;
static uint8_t s_sync_retry_attempts;
static uint8_t s_sync_post_failures;
static bool s_sync_lp_params_pending;
static bool s_ext_adv_paused_for_acl;
/* The AP task starts/aborts, the ESP event loop consumes GAP results.
 * Keep ownership through link preparation, even after GAP has succeeded. */
typedef struct {
    ble_addr_t peer;
    uint32_t id;
    bool pending;
    bool retiring;
} acl_attempt_t;
static portMUX_TYPE s_attempt_lock = portMUX_INITIALIZER_UNLOCKED;
static acl_attempt_t s_attempt;
static facade_tag_t s_tags[CONFIG_BLE_ESL_PROFILE_AP_MAX_TAGS];

static void resume_ext_adv_after_acl_connect(void);
static esp_err_t sync_retry_schedule(uint64_t delay_us);
static void sync_wait_clear(void);
static void emit_synchronized(uint16_t conn_handle, ble_esl_address_t esl_addr, esp_err_t status);

static void sync_fail_from_timer(esp_err_t status)
{
    uint16_t conn_handle = s_sync_conn;
    ble_esl_address_t esl_addr = s_sync_esl_addr;
    sync_wait_clear();
    emit_synchronized(conn_handle, esl_addr, status);
    if (conn_handle != BLE_CONN_HANDLE_INVALID) {
        (void)ble_esl_ap_disconnect(conn_handle);
    }
}

static void sync_retry_timer_cb(void *arg)
{
    (void)arg;
    uint32_t epoch = s_sync_retry_epoch;
    if (!s_inited || !s_sync_in_progress) {
        return;
    }

    /* ticks_to_wait=0: never block ESP_TIMER_TASK on a full event queue. */
    esp_err_t ret = esp_event_post(BLE_ESLP_AP_EVENTS, FACADE_INTERNAL_PAST_RETRY_EVENT,
                                   &epoch, sizeof(epoch), 0);
    if (epoch != s_sync_retry_epoch) {
        return;
    }
    if (ret == ESP_OK) {
        s_sync_post_failures = 0;
        return;
    }

    ESP_LOGW(TAG, "PAST retry event post failed: %s (miss %u/%u)",
             esp_err_to_name(ret),
             (unsigned)(s_sync_post_failures + 1),
             (unsigned)FACADE_PAST_POST_RETRY_MAX);
    if (++s_sync_post_failures > FACADE_PAST_POST_RETRY_MAX) {
        ESP_LOGW(TAG, "PAST retry event post exhausted; clearing sync pipeline");
        sync_fail_from_timer(ESP_ERR_TIMEOUT);
        return;
    }
    if (sync_retry_schedule(FACADE_PAST_RETRY_INTERVAL_US) != ESP_OK) {
        ESP_LOGW(TAG, "Unable to re-arm PAST retry after event post failure");
        sync_fail_from_timer(ESP_FAIL);
    }
}

static esp_err_t sync_retry_schedule(uint64_t delay_us)
{
    if (!s_sync_in_progress) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_sync_retry_timer) {
        const esp_timer_create_args_t args = {
            .callback = sync_retry_timer_cb,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "eslp_past_retry",
        };
        esp_err_t ret = esp_timer_create(&args, &s_sync_retry_timer);
        if (ret != ESP_OK) {
            return ret;
        }
    }
    (void)esp_timer_stop(s_sync_retry_timer);
    ++s_sync_retry_epoch;
    return esp_timer_start_once(s_sync_retry_timer, delay_us);
}

static void emit(ble_esl_ap_evt_t event, void *param)
{
    if (s_cb) {
        s_cb(event, param);
    }
}

static void sync_wait_clear(void)
{
    if (s_sync_retry_timer) {
        (void)esp_timer_stop(s_sync_retry_timer);
    }
    s_sync_retry_attempts = 0;
    s_sync_post_failures = 0;
    s_sync_lp_params_pending = false;
    s_sync_in_progress = false;
    s_sync_conn = BLE_CONN_HANDLE_INVALID;
    s_sync_has_addr = false;
    memset(&s_sync_esl_addr, 0, sizeof(s_sync_esl_addr));
}

static void sync_wait_arm(uint16_t conn_handle, const facade_tag_t *tag)
{
    if (s_sync_retry_timer) {
        (void)esp_timer_stop(s_sync_retry_timer);
    }
    ++s_sync_retry_epoch;
    s_sync_retry_attempts = 0;
    s_sync_post_failures = 0;
    s_sync_lp_params_pending = false;
    s_sync_in_progress = true;
    s_sync_conn = conn_handle;
    if (tag && tag->has_esl_addr) {
        s_sync_has_addr = true;
        s_sync_esl_addr = tag->esl_addr;
    } else {
        s_sync_has_addr = false;
        memset(&s_sync_esl_addr, 0, sizeof(s_sync_esl_addr));
    }
}

static bool sync_wait_matches_addr(const ble_esl_address_t *addr)
{
    return s_sync_in_progress && s_sync_has_addr && addr &&
           s_sync_esl_addr.esl_id == addr->esl_id &&
           s_sync_esl_addr.group_id_rfu == addr->group_id_rfu;
}

static void emit_synchronized(uint16_t conn_handle, ble_esl_address_t esl_addr, esp_err_t status)
{
    ble_esl_ap_synchronized_t sync = {
        .conn_handle = conn_handle,
        .esl_addr = esl_addr,
        .status = status,
    };
    emit(BLE_ESL_AP_EVT_SYNCHRONIZED, &sync);
}

static bool addr_eq(const uint8_t a[6], const uint8_t b[6])
{
    return memcmp(a, b, 6) == 0;
}

static bool begin_acl(const uint8_t addr[6], uint8_t type, uint32_t id)
{
    portENTER_CRITICAL(&s_attempt_lock);
    bool available = !s_attempt.id && !s_attempt.pending && !s_attempt.retiring;
    if (available) {
        s_attempt = (acl_attempt_t) {
            .id = id, .pending = true, .peer.type = type
        };
        memcpy(s_attempt.peer.val, addr, 6);
    }
    portEXIT_CRITICAL(&s_attempt_lock);
    return available;
}

static acl_attempt_t current_acl(void)
{
    portENTER_CRITICAL(&s_attempt_lock);
    acl_attempt_t attempt = s_attempt;
    portEXIT_CRITICAL(&s_attempt_lock);
    return attempt;
}

static bool take_gap_result(const uint8_t addr[6], uint8_t type, uint32_t id, bool success)
{
    portENTER_CRITICAL(&s_attempt_lock);
    bool match = s_attempt.pending && s_attempt.id == id && s_attempt.peer.type == type &&
                 addr_eq(addr, s_attempt.peer.val);
    if (match) {
        s_attempt.pending = false;
        if (!success) {
            s_attempt.id = 0;
        }
    }
    portEXIT_CRITICAL(&s_attempt_lock);
    return match;
}

static bool release_acl(uint32_t id)
{
    portENTER_CRITICAL(&s_attempt_lock);
    bool owned = id && s_attempt.id == id;
    if (owned) {
        s_attempt = (acl_attempt_t) {
            0
        };
    }
    portEXIT_CRITICAL(&s_attempt_lock);
    return owned;
}

static bool find_central_acl(const ble_addr_t *peer, uint16_t *handle)
{
    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find_by_addr(peer, &desc) != 0 || desc.role != BLE_GAP_ROLE_MASTER) {
        return false;
    }
    *handle = desc.conn_handle;
    return true;
}

bool ble_esl_ap_attempt_handle(uint32_t attempt_id, uint16_t *handle)
{
    acl_attempt_t attempt = current_acl();
    return handle && attempt_id && attempt.id == attempt_id && find_central_acl(&attempt.peer, handle);
}

void ble_esl_ap_abort_attempt(uint32_t attempt_id)
{
    portENTER_CRITICAL(&s_attempt_lock);
    acl_attempt_t attempt = s_attempt;
    bool owned = attempt_id && attempt.id == attempt_id;
    if (owned) {
        /* Keep the initiator reserved across the unlocked GAP calls below. */
        s_attempt = (acl_attempt_t) {
            .retiring = true
        };
    }
    portEXIT_CRITICAL(&s_attempt_lock);
    if (!owned) {
        return;
    }
    if (attempt.pending) {
        (void)esp_ble_conn_connect_cancel_tracked(attempt_id);
    }
    uint16_t handle;
    if (find_central_acl(&attempt.peer, &handle)) {
        (void)ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
    }
    resume_ext_adv_after_acl_connect();
    portENTER_CRITICAL(&s_attempt_lock);
    s_attempt.retiring = false;
    portEXIT_CRITICAL(&s_attempt_lock);
}

static facade_tag_t *tag_by_conn(uint16_t conn)
{
    for (int i = 0; i < CONFIG_BLE_ESL_PROFILE_AP_MAX_TAGS; i++) {
        if (s_tags[i].used && s_tags[i].conn_handle == conn) {
            return &s_tags[i];
        }
    }
    return NULL;
}

static facade_tag_t *tag_by_ble(const uint8_t addr[6], uint8_t addr_type)
{
    for (int i = 0; i < CONFIG_BLE_ESL_PROFILE_AP_MAX_TAGS; i++) {
        if (s_tags[i].used && s_tags[i].ble_addr_type == addr_type &&
                addr_eq(s_tags[i].ble_addr, addr)) {
            return &s_tags[i];
        }
    }
    return NULL;
}

static facade_tag_t *tag_by_esl(ble_esl_address_t addr)
{
    for (int i = 0; i < CONFIG_BLE_ESL_PROFILE_AP_MAX_TAGS; i++) {
        if (s_tags[i].used && s_tags[i].has_esl_addr &&
                s_tags[i].esl_addr.esl_id == addr.esl_id &&
                s_tags[i].esl_addr.group_id_rfu == addr.group_id_rfu) {
            return &s_tags[i];
        }
    }
    return NULL;
}

static facade_tag_t *tag_alloc(void)
{
    for (int i = 0; i < CONFIG_BLE_ESL_PROFILE_AP_MAX_TAGS; i++) {
        if (!s_tags[i].used) {
            memset(&s_tags[i], 0, sizeof(s_tags[i]));
            s_tags[i].conn_handle = BLE_CONN_HANDLE_INVALID;
            s_tags[i].used = true;
            return &s_tags[i];
        }
    }
    return NULL;
}

static void tag_release(facade_tag_t *tag)
{
    if (tag == NULL) {
        return;
    }
    memset(tag, 0, sizeof(*tag));
    tag->conn_handle = BLE_CONN_HANDLE_INVALID;
}

static bool adv_has_uuid16(const uint8_t *data, uint16_t len, uint16_t uuid)
{
    size_t i = 0;
    while (i + 1 < len) {
        uint8_t elen = data[i];
        if (elen == 0 || (i + 1 + elen) > len) {
            break;
        }
        uint8_t type = data[i + 1];
        if (type == 0x02 || type == 0x03) {
            for (size_t j = i + 2; j + 1 < i + 1 + elen; j += 2) {
                uint16_t u = (uint16_t)(data[j] | (data[j + 1] << 8));
                if (u == uuid) {
                    return true;
                }
            }
        }
        i += (size_t)(1 + elen);
    }
    return false;
}

static void maybe_note_mtu(facade_tag_t *tag)
{
    uint16_t mtu = 0;
    if (!tag || tag->mtu_done) {
        return;
    }
    if (esp_ble_conn_get_mtu_by_handle(tag->conn_handle, &mtu) == ESP_OK &&
            mtu >= FACADE_MIN_ATT_MTU) {
        tag->mtu_done = true;
    }
}

static void maybe_emit_connected(facade_tag_t *tag)
{
    if (!tag || tag->announced || (tag->attempt_id && tag->attempt_id != current_acl().id)) {
        return;
    }
    maybe_note_mtu(tag);
    if (!tag->disc_done || !tag->enc_done || !tag->mtu_done) {
        ESP_LOGI(TAG, "Tag conn=%u waiting disc=%d enc=%d mtu=%d",
                 tag->conn_handle, (int)tag->disc_done, (int)tag->enc_done,
                 (int)tag->mtu_done);
        if (tag->disc_done && tag->enc_done && !tag->mtu_done) {
            (void)esp_ble_conn_mtu_update(tag->conn_handle, FACADE_PREF_ATT_MTU);
        }
        return;
    }
    ble_esl_ap_conn_info_t info = {
        .conn_handle = tag->conn_handle,
        .attempt_id = tag->attempt_id,
        .addr_type = tag->ble_addr_type,
    };
    memcpy(info.addr, tag->ble_addr, 6);
    tag->announced = true;
    emit(BLE_ESL_AP_EVT_CONNECTED, &info);
}

static void on_conn_event(void *handler_args, esp_event_base_t base, int32_t id, void *event_data)
{
    (void)handler_args;
    if (base != BLE_CONN_MGR_EVENTS || !s_inited) {
        return;
    }

    switch (id) {
    case ESP_BLE_CONN_EVENT_SCAN_RESULT: {
        const esp_ble_conn_scan_result_t *res = event_data;
        if (!res) {
            break;
        }
        ble_esl_ap_scan_result_t scan = {0};
        memcpy(scan.addr, res->addr, 6);
        scan.addr_type = res->addr_type;
        scan.rssi = res->rssi;
        scan.adv_data_len = res->adv_data_len;
        if (scan.adv_data_len > sizeof(scan.adv_data_storage)) {
            scan.adv_data_len = sizeof(scan.adv_data_storage);
        }
        memcpy(scan.adv_data_storage, res->adv_data, scan.adv_data_len);
        scan.adv_data = scan.adv_data_storage;
        scan.advertises_esl_service = adv_has_uuid16(scan.adv_data, scan.adv_data_len, BLE_ESL_UUID16);
        /* ESL UUID => Unassociated; flags-only / no ESL UUID => associated Unsynchronized. */
        scan.is_associated = !scan.advertises_esl_service;
        scan.data_complete = (res->ext_data_status == 0) ||
                             (res->ext_data_status == ESP_BLE_CONN_SCAN_EXT_STATUS_LEGACY);
        scan.is_connectable = res->is_connectable;
        scan.observed_us = esp_timer_get_time();
        if (scan.advertises_esl_service) {
            ESP_LOGI(TAG, "GAP scan ESL %02x:%02x:%02x:%02x:%02x:%02x rssi=%d len=%u",
                     scan.addr[5], scan.addr[4], scan.addr[3],
                     scan.addr[2], scan.addr[1], scan.addr[0],
                     scan.rssi, (unsigned)scan.adv_data_len);
        } else {
            static uint8_t s_no_uuid_logs;
            if (s_no_uuid_logs < 8) {
                ESP_LOGI(TAG, "GAP scan no-ESL-UUID %02x:%02x:%02x:%02x:%02x:%02x rssi=%d len=%u (not forwarded unless in inventory)",
                         scan.addr[5], scan.addr[4], scan.addr[3],
                         scan.addr[2], scan.addr[1], scan.addr[0],
                         scan.rssi, (unsigned)scan.adv_data_len);
                s_no_uuid_logs++;
            }
        }
        emit(BLE_ESL_AP_EVT_SCAN_RESULT, &scan);
        break;
    }
    case ESP_BLE_CONN_EVENT_CONNECTED: {
        const esp_ble_conn_event_data_t *ev = event_data;
        if (!ev) {
            break;
        }
        uint32_t attempt_id = ev->connected.attempt_id;
        bool expect_tag = take_gap_result(ev->connected.peer_addr, ev->connected.peer_addr_type, attempt_id, true);
        facade_tag_t *known = tag_by_ble(ev->connected.peer_addr, ev->connected.peer_addr_type);
        ESP_LOGI(TAG, "GAP connected conn=%u type=%u %02x:%02x:%02x:%02x:%02x:%02x attempt=%" PRIu32 " expect=%d known=%d",
                 ev->connected.conn_handle, ev->connected.peer_addr_type,
                 ev->connected.peer_addr[5], ev->connected.peer_addr[4],
                 ev->connected.peer_addr[3], ev->connected.peer_addr[2],
                 ev->connected.peer_addr[1], ev->connected.peer_addr[0],
                 attempt_id, (int)expect_tag, known ? 1 : 0);
        if (!expect_tag) {
            /* Known address alone does not identify a particular attempt. */
            break;
        }
        resume_ext_adv_after_acl_connect();
        facade_tag_t *tag = known ? known : tag_alloc();
        if (!tag) {
            ESP_LOGW(TAG, "tag table full, drop conn=%u", ev->connected.conn_handle);
            (void)esp_ble_conn_disconnect_by_handle(ev->connected.conn_handle);
            if (release_acl(attempt_id)) {
                ble_esl_ap_connect_failed_t failed = {
                    .attempt_id = attempt_id, .status = BLE_HS_ENOMEM, .addr_type = ev->connected.peer_addr_type,
                };
                memcpy(failed.addr, ev->connected.peer_addr, sizeof(failed.addr));
                emit(BLE_ESL_AP_EVT_CONNECT_FAILED, &failed);
            }
            break;
        }
        tag->conn_handle = ev->connected.conn_handle;
        tag->attempt_id = attempt_id;
        memcpy(tag->ble_addr, ev->connected.peer_addr, 6);
        tag->ble_addr_type = ev->connected.peer_addr_type;
        tag->announced = false;
        tag->disc_done = false;
        tag->enc_done = false;
        tag->mtu_done = false;
        tag->image_transferred = false;
        if (attempt_id) {
            ble_esl_ap_conn_info_t link = {
                .conn_handle = tag->conn_handle, .addr_type = tag->ble_addr_type, .attempt_id = attempt_id,
            };
            memcpy(link.addr, tag->ble_addr, sizeof(link.addr));
            emit(BLE_ESL_AP_EVT_ACL_ESTABLISHED, &link);
        }
        (void)esp_ble_conn_mtu_update(tag->conn_handle, FACADE_PREF_ATT_MTU);
        break;
    }
    case ESP_BLE_CONN_EVENT_CONNECT_FAILED: {
        const esp_ble_conn_event_data_t *ev = event_data;
        if (!ev) {
            break;
        }
        uint32_t attempt_id = ev->connect_failed.attempt_id;
        bool expect_tag = take_gap_result(ev->connect_failed.peer_addr, ev->connect_failed.peer_addr_type,
                                          attempt_id, false);
        ESP_LOGW(TAG, "GAP connect failed status=%d type=%u %02x:%02x:%02x:%02x:%02x:%02x attempt=%" PRIu32 " expect=%d",
                 ev->connect_failed.status, ev->connect_failed.peer_addr_type,
                 ev->connect_failed.peer_addr[5], ev->connect_failed.peer_addr[4],
                 ev->connect_failed.peer_addr[3], ev->connect_failed.peer_addr[2],
                 ev->connect_failed.peer_addr[1], ev->connect_failed.peer_addr[0],
                 attempt_id, (int)expect_tag);
        if (!expect_tag) {
            break;
        }
        resume_ext_adv_after_acl_connect();
        ble_esl_ap_connect_failed_t failed = {
            .status = ev->connect_failed.status,
            .addr_type = ev->connect_failed.peer_addr_type,
            .attempt_id = attempt_id,
        };
        memcpy(failed.addr, ev->connect_failed.peer_addr, sizeof(failed.addr));
        emit(BLE_ESL_AP_EVT_CONNECT_FAILED, &failed);
        break;
    }
    case ESP_BLE_CONN_EVENT_MTU: {
        const esp_ble_conn_event_data_t *ev = event_data;
        if (!ev) {
            break;
        }
        ESP_LOGI(TAG, "MTU updated conn=%u mtu=%u",
                 ev->mtu_update.conn_handle, ev->mtu_update.mtu);
        facade_tag_t *tag = tag_by_conn(ev->mtu_update.conn_handle);
        if (!tag) {
            break;
        }
        tag->mtu_done = ev->mtu_update.mtu >= FACADE_MIN_ATT_MTU;
        maybe_emit_connected(tag);
        break;
    }
    case ESP_BLE_CONN_EVENT_DISC_COMPLETE: {
        uint16_t conn = BLE_CONN_HANDLE_INVALID;
        if (event_data) {
            conn = *(const uint16_t *)event_data;
        }
        ESP_LOGI(TAG, "GATT discovery complete conn=%u", conn);
        if (event_data) {
            if (conn == BLE_CONN_HANDLE_INVALID) {
                break;
            }
            facade_tag_t *tag = tag_by_conn(conn);
            if (tag) {
                tag->disc_done = true;
                maybe_emit_connected(tag);
            }
            break;
        }
        /* Older conn_mgr posted a NULL payload; mark unannounced Tag links. */
        for (int i = 0; i < CONFIG_BLE_ESL_PROFILE_AP_MAX_TAGS; i++) {
            if (s_tags[i].used && !s_tags[i].attempt_id && s_tags[i].conn_handle != BLE_CONN_HANDLE_INVALID &&
                    !s_tags[i].announced) {
                s_tags[i].disc_done = true;
                maybe_emit_connected(&s_tags[i]);
            }
        }
        break;
    }
    case ESP_BLE_CONN_EVENT_ENC_CHANGE: {
        const esp_ble_conn_event_data_t *ev = event_data;
        if (!ev) {
            break;
        }
        facade_tag_t *tag = tag_by_conn(ev->enc_change.conn_handle);
        if (!tag) {
            break;
        }
        if (ev->enc_change.status != 0 || !ev->enc_change.encrypted) {
            if (tag->attempt_id && !tag->announced && tag->attempt_id == current_acl().id) {
                (void)ble_esl_ap_disconnect(tag->conn_handle);
            }
            break;
        }
        tag->enc_done = true;
        ESP_LOGI(TAG, "Link encrypted conn=%u disc_done=%d", tag->conn_handle, (int)tag->disc_done);
        maybe_emit_connected(tag);
        break;
    }
    case ESP_BLE_CONN_EVENT_CONN_PARAM_UPDATE: {
        const esp_ble_conn_event_data_t *ev = event_data;
        if (!ev || tag_by_conn(ev->conn_param_update.conn_handle) == NULL) {
            break;
        }
        ESP_LOGI(TAG, "ACL params updated conn=%u status=%u itvl=%u (%u ms) latency=%u sup_to=%u (%u ms)",
                 ev->conn_param_update.conn_handle,
                 (unsigned)ev->conn_param_update.status,
                 (unsigned)ev->conn_param_update.params.itvl_max,
                 (unsigned)((ev->conn_param_update.params.itvl_max * 5u) / 4u),
                 (unsigned)ev->conn_param_update.params.latency,
                 (unsigned)ev->conn_param_update.params.supervision_timeout,
                 (unsigned)(ev->conn_param_update.params.supervision_timeout * 10u));
        break;
    }
    case ESP_BLE_CONN_EVENT_DISCONNECTED: {
        const esp_ble_conn_event_data_t *ev = event_data;
        if (!ev) {
            break;
        }
        facade_tag_t *tag = tag_by_conn(ev->disconnected.conn_handle);
        if (!tag || tag->ble_addr_type != ev->disconnected.peer_addr_type ||
                !addr_eq(tag->ble_addr, ev->disconnected.peer_addr)) {
            break;
        }
        const uint32_t attempt_id = tag->attempt_id;
        const bool announced = tag->announced;
        bool owned = release_acl(attempt_id);
        /* A pre-configuration slot has no ESL address for forget_tag() to
         * find. Release it before notifying the application, which may retry. */
        if (!tag->has_esl_addr) {
            tag_release(tag);
        } else {
            tag->conn_handle = BLE_CONN_HANDLE_INVALID;
            tag->attempt_id = 0;
            tag->announced = false;
            tag->disc_done = false;
            tag->enc_done = false;
            tag->mtu_done = false;
        }
        /* Retry if the controller was busy at connect completion. */
        if (!current_acl().pending) {
            resume_ext_adv_after_acl_connect();
        }
        if (s_sync_in_progress && s_sync_conn == ev->disconnected.conn_handle) {
            /* Lifecycle normally posts TAG_STATE_CHANGED from this same GAP
             * event. Keep a short fallback so a missing lifecycle event cannot
             * leave the facade permanently busy; a normal state event clears it. */
            s_sync_lp_params_pending = false;
            s_sync_retry_attempts = FACADE_PAST_RETRY_MAX_ATTEMPTS;
            (void)sync_retry_schedule(FACADE_PAST_RETRY_INTERVAL_US);
        }
        /* Do not clear s_sync_in_progress here: lifecycle decides Synchronized
         * vs Unsynchronized on this disconnect and posts TAG_STATE_CHANGED. */
        if (announced) {
            ble_esl_ap_disconn_info_t info = {
                .conn_handle = ev->disconnected.conn_handle,
                .reason = ev->disconnected.reason,
                .attempt_id = attempt_id,
            };
            memcpy(info.addr, ev->disconnected.peer_addr, 6);
            emit(BLE_ESL_AP_EVT_DISCONNECTED, &info);
        } else if (owned) {
            /* Discovery or encryption failed before the ready event. */
            ble_esl_ap_connect_failed_t failed = {
                .attempt_id = attempt_id, .status = BLE_HS_EAGAIN, .addr_type = ev->disconnected.peer_addr_type,
            };
            memcpy(failed.addr, ev->disconnected.peer_addr, sizeof(failed.addr));
            emit(BLE_ESL_AP_EVT_CONNECT_FAILED, &failed);
        }
        break;
    }
    default:
        break;
    }
}

static void emit_response_from_tlvs(uint8_t group_id, const esp_ble_esl_address_t *addr,
                                    const uint8_t *data, uint8_t data_len,
                                    uint32_t request_id, uint8_t response_slot)
{
    if (!data || data_len == 0) {
        return;
    }
    esl_ap_response_t resp = {
        .esl_id = addr ? addr->esl_id : data[1],
        .group_id = group_id,
        .type = data[0],
        .pawr_request_id = request_id,
        .response_slot = response_slot,
    };
    emit(BLE_ESL_AP_EVT_RESPONSE, &resp);
}

static void on_ap_event(void *handler_args, esp_event_base_t base, int32_t id, void *event_data)
{
    (void)handler_args;
    if (base != BLE_ESLP_AP_EVENTS || !s_inited) {
        return;
    }

    switch (id) {
    case FACADE_INTERNAL_PAST_RETRY_EVENT: {
        if (!s_sync_in_progress || s_sync_conn == BLE_CONN_HANDLE_INVALID ||
                !event_data || *(const uint32_t *)event_data != s_sync_retry_epoch) {
            /* A queued tick cannot bypass a newer grace or disconnect wait. */
            break;
        }
        uint16_t conn_handle = s_sync_conn;
        ble_esl_address_t esl_addr = s_sync_esl_addr;
        if (s_sync_retry_attempts >= FACADE_PAST_RETRY_MAX_ATTEMPTS) {
            if (s_sync_lp_params_pending) {
                s_sync_lp_params_pending = false;
                const esp_ble_conn_params_t lp_params = {
                    .itvl_min = FACADE_PAST_WAIT_CONN_ITVL_MIN,
                    .itvl_max = FACADE_PAST_WAIT_CONN_ITVL_MAX,
                    .latency = FACADE_PAST_WAIT_CONN_LATENCY,
                    .supervision_timeout = FACADE_PAST_WAIT_SUPERVISION_TO,
                    .min_ce_len = 0,
                    .max_ce_len = 0,
                };
                esp_err_t upd_ret = esp_ble_conn_update_params(conn_handle, &lp_params);
                if (upd_ret != ESP_OK) {
                    ESP_LOGW(TAG, "Low-power ACL param update failed conn=%u: %s",
                             (unsigned)conn_handle, esp_err_to_name(upd_ret));
                } else {
                    ESP_LOGI(TAG, "Requested low-power ACL params conn=%u (itvl=%u ms latency=%u sup_to=%u ms)",
                             (unsigned)conn_handle,
                             (unsigned)((FACADE_PAST_WAIT_CONN_ITVL_MAX * 5u) / 4u),
                             (unsigned)FACADE_PAST_WAIT_CONN_LATENCY,
                             (unsigned)(FACADE_PAST_WAIT_SUPERVISION_TO * 10u));
                }
                ESP_LOGW(TAG, "PAST set_info x%u done conn=%u; waiting %llu ms (PAI=%llu ms)",
                         (unsigned)s_sync_retry_attempts, (unsigned)conn_handle,
                         (unsigned long long)(FACADE_PAST_CONFIRM_GRACE_US / 1000ULL),
                         (unsigned long long)(FACADE_PAI_US / 1000ULL));
                if (sync_retry_schedule(FACADE_PAST_CONFIRM_GRACE_US) != ESP_OK) {
                    ESP_LOGW(TAG, "Unable to schedule PAST confirmation timeout");
                    sync_wait_clear();
                    emit_synchronized(conn_handle, esl_addr, ESP_FAIL);
                    (void)ble_esl_ap_disconnect(conn_handle);
                }
                break;
            }
            ESP_LOGW(TAG, "PAST confirmation timeout conn=%u after %u attempts",
                     (unsigned)conn_handle, (unsigned)s_sync_retry_attempts);
            sync_wait_clear();
            emit_synchronized(conn_handle, esl_addr, ESP_ERR_TIMEOUT);
            (void)ble_esl_ap_disconnect(conn_handle);
            break;
        }

        if (!s_sync_retry_attempts) {
            ESP_LOGW(TAG, "Image Update Complete: ACL still up conn=%u; fallback to PAST",
                     (unsigned)conn_handle);
        }
        s_sync_retry_attempts++;
        esp_err_t ret = esp_ble_eslp_ap_sync_transfer(conn_handle, 0);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "PAST retry %u/%u failed conn=%u: %s",
                     (unsigned)s_sync_retry_attempts,
                     (unsigned)FACADE_PAST_RETRY_MAX_ATTEMPTS,
                     (unsigned)conn_handle, esp_err_to_name(ret));
        } else {
            ESP_LOGD(TAG, "PAST retry %u/%u accepted conn=%u",
                     (unsigned)s_sync_retry_attempts,
                     (unsigned)FACADE_PAST_RETRY_MAX_ATTEMPTS,
                     (unsigned)conn_handle);
        }

        if (s_sync_retry_attempts >= FACADE_PAST_RETRY_MAX_ATTEMPTS) {
            /* Give the final PAST PDU one retry tick to clear LL before updating ACL params. */
            s_sync_lp_params_pending = true;
        }
        if (sync_retry_schedule(FACADE_PAST_RETRY_INTERVAL_US) != ESP_OK) {
            ESP_LOGW(TAG, "Unable to schedule next PAST retry");
            sync_wait_clear();
            emit_synchronized(conn_handle, esl_addr, ESP_FAIL);
            (void)ble_esl_ap_disconnect(conn_handle);
        }
        break;
    }
    case BLE_ESLP_AP_EVENT_TAG_CONFIGURED: {
        const esp_ble_eslp_ap_tag_configured_t *ev = event_data;
        if (!ev) {
            break;
        }
        facade_tag_t *tag = tag_by_conn(ev->conn_handle);
        if (tag) {
            tag->esl_addr = ev->address;
            tag->has_esl_addr = true;
        }
        ble_esl_ap_configured_t cfg = {
            .conn_handle = ev->conn_handle,
            .status = 0,
        };
        emit(BLE_ESL_AP_EVT_CONFIGURED, &cfg);
        break;
    }
    case BLE_ESLP_AP_EVENT_IMAGE_TRANSFERRED: {
        const esp_ble_eslp_ap_image_transferred_t *ev = event_data;
        if (!ev) {
            break;
        }
        facade_tag_t *tag = tag_by_conn(ev->conn_handle);
        if (tag) {
            tag->image_transferred = ev->status == ESP_OK;
        }
        ble_esl_ap_image_transferred_t xfer = {
            .conn_handle = ev->conn_handle,
            .image_index = ev->image_index,
            .status = ev->status,
        };
        emit(BLE_ESL_AP_EVT_IMAGE_TRANSFERRED, &xfer);
        break;
    }
    case BLE_ESLP_AP_EVENT_SYNC_TRANSFERRED: {
        /* PAST set_info accepted only — not Tag sync confirmation.
         * Wait for TAG_STATE_CHANGED -> SYNCHRONIZED (Tag ACL teardown or
         * decryptable PAwR response). */
        uint16_t conn = BLE_CONN_HANDLE_INVALID;
        if (event_data) {
            conn = *(const uint16_t *)event_data;
        }
        ESP_LOGI(TAG, "PAST set_info accepted conn=%u; waiting for Tag sync confirm",
                 (unsigned)conn);
        break;
    }
    case BLE_ESLP_AP_EVENT_ECP_RESPONSE: {
        const esp_ble_eslp_ap_ecp_response_t *ev = event_data;
        if (!ev || ev->data_len == 0) {
            break;
        }
        facade_tag_t *tag = tag_by_conn(ev->conn_handle);
        uint8_t group = tag && tag->has_esl_addr ? BLE_ESL_ADDR_GROUP_ID(tag->esl_addr) : 0;
        esp_ble_esl_address_t addr = {0};
        if (tag && tag->has_esl_addr) {
            addr = tag->esl_addr;
        }
        emit_response_from_tlvs(group, &addr, ev->data, ev->data_len, 0, 0);
        break;
    }
    case BLE_ESLP_AP_EVENT_ECP_TIMEOUT: {
        const esp_ble_eslp_ap_ecp_timeout_t *ev = event_data;
        if (!ev) {
            break;
        }
        esl_ap_cmd_timeout_t to = {
            .esl_id = ev->esl_id,
            .group_id = ev->group_id,
        };
        emit(BLE_ESL_AP_EVT_CMD_TIMEOUT, &to);
        break;
    }
    case BLE_ESLP_AP_EVENT_PAWR_SUBMITTED:
        emit(BLE_ESL_AP_EVT_PAWR_SUBMITTED, event_data);
        break;
    case BLE_ESLP_AP_EVENT_SUBEV_RESP: {
        const esp_ble_eslp_ap_subev_resp_t *ev = event_data;
        if (!ev || !ev->address_valid || ev->data_len == 0 ||
                ev->subevent != BLE_ESL_ADDR_GROUP_ID(ev->address)) {
            break;
        }
        emit_response_from_tlvs(BLE_ESL_ADDR_GROUP_ID(ev->address), &ev->address,
                                ev->data, ev->data_len, ev->request_id, ev->response_slot);
        break;
    }
    case BLE_ESLP_AP_EVENT_TAG_STATE_CHANGED: {
        const esp_ble_eslp_ap_tag_state_changed_t *ev = event_data;
        if (!ev) {
            break;
        }
        ble_esl_ap_state_changed_t ch = {
            .esl_addr = ev->address,
            .old_state = ev->prev_state,
            .new_state = ev->new_state,
        };
        emit(BLE_ESL_AP_EVT_STATE_CHANGED, &ch);

        /* Only complete an armed PAST wait here. Idle PAwR promotions stay as
         * STATE_CHANGED so inventory ONLINE still requires Ping / provision. */
        if (!s_sync_in_progress) {
            break;
        }
        bool addr_match = sync_wait_matches_addr(&ev->address);
        bool conn_match = (s_sync_conn != BLE_CONN_HANDLE_INVALID &&
                           s_sync_conn == ev->conn_handle);
        if (!addr_match && !conn_match) {
            break;
        }
        if (ev->new_state == BLE_ESLP_STATE_SYNCHRONIZED) {
            uint16_t conn = (ev->conn_handle != BLE_CONN_HANDLE_INVALID)
                            ? ev->conn_handle : s_sync_conn;
            sync_wait_clear();
            emit_synchronized(conn, ev->address, ESP_OK);
        } else if (ev->new_state == BLE_ESLP_STATE_UNSYNCHRONIZED ||
                   ev->new_state == BLE_ESLP_STATE_UNASSOCIATED) {
            ESP_LOGW(TAG, "PAST wait failed: state -> %d", (int)ev->new_state);
            sync_wait_clear();
            emit_synchronized(ev->conn_handle, ev->address, ESP_FAIL);
        }
        break;
    }
    default:
        break;
    }
}

esp_err_t ble_esl_ap_init(const ble_esl_ap_config_t *config)
{
    if (config == NULL || config->callback == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_inited) {
        return ESP_ERR_INVALID_STATE;
    }

    s_cb = config->callback;
    s_pawr = config->pawr_config;
    memset(s_tags, 0, sizeof(s_tags));
    for (int i = 0; i < CONFIG_BLE_ESL_PROFILE_AP_MAX_TAGS; i++) {
        s_tags[i].conn_handle = BLE_CONN_HANDLE_INVALID;
    }

    esp_err_t ret = esp_event_handler_register(BLE_CONN_MGR_EVENTS, ESP_EVENT_ANY_ID,
                                               on_conn_event, NULL);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = esp_event_handler_register(BLE_ESLP_AP_EVENTS, ESP_EVENT_ANY_ID, on_ap_event, NULL);
    if (ret != ESP_OK) {
        (void)esp_event_handler_unregister(BLE_CONN_MGR_EVENTS, ESP_EVENT_ANY_ID, on_conn_event);
        return ret;
    }

    ret = esp_ble_eslp_ap_init();
    if (ret != ESP_OK) {
        (void)esp_event_handler_unregister(BLE_ESLP_AP_EVENTS, ESP_EVENT_ANY_ID, on_ap_event);
        (void)esp_event_handler_unregister(BLE_CONN_MGR_EVENTS, ESP_EVENT_ANY_ID, on_conn_event);
        return ret;
    }

    s_inited = true;
    return ESP_OK;
}

esp_err_t ble_esl_ap_start_scan(void)
{
    /* Disable HCI duplicate filter so a stable public Tag keeps emitting
     * scan_result. Do not stop/restart discovery: that races PAwR on
     * instance 0 and trips pawrBcast_hal_sched_subevent on ESP32-C6. */
    esp_ble_conn_scan_params_t params = {
        .passive = true,
        .filter_duplicates = false,
    };
    (void)esp_ble_conn_scan_params_set(&params);

    if (ble_gap_disc_active()) {
        return ESP_OK;
    }
    return esp_ble_conn_scan_start();
}

esp_err_t ble_esl_ap_stop_scan(void)
{
    return esp_ble_conn_scan_stop();
}

esp_err_t ble_esl_ap_start_pawr(void)
{
    esp_ble_eslp_ap_pawr_config_t cfg = {
        .itvl_min = s_pawr.periodic_adv_interval_min,
        .itvl_max = s_pawr.periodic_adv_interval_max,
        .num_subevents = s_pawr.num_subevents,
        .subevent_interval = s_pawr.subevent_interval,
        .response_slot_delay = s_pawr.response_slot_delay,
        .response_slot_spacing = s_pawr.response_slot_spacing,
        .num_response_slots = s_pawr.num_response_slots,
        .include_tx_power = false,
    };
    esp_err_t ret = esp_ble_eslp_ap_pawr_start(&cfg);
    if (ret == ESP_OK) {
        esp_err_t pwr_ret = esp_ble_tx_power_set_enhanced(ESP_BLE_ENHANCED_PWR_TYPE_ADV, 0, ESP_PWR_LVL_P20);
        if (pwr_ret != ESP_OK) {
            ESP_LOGW(TAG, "Failed to set ADV TX power to +20 dBm: %s", esp_err_to_name(pwr_ret));
        } else {
            ESP_LOGI(TAG, "Set ADV TX power to +20 dBm");
        }
    }
    return ret;
}

esp_err_t ble_esl_ap_stop_pawr(void)
{
    esp_err_t ret = esp_ble_eslp_ap_pawr_stop();
    if (ret == ESP_OK) {
        /* A late connect completion must not re-enable a stopped set. */
        s_ext_adv_paused_for_acl = false;
    }
    return ret;
}

static esp_err_t pause_ext_adv_for_acl_connect(void)
{
    bool active = false;
    esp_err_t ret = esp_ble_conn_adv_is_active(&active);
    if (ret != ESP_OK || !active) {
        return ret;
    }
    /* Keep the C6 ACL workaround limited to extended advertising. The periodic
     * train must keep serving all other Tags throughout the connection. */
    ret = esp_ble_conn_adv_stop();
    if (ret == ESP_OK) {
        s_ext_adv_paused_for_acl = true;
        ESP_LOGI(TAG, "Paused extended advertising for ACL; PAwR unchanged");
    }
    return ret;
}

static void resume_ext_adv_after_acl_connect(void)
{
    if (!s_ext_adv_paused_for_acl) {
        return;
    }
    esp_err_t ret = esp_ble_conn_ext_adv_resume();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Resume extended advertising failed: %s", esp_err_to_name(ret));
        return;
    }
    s_ext_adv_paused_for_acl = false;
    ESP_LOGI(TAG, "Resumed extended advertising after ACL; PAwR unchanged");
}

esp_err_t ble_esl_ap_connect(const uint8_t addr[6], uint8_t addr_type, int32_t duration_ms)
{
    return ble_esl_ap_connect_tracked(addr, addr_type, duration_ms, 0);
}

esp_err_t ble_esl_ap_connect_tracked(const uint8_t addr[6], uint8_t addr_type, int32_t duration_ms,
                                     uint32_t attempt_id)
{
    if (addr == NULL || duration_ms <= 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!begin_acl(addr, addr_type, attempt_id)) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = pause_ext_adv_for_acl_connect();
    if (ret != ESP_OK) {
        (void)take_gap_result(addr, addr_type, attempt_id, false);
        return ret;
    }
    ESP_LOGI(TAG, "ACL connect type=%u %02x:%02x:%02x:%02x:%02x:%02x",
             addr_type, addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);
    ret = attempt_id ? esp_ble_conn_connect_to_addr_tracked(addr, addr_type, duration_ms, attempt_id) :
          esp_ble_conn_connect_to_addr(addr, addr_type, duration_ms);
    if (!attempt_id && ret == ESP_ERR_INVALID_STATE) {
        (void)esp_ble_conn_connect_cancel();
        ret = esp_ble_conn_connect_to_addr(addr, addr_type, duration_ms);
    }
    if (ret != ESP_OK) {
        (void)take_gap_result(addr, addr_type, attempt_id, false);
        resume_ext_adv_after_acl_connect();
    }
    return ret;
}

esp_err_t ble_esl_ap_connect_synced(ble_esl_address_t addr, int32_t pawr_duration_ms, int32_t acl_duration_ms)
{
    if (pawr_duration_ms <= 0 || acl_duration_ms <= 0) {
        return ESP_ERR_INVALID_ARG;
    }

    facade_tag_t *tag = tag_by_esl(addr);
    if (tag == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    if (tag->conn_handle != BLE_CONN_HANDLE_INVALID) {
        /* Provision ACL is still up (Tag waiting for PAST). Re-announce so
         * the app starts OTS on this link instead of waiting for a new CONNECTED. */
        if (!tag->announced || (tag->attempt_id && !release_acl(tag->attempt_id))) {
            return ESP_ERR_INVALID_STATE;
        }
        ESP_LOGI(TAG, "connect_synced: reuse ACL conn=%u", tag->conn_handle);
        tag->attempt_id = 0; /* Reused by an untracked OTS transaction. */
        tag->announced = false;
        maybe_emit_connected(tag);
        return ESP_OK;
    }

    uint8_t subevent = BLE_ESL_ADDR_GROUP_ID(addr);
    if (!begin_acl(tag->ble_addr, tag->ble_addr_type, 0)) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t ret = esp_ble_conn_connect_with_synced(tag->ble_addr, tag->ble_addr_type, subevent,
                                                     pawr_duration_ms);
    if (ret == ESP_ERR_INVALID_STATE) {
        /* A previous initiator can still own the single GAP connect procedure. */
        ESP_LOGW(TAG, "PAwR connect_synced busy, cancel leftover GAP then retry");
        (void)esp_ble_conn_connect_cancel();
        ret = esp_ble_conn_connect_with_synced(tag->ble_addr, tag->ble_addr_type, subevent,
                                               pawr_duration_ms);
    }
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "PAwR connect_synced failed (%s), fallback ACL", esp_err_to_name(ret));
        (void)take_gap_result(tag->ble_addr, tag->ble_addr_type, 0, false);
        return ble_esl_ap_connect(tag->ble_addr, tag->ble_addr_type, acl_duration_ms);
    }
    return ret;
}

esp_err_t ble_esl_ap_disconnect(uint16_t conn_handle)
{
    return esp_ble_conn_disconnect_by_handle(conn_handle);
}

void ble_esl_ap_abort_tag_connections(void)
{
    acl_attempt_t attempt = current_acl();
    if (attempt.id || attempt.retiring) {
        /* The image watchdog does not own a tracked recovery/provision ACL. */
        return;
    }
    (void)take_gap_result(attempt.peer.val, attempt.peer.type, 0, false);
    (void)esp_ble_conn_connect_cancel();

    /* Tag may already hold ACL while host still thinks connect is in progress
     * (missed AUX_CONNECT_RSP). Cancel does not drop that link. */
    if (attempt.pending) {
        struct ble_gap_conn_desc desc;
        ble_addr_t a = attempt.peer;
        static const uint8_t k_types[] = {
            BLE_ADDR_PUBLIC, BLE_ADDR_RANDOM, BLE_ADDR_PUBLIC_ID, BLE_ADDR_RANDOM_ID
        };
        bool found = (ble_gap_conn_find_by_addr(&a, &desc) == 0);
        for (size_t i = 0; !found && i < sizeof(k_types); i++) {
            a.type = k_types[i];
            found = (ble_gap_conn_find_by_addr(&a, &desc) == 0);
        }
        if (found) {
            ESP_LOGW(TAG, "Abort: terminate leftover ACL conn=%u", desc.conn_handle);
            (void)ble_gap_terminate(desc.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
    }

    resume_ext_adv_after_acl_connect();
    for (int i = 0; i < CONFIG_BLE_ESL_PROFILE_AP_MAX_TAGS; i++) {
        if (s_tags[i].used && s_tags[i].conn_handle != BLE_CONN_HANDLE_INVALID) {
            (void)esp_ble_conn_disconnect_by_handle(s_tags[i].conn_handle);
        }
    }
}

static esp_err_t lookup_esl_characteristic(uint16_t conn_handle, uint16_t uuid)
{
    uint16_t handle;
    return esp_ble_conn_get_peer_chr_handle(conn_handle,
    BLE_CONN_UUID_TYPE_16, (esp_ble_conn_uuid_t) {
        .uuid16 = BLE_ESL_UUID16
    },
    BLE_CONN_UUID_TYPE_16, (esp_ble_conn_uuid_t) {
        .uuid16 = uuid
    },
    &handle);
}

esp_err_t ble_esl_ap_read_info(uint16_t conn_handle)
{
    facade_tag_t *tag = tag_by_conn(conn_handle);
    if (!tag) {
        return ESP_ERR_NOT_FOUND;
    }
    ble_esl_ap_esl_info_t out = {
        .conn_handle = conn_handle,
        .attempt_id = tag->attempt_id,
    };
    memcpy(out.addr, tag->ble_addr, sizeof(out.addr));
    esp_ble_eslp_ap_tag_info_t info = {0};
    esp_err_t ret = esp_ble_eslp_ap_read_info(conn_handle, &info);
    out.supported = (info.has_display_info ? ESL_PRODUCT_CAP_DISPLAY : 0) |
                    (info.has_led_info ? ESL_PRODUCT_CAP_LED : 0) |
                    (info.has_sensor_info ? ESL_PRODUCT_CAP_SENSOR : 0) |
                    (info.has_image_info ? ESL_PRODUCT_CAP_IMAGE : 0);
    out.num_displays = info.num_displays;
    out.max_image_index = info.image_info.max_image_index;

    /* The Profile also counts DIS PnP ID as a successful read. Only mark an
     * unread optional characteristic absent if discovery confirms it. Check
     * the mandatory control point last: disconnect also returns NOT_FOUND. */
    static const struct {
        uint8_t bit;
        uint16_t uuid;
    } optional[] = {
        { ESL_PRODUCT_CAP_DISPLAY, BLE_ESL_CHR_UUID16_DISPLAY_INFO },
        { ESL_PRODUCT_CAP_LED, BLE_ESL_CHR_UUID16_LED_INFO },
        { ESL_PRODUCT_CAP_SENSOR, BLE_ESL_CHR_UUID16_SENSOR_INFO },
        { ESL_PRODUCT_CAP_IMAGE, BLE_ESL_CHR_UUID16_IMAGE_INFO },
    };
    uint8_t absent = 0;
    for (size_t i = 0; i < sizeof(optional) / sizeof(optional[0]); ++i) {
        if (!(out.supported & optional[i].bit) &&
                lookup_esl_characteristic(conn_handle, optional[i].uuid) == ESP_ERR_NOT_FOUND) {
            absent |= optional[i].bit;
        }
    }
    out.known = out.supported;
    if (absent && lookup_esl_characteristic(conn_handle, BLE_ESL_CHR_UUID16_ECP) == ESP_OK) {
        out.known |= absent;
    }
    /* Always deliver ESL_INFO so provision can continue even if optional chars are missing. */
    emit(BLE_ESL_AP_EVT_ESL_INFO, &out);
    return ret == ESP_ERR_NOT_FOUND ? ESP_OK : ret;
}

esp_err_t ble_esl_ap_configure(uint16_t conn_handle, const ble_esl_ap_esl_config_t *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_ble_eslp_ap_tag_config_t tcfg;
    (void)esp_ble_eslp_ap_tag_config_default(&tcfg);
    tcfg.address.esl_id = cfg->esl_id;
    BLE_ESL_ADDR_SET_GROUP_ID(tcfg.address, cfg->group_id);
    tcfg.ap_sync_key = cfg->ap_sync_key;
    tcfg.resp_key = cfg->resp_key;
    tcfg.subscribe_ecp = true;
    tcfg.send_update_complete = false;

    facade_tag_t *tag = tag_by_conn(conn_handle);
    if (tag) {
        tag->esl_addr = tcfg.address;
        tag->has_esl_addr = true;
    }
    return esp_ble_eslp_ap_configure_tag(conn_handle, &tcfg);
}

esp_err_t ble_esl_ap_transfer_image(const ble_esl_ap_image_transfer_params_t *params)
{
    if (params == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)params->truncate;
    esp_ble_eslp_ap_image_transfer_t xfer = {
        .conn_handle = params->conn_handle,
        .image_index = params->image_index,
        .data = params->data,
        .data_len = params->data_len,
    };
    return esp_ble_eslp_ap_transfer_image(&xfer);
}

esp_err_t ble_esl_ap_synchronize(uint16_t conn_handle)
{
    facade_tag_t *tag = tag_by_conn(conn_handle);
    uint8_t esl_id = tag && tag->has_esl_addr ? tag->esl_addr.esl_id : 0;
    uint8_t group_id = tag && tag->has_esl_addr ? BLE_ESL_ADDR_GROUP_ID(tag->esl_addr) : 0;
    const bool keep_sync = tag && tag->image_transferred && esp_ble_eslp_ap_keeps_sync_without_past(conn_handle);
    if (tag) {
        tag->image_transferred = false;
    }
    ble_esl_address_t esl_addr = {0};
    if (tag && tag->has_esl_addr) {
        esl_addr = tag->esl_addr;
    }

    /* Arm before Update Complete: Tag may drop ACL synchronously on UC. */
    sync_wait_arm(conn_handle, tag);

    esp_err_t ret = esp_ble_eslp_ap_update_complete(esl_id, group_id);
    if (ret != ESP_OK) {
        sync_wait_clear();
        return ret;
    }

    /* UC write can complete the wait inline (Tag 0x13 teardown → SYNCHRONIZED). */
    if (!s_sync_in_progress) {
        esp_ble_eslp_state_t st = BLE_ESLP_STATE_UNASSOCIATED;
        if (tag && tag->has_esl_addr &&
                esp_ble_eslp_ap_get_tag_state(&tag->esl_addr, &st) == ESP_OK &&
                st == BLE_ESLP_STATE_SYNCHRONIZED) {
            return ESP_OK;
        }
        return ESP_FAIL;
    }

    esp_ble_eslp_state_t st = BLE_ESLP_STATE_UNASSOCIATED;
    if (tag && tag->has_esl_addr) {
        (void)esp_ble_eslp_ap_get_tag_state(&tag->esl_addr, &st);
    }
    /* Tag already tore down on UC (true keep-sync): wait for confirm only. */
    if (tag_by_conn(conn_handle) == NULL) {
        ESP_LOGI(TAG, "Update Complete conn=%u; ACL already gone, waiting for sync confirm",
                 (unsigned)conn_handle);
        return ESP_OK;
    }

    /* Only a successful image update from Synchronized gets a grace period.
     * This is not a sync confirmation. A real loss (or an older Tag) keeps
     * the ACL open; the timer then starts the normal PAST sequence at #1. */
    if (keep_sync) {
        ret = sync_retry_schedule(FACADE_IMAGE_KEEP_SYNC_GRACE_US);
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "Image Update Complete conn=%u; wait for Tag to drop ACL before PAST",
                     (unsigned)conn_handle);
            return ESP_OK;
        }
        ESP_LOGW(TAG, "Image keep-sync timer failed: %s; send PAST now", esp_err_to_name(ret));
    }

    ret = esp_ble_eslp_ap_sync_transfer(conn_handle, 0);
    if (ret == ESP_OK) {
        /* Update Complete has no readiness response. Retry set_info while the
         * ACL is alive so the Tag can first release its old sync slot and arm
         * PAST reception. TAG_STATE_CHANGED / disconnect cancels this timer. */
        s_sync_retry_attempts = 1;
        ret = sync_retry_schedule(FACADE_PAST_RETRY_INTERVAL_US);
        if (ret == ESP_OK) {
            return ESP_OK;
        }
        ESP_LOGW(TAG, "PAST retry timer start failed: %s", esp_err_to_name(ret));
    }

    sync_wait_clear();

    if (ret == ESP_ERR_NOT_FOUND && tag && tag->has_esl_addr) {
        st = BLE_ESLP_STATE_UNASSOCIATED;
        if (esp_ble_eslp_ap_get_tag_state(&tag->esl_addr, &st) == ESP_OK &&
                st == BLE_ESLP_STATE_SYNCHRONIZED) {
            ESP_LOGI(TAG, "Tag closed conn=%u on Update Complete; profile already SYNCHRONIZED",
                     (unsigned)conn_handle);
            emit_synchronized(conn_handle, esl_addr, ESP_OK);
            return ESP_OK;
        }
        ESP_LOGW(TAG, "sync_transfer NOT_FOUND conn=%u but Tag not SYNCHRONIZED (st=%s)",
                 (unsigned)conn_handle, esp_ble_eslp_state_str(st));
    }

    emit_synchronized(conn_handle, esl_addr, ret);
    return ret;
}

bool ble_esl_ap_synchronize_in_progress(void)
{
    return s_sync_in_progress;
}

esp_err_t ble_esl_ap_write_absolute_time(uint16_t conn_handle)
{
    esp_ble_esl_abs_time_t abs_time = (esp_ble_esl_abs_time_t)esp_log_timestamp();
    esp_ble_conn_data_t buff = {
        .type = BLE_CONN_UUID_TYPE_16,
        .uuid = {
            .uuid16 = BLE_ESL_CHR_UUID16_CURRENT_ABS_TIME,
        },
        .data = (uint8_t *) &abs_time,
        .data_len = sizeof(abs_time),
    };
    esp_err_t ret = esp_ble_conn_write_by_handle(conn_handle, &buff);
    ble_esl_ap_abs_time_written_t ev = {
        .conn_handle = conn_handle,
        .status = ret,
    };
    emit(BLE_ESL_AP_EVT_ABS_TIME_WRITTEN, &ev);
    return ret;
}

esp_err_t ble_esl_ap_unassociate(uint8_t esl_id, uint8_t group_id)
{
    return esp_ble_eslp_ap_unassociate(esl_id, group_id);
}

esp_err_t ble_esl_ap_forget_tag(uint8_t esl_id, uint8_t group_id)
{
    ble_esl_address_t addr = {
        .esl_id = esl_id,
    };
    BLE_ESL_ADDR_SET_GROUP_ID(addr, group_id);

    facade_tag_t *tag = tag_by_esl(addr);
    esp_err_t profile_ret = esp_ble_eslp_ap_forget_tag(esl_id, group_id);
    if (profile_ret != ESP_OK && profile_ret != ESP_ERR_NOT_FOUND) {
        return profile_ret;
    }

    if (sync_wait_matches_addr(&addr)) {
        sync_wait_clear();
    }
    if (tag != NULL) {
        acl_attempt_t attempt = current_acl();
        if ((attempt.pending || attempt.id) && tag->ble_addr_type == attempt.peer.type &&
                addr_eq(tag->ble_addr, attempt.peer.val)) {
            if (attempt.id) {
                ble_esl_ap_abort_attempt(attempt.id);
            } else if (take_gap_result(tag->ble_addr, tag->ble_addr_type, 0, false)) {
                (void)esp_ble_conn_connect_cancel();
                resume_ext_adv_after_acl_connect();
            }
        }
        tag_release(tag);
        ESP_LOGI(TAG, "Released Tag slot esl_id=%u group=%u", esl_id, group_id);
        return ESP_OK;
    }

    return profile_ret;
}

esp_err_t ble_esl_ap_led_control(uint8_t esl_id, uint8_t group_id, uint8_t led_index,
                                 const esl_ap_led_settings_t *led)
{
    return esp_ble_eslp_ap_led_control(esl_id, group_id, led_index, led);
}

esp_err_t ble_esl_ap_pawr_command(uint8_t esl_id, uint8_t group_id, uint8_t opcode,
                                  const uint8_t *params, uint8_t params_len, uint32_t request_id)
{
    if (params_len > 0 && params == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t tlv[BLE_ESL_ECP_MAX_SIZE];
    if ((uint16_t)(1 + params_len) > sizeof(tlv)) {
        return ESP_ERR_INVALID_ARG;
    }
    tlv[0] = opcode;
    if (params_len > 0) {
        memcpy(&tlv[1], params, params_len);
    }
    uint8_t tlv_len = (uint8_t)(1 + params_len);
    if (request_id == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t slots = esl_id == BLE_ESL_BROADCAST_ADDRESS ? 0 : 1;
    return esp_ble_eslp_ap_queue_pawr_command_tracked(group_id, tlv, tlv_len, 0, slots, request_id);
}

ble_esl_state_t ble_esl_ap_get_esl_state(ble_esl_address_t addr)
{
    esp_ble_eslp_state_t st = BLE_ESLP_STATE_UNASSOCIATED;
    if (esp_ble_eslp_ap_get_tag_state(&addr, &st) != ESP_OK) {
        return BLE_ESL_STATE_UNASSOCIATED;
    }
    return st;
}

esp_err_t ble_esl_ap_restore_persisted_esl(const ble_esl_ap_persisted_esl_t *info)
{
    if (info == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = esp_ble_eslp_ap_set_ap_sync_key(&info->ap_sync_key);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = esp_ble_eslp_ap_restore_persisted(&info->esl_address, info->ble_addr,
                                            info->ble_addr_type, &info->resp_key);
    if (ret != ESP_OK) {
        return ret;
    }
    facade_tag_t *tag = tag_by_esl(info->esl_address);
    if (!tag) {
        tag = tag_alloc();
    }
    if (tag) {
        tag->esl_addr = info->esl_address;
        tag->has_esl_addr = true;
        memcpy(tag->ble_addr, info->ble_addr, 6);
        tag->ble_addr_type = info->ble_addr_type;
        tag->conn_handle = BLE_CONN_HANDLE_INVALID;
    }
    return ESP_OK;
}
