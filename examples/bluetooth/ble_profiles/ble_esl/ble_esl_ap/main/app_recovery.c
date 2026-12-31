/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Hard-reboot recovery coordinator:
 * scan → ACL + bond encrypt → Absolute Time → Update Complete + PAST →
 * ACL drop → per-Tag Ping confirmation. Only the ACL is serialized;
 * each group can send several unicast Pings in one payload. ONLINE requires a reply.
 */

#include "app_recovery.h"

#include <inttypes.h>
#include <string.h>
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "host/ble_gap.h"
#include "ble_esl_common.h"
#include "app_inventory.h"
#include "app_esl_ap.h"
#include "esl_ap_arbiter.h"
#include "app_recovery_policy.h"
#include "app_gateway.h"
#include "sdkconfig.h"

#if CONFIG_ESL_AP_MODE_WITH_APP
#define APP_RECOVERY_HAS_GATEWAY 1
#else
#define APP_RECOVERY_HAS_GATEWAY 0
#endif

static const char *TAG = "app_recovery";

#define APP_RECOVERY_FIRST_ROUND_MS     480000u
#define APP_RECOVERY_CONNECT_TIMEOUT_MS (BLE_ESL_AP_ACL_CONNECT_TIMEOUT_MS + 10000u)
#define APP_RECOVERY_PREPARE_TIMEOUT_MS 20000u
#define APP_RECOVERY_WRITE_TIMEOUT_MS   60000u
/* Two intervals plus the facade's 5 s ACL-drop margin and the PAST burst. */
#define APP_RECOVERY_SYNC_TIMEOUT_MS    ((uint32_t)((BLE_ESL_AP_SYNC_BUDGET_US + 999ULL) / 1000ULL))
/* After reboot the Tag stays on the old train until its 163.84 s sync timeout. */
#define APP_RECOVERY_BOOT_SCAN_MS       170000u
#define APP_RECOVERY_BACKOFF_MIN_MS     5000u
#define APP_RECOVERY_BACKOFF_MAX_MS     300000u  /* 5 min */
#define APP_RECOVERY_TICK_MS            200u
/* Periodic discovery restart so controller scan state cannot permanently hide
 * a known TAG that starts advertising after reboot. */
#define APP_RECOVERY_SCAN_REFRESH_MS    10000u

_Static_assert(CONFIG_ESL_AP_PAWR_NUM_SUBEVENTS <= ESL_AP_ARBITER_MAX_GROUPS,
               "Each PAwR subevent needs an arbiter group");
#ifndef ESL_AP_ARBITER_HOST_TEST
_Static_assert(CONFIG_ESL_AP_PAWR_NUM_SUBEVENTS <= CONFIG_BLE_ESL_PROFILE_AP_MAX_SUBEVENTS,
               "PAwR groups exceed the configured ESL Profile capacity");
_Static_assert(CONFIG_ESL_AP_PAWR_NUM_SUBEVENTS <= CONFIG_BLE_CONN_MGR_PAWR_MAX_SUBEV_SET,
               "The connection manager must serve a DATA_REQ covering all PAwR groups");
_Static_assert(CONFIG_ESL_AP_DEFAULT_GROUP_ID < CONFIG_ESL_AP_PAWR_NUM_SUBEVENTS,
               "Default ESL group must be a configured PAwR subevent");
#endif

static const uint8_t ping_batch_limit = CONFIG_ESL_AP_PAWR_NUM_RESPONSE_SLOTS < ESL_AP_RECOVERY_BATCH_MAX ?
                                        CONFIG_ESL_AP_PAWR_NUM_RESPONSE_SLOTS : ESL_AP_RECOVERY_BATCH_MAX;

typedef enum {
    HEALTH_IDLE = 0,
    HEALTH_SWEEP,
    HEALTH_DRAINING, /* Controller accepted the tail; wait for replies or timeout. */
} health_phase_t;

typedef struct {
    health_phase_t phase;
    bool pending; /* Coalesce timer triggers without rewinding an active sweep. */
    bool staged_tail;
    uint8_t probe_cursor;
    uint16_t after_probe; /* One past the last staged probe, zero if none. */
    uint16_t next_slot;
    uint16_t after_batch; /* Commit the cursor only on controller acceptance. */
    int64_t retry_us;
} health_round_t;

typedef enum {
    REC_TX_IDLE = 0,
    REC_TX_CONNECTING,
    REC_TX_LINK_PREPARING,
    REC_TX_WRITE_TIME,
    REC_TX_SYNCHRONIZING,
} recovery_tx_phase_t;

typedef enum {
    CONFIRM_IDLE = 0,
    CONFIRM_READY,
    CONFIRM_IN_FLIGHT, /* Arbiter owns queue position, submitted flag and guard. */
    CONFIRM_BACKOFF,   /* Local failure, not a missed response. */
} recovery_confirm_phase_t;

typedef struct {
    recovery_confirm_phase_t phase;
    uint32_t record_generation;
    uint32_t recovery_generation;
    uint32_t request_id;
    uint16_t esl_addr;
    uint8_t group_id;
    bool scan_deferred; /* One opportunity when this queued Ping becomes active. */
    int64_t next_retry_us;
    int64_t acl_started_us;
    int64_t started_us;
    int64_t queued_us;
} recovery_confirm_t;

typedef struct {
    uint64_t boot_id;
    esl_ap_lifecycle_status_t lifecycle;
    bool healthy;
    bool started;
    bool paused;
    bool first_round_done;
    int64_t first_round_deadline_us;
    uint8_t rr_cursor;

    recovery_tx_phase_t tx_phase;
    uint8_t tx_slot;
    uint16_t tx_conn_handle;
    uint8_t tx_peer_addr[6];
    uint32_t tx_attempt_id;
    bool scan_after_failure;
    uint8_t failed_group;
    uint32_t tx_recovery_generation;
    uint32_t tx_record_generation;
    bool tx_past_ok;
    bool tx_disconnected;
    int64_t tx_started_us;
    int64_t tx_deadline_us;
    recovery_confirm_t confirm[ESL_PRODUCT_MAX_TAGS];
    health_round_t health[ESL_AP_ARBITER_MAX_GROUPS];
    uint8_t confirm_cursor;
    bool tx_attempted[ESL_PRODUCT_MAX_TAGS];
    app_recovery_adv_t adv[ESL_PRODUCT_MAX_TAGS];
    int64_t boot_scan_until_us;
    app_recovery_suspect_state_t suspect[ESL_PRODUCT_MAX_TAGS];
    int64_t last_scan_refresh_us;

    esp_timer_handle_t tick_timer;
    esp_timer_handle_t connect_timer;
} app_recovery_ctx_t;

static app_recovery_ctx_t s_rec;

static bool peer_addr_is_set(const uint8_t addr[6])
{
    static const uint8_t zero[6] = { 0 };
    return memcmp(addr, zero, 6) != 0;
}

static int64_t now_us(void)
{
    return esp_timer_get_time();
}

static uint64_t now_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000ULL);
}

/* stop first so scan_suppressed blocks auto-resume between cancel and restart */
static esp_err_t refresh_scan(void)
{
    (void)ble_esl_ap_stop_scan();
    return ble_esl_ap_start_scan();
}

static bool slot_view(uint8_t slot, esl_product_tag_record_t *out)
{
    return app_inventory_tag_view(slot, out);
}

static bool is_quarantined(const esl_product_tag_wire_t *w, const esl_ap_tag_runtime_t *rt)
{
    if (rt->product_state == ESL_PRODUCT_STATE_QUARANTINED) {
        return true;
    }
    return w->quarantine_reason != ESL_PRODUCT_QUARANTINE_NONE &&
           w->quarantine_reason != ESL_PRODUCT_QUARANTINE_INVALID;
}

static bool tag_eligible(const esl_product_tag_record_t *rec)
{
    if (rec == NULL || rec->wire == NULL || rec->rt == NULL) {
        return false;
    }
    if (rec->wire->valid != 1) {
        return false;
    }
    if (rec->wire->provision_phase != ESL_PRODUCT_PHASE_ACTIVE) {
        return false;
    }
    if (rec->wire->desired_state != ESL_PRODUCT_DESIRED_ACTIVE) {
        return false;
    }
    if (is_quarantined(rec->wire, rec->rt)) {
        return false;
    }
    if (!peer_addr_is_set(rec->wire->addr)) {
        return false;
    }
    if (!app_inventory_runtime_generation_valid(rec->slot)) {
        return false;
    }
    return rec->rt->product_state == ESL_PRODUCT_STATE_RECOVERING ||
           rec->rt->product_state == ESL_PRODUCT_STATE_RETRY_WAIT ||
           rec->rt->product_state == ESL_PRODUCT_STATE_OFFLINE;
}

static bool has_recent_adv(const esl_product_tag_record_t *rec)
{
    return app_recovery_adv_valid(&s_rec.adv[rec->slot], rec->rt->bound_record_generation, now_us());
}

static uint32_t backoff_ms_for_retry(uint16_t retry_count)
{
    uint32_t ms = APP_RECOVERY_BACKOFF_MIN_MS;
    for (uint16_t i = 1; i < retry_count && ms < APP_RECOVERY_BACKOFF_MAX_MS; i++) {
        if (ms > APP_RECOVERY_BACKOFF_MAX_MS / 2u) {
            ms = APP_RECOVERY_BACKOFF_MAX_MS;
            break;
        }
        ms *= 2u;
    }
    if (ms > APP_RECOVERY_BACKOFF_MAX_MS) {
        ms = APP_RECOVERY_BACKOFF_MAX_MS;
    }
    return ms;
}

static void emit_summary_changed(void)
{
#if APP_RECOVERY_HAS_GATEWAY
    app_gateway_on_recovery_summary_changed();
#endif
}

static void emit_tag_changed(uint8_t slot)
{
#if APP_RECOVERY_HAS_GATEWAY
    app_gateway_on_tag_recovery_changed(slot);
#else
    (void)slot;
#endif
}

static bool recovery_has_boot_scan_gateway_blocker(void)
{
    if (!s_rec.started || s_rec.paused || now_us() >= s_rec.boot_scan_until_us) {
        return false;
    }
    if (s_rec.lifecycle.lifecycle != ESL_AP_LIFECYCLE_RECOVERING &&
            s_rec.lifecycle.lifecycle != ESL_AP_LIFECYCLE_READY) {
        return false;
    }

    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
        esl_product_tag_record_t view;
        if (!slot_view(i, &view) || !tag_eligible(&view)) {
            continue;
        }
        if (view.rt->product_state == ESL_PRODUCT_STATE_RECOVERING &&
                view.rt->esl_runtime_state == BLE_ESL_STATE_UNSYNCHRONIZED && !has_recent_adv(&view)) {
            return true;
        }
    }
    return false;
}

static void maybe_start_gateway(void)
{
#if APP_RECOVERY_HAS_GATEWAY
    if (app_recovery_blocks_gateway()) {
        ESP_LOGD(TAG, "Defer NUS Gateway during recovery radio protection");
        return;
    }
    if (!app_gateway_is_started()) {
        ESP_LOGI(TAG, "Starting deferred NUS Gateway");
        (void)app_gateway_start();
    }
#else
    (void)0;
#endif
}

static void recompute_health(void)
{
    if (s_rec.lifecycle.lifecycle == ESL_AP_LIFECYCLE_FAILED) {
        s_rec.healthy = false;
        return;
    }

    bool degraded = false;
    bool any_online = false;
    bool any_eligible_pending = false;

    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
        esl_product_tag_record_t view;
        if (!slot_view(i, &view)) {
            continue;
        }
        if (view.wire->provision_phase != ESL_PRODUCT_PHASE_ACTIVE ||
                view.wire->desired_state != ESL_PRODUCT_DESIRED_ACTIVE) {
            continue;
        }
        if (is_quarantined(view.wire, view.rt)) {
            degraded = true;
            continue;
        }
        if (view.rt->product_state == ESL_PRODUCT_STATE_ONLINE && view.rt->time_synced) {
            any_online = true;
            continue;
        }
        if (view.rt->product_state == ESL_PRODUCT_STATE_RECOVERING ||
                view.rt->product_state == ESL_PRODUCT_STATE_RETRY_WAIT ||
                view.rt->product_state == ESL_PRODUCT_STATE_OFFLINE) {
            any_eligible_pending = true;
            degraded = true;
        }
    }

    s_rec.healthy = !degraded;
    (void)any_online;
    (void)any_eligible_pending;
}

static void set_lifecycle(esl_ap_lifecycle_t life, bool retryable, esl_ap_error_code_t err)
{
    if (s_rec.lifecycle.lifecycle == life &&
            s_rec.lifecycle.retryable == retryable &&
            s_rec.lifecycle.error_code == err) {
        return;
    }
    s_rec.lifecycle.lifecycle = life;
    s_rec.lifecycle.retryable = retryable;
    s_rec.lifecycle.error_code = err;
    recompute_health();
    emit_summary_changed();
}

bool app_recovery_tx_busy(void)
{
    return s_rec.tx_phase != REC_TX_IDLE;
}

bool app_recovery_radio_busy(void)
{
    if (app_recovery_tx_busy()) {
        return true;
    }
    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; ++i) {
        recovery_confirm_phase_t phase = s_rec.confirm[i].phase;
        if (!s_rec.paused && (phase == CONFIRM_READY || phase == CONFIRM_IN_FLIGHT)) {
            return true;
        }
    }
    return false;
}

static void update_radio_hold(void)
{
#if APP_RECOVERY_HAS_GATEWAY
    app_gateway_set_pawr_radio_hold(app_recovery_radio_busy());
    /* Hold release alone only restarts advertising if the gateway already
     * started. Boot-deferred NUS must start here or the phone never sees AP. */
    maybe_start_gateway();
#endif
}

static void cancel_confirmation(uint8_t slot, bool resume)
{
    recovery_confirm_t *c = &s_rec.confirm[slot];
    if (c->phase == CONFIRM_IDLE) {
        return;
    }
    uint32_t id = c->request_id;
    uint8_t group = c->group_id;
    /* Cancellation can synchronously call the completion handler. */
    c->request_id = 0;
    c->scan_deferred = false;
    c->phase = resume ? CONFIRM_READY : CONFIRM_IDLE;
    if (id) {
        esl_ap_arbiter_cancel_recovery(group, id);
    }
}

static void clear_tx(void)
{
    s_rec.tx_phase = REC_TX_IDLE;
    s_rec.tx_attempt_id = 0;
    s_rec.tx_slot = 0;
    s_rec.tx_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    memset(s_rec.tx_peer_addr, 0, sizeof(s_rec.tx_peer_addr));
    s_rec.tx_recovery_generation = 0;
    s_rec.tx_record_generation = 0;
    s_rec.tx_past_ok = false;
    s_rec.tx_disconnected = false;
    s_rec.tx_deadline_us = 0;
    update_radio_hold();
    if (s_rec.connect_timer != NULL) {
        esp_timer_stop(s_rec.connect_timer);
    }
}

static void bump_generation_and_invalidate(esl_product_tag_record_t *rec)
{
    rec->rt->recovery_generation++;
    if (rec->rt->recovery_generation == 0) {
        rec->rt->recovery_generation = 1;
    }
    uint16_t esl_addr = app_inventory_esl_addr(rec);
    (void)esl_ap_arbiter_invalidate_generation(rec->wire->group_id, esl_addr,
                                               rec->rt->recovery_generation);
}

static void mark_retry_wait(uint8_t slot, esl_ap_failure_reason_t reason)
{
    esl_product_tag_record_t view;
    if (!slot_view(slot, &view) || !app_inventory_runtime_generation_valid(slot)) {
        return;
    }

    bool ping_failure = reason == ESL_AP_FAIL_PING_TIMEOUT || reason == ESL_AP_FAIL_HEALTH_MISS;
    bool unchanged = ping_failure && view.rt->product_state == ESL_PRODUCT_STATE_OFFLINE &&
                     view.rt->failure_reason == reason;
    view.rt->failure_reason = reason;
    if (!ping_failure) {
        view.rt->time_synced = false;
        view.rt->esl_runtime_state = BLE_ESL_STATE_UNSYNCHRONIZED;
    }
    view.rt->retry_count++;
    s_rec.tx_attempted[slot] = true;

    uint32_t backoff = backoff_ms_for_retry(view.rt->retry_count);
    view.rt->retry_deadline_us = now_us() + (int64_t)backoff * 1000LL;

    if (s_rec.first_round_done || ping_failure) {
        view.rt->product_state = ESL_PRODUCT_STATE_OFFLINE;
    } else {
        view.rt->product_state = ESL_PRODUCT_STATE_RETRY_WAIT;
    }

    ESP_LOGW(TAG, "Tag slot=%u -> %s reason=%u backoff=%u ms gen=%" PRIu32,
             slot,
             view.rt->product_state == ESL_PRODUCT_STATE_OFFLINE ? "OFFLINE" : "RETRY_WAIT",
             (unsigned)reason, backoff, view.rt->recovery_generation);
    if (unchanged) {
        return; /* A failed retry does not change the phone's inventory. */
    }
    recompute_health();
    emit_tag_changed(slot);
}

static bool tx_view(esl_product_tag_record_t *view)
{
    return slot_view(s_rec.tx_slot, view) && tag_eligible(view) &&
           view->rt->bound_record_generation == s_rec.tx_record_generation &&
           view->rt->recovery_generation == s_rec.tx_recovery_generation &&
           memcmp(view->wire->addr, s_rec.tx_peer_addr, 6) == 0;
}

static bool awaiting_connection(void)
{
    return s_rec.tx_phase == REC_TX_CONNECTING || s_rec.tx_phase == REC_TX_LINK_PREPARING;
}

static void fail_acl(esl_ap_failure_reason_t reason)
{
    /* A restored/reprovisioned slot can be internally consistent yet no
     * longer belong to the ACL that just failed. Check before clear_tx(). */
    esl_product_tag_record_t view;
    bool current = tx_view(&view);
    if (current && awaiting_connection()) {
        s_rec.scan_after_failure = true;
        s_rec.failed_group = view.wire->group_id;
    }
    clear_tx();
    if (current) {
        mark_retry_wait(view.slot, reason);
    }
}

static void mark_online(uint8_t slot)
{
    esl_product_tag_record_t view;
    if (!slot_view(slot, &view) || !app_inventory_runtime_generation_valid(slot)) {
        return;
    }

    view.rt->product_state = ESL_PRODUCT_STATE_ONLINE;
    view.rt->time_synced = true;
    view.rt->failure_reason = ESL_AP_FAIL_NONE;
    view.rt->miss_count = 0;
    view.rt->retry_count = 0;
    view.rt->retry_deadline_us = 0;
    view.rt->esl_runtime_state = BLE_ESL_STATE_SYNCHRONIZED;
    view.rt->last_seen_uptime_us = now_us();
    s_rec.tx_attempted[slot] = true;
    s_rec.adv[slot] = (app_recovery_adv_t) {
        0
    };
    app_recovery_suspect_clear(&s_rec.suspect[slot]);

    ESP_LOGI(TAG, "Tag slot=%u ONLINE time_synced gen=%" PRIu32,
             slot, view.rt->recovery_generation);
    recompute_health();
    emit_tag_changed(slot);
}

static void mark_recovering_from_advertising(uint8_t slot)
{
    esl_product_tag_record_t view;
    if (!slot_view(slot, &view) || !app_inventory_runtime_generation_valid(slot)) {
        return;
    }
    /* A fresh broadcast ends a Ping-only outage, not an ACL failure streak. */
    if (view.rt->failure_reason == ESL_AP_FAIL_HEALTH_MISS ||
            view.rt->failure_reason == ESL_AP_FAIL_PING_TIMEOUT) {
        view.rt->retry_count = 0;
    }
    view.rt->product_state = ESL_PRODUCT_STATE_RECOVERING;
    view.rt->retry_deadline_us = 0;
    view.rt->miss_count = 0;
    view.rt->time_synced = false;
    view.rt->failure_reason = ESL_AP_FAIL_ADVERTISING_DETECTED;
    view.rt->esl_runtime_state = BLE_ESL_STATE_UNSYNCHRONIZED;
    app_recovery_suspect_clear(&s_rec.suspect[slot]);

    ESP_LOGI(TAG, "Tag slot=%u RECOVERING (connectable advertising)", slot);
    recompute_health();
    emit_tag_changed(slot);
}

static void mark_quarantine_unassociated(uint8_t slot)
{
    esl_product_tag_record_t view;
    if (!slot_view(slot, &view) || !app_inventory_runtime_generation_valid(slot)) {
        return;
    }

    s_rec.adv[slot] = (app_recovery_adv_t) {
        0
    };
    /* Quarantine owns generation bump because begin_attempt() is not called. */
    cancel_confirmation(slot, false);
    update_radio_hold();
    bump_generation_and_invalidate(&view);
    view.wire->quarantine_reason = ESL_PRODUCT_QUARANTINE_TAG_UNASSOCIATED;
    view.rt->product_state = ESL_PRODUCT_STATE_QUARANTINED;
    view.rt->time_synced = false;
    view.rt->failure_reason = ESL_AP_FAIL_ADVERTISING_DETECTED;
    view.rt->esl_runtime_state = BLE_ESL_STATE_UNASSOCIATED;
    app_recovery_suspect_clear(&s_rec.suspect[slot]);
    (void)app_inventory_save();

    ESP_LOGW(TAG, "Tag slot=%u QUARANTINED tag_unassociated (requires reprovision)", slot);
    recompute_health();
    emit_tag_changed(slot);
}

static esp_err_t submit_verify_ping(uint8_t slot)
{
    esl_product_tag_record_t view;
    app_recovery_suspect_state_t *suspect = &s_rec.suspect[slot];
    if (!slot_view(slot, &view) || !app_inventory_runtime_generation_valid(slot) ||
            view.rt->product_state != ESL_PRODUCT_STATE_ONLINE ||
            view.rt->bound_record_generation != suspect->record_generation) {
        app_recovery_suspect_clear(suspect);
        return ESP_ERR_INVALID_STATE;
    }

    esl_ap_arbiter_request_t req;
    memset(&req, 0, sizeof(req));
    req.request_id = esl_ap_arbiter_next_id();
    req.boot_id = s_rec.boot_id;
    req.recovery_generation = 0; /* verify ping marker while still ONLINE */
    req.record_generation = esl_product_rd_le32(view.wire->record_generation_le);
    req.record_slot = slot;
    req.esl_addr = app_inventory_esl_addr(&view);
    req.group_id = view.wire->group_id;
    req.command_opcode = BLE_ESL_CMD_PING;
    req.expected_response = ESL_AP_EXPECT_BASIC_STATE;
    req.priority = ESL_AP_ARBITER_PRIO_RECOVERY;
    req.guard_timeout_ms = APP_RECOVERY_PING_GUARD_MS;
    req.params_len = 1;
    req.params[0] = view.wire->esl_id;

    /* submit() may synchronously complete a local send failure. */
    suspect->suspect_token = req.request_id;
    suspect->ping_pending = true;
    suspect->verify_due_us = now_us() + APP_RECOVERY_BACKOFF_MIN_MS * 1000LL;
    esp_err_t ret = esl_ap_arbiter_submit(&req);
    if (ret != ESP_OK) {
        suspect->ping_pending = false;
        ESP_LOGD(TAG, "Verify Ping submit deferred slot=%u: %s",
                 slot, esp_err_to_name(ret));
    }
    return ret;
}

static void maybe_finish_first_round(void)
{
    if (s_rec.first_round_done ||
            s_rec.lifecycle.lifecycle != ESL_AP_LIFECYCLE_RECOVERING) {
        return;
    }

    bool budget_expired = now_us() >= s_rec.first_round_deadline_us;
    if (s_rec.tx_phase != REC_TX_IDLE && !budget_expired) {
        return;
    }
    bool all_attempted = true;
    bool any_eligible = false;

    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
        esl_product_tag_record_t view;
        if (!slot_view(i, &view)) {
            continue;
        }
        if (view.wire->provision_phase != ESL_PRODUCT_PHASE_ACTIVE ||
                view.wire->desired_state != ESL_PRODUCT_DESIRED_ACTIVE ||
                is_quarantined(view.wire, view.rt)) {
            continue;
        }
        any_eligible = true;
        if (view.rt->product_state == ESL_PRODUCT_STATE_ONLINE && view.rt->time_synced) {
            continue;
        }
        if (s_rec.confirm[i].phase != CONFIRM_IDLE ||
                view.rt->failure_reason == ESL_AP_FAIL_ACL_TIMEOUT) {
            all_attempted = false;
            continue;
        }
        if (!s_rec.tx_attempted[i] && view.rt->retry_count == 0) {
            all_attempted = false;
        }
    }

    if (!any_eligible) {
        s_rec.first_round_done = true;
        set_lifecycle(ESL_AP_LIFECYCLE_READY, false, ESL_AP_ERROR_NONE);
        ESP_LOGI(TAG, "First round: no eligible tags -> READY");
        return;
    }

    if (!budget_expired && !all_attempted) {
        return;
    }

    s_rec.first_round_done = true;
    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
        esl_product_tag_record_t view;
        if (!slot_view(i, &view)) {
            continue;
        }
        if (!tag_eligible(&view)) {
            continue;
        }
        if ((s_rec.tx_phase != REC_TX_IDLE && i == s_rec.tx_slot) ||
                view.rt->esl_runtime_state == BLE_ESL_STATE_SYNCHRONIZED) {
            continue;
        }
        if (view.rt->product_state == ESL_PRODUCT_STATE_RECOVERING ||
                view.rt->product_state == ESL_PRODUCT_STATE_RETRY_WAIT) {
            view.rt->product_state = ESL_PRODUCT_STATE_OFFLINE;
            if (view.rt->failure_reason == ESL_AP_FAIL_NONE) {
                view.rt->failure_reason = ESL_AP_FAIL_UNREACHABLE;
            }
            if (view.rt->retry_deadline_us == 0) {
                view.rt->retry_deadline_us =
                    now_us() + (int64_t)APP_RECOVERY_BACKOFF_MIN_MS * 1000LL;
            }
            emit_tag_changed(i);
        }
    }

    set_lifecycle(ESL_AP_LIFECYCLE_READY, false, ESL_AP_ERROR_NONE);
    ESP_LOGI(TAG, "First round done (budget=%d all_attempted=%d) -> READY degraded=%d",
             budget_expired, all_attempted, app_recovery_is_degraded());
}

static void arm_phase_timeout(uint32_t timeout_ms)
{
    s_rec.tx_deadline_us = now_us() + (int64_t)timeout_ms * 1000;
    if (s_rec.connect_timer == NULL) {
        return;
    }
    esp_timer_stop(s_rec.connect_timer);
    esp_timer_start_once(s_rec.connect_timer, (uint64_t)timeout_ms * 1000ULL);
}

static void yield_unsent_health(uint8_t group);

static void begin_attempt(uint8_t slot)
{
    if (s_rec.tx_phase != REC_TX_IDLE) {
        return;
    }
    if (s_rec.paused || app_esl_ap_acl_busy()) {
        return;
    }

    esl_product_tag_record_t view;
    if (!slot_view(slot, &view) || !tag_eligible(&view) || !has_recent_adv(&view)) {
        return;
    }

    if (ble_gap_disc_active()) {
        int rc = ble_gap_disc_cancel();
        if (rc != 0 && rc != BLE_HS_EALREADY) {
            ESP_LOGW(TAG, "disc_cancel before connect failed: %d", rc);
        }
    }

    /* Re-check while still IDLE so acl_busy() cannot see our own TX. */
    int64_t observed_us = s_rec.adv[slot].expires_us - APP_RECOVERY_ADV_TTL_US;
    if (s_rec.paused || app_esl_ap_acl_busy() ||
            !app_recovery_take_adv(&s_rec.adv[slot], view.rt->bound_record_generation, now_us())) {
        return;
    }

    bump_generation_and_invalidate(&view);
    view.rt->product_state = ESL_PRODUCT_STATE_RECOVERING;
    view.rt->time_synced = false;
    view.rt->retry_deadline_us = 0;
    view.rt->failure_reason = ESL_AP_FAIL_NONE;

    s_rec.tx_phase = REC_TX_CONNECTING;
    s_rec.scan_after_failure = false;
    s_rec.tx_attempt_id = esl_ap_arbiter_next_id();
    s_rec.tx_slot = slot;
    s_rec.tx_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    memcpy(s_rec.tx_peer_addr, view.wire->addr, 6);
    s_rec.tx_recovery_generation = view.rt->recovery_generation;
    s_rec.tx_record_generation = esl_product_rd_le32(view.wire->record_generation_le);
    s_rec.tx_past_ok = false;
    s_rec.tx_started_us = now_us();
    update_radio_hold();
    s_rec.tx_attempted[slot] = true;
    s_rec.rr_cursor = (uint8_t)((slot + 1) % ESL_PRODUCT_MAX_TAGS);

    yield_unsent_health(view.wire->group_id);
    uint16_t esl_addr = app_inventory_esl_addr(&view);
    ESP_LOGI(TAG, "Recovery ACL connect slot=%u esl_addr=0x%04x gen=%" PRIu32 " adv_age_ms=%" PRId64,
             slot, esl_addr, view.rt->recovery_generation, (s_rec.tx_started_us - observed_us) / 1000);
    esp_err_t ret = ble_esl_ap_connect_tracked(view.wire->addr, view.wire->addr_type,
                                               BLE_ESL_AP_ACL_CONNECT_TIMEOUT_MS, s_rec.tx_attempt_id);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Recovery connect failed: %s", esp_err_to_name(ret));
        fail_acl(ESL_AP_FAIL_UNREACHABLE);
        maybe_start_gateway();
        maybe_finish_first_round();
        return;
    }
    arm_phase_timeout(APP_RECOVERY_CONNECT_TIMEOUT_MS);
    emit_tag_changed(slot);
}

static bool pawr_group_active(void)
{
    for (uint8_t g = 0; g < ESL_AP_ARBITER_MAX_GROUPS; g++) {
        if (esl_ap_arbiter_group_busy(g, NULL)) {
            return true;
        }
    }
    return false;
}

static int next_acl_slot(void)
{
    /* Neither the boot scan deadline nor a retry timer authorizes an ACL. */
    uint8_t start = s_rec.rr_cursor % ESL_PRODUCT_MAX_TAGS;
    int64_t now = now_us();
    for (uint8_t step = 0; step < ESL_PRODUCT_MAX_TAGS; step++) {
        uint8_t i = (uint8_t)((start + step) % ESL_PRODUCT_MAX_TAGS);
        esl_product_tag_record_t view;
        if (s_rec.confirm[i].phase != CONFIRM_IDLE ||
                !slot_view(i, &view) || !tag_eligible(&view) || !has_recent_adv(&view) ||
                view.rt->retry_deadline_us > now) {
            continue;
        }
        return i;
    }
    return -1;
}

static bool can_overlap_scan(uint8_t group, esl_ap_arbiter_request_t *active, bool *defer);

static void try_schedule_next(void)
{
    if (s_rec.paused || app_esl_ap_acl_busy()) {
        return;
    }
    if (s_rec.lifecycle.lifecycle != ESL_AP_LIFECYCLE_RECOVERING &&
            s_rec.lifecycle.lifecycle != ESL_AP_LIFECYCLE_READY) {
        return;
    }

    int slot = next_acl_slot();
    if (slot >= 0) {
        begin_attempt((uint8_t)slot);
        return;
    }

    maybe_finish_first_round();

    if (s_rec.scan_after_failure) {
        esl_ap_arbiter_request_t active;
        bool defer = false;
        if (ble_gap_disc_active() || !pawr_group_active()) {
            s_rec.scan_after_failure = false; /* normal discovery below */
        } else if (can_overlap_scan(s_rec.failed_group, &active, &defer) && !defer) {
            s_rec.scan_after_failure = false;
            esp_err_t ret = ble_esl_ap_start_scan();
            if (ret == ESP_OK) {
                s_rec.last_scan_refresh_us = now_us();
            }
            ESP_LOGI(TAG, "Recovery scan after ACL failure request=%" PRIu32 " status=%s",
                     active.request_id, esp_err_to_name(ret));
        }
    }

    /* NUS is independent of an in-flight PAwR group; do not wait for idle. */
    maybe_start_gateway();

    if (s_rec.paused || app_esl_ap_pipeline_busy()) {
        return;
    }
    int64_t now = now_us();
    bool due = (s_rec.last_scan_refresh_us == 0) ||
               ((now - s_rec.last_scan_refresh_us) >=
                (int64_t)APP_RECOVERY_SCAN_REFRESH_MS * 1000LL);
    /* Scan stop/start is global and can starve a response slot. A probe
     * only needs its own subevent, even if other groups never go idle. */
    if ((!ble_gap_disc_active() || due) && !pawr_group_active()) {
        if (refresh_scan() == ESP_OK) {
            s_rec.last_scan_refresh_us = now;
        }
    }
}

static bool matching_connection(const ble_esl_ap_conn_info_t *info, esl_product_tag_record_t *view)
{
    return info && awaiting_connection() && info->attempt_id && info->attempt_id == s_rec.tx_attempt_id &&
           info->conn_handle != BLE_HS_CONN_HANDLE_NONE && tx_view(view) &&
           info->addr_type == view->wire->addr_type && !memcmp(info->addr, s_rec.tx_peer_addr, 6) &&
           (s_rec.tx_phase == REC_TX_CONNECTING || info->conn_handle == s_rec.tx_conn_handle);
}

bool app_recovery_matches_connection(const ble_esl_ap_conn_info_t *info)
{
    esl_product_tag_record_t view;
    return matching_connection(info, &view);
}

static void start_link_preparation(uint16_t handle)
{
    s_rec.tx_phase = REC_TX_LINK_PREPARING;
    s_rec.tx_conn_handle = handle;
    arm_phase_timeout(APP_RECOVERY_PREPARE_TIMEOUT_MS);
    ESP_LOGI(TAG, "Recovery preparing slot=%u attempt=%" PRIu32 " conn=%u elapsed_ms=%" PRId64,
             s_rec.tx_slot, s_rec.tx_attempt_id, handle, (now_us() - s_rec.tx_started_us) / 1000);
}

void app_recovery_on_acl_established(const ble_esl_ap_conn_info_t *info)
{
    if (s_rec.tx_phase == REC_TX_CONNECTING && app_recovery_matches_connection(info)) {
        start_link_preparation(info->conn_handle);
    }
}

bool app_recovery_on_connect_failed(const ble_esl_ap_connect_failed_t *info)
{
    esl_product_tag_record_t view;
    if (!info || !awaiting_connection() || !info->attempt_id ||
            info->attempt_id != s_rec.tx_attempt_id || !tx_view(&view) ||
            info->addr_type != view.wire->addr_type || memcmp(info->addr, s_rec.tx_peer_addr, 6) != 0) {
        return false;
    }
    ESP_LOGW(TAG, "Recovery %s failure slot=%u attempt=%" PRIu32 " status=%d elapsed_ms=%" PRId64,
             s_rec.tx_phase == REC_TX_CONNECTING ? "GAP" : "preparation",
             s_rec.tx_slot, info->attempt_id, info->status, (now_us() - s_rec.tx_started_us) / 1000);
    fail_acl(info->status == BLE_HS_ETIMEOUT ? ESL_AP_FAIL_ACL_TIMEOUT : ESL_AP_FAIL_UNREACHABLE);
    try_schedule_next();
    return true;
}

void app_recovery_handle_connect_timeout(void)
{
    /* A timeout posted by the previous phase or ACL may still be queued. */
    if (!s_rec.tx_deadline_us || now_us() < s_rec.tx_deadline_us) {
        return;
    }
    if (awaiting_connection()) {
        esl_product_tag_record_t view;
        uint16_t handle;
        /* NimBLE can already own an ACL before delivering GAP CONNECT.
         * Grant the preparation window once, even if that event is delayed. */
        if (s_rec.tx_phase == REC_TX_CONNECTING && tx_view(&view) &&
                ble_esl_ap_attempt_handle(s_rec.tx_attempt_id, &handle)) {
            start_link_preparation(handle);
            return;
        }
        ESP_LOGW(TAG, "Recovery %s timeout slot=%u attempt=%" PRIu32,
                 s_rec.tx_phase == REC_TX_CONNECTING ? "connect" : "preparation",
                 s_rec.tx_slot, s_rec.tx_attempt_id);
        ble_esl_ap_abort_attempt(s_rec.tx_attempt_id);
        fail_acl(ESL_AP_FAIL_ACL_TIMEOUT);
        maybe_start_gateway();
        maybe_finish_first_round();
        try_schedule_next();
        return;
    }
    if (s_rec.tx_phase == REC_TX_WRITE_TIME) {
        uint8_t slot = s_rec.tx_slot;
        ESP_LOGW(TAG, "Recovery Absolute Time timeout slot=%u", slot);
        if (s_rec.tx_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
            ble_esl_ap_disconnect(s_rec.tx_conn_handle);
        }
        fail_acl(ESL_AP_FAIL_TIME_SYNC_FAILED);
        maybe_finish_first_round();
        try_schedule_next();
        return;
    }
    if (s_rec.tx_phase == REC_TX_SYNCHRONIZING) {
        uint8_t slot = s_rec.tx_slot;
        ESP_LOGW(TAG, "Recovery sync timeout slot=%u", slot);
        if (!s_rec.tx_disconnected && s_rec.tx_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
            ble_esl_ap_disconnect(s_rec.tx_conn_handle);
        }
        fail_acl(ESL_AP_FAIL_PAST_FAILED);
        maybe_finish_first_round();
        try_schedule_next();
    }
}

static void connect_timeout_cb(void *arg)
{
    (void)arg;
    if (!app_esl_ap_post_recovery_connect_timeout()) {
        ESP_LOGW(TAG, "Recovery connect timeout event dropped (queue full)");
    }
}

bool app_recovery_on_abs_time_written(const ble_esl_ap_abs_time_written_t *info)
{
    if (info == NULL) {
        return false;
    }
    uint16_t conn_handle = info->conn_handle;
    esp_err_t status = info->status;
    uint8_t slot = s_rec.tx_slot;

    if (s_rec.tx_phase != REC_TX_WRITE_TIME || s_rec.tx_conn_handle != conn_handle) {
        ESP_LOGD(TAG, "Stale abs-time event conn=%u", conn_handle);
        return false;
    }
    esl_product_tag_record_t view;
    if (!tx_view(&view)) {
        ble_esl_ap_disconnect(conn_handle);
        clear_tx();
        return true;
    }

    if (s_rec.connect_timer != NULL) {
        esp_timer_stop(s_rec.connect_timer);
    }

    if (status != ESP_OK) {
        ESP_LOGW(TAG, "Absolute Time write failed: %s", esp_err_to_name(status));
        esl_ap_failure_reason_t reason = ESL_AP_FAIL_TIME_SYNC_FAILED;
        if (status == ESP_ERR_NOT_ALLOWED || status == ESP_ERR_INVALID_STATE) {
            reason = ESL_AP_FAIL_WRITE_NOT_PERMITTED;
        }
        ble_esl_ap_disconnect(conn_handle);
        fail_acl(reason);
        maybe_finish_first_round();
        try_schedule_next();
        return true;
    }

    ESP_LOGI(TAG, "Absolute Time OK slot=%u; synchronize", slot);
    s_rec.tx_phase = REC_TX_SYNCHRONIZING;
    arm_phase_timeout(APP_RECOVERY_SYNC_TIMEOUT_MS);
    esp_err_t ret = ble_esl_ap_synchronize(conn_handle);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "synchronize failed: %s", esp_err_to_name(ret));
        ble_esl_ap_disconnect(conn_handle);
        fail_acl(ESL_AP_FAIL_PAST_FAILED);
        maybe_finish_first_round();
        try_schedule_next();
    }
    return true;
}

static bool confirmation_valid(uint8_t slot, esl_product_tag_record_t *view)
{
    const recovery_confirm_t *c = &s_rec.confirm[slot];
    return slot_view(slot, view) && tag_eligible(view) &&
           view->rt->product_state == ESL_PRODUCT_STATE_RECOVERING &&
           view->rt->esl_runtime_state == BLE_ESL_STATE_SYNCHRONIZED &&
           view->rt->bound_record_generation == c->record_generation &&
           view->rt->recovery_generation == c->recovery_generation &&
           app_inventory_esl_addr(view) == c->esl_addr;
}

static void defer_recovery_ping(recovery_confirm_t *c)
{
    c->phase = CONFIRM_BACKOFF;
    c->request_id = 0;
    c->scan_deferred = false;
    c->next_retry_us = now_us() + APP_RECOVERY_BACKOFF_MIN_MS * 1000LL;
    update_radio_hold();
}

static esp_err_t send_ping_batch(const esl_ap_arbiter_request_t *active, bool replace);

static void submit_recovery_ping(uint8_t slot)
{
    recovery_confirm_t *c = &s_rec.confirm[slot];
    if (s_rec.paused || c->phase != CONFIRM_READY) {
        return;
    }
    esl_product_tag_record_t view;
    if (!confirmation_valid(slot, &view)) {
        cancel_confirmation(slot, false);
        update_radio_hold();
        return;
    }

    esl_ap_arbiter_request_t req;
    memset(&req, 0, sizeof(req));
    req.request_id = esl_ap_arbiter_next_id();
    req.boot_id = s_rec.boot_id;
    req.recovery_generation = view.rt->recovery_generation;
    req.record_generation = esl_product_rd_le32(view.wire->record_generation_le);
    req.record_slot = slot;
    req.esl_addr = app_inventory_esl_addr(&view);
    req.group_id = view.wire->group_id;
    req.command_opcode = BLE_ESL_CMD_PING;
    req.expected_response = ESL_AP_EXPECT_BASIC_STATE;
    req.priority = ESL_AP_ARBITER_PRIO_RECOVERY;
    req.guard_timeout_ms = APP_RECOVERY_SUBMIT_GUARD_MS;
    req.response_timeout_ms = APP_RECOVERY_RESPONSE_GUARD_MS;
    req.params_len = 1;
    req.params[0] = view.wire->esl_id;

    c->phase = CONFIRM_IN_FLIGHT;
    c->request_id = req.request_id;
    c->queued_us = now_us();
    update_radio_hold();
    yield_unsent_health(req.group_id);
    esp_err_t ret = esl_ap_arbiter_submit(&req);
    if (c->request_id != req.request_id) {
        return; /* Synchronous send failure already handled by completion. */
    }
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Recovery Ping submit failed slot=%u: %s", slot, esp_err_to_name(ret));
        defer_recovery_ping(c);
        return;
    }
    esl_ap_arbiter_request_t active;
    if (esl_ap_arbiter_peek_active(req.group_id, &active) && active.response_timeout_ms &&
            active.priority == ESL_AP_ARBITER_PRIO_RECOVERY && !active.submitted && active.request_id != req.request_id) {
        /* The controller may have consumed the old payload before its event
         * reached us. In that case replacement fails and this Ping stays queued. */
        (void)send_ping_batch(&active, true);
    }
    ESP_LOGI(TAG, "Recovery Ping queued slot=%u esl_addr=0x%04x gen=%" PRIu32
             " request=%" PRIu32 " try=%u/%u submit_guard=%u ms",
             slot, req.esl_addr, req.recovery_generation, req.request_id,
             (unsigned)view.rt->miss_count + 1, (unsigned)APP_RECOVERY_PING_MAX_TRIES,
             (unsigned)req.guard_timeout_ms);
}

static bool needs_recovery_scan(void)
{
    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; ++i) {
        esl_product_tag_record_t view;
        if (s_rec.confirm[i].phase == CONFIRM_IDLE && slot_view(i, &view) && tag_eligible(&view) &&
                view.rt->esl_runtime_state == BLE_ESL_STATE_UNSYNCHRONIZED &&
                !has_recent_adv(&view)) {
            return true;
        }
    }
    return false;
}

/* Give discovery the first round. After the budget expires an absent peer
 * must not suppress periodic checks once discovery is running. */
static bool health_window_open(void)
{
    return !s_rec.paused && !app_esl_ap_pipeline_busy() && next_acl_slot() < 0 &&
           ((s_rec.first_round_done && ble_gap_disc_active()) || !needs_recovery_scan());
}

static bool health_target_valid(uint8_t esl_id, uint8_t group_id, uint8_t slot,
                                uint32_t generation, esl_product_tag_record_t *view)
{
    if (slot >= ESL_PRODUCT_MAX_TAGS || s_rec.confirm[slot].phase != CONFIRM_IDLE ||
            (app_recovery_tx_busy() && s_rec.tx_slot == slot) ||
            !slot_view(slot, view) || !app_inventory_runtime_generation_valid(slot) ||
            view->wire->group_id != group_id || view->wire->esl_id != esl_id ||
            view->rt->bound_record_generation != generation ||
            s_rec.suspect[slot].advertising_suspect ||
            view->rt->esl_runtime_state != BLE_ESL_STATE_SYNCHRONIZED) {
        return false;
    }
    /* Synchronized OFFLINE retry probes follow their own backoff. */
    if (view->rt->product_state != ESL_PRODUCT_STATE_ONLINE) {
        return true;
    }
    int64_t last_seen = view->rt->last_seen_uptime_us;
    if (last_seen > 0 && now_us() - last_seen < BLE_ESL_AP_PAI_MS * 1000LL) {
        ESP_LOGI(TAG, "Health Ping skipped slot=%u reason=recent_response", slot);
        return false;
    }
    return true;
}

/* Recovery owns this group until its confirmation is queued and answered.
 * An ACL still in progress counts too: Health must not be submitted first. */
static bool group_recovery_blocks_health(uint8_t group)
{
    if (s_rec.tx_phase != REC_TX_IDLE) {
        esl_product_tag_record_t view;
        if (slot_view(s_rec.tx_slot, &view) && view.wire->group_id == group) {
            return true;
        }
    }
    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; ++i) {
        recovery_confirm_phase_t phase = s_rec.confirm[i].phase;
        if (s_rec.confirm[i].group_id == group &&
                (phase == CONFIRM_READY || phase == CONFIRM_IN_FLIGHT || phase == CONFIRM_BACKOFF)) {
            return true;
        }
    }
    return false;
}

/* Recheck at dispatch: a queued Ping can outlive its record or idle window. */
static bool health_ping_allowed(uint8_t esl_id, uint8_t group_id, uint8_t slot,
                                uint32_t generation, esl_product_tag_record_t *view)
{
    return health_target_valid(esl_id, group_id, slot, generation, view) &&
           !group_recovery_blocks_health(group_id) &&
           (view->rt->product_state != ESL_PRODUCT_STATE_ONLINE || health_window_open());
}

static bool probe_due(const esl_product_tag_record_t *view, int64_t now)
{
    return view->rt->product_state == ESL_PRODUCT_STATE_OFFLINE &&
           view->rt->esl_runtime_state == BLE_ESL_STATE_SYNCHRONIZED &&
           view->rt->retry_deadline_us > 0 && view->rt->retry_deadline_us <= now &&
           !s_rec.suspect[view->slot].advertising_suspect && tag_eligible(view);
}

static bool batch_health_target(const esl_ap_arbiter_request_t *req)
{
    esl_product_tag_record_t view;
    if (req->boot_id != s_rec.boot_id || group_recovery_blocks_health(req->group_id) ||
            !health_target_valid((uint8_t)req->esl_addr, req->group_id, req->record_slot,
                                 req->record_generation, &view) ||
            view.rt->recovery_generation != req->recovery_generation) {
        return false;
    }
    if (req->offline_probe) {
        return probe_due(&view, now_us());
    }
    return view.wire->provision_phase == ESL_PRODUCT_PHASE_ACTIVE &&
           view.wire->desired_state == ESL_PRODUCT_DESIRED_ACTIVE && !is_quarantined(view.wire, view.rt) &&
           view.rt->product_state == ESL_PRODUCT_STATE_ONLINE && view.rt->time_synced &&
           ble_esl_ap_get_esl_state(esl_product_pack_esl_addr_u16(req->esl_addr)) == BLE_ESL_STATE_SYNCHRONIZED;
}

static bool live_recovery_ping(uint8_t group, esl_ap_arbiter_request_t *active)
{
    if (!esl_ap_arbiter_peek_active(group, active)) {
        return false;
    }
    uint8_t peer = active->record_slot;
    esl_product_tag_record_t view;
    return active->priority == ESL_AP_ARBITER_PRIO_RECOVERY && active->command_opcode == BLE_ESL_CMD_PING &&
           active->recovery_generation && active->boot_id == s_rec.boot_id && peer < ESL_PRODUCT_MAX_TAGS &&
           s_rec.confirm[peer].request_id == active->request_id && confirmation_valid(peer, &view);
}

/* Overlap passive scan with unsubmitted Recovery Pings on any group. A
 * submitted Ping, or any APP, Health or Verify request, still blocks it. */
static bool can_overlap_scan(uint8_t group, esl_ap_arbiter_request_t *active, bool *defer)
{
    *defer = false;
    memset(active, 0, sizeof(*active));
    if (!needs_recovery_scan()) {
        return false;
    }
    for (uint8_t g = 0; g < ESL_AP_ARBITER_MAX_GROUPS; ++g) {
        if (!esl_ap_arbiter_group_busy(g, NULL)) {
            continue;
        }
        esl_ap_arbiter_request_t req;
        if (!live_recovery_ping(g, &req)) {
            return false;
        }
        if (req.submitted || g == group) {
            *active = req;
        }
        if (req.submitted) {
            *defer = true;
        }
    }
    return true;
}

/* Only start stopped discovery at a handoff. Never use the periodic stop/start
 * refresh while confirmations are active, even if the scan start fails.
 * Returns true when this call already started discovery or deferred it. */
static bool resume_scan_before_ping(uint8_t slot)
{
    recovery_confirm_t *c = &s_rec.confirm[slot];
    c->scan_deferred = false;
    if (s_rec.paused || app_esl_ap_acl_busy() || ble_gap_disc_active() || next_acl_slot() >= 0) {
        return false;
    }

    esl_ap_arbiter_request_t active;
    bool busy = pawr_group_active();
    bool defer = false;
    if (busy) {
        if (!can_overlap_scan(c->group_id, &active, &defer)) {
            return false;
        }
        if (defer) {
            /* Protect a submitted response, then try before the next DATA_REQ
             * instead of waiting for every group queue to drain. */
            c->scan_deferred = true;
            ESP_LOGI(TAG, "Recovery scan deferred slot=%u awaiting slot=%u", slot, active.record_slot);
            return true;
        }
    }
    esp_err_t ret = ble_esl_ap_start_scan();
    if (ret == ESP_OK) {
        s_rec.scan_after_failure = false;
        s_rec.last_scan_refresh_us = now_us();
        ESP_LOGI(TAG, "Recovery scan resumed before Ping slot=%u active_request=%" PRIu32,
                 slot, busy ? active.request_id : 0);
    } else {
        ESP_LOGW(TAG, "Recovery scan resume failed slot=%u: %s", slot, esp_err_to_name(ret));
    }
    return true;
}

static void retry_deferred_scans(void)
{
    if (app_esl_ap_acl_busy() || ble_gap_disc_active() || !needs_recovery_scan()) {
        return;
    }
    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; ++i) {
        if (!s_rec.confirm[i].scan_deferred) {
            continue;
        }
        resume_scan_before_ping(i);
        if (ble_gap_disc_active()) {
            return;
        }
    }
}

static void finish_acl_if_ready(void)
{
    if (!s_rec.tx_past_ok || !s_rec.tx_disconnected) {
        return;
    }
    uint8_t slot = s_rec.tx_slot;
    esl_product_tag_record_t view;
    if (!tx_view(&view)) {
        clear_tx();
        return;
    }
    /* Transfer ownership before clearing the ACL so the radio hold never drops. */
    s_rec.confirm[slot] = (recovery_confirm_t) {
        .phase = CONFIRM_READY,
        .record_generation = s_rec.tx_record_generation,
        .recovery_generation = s_rec.tx_recovery_generation,
        .group_id = view.wire->group_id,
        .esl_addr = app_inventory_esl_addr(&view),
        .acl_started_us = s_rec.tx_started_us,
        .started_us = now_us(),
    };
    ESP_LOGI(TAG, "Recovery ACL done slot=%u acl_ms=%" PRId64, slot,
             (s_rec.confirm[slot].started_us - s_rec.tx_started_us) / 1000);
    clear_tx();
    if (!resume_scan_before_ping(slot)) {
        /* Health on this group can hide the first attempt. Retry once it yields. */
        submit_recovery_ping(slot);
        resume_scan_before_ping(slot);
    } else {
        submit_recovery_ping(slot);
    }
    try_schedule_next();
}

/* Called only after a failed enqueue or a successful Profile cancellation.
 * Do not release a batch if DATA_REQ already consumed the payload. */
static void cancel_unsent_health(uint8_t group, uint32_t batch)
{
    esl_ap_arbiter_request_t member;
    while (esl_ap_arbiter_peek_active(group, &member) && member.batch_id == batch &&
            member.priority == ESL_AP_ARBITER_PRIO_HEALTH && !member.submitted) {
        if (esl_ap_arbiter_complete(group, member.esl_addr, member.command_opcode,
                                    member.request_id, ESP_ERR_INVALID_STATE) != ESP_OK) {
            break;
        }
    }
}

static void yield_unsent_health(uint8_t group)
{
    esl_ap_arbiter_request_t active;
    if (group >= CONFIG_ESL_AP_PAWR_NUM_SUBEVENTS ||
            !esl_ap_arbiter_peek_active(group, &active) ||
            active.priority != ESL_AP_ARBITER_PRIO_HEALTH ||
            !active.response_timeout_ms || active.submitted) {
        return;
    }
    if (!esp_ble_eslp_ap_cancel_pawr_command(group, active.batch_id)) {
        return;
    }
    cancel_unsent_health(group, active.batch_id);
    s_rec.health[group].pending = true;
    s_rec.health[group].phase = HEALTH_IDLE;
    s_rec.health[group].retry_us = 0;
    ESP_LOGI(TAG, "Health Ping yielded group=%u batch=%" PRIu32, group, active.batch_id);
}

static esp_err_t send_ping_batch(const esl_ap_arbiter_request_t *active, bool replace)
{
    esl_ap_arbiter_request_t members[ESL_AP_RECOVERY_BATCH_MAX];
    bool health = active->priority == ESL_AP_ARBITER_PRIO_HEALTH;
    uint8_t previous = 0;
    uint8_t group = active->group_id;
    uint32_t id = active->batch_id;
    uint8_t count = esl_ap_arbiter_stage_pings(group, id, ping_batch_limit, members, &previous);
    if (!count || (replace && count == previous)) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t tlvs[2 * ESL_AP_RECOVERY_BATCH_MAX];
    for (uint8_t i = 0; i < count; ++i) {
        uint8_t slot = members[i].record_slot;
        esl_product_tag_record_t view;
        bool valid = health ? batch_health_target(&members[i]) :
                     (slot < ESL_PRODUCT_MAX_TAGS && members[i].boot_id == s_rec.boot_id &&
                      s_rec.confirm[slot].request_id == members[i].request_id && confirmation_valid(slot, &view));
        if (s_rec.paused || !valid) {
            esl_ap_arbiter_rollback_pings(group, id, previous);
            return ESP_ERR_INVALID_STATE;
        }
        tlvs[2 * i] = BLE_ESL_CMD_PING;
        tlvs[2 * i + 1] = (uint8_t)members[i].esl_addr;
    }
    esp_err_t ret = replace ?
                    esp_ble_eslp_ap_replace_pending_pawr_command(group, tlvs, count * 2, 0, count, id) :
                    esp_ble_eslp_ap_queue_pawr_command_tracked(group, tlvs, count * 2, 0, count, id);
    if (ret != ESP_OK) {
        esl_ap_arbiter_rollback_pings(group, id, previous);
        return ret;
    }
    for (uint8_t i = replace ? previous : 0; i < count; ++i) {
        uint8_t slot = members[i].record_slot;
        if (health) {
            ESP_LOGI(TAG, "Health Ping staged group=%u batch=%" PRIu32 " rsp_slot=%u slot=%u esl_id=%u probe=%u",
                     group, id, i, slot, (uint8_t)members[i].esl_addr, members[i].offline_probe);
            continue;
        }
        ESP_LOGI(TAG, "Recovery Ping staged group=%u batch=%" PRIu32 " rsp_slot=%u slot=%u request=%" PRIu32
                 " queue_ms=%" PRId64, group, id, i, slot, members[i].request_id,
                 (now_us() - s_rec.confirm[slot].queued_us) / 1000);
    }
    return ESP_OK;
}

static void arbiter_send_cb(const esl_ap_arbiter_request_t *request)
{
    if (request == NULL) {
        return;
    }
    uint8_t esl_id = (uint8_t)(request->esl_addr & 0xFF);
    uint8_t group_id = request->group_id;
    esp_err_t ret = ESP_ERR_INVALID_ARG;

    if (request->priority == ESL_AP_ARBITER_PRIO_HEALTH && !request->response_timeout_ms) {
        esl_product_tag_record_t view;
        if (request->boot_id != s_rec.boot_id ||
                !health_ping_allowed(esl_id, group_id, request->record_slot, request->record_generation, &view) ||
                view.rt->recovery_generation != request->recovery_generation) {
            /* Local cancellation before controller submission is not a miss. */
            (void)esl_ap_arbiter_complete(group_id, request->esl_addr, request->command_opcode,
                                          request->request_id, ESP_ERR_INVALID_STATE);
            return;
        }
    }

    if (request->response_timeout_ms && request->priority == ESL_AP_ARBITER_PRIO_RECOVERY) {
        uint8_t slot = request->record_slot;
        esl_product_tag_record_t view;
        if (slot >= ESL_PRODUCT_MAX_TAGS || s_rec.paused || request->boot_id != s_rec.boot_id ||
                s_rec.confirm[slot].request_id != request->request_id || !confirmation_valid(slot, &view)) {
            esl_ap_arbiter_cancel_recovery(group_id, request->request_id);
            return;
        }
        /* A failed connection can leave scanning stopped while the previous
         * response is protected. Use this handoff before the next DATA_REQ. */
        if (s_rec.confirm[slot].scan_deferred ||
                (s_rec.scan_after_failure && group_id == s_rec.failed_group)) {
            resume_scan_before_ping(slot);
        }
    }
    /* APP unicast also uses a response timer, but always sends one command. */
    if (request->response_timeout_ms && request->priority != ESL_AP_ARBITER_PRIO_APP) {
        ret = send_ping_batch(request, false);
    } else {
        ret = ble_esl_ap_pawr_command(esl_id, group_id, request->command_opcode,
                                      request->params, request->params_len, request->request_id);
    }

    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "arbiter send failed opcode=0x%02x esl=0x%04x: %s",
                 request->command_opcode, request->esl_addr, esp_err_to_name(ret));
        if (request->priority == ESL_AP_ARBITER_PRIO_HEALTH && request->response_timeout_ms) {
            cancel_unsent_health(group_id, request->batch_id);
            return;
        }
        (void)esl_ap_arbiter_complete(group_id, request->esl_addr,
                                      request->command_opcode, request->request_id, ret);
    }
}

static void arbiter_completion_cb(const esl_ap_arbiter_request_t *request,
                                  const uint8_t *data, uint8_t len, esp_err_t status)
{
    (void)data;
    (void)len;
    if (request == NULL) {
        return;
    }

    if (request->boot_id != 0 && request->boot_id != s_rec.boot_id) {
        ESP_LOGD(TAG, "Ignore arbiter completion from other boot");
        return;
    }
    /* The completed request has already left the arbiter. A Ping that deferred
     * discovery can scan now if no submitted response remains. */
    retry_deferred_scans();

    bool periodic = request->priority == ESL_AP_ARBITER_PRIO_HEALTH && request->response_timeout_ms;
    if (periodic && !request->submitted && status != ESP_OK) {
        /* Leave next_slot unchanged so valid siblings get another chance. */
        s_rec.health[request->group_id].retry_us = now_us() + APP_RECOVERY_BACKOFF_MIN_MS * 1000LL;
    }
    /* A request can expire in the Profile slot without ever reaching the
     * controller. Remove only that request, not a successor in the group. */
    if (!request->submitted && status != ESP_OK && request->batch_id &&
            esp_ble_eslp_ap_cancel_pawr_command(request->group_id, request->batch_id)) {
        /* A member was invalidated before submission. The payload no longer
         * exists: release the other members for re-dispatch without a miss. */
        esl_ap_arbiter_request_t remaining;
        if (periodic) {
            cancel_unsent_health(request->group_id, request->batch_id);
        } else if (esl_ap_arbiter_peek_active(request->group_id, &remaining) &&
                   remaining.batch_id == request->batch_id) {
            esl_ap_arbiter_rollback_pings(request->group_id, request->batch_id, 1);
            esl_ap_arbiter_cancel_recovery(request->group_id, remaining.request_id);
        }
    }
    bool radio_timeout = request->submitted && status == ESP_ERR_TIMEOUT;

    /* ONLINE advertising verify Ping: RECOVERY prio + generation 0. */
    if (request->priority == ESL_AP_ARBITER_PRIO_RECOVERY &&
            request->recovery_generation == 0) {
        uint8_t slot = request->record_slot;
        if (slot >= ESL_PRODUCT_MAX_TAGS) {
            return;
        }
        esl_product_tag_record_t view;
        bool still_online = false;
        if (slot_view(slot, &view) &&
                app_inventory_runtime_generation_valid(slot) &&
                esl_product_rd_le32(view.wire->record_generation_le) ==
                request->record_generation &&
                view.rt->product_state == ESL_PRODUCT_STATE_ONLINE) {
            still_online = true;
        }

        app_recovery_confirm_decision_t dec =
            app_recovery_suspect_on_ping_result(&s_rec.suspect[slot],
                                                request->request_id,
                                                still_online,
                                                radio_timeout,
                                                status == ESP_OK,
                                                now_us());
        if (dec == APP_RECOVERY_CONFIRM_CLEAR_SUSPECT) {
            if (status == ESP_OK) {
                view.rt->miss_count = 0;
                view.rt->last_seen_uptime_us = now_us();
            }
            return;
        }
        if (dec == APP_RECOVERY_CONFIRM_COUNT_MISS) {
            ESP_LOGD(TAG, "Verify Ping miss slot=%u count=%u",
                     slot, s_rec.suspect[slot].confirm_misses);
            return;
        }
        if (dec == APP_RECOVERY_CONFIRM_CONFIRMED) {
            mark_quarantine_unassociated(slot);
        }
        return;
    }

    if (request->priority == ESL_AP_ARBITER_PRIO_APP) {
#if APP_RECOVERY_HAS_GATEWAY
        app_gateway_on_arbiter_complete(request, status);
#endif
        if (status == ESP_OK && request->record_slot < ESL_PRODUCT_MAX_TAGS) {
            esl_product_tag_record_t view;
            if (slot_view(request->record_slot, &view) &&
                    app_inventory_runtime_generation_valid(request->record_slot) &&
                    view.rt->product_state == ESL_PRODUCT_STATE_ONLINE &&
                    esl_product_rd_le32(view.wire->record_generation_le) ==
                    request->record_generation) {
                view.rt->last_seen_uptime_us = now_us();
                view.rt->miss_count = 0;
            }
        }
        return;
    }

    uint8_t slot = request->record_slot;
    if (slot >= ESL_PRODUCT_MAX_TAGS) {
        return;
    }
    bool recovery = request->priority == ESL_AP_ARBITER_PRIO_RECOVERY;
    recovery_confirm_t *c = &s_rec.confirm[slot];
    esl_product_tag_record_t view;
    if (recovery) {
        if (c->phase != CONFIRM_IN_FLIGHT || c->request_id != request->request_id ||
                c->record_generation != request->record_generation ||
                c->recovery_generation != request->recovery_generation || c->esl_addr != request->esl_addr) {
            return;
        }
        c->request_id = 0;
        if (!confirmation_valid(slot, &view)) {
            c->phase = CONFIRM_IDLE;
            update_radio_hold();
            return;
        }
        if (!request->submitted || (status != ESP_OK && !radio_timeout)) {
            if (status == ESP_ERR_TIMEOUT && !request->submitted) {
                ESP_LOGW(TAG, "Recovery Ping submission timeout slot=%u batch=%" PRIu32
                         "; retry without counting a miss", slot, request->batch_id);
            }
            defer_recovery_ping(c);
            return;
        }
    } else if (c->phase != CONFIRM_IDLE || !slot_view(slot, &view) ||
               !app_inventory_runtime_generation_valid(slot) || is_quarantined(view.wire, view.rt) ||
               app_inventory_esl_addr(&view) != request->esl_addr ||
               view.rt->bound_record_generation != request->record_generation ||
               view.rt->recovery_generation != request->recovery_generation ||
               (periodic && (request->offline_probe ? !probe_due(&view, now_us()) :
                             (view.rt->product_state != ESL_PRODUCT_STATE_ONLINE || !view.rt->time_synced))) ||
               view.rt->esl_runtime_state != BLE_ESL_STATE_SYNCHRONIZED) {
        return;
    }

    if (status == ESP_OK) {
        if (view.rt->product_state == ESL_PRODUCT_STATE_ONLINE) {
            view.rt->last_seen_uptime_us = now_us();
            view.rt->miss_count = 0;
            app_recovery_suspect_clear(&s_rec.suspect[slot]);
        } else if (tag_eligible(&view)) {
            mark_online(slot);
        }
    } else if (radio_timeout) {
        if (view.rt->miss_count < APP_RECOVERY_PING_MAX_TRIES) {
            view.rt->miss_count++;
        }
        ESP_LOGW(TAG, "Ping missed slot=%u count=%u/%u", slot, (unsigned)view.rt->miss_count,
                 (unsigned)APP_RECOVERY_PING_MAX_TRIES);
        if (app_recovery_policy_on_ping_result(false, view.rt->miss_count) == APP_RECOVERY_PING_ACT_GIVE_UP) {
            mark_retry_wait(slot, recovery ? ESL_AP_FAIL_PING_TIMEOUT : ESL_AP_FAIL_HEALTH_MISS);
        } else if (recovery) {
            /* The arbiter dispatches queued first attempts before our tick
             * re-enqueues this Tag at the back of the group. */
            c->phase = CONFIRM_READY;
            return;
        }
    }

    if (recovery) {
        int64_t end = now_us();
        ESP_LOGI(TAG, "Recovery done slot=%u gen=%" PRIu32 " result=%s confirm_ms=%" PRId64
                 " total_ms=%" PRId64, slot, c->recovery_generation, status == ESP_OK ? "ONLINE" : "OFFLINE",
                 (end - c->started_us) / 1000, (end - c->acl_started_us) / 1000);
        c->phase = CONFIRM_IDLE;
        update_radio_hold();
        maybe_finish_first_round();
    }
}

static void pump_health_rounds(void);

void app_recovery_handle_tick(void)
{
    /* A saturated event queue may drop the one-shot timer notification. */
    if (s_rec.tx_deadline_us && now_us() >= s_rec.tx_deadline_us) {
        app_recovery_handle_connect_timeout();
    }
    /* Retire obsolete slots before the arbiter can dispatch queued work. */
    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; ++i) {
        esl_product_tag_record_t view;
        if (s_rec.confirm[i].phase != CONFIRM_IDLE && !confirmation_valid(i, &view)) {
            cancel_confirmation(i, false);
            update_radio_hold();
        }
    }
    esl_ap_arbiter_tick(now_ms());

    int64_t now = now_us();
    uint8_t start = s_rec.confirm_cursor;
    for (uint8_t step = 0; !s_rec.paused && step < ESL_PRODUCT_MAX_TAGS; ++step) {
        uint8_t i = (start + step) % ESL_PRODUCT_MAX_TAGS;
        recovery_confirm_t *c = &s_rec.confirm[i];
        if (c->phase == CONFIRM_BACKOFF && now >= c->next_retry_us) {
            c->phase = CONFIRM_READY;
        }
        if (c->phase == CONFIRM_READY) {
            submit_recovery_ping(i);
            s_rec.confirm_cursor = (i + 1) % ESL_PRODUCT_MAX_TAGS;
        }
    }
    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
        app_recovery_suspect_state_t *s = &s_rec.suspect[i];
        if (!s->advertising_suspect) {
            continue;
        }
        if (s->suspect_deadline_us > 0 && now >= s->suspect_deadline_us) {
            app_recovery_suspect_clear(s);
            continue;
        }
        esl_product_tag_record_t view;
        if (!slot_view(i, &view) || view.rt->bound_record_generation != s->record_generation) {
            app_recovery_suspect_clear(s);
            continue;
        }
        if (view.rt->product_state == ESL_PRODUCT_STATE_ONLINE && !s->ping_pending && now >= s->verify_due_us &&
                s->confirm_misses < APP_RECOVERY_CONFIRM_MISS_NEED &&
                !s_rec.paused && !app_esl_ap_pipeline_busy()) {
            (void)submit_verify_ping(i);
        }
    }

    maybe_finish_first_round();
    try_schedule_next();
    pump_health_rounds();
}

static void tick_cb(void *arg)
{
    (void)arg;
    /* Drop quietly if queue is saturated; next periodic tick retries. */
    (void)app_esl_ap_post_recovery_tick();
}

static uint64_t generate_boot_id(void)
{
    uint32_t hi = esp_random();
    uint32_t lo = esp_random();
    uint64_t id = ((uint64_t)hi << 32) | (uint64_t)lo;
    if (id == 0) {
        id = 1;
    }
    return id;
}

esp_err_t app_recovery_init(void)
{
    memset(&s_rec, 0, sizeof(s_rec));
    s_rec.tx_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    s_rec.lifecycle.lifecycle = ESL_AP_LIFECYCLE_BOOTING;
    s_rec.lifecycle.error_code = ESL_AP_ERROR_NONE;
    s_rec.healthy = true;

    esp_err_t ret = esl_ap_arbiter_init(arbiter_completion_cb);
    if (ret != ESP_OK) {
        return ret;
    }
    esl_ap_arbiter_set_send_cb(arbiter_send_cb);

    esp_timer_create_args_t tick_args = {
        .callback = tick_cb,
        .name = "esl_rec_tick",
    };
    ret = esp_timer_create(&tick_args, &s_rec.tick_timer);
    if (ret != ESP_OK) {
        return ret;
    }

    esp_timer_create_args_t conn_args = {
        .callback = connect_timeout_cb,
        .name = "esl_rec_conn",
    };
    ret = esp_timer_create(&conn_args, &s_rec.connect_timer);
    if (ret != ESP_OK) {
        return ret;
    }

    return ESP_OK;
}

esp_err_t app_recovery_start(void)
{
    if (s_rec.lifecycle.lifecycle == ESL_AP_LIFECYCLE_FAILED &&
            !s_rec.lifecycle.retryable) {
        ESP_LOGW(TAG, "Recovery start skipped: lifecycle FAILED");
        return ESP_ERR_INVALID_STATE;
    }

    if (awaiting_connection()) {
        ble_esl_ap_abort_attempt(s_rec.tx_attempt_id);
    }
    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; ++i) {
        cancel_confirmation(i, false);
    }
    s_rec.confirm_cursor = 0;
    memset(s_rec.health, 0, sizeof(s_rec.health));
    s_rec.boot_id = generate_boot_id();
    s_rec.started = true;
    s_rec.first_round_done = false;
    s_rec.scan_after_failure = false;
    s_rec.first_round_deadline_us =
        now_us() + (int64_t)APP_RECOVERY_FIRST_ROUND_MS * 1000LL;
    /* Arm lifecycle + boot-scan window before clear_tx() so deferred NUS
     * stays blocked while unsynchronized Tags still need discovery. */
    s_rec.boot_scan_until_us =
        now_us() + (int64_t)APP_RECOVERY_BOOT_SCAN_MS * 1000LL;
    memset(s_rec.tx_attempted, 0, sizeof(s_rec.tx_attempted));
    memset(s_rec.adv, 0, sizeof(s_rec.adv));
    memset(s_rec.suspect, 0, sizeof(s_rec.suspect));
    set_lifecycle(ESL_AP_LIFECYCLE_RECOVERING, false, ESL_AP_ERROR_NONE);
    clear_tx();
    ESP_LOGI(TAG, "Recovery start boot_id=%016" PRIx64, s_rec.boot_id);
    ESP_LOGI(TAG, "Recovery waiting for connectable advertising (boot scan protection %u ms)",
             (unsigned)APP_RECOVERY_BOOT_SCAN_MS);

    if (s_rec.tick_timer != NULL) {
        esp_timer_stop(s_rec.tick_timer);
        esp_timer_start_periodic(s_rec.tick_timer,
                                 (uint64_t)APP_RECOVERY_TICK_MS * 1000ULL);
    }

    s_rec.last_scan_refresh_us = 0;
    (void)refresh_scan();
    s_rec.last_scan_refresh_us = now_us();
    try_schedule_next();
    maybe_finish_first_round();
    return ESP_OK;
}

static void recovery_storage_failed(esl_ap_error_code_t error)
{
    s_rec.lifecycle.lifecycle = ESL_AP_LIFECYCLE_FAILED;
    s_rec.lifecycle.retryable = false;
    s_rec.lifecycle.error_code = error;
    s_rec.healthy = false;
    ESP_LOGE(TAG, "Lifecycle FAILED: %s", error == ESL_AP_ERROR_INVENTORY_UNREADABLE ?
             "INVENTORY_UNREADABLE" : "KEY_STORE_UNAVAILABLE");
    emit_summary_changed();
}

void app_recovery_set_inventory_unreadable(void)
{
    recovery_storage_failed(ESL_AP_ERROR_INVENTORY_UNREADABLE);
}

void app_recovery_set_key_store_unavailable(void)
{
    recovery_storage_failed(ESL_AP_ERROR_KEY_STORE_UNAVAILABLE);
}

uint64_t app_recovery_boot_id(void)
{
    return s_rec.boot_id;
}

void app_recovery_get_lifecycle_status(esl_ap_lifecycle_status_t *out)
{
    if (out == NULL) {
        return;
    }
    *out = s_rec.lifecycle;
}

bool app_recovery_is_healthy(void)
{
    recompute_health();
    return s_rec.healthy;
}

bool app_recovery_is_degraded(void)
{
    return !app_recovery_is_healthy();
}

bool app_recovery_blocks_gateway(void)
{
    if (s_rec.paused) {
        return false;
    }
    return app_recovery_radio_busy() || recovery_has_boot_scan_gateway_blocker();
}

void app_recovery_set_paused(bool paused)
{
    s_rec.paused = paused;
    if (paused) {
        memset(s_rec.adv, 0, sizeof(s_rec.adv));
        for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
            cancel_confirmation(i, true);
            app_recovery_suspect_clear(&s_rec.suspect[i]);
        }
        /* Drop an in-flight GAP connect so provision/OTS can use the radio. */
        if (awaiting_connection()) {
            ble_esl_ap_abort_attempt(s_rec.tx_attempt_id);
            clear_tx();
        }
    }
    update_radio_hold();
    if (!paused) {
        /* Provision / OTS cancelled discovery; resume so reboot ads are seen. */
        if (refresh_scan() == ESP_OK) {
            s_rec.last_scan_refresh_us = now_us();
        }
        try_schedule_next();
    }
}

bool app_recovery_on_scan(const ble_esl_ap_scan_result_t *scan)
{
    if (scan == NULL || !s_rec.started) {
        return false;
    }
    if (s_rec.lifecycle.lifecycle != ESL_AP_LIFECYCLE_RECOVERING &&
            s_rec.lifecycle.lifecycle != ESL_AP_LIFECYCLE_READY) {
        return false;
    }

    esl_product_tag_record_t *rec = app_inventory_find_by_addr(scan->addr);
    if (rec == NULL) {
        return false;
    }
    if (rec->wire->provision_phase != ESL_PRODUCT_PHASE_ACTIVE) {
        return true; /* inventory identity, but first-config path owns it */
    }

    app_recovery_scan_input_t in = {
        .record_valid = (rec->wire->valid == 1),
        .provision_active = true,
        .desired_active = (rec->wire->desired_state == ESL_PRODUCT_DESIRED_ACTIVE),
        .quarantined = is_quarantined(rec->wire, rec->rt),
        .peer_addr_set = peer_addr_is_set(rec->wire->addr),
        .record_generation_valid = app_inventory_runtime_generation_valid(rec->slot),
        .product_state = (uint8_t)rec->rt->product_state,
        .scan_data_complete = scan->data_complete,
        .scan_is_connectable = scan->is_connectable,
        .scan_advertises_esl_service = scan->advertises_esl_service,
    };

    app_recovery_scan_decision_t decision = app_recovery_policy_on_scan(&in);
    uint8_t slot = rec->slot;
    int64_t now = now_us();
    if (decision == APP_RECOVERY_SCAN_IGNORE || s_rec.paused || slot >= ESL_PRODUCT_MAX_TAGS ||
            rec->wire->addr_type != scan->addr_type || now - scan->observed_us >= APP_RECOVERY_ADV_TTL_US ||
            scan->observed_us <= rec->rt->last_seen_uptime_us) {
        return true;
    }

    if (app_recovery_tx_busy() && s_rec.tx_slot == slot) {
        /* Duplicate reports from the connection attempt must not re-arm it. */
        return true;
    }

    app_recovery_suspect_state_t *suspect = &s_rec.suspect[slot];
    if (decision == APP_RECOVERY_SCAN_SUSPECT_UNASSOCIATED) {
        /* ESL UUID means unassociated, never enter the bonded ACL fast path. */
        s_rec.adv[slot] = (app_recovery_adv_t) {
            0
        };
        (void)app_recovery_suspect_on_adv(suspect, APP_RECOVERY_SUSPECT_UNASSOCIATED,
                                          now, rec->rt->bound_record_generation);
        if ((rec->rt->product_state != ESL_PRODUCT_STATE_ONLINE ||
                suspect->confirm_misses >= APP_RECOVERY_CONFIRM_MISS_NEED) &&
                suspect->adv_observations >= APP_RECOVERY_CONFIRM_ADV_NEED) {
            mark_quarantine_unassociated(slot);
        }
        return true;
    }

    cancel_confirmation(slot, false);
    app_recovery_suspect_clear(suspect);
    app_recovery_note_adv(&s_rec.adv[slot], rec->rt->bound_record_generation, scan->observed_us);
    /* An actual loss overrides Ping-only backoff. Keep ACL failure backoff
     * so repeated reports from an unreachable Tag cannot monopolize GAP. */
    if (rec->rt->esl_runtime_state == BLE_ESL_STATE_SYNCHRONIZED ||
            rec->rt->product_state == ESL_PRODUCT_STATE_ONLINE ||
            (rec->rt->failure_reason == ESL_AP_FAIL_UNREACHABLE && rec->rt->retry_count == 0)) {
        mark_recovering_from_advertising(slot);
    }
    try_schedule_next();
    update_radio_hold();
    return true;
}

bool app_recovery_on_connected(const ble_esl_ap_conn_info_t *info)
{
    esl_product_tag_record_t view;
    if (!matching_connection(info, &view)) {
        return false;
    }

    s_rec.tx_conn_handle = info->conn_handle;
    s_rec.tx_phase = REC_TX_WRITE_TIME;
    arm_phase_timeout(APP_RECOVERY_WRITE_TIMEOUT_MS);
    maybe_start_gateway();

    view.rt->conn_handle = info->conn_handle;
    view.rt->esl_runtime_state = BLE_ESL_STATE_UPDATING;

    ESP_LOGI(TAG, "Recovery connected conn=%u slot=%u; write Absolute Time",
             info->conn_handle, s_rec.tx_slot);

    esp_err_t ret = ble_esl_ap_write_absolute_time(info->conn_handle);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "write_absolute_time failed: %s", esp_err_to_name(ret));
        ble_esl_ap_disconnect(info->conn_handle);
        fail_acl(ESL_AP_FAIL_TIME_SYNC_FAILED);
        maybe_finish_first_round();
        try_schedule_next();
    }
    return true;
}

bool app_recovery_on_disconnected(const ble_esl_ap_disconn_info_t *info)
{
    if (!info || info->attempt_id != s_rec.tx_attempt_id || s_rec.tx_conn_handle == BLE_HS_CONN_HANDLE_NONE ||
            info->conn_handle != s_rec.tx_conn_handle ||
            (peer_addr_is_set(info->addr) && memcmp(info->addr, s_rec.tx_peer_addr, 6) != 0)) {
        return false;
    }

    uint8_t slot = s_rec.tx_slot;

    if (s_rec.tx_phase == REC_TX_SYNCHRONIZING) {
        /* PAST is applied on ACL; Tag only follows PAwR after this drop. */
        s_rec.tx_disconnected = true;
        finish_acl_if_ready();
        return true;
    }

    ESP_LOGW(TAG, "Recovery disconnect mid-ACL phase=%u slot=%u reason=0x%02x",
             (unsigned)s_rec.tx_phase, slot, info->reason);
    fail_acl(ESL_AP_FAIL_UNREACHABLE);
    maybe_finish_first_round();
    try_schedule_next();
    return true;
}

bool app_recovery_on_synchronized(const ble_esl_ap_synchronized_t *info)
{
    if (info == NULL) {
        return false;
    }
    esl_product_tag_record_t view;
    uint16_t addr = esl_product_unpack_esl_addr(info->esl_addr);
    if (s_rec.tx_phase != REC_TX_SYNCHRONIZING || !slot_view(s_rec.tx_slot, &view) ||
            app_inventory_esl_addr(&view) != addr) {
        /* Never let a delayed recovery event fall through to first-config
         * promotion. Image updates own ACTIVE records while paused. */
        for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; ++i) {
            if (slot_view(i, &view) && app_inventory_esl_addr(&view) == addr &&
                    view.wire->provision_phase == ESL_PRODUCT_PHASE_ACTIVE &&
                    (!s_rec.paused || s_rec.confirm[i].phase != CONFIRM_IDLE)) {
                return true;
            }
        }
        return false;
    }
    if (s_rec.tx_past_ok || (info->conn_handle != BLE_HS_CONN_HANDLE_NONE &&
                             info->conn_handle != s_rec.tx_conn_handle)) {
        return true;
    }
    if (!tx_view(&view)) {
        clear_tx();
        return true;
    }

    if (info->status != ESP_OK) {
        uint8_t slot = s_rec.tx_slot;
        ESP_LOGW(TAG, "Recovery PAST/sync failed slot=%u", slot);
        fail_acl(ESL_AP_FAIL_PAST_FAILED);
        maybe_finish_first_round();
        try_schedule_next();
        return true;
    }

    view.rt->esl_runtime_state = BLE_ESL_STATE_SYNCHRONIZED;
    s_rec.adv[s_rec.tx_slot] = (app_recovery_adv_t) {
        0
    };
    view.rt->last_seen_uptime_us = now_us();
    view.rt->miss_count = 0;
    s_rec.tx_past_ok = true;
    finish_acl_if_ready();
    return true;
}

void app_recovery_on_pawr_submitted(const esp_ble_eslp_ap_pawr_submitted_t *event)
{
    esl_ap_arbiter_request_t active;
    if (!event || !esl_ap_arbiter_mark_submitted(event->subevent, event->request_id, now_ms()) ||
            !esl_ap_arbiter_peek_active(event->subevent, &active)) {
        return; /* Delayed event after the guard expired. */
    }
    if (active.response_timeout_ms && active.priority == ESL_AP_ARBITER_PRIO_HEALTH) {
        health_round_t *round = &s_rec.health[event->subevent];
        round->next_slot = round->after_batch;
        if (round->staged_tail) {
            round->phase = HEALTH_DRAINING;
        }
        if (round->after_probe) {
            round->probe_cursor = round->after_probe % ESL_PRODUCT_MAX_TAGS;
        }
        ESP_LOGI(TAG, "Health Ping submitted group=%u batch=%" PRIu32 " next_slot=%u",
                 event->subevent, event->request_id, round->next_slot);
        return;
    }
    if (active.response_timeout_ms && active.priority == ESL_AP_ARBITER_PRIO_RECOVERY) {
        ESP_LOGI(TAG, "Recovery Ping submitted group=%u request=%" PRIu32 " response_guard=%" PRIu32 " ms",
                 event->subevent, event->request_id, active.response_timeout_ms);
        return;
    }
    if ((uint8_t)active.esl_addr != BLE_ESL_BROADCAST_ADDRESS || active.request_id != event->request_id) {
        return;
    }
    ESP_LOGI(TAG, "PAwR broadcast submitted to controller group=%u opcode=0x%02x request=%" PRIu32,
             event->subevent, active.command_opcode, event->request_id);
    (void)esl_ap_arbiter_complete(event->subevent, active.esl_addr, active.command_opcode,
                                  event->request_id, ESP_OK);
}

static void log_pawr_match(const esl_ap_response_t *resp, uint32_t request_id, const char *result)
{
    /* GATT indications carry no PAwR batch ID. */
    if (resp->pawr_request_id) {
        ESP_LOGW(TAG, "PAwR match result=%s esl_id=%u group=%u batch=%" PRIu32 " rsp_slot=%u request=%" PRIu32 " type=%d",
                 result, resp->esl_id, resp->group_id, resp->pawr_request_id, resp->response_slot, request_id, resp->type);
    }
}

void app_recovery_on_pawr_response(const esl_ap_response_t *resp)
{
    if (resp == NULL || resp->esl_id == BLE_ESL_BROADCAST_ADDRESS) {
        return;
    }
    uint16_t esl_addr = (uint16_t)(resp->esl_id | ((uint16_t)resp->group_id << 8));

    esl_ap_arbiter_request_t active;
    if (!esl_ap_arbiter_find_response(resp->group_id, esl_addr, resp->pawr_request_id,
                                      resp->response_slot, &active)) {
        log_pawr_match(resp, 0, "unmatched");
        return;
    }
    if (active.esl_addr != esl_addr ||
            (active.priority != ESL_AP_ARBITER_PRIO_APP && !active.submitted)) {
        log_pawr_match(resp, active.request_id, "inactive");
        return;
    }

    bool match = false;
    switch (active.expected_response) {
    case ESL_AP_EXPECT_BASIC_STATE:
        match = (resp->type == ESL_AP_RESP_BASIC_STATE);
        break;
    case ESL_AP_EXPECT_ERROR_OR_BASIC_STATE:
        match = (resp->type == ESL_AP_RESP_BASIC_STATE ||
                 resp->type == ESL_AP_RESP_ERROR);
        break;
    case ESL_AP_EXPECT_COMMAND_SPECIFIC:
        match = (resp->type == ESL_AP_RESP_LED_STATE ||
                 resp->type == ESL_AP_RESP_DISPLAY_STATE ||
                 resp->type == ESL_AP_RESP_BASIC_STATE ||
                 resp->type == ESL_AP_RESP_ERROR);
        break;
    default:
        break;
    }
    if (!match) {
        log_pawr_match(resp, active.request_id, "unexpected_type");
        return;
    }

    esp_err_t st = (resp->type == ESL_AP_RESP_ERROR) ? ESP_FAIL : ESP_OK;
    esp_err_t ret = esl_ap_arbiter_complete(resp->group_id, esl_addr, active.command_opcode,
                                            active.request_id, st);
    if (ret != ESP_OK) {
        log_pawr_match(resp, active.request_id, "completion_failed");
    }
}

static esl_ap_arbiter_request_t health_request(const esl_product_tag_record_t *view)
{
    return (esl_ap_arbiter_request_t) {
        .boot_id = s_rec.boot_id,
        .recovery_generation = view->rt->recovery_generation,
        .record_generation = view->rt->bound_record_generation,
        .record_slot = view->slot,
        .esl_addr = app_inventory_esl_addr(view),
        .group_id = view->wire->group_id,
        .command_opcode = BLE_ESL_CMD_PING,
        .expected_response = ESL_AP_EXPECT_BASIC_STATE,
        .priority = ESL_AP_ARBITER_PRIO_HEALTH,
        .guard_timeout_ms = APP_RECOVERY_PING_GUARD_MS,
        .params_len = 1,
        .params = {view->wire->esl_id},
    };
}

esp_err_t app_recovery_submit_health_ping(uint8_t esl_id, uint8_t group_id,
                                          uint8_t record_slot, uint32_t record_generation)
{
    esl_product_tag_record_t view;
    if (!health_ping_allowed(esl_id, group_id, record_slot, record_generation, &view)) {
        return ESP_ERR_INVALID_STATE;
    }
    esl_ap_arbiter_request_t req = health_request(&view);
    req.request_id = esl_ap_arbiter_next_id();
    return esl_ap_arbiter_submit(&req);
}

/* Wait for a periodic sweep only when one is configured and has online
 * peers. Otherwise a due probe must be able to run independently. */
static void start_offline_rounds(void)
{
    if (s_rec.paused || !ble_gap_disc_active() || app_esl_ap_pipeline_busy()) {
        return;
    }
    bool online[ESL_AP_ARBITER_MAX_GROUPS] = {0};
    bool due[ESL_AP_ARBITER_MAX_GROUPS] = {0};
    int64_t now = now_us();
    for (unsigned i = 0; i < ESL_PRODUCT_MAX_TAGS; ++i) {
        esl_product_tag_record_t view;
        if (!slot_view(i, &view) || view.wire->group_id >= CONFIG_ESL_AP_PAWR_NUM_SUBEVENTS) {
            continue;
        }
        uint8_t group = view.wire->group_id;
#if CONFIG_ESL_AP_AUTO_PING
        online[group] |= view.rt->product_state == ESL_PRODUCT_STATE_ONLINE;
#endif
        due[group] |= probe_due(&view, now);
    }
    for (unsigned g = 0; g < CONFIG_ESL_AP_PAWR_NUM_SUBEVENTS; ++g) {
        health_round_t *round = &s_rec.health[g];
        if (round->phase == HEALTH_IDLE && !round->pending && !online[g] && due[g]) {
            round->phase = HEALTH_SWEEP;
            round->next_slot = ESL_PRODUCT_MAX_TAGS;
        }
    }
}

static void pump_health_rounds(void)
{
    if (!s_rec.started || s_rec.lifecycle.lifecycle == ESL_AP_LIFECYCLE_FAILED) {
        return;
    }
    start_offline_rounds();
    bool checked_window = false;
    bool window_open = false;
    for (uint8_t group = 0; group < CONFIG_ESL_AP_PAWR_NUM_SUBEVENTS; ++group) {
        health_round_t *round = &s_rec.health[group];
        if (group_recovery_blocks_health(group)) {
            esl_ap_arbiter_request_t blocking;
            yield_unsent_health(group);
            if (esl_ap_arbiter_peek_active(group, &blocking)) {
                continue;
            }
            round->pending = true;
            round->phase = HEALTH_IDLE;
            continue;
        }
        if (round->phase == HEALTH_IDLE) {
            if (!round->pending) {
                continue;
            }
            round->pending = false;
            round->phase = HEALTH_SWEEP;
            round->next_slot = 0;
        }
        esl_ap_arbiter_request_t batch[ESL_AP_RECOVERY_BATCH_MAX];
        esl_ap_arbiter_request_t active;
        if (esl_ap_arbiter_peek_active(group, &active)) {
            /* A record can be removed after staging but before DATA_REQ.
             * Never repack an accepted payload, even if its first Tag left. */
            if (active.priority == ESL_AP_ARBITER_PRIO_HEALTH && active.response_timeout_ms && !active.submitted) {
                uint8_t previous;
                uint8_t count = esl_ap_arbiter_stage_pings(group, active.batch_id, ping_batch_limit, batch, &previous);
                for (uint8_t i = 0; i < count; ++i) {
                    if (s_rec.paused || !batch_health_target(&batch[i])) {
                        if (esp_ble_eslp_ap_cancel_pawr_command(group, active.batch_id)) {
                            cancel_unsent_health(group, active.batch_id);
                        }
                        break;
                    }
                }
            }
            continue;
        }
        if (round->phase == HEALTH_DRAINING) {
            round->phase = HEALTH_IDLE;
            continue;
        }
        if (round->retry_us > now_us()) {
            continue;
        }
        if (!checked_window) {
            window_open = health_window_open();
            checked_window = true;
        }
        if (!window_open) {
            continue;
        }

        bool has_online = false;
        uint8_t count = 0;
        uint16_t slot = round->next_slot;
        for (; slot < ESL_PRODUCT_MAX_TAGS && count < ping_batch_limit; ++slot) {
            esl_product_tag_record_t view;
            if (!slot_view(slot, &view) || view.wire->group_id != group ||
                    view.rt->product_state != ESL_PRODUCT_STATE_ONLINE) {
                continue;
            }
            has_online = true;
            esl_ap_arbiter_request_t req = health_request(&view);
            if (!batch_health_target(&req)) {
                continue;
            }
            batch[count++] = req;
        }
        /* An underfilled ONLINE batch exhausts the sweep's probe opportunity,
         * even if nothing is due yet. A full batch leaves it for the next pass. */
        round->staged_tail = count < ping_batch_limit;
        round->after_probe = 0;
        /* An empty first pass can mean all ONLINE peers were filtered out.
         * Only a full preceding batch or an offline-only group permits a solo probe. */
        bool probe_allowed = count > 0 || round->next_slot > 0 || !has_online;
        if (round->staged_tail && probe_allowed && ble_gap_disc_active()) {
            int64_t now = now_us();
            for (unsigned step = 0; step < ESL_PRODUCT_MAX_TAGS && count < ping_batch_limit; ++step) {
                uint8_t i = (round->probe_cursor + step) % ESL_PRODUCT_MAX_TAGS;
                esl_product_tag_record_t view;
                if (!slot_view(i, &view) || view.wire->group_id != group || !probe_due(&view, now)) {
                    continue;
                }
                esl_ap_arbiter_request_t req = health_request(&view);
                req.offline_probe = true;
                if (batch_health_target(&req)) {
                    batch[count++] = req;
                    round->after_probe = i + 1;
                }
            }
        }
        if (!count) {
            round->phase = HEALTH_IDLE;
            continue;
        }
        for (unsigned i = 0; i < count; ++i) {
            batch[i].request_id = esl_ap_arbiter_next_id();
            batch[i].guard_timeout_ms = APP_RECOVERY_SUBMIT_GUARD_MS;
            batch[i].response_timeout_ms = APP_RECOVERY_RESPONSE_GUARD_MS;
        }
        round->after_batch = slot;
        esp_err_t ret = esl_ap_arbiter_submit_health_batch(batch, count);
        if (ret != ESP_OK) {
            ESP_LOGD(TAG, "Health batch deferred group=%u: %s", group, esp_err_to_name(ret));
        }
    }
}

void app_recovery_start_health_round(void)
{
    for (uint8_t group = 0; group < CONFIG_ESL_AP_PAWR_NUM_SUBEVENTS; ++group) {
        s_rec.health[group].pending = true;
    }
    pump_health_rounds();
}
