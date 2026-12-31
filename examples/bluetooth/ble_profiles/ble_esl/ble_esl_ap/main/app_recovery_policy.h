/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Pure-C recovery scan / ONLINE advertising / Ping-retry policy (host-testable).
 */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    APP_RECOVERY_SCAN_IGNORE = 0,
    APP_RECOVERY_SCAN_EXISTING_RECOVERY,
    APP_RECOVERY_SCAN_SUSPECT_UNSYNCHRONIZED,
    APP_RECOVERY_SCAN_SUSPECT_UNASSOCIATED,
} app_recovery_scan_decision_t;

typedef enum {
    APP_RECOVERY_SUSPECT_NONE = 0,
    APP_RECOVERY_SUSPECT_UNSYNCHRONIZED,
    APP_RECOVERY_SUSPECT_UNASSOCIATED,
} app_recovery_suspect_kind_t;

typedef enum {
    APP_RECOVERY_CONFIRM_IGNORE = 0,
    APP_RECOVERY_CONFIRM_CLEAR_SUSPECT,
    APP_RECOVERY_CONFIRM_COUNT_MISS,
    APP_RECOVERY_CONFIRM_CONFIRMED,
} app_recovery_confirm_decision_t;

/** Snapshot of inventory + scan flags for pure policy evaluation. */
typedef struct {
    bool record_valid;
    bool provision_active;
    bool desired_active;
    bool quarantined;
    bool peer_addr_set;
    bool record_generation_valid;
    uint8_t product_state; /* esl_product_state_t numeric */
    bool scan_data_complete;
    bool scan_is_connectable;
    bool scan_advertises_esl_service;
} app_recovery_scan_input_t;

/**
 * Evaluate a scan hit against an inventory identity.
 *
 * product_state values used:
 *   1=RECOVERING, 2=ONLINE, 3=RETRY_WAIT, 4=OFFLINE, 5=QUARANTINED
 */
static inline app_recovery_scan_decision_t
app_recovery_policy_on_scan(const app_recovery_scan_input_t *in)
{
    if (in == NULL || !in->record_valid) {
        return APP_RECOVERY_SCAN_IGNORE;
    }
    if (!in->provision_active || !in->desired_active || in->quarantined ||
            !in->peer_addr_set || !in->record_generation_valid) {
        return APP_RECOVERY_SCAN_IGNORE;
    }
    if (!in->scan_data_complete || !in->scan_is_connectable) {
        return APP_RECOVERY_SCAN_IGNORE;
    }

    /* Existing recovery-eligible states: RECOVERING / RETRY_WAIT / OFFLINE */
    if (in->product_state == 1 || in->product_state == 3 || in->product_state == 4) {
        /* Unassociated advertising must not enter Absolute-Time/PAST fast path. */
        if (in->scan_advertises_esl_service) {
            return APP_RECOVERY_SCAN_SUSPECT_UNASSOCIATED;
        }
        return APP_RECOVERY_SCAN_EXISTING_RECOVERY;
    }

    /* ONLINE: only UUID advertising needs a cross-check. */
    if (in->product_state == 2) {
        if (in->scan_advertises_esl_service) {
            return APP_RECOVERY_SCAN_SUSPECT_UNASSOCIATED;
        }
        return APP_RECOVERY_SCAN_SUSPECT_UNSYNCHRONIZED;
    }

    return APP_RECOVERY_SCAN_IGNORE;
}

/* Only a complete, connectable non-ESL-UUID report can arm an ACL.
 * Allow two 20 s advertising intervals plus scheduling slack. */
#define APP_RECOVERY_ADV_TTL_US 45000000LL

typedef struct {
    uint32_t generation;
    int64_t expires_us;
} app_recovery_adv_t;

static inline void app_recovery_note_adv(app_recovery_adv_t *adv, uint32_t generation, int64_t now_us)
{
    adv->generation = generation;
    adv->expires_us = now_us + APP_RECOVERY_ADV_TTL_US;
}

static inline bool app_recovery_adv_valid(const app_recovery_adv_t *adv, uint32_t generation, int64_t now_us)
{
    return generation != 0 && adv->generation == generation && now_us < adv->expires_us;
}

static inline bool app_recovery_take_adv(app_recovery_adv_t *adv, uint32_t generation, int64_t now_us)
{
    bool valid = app_recovery_adv_valid(adv, generation, now_us);
    adv->expires_us = 0;
    return valid;
}

typedef struct {
    bool advertising_suspect;
    app_recovery_suspect_kind_t kind;
    uint8_t adv_observations;
    bool ping_pending;
    uint8_t confirm_misses;
    uint32_t suspect_token;
    uint32_t record_generation;
    int64_t suspect_deadline_us;
    int64_t verify_due_us;
} app_recovery_suspect_state_t;

#define APP_RECOVERY_CONFIRM_MISS_NEED   2
#define APP_RECOVERY_CONFIRM_ADV_NEED    2
#define APP_RECOVERY_PING_GUARD_MS       (BLE_ESL_AP_SUBMIT_MS + BLE_ESL_AP_RESPONSE_MS)
/* Leave room for both verify attempts and another advertising observation. */
#define APP_RECOVERY_CONFIRM_WINDOW_US \
    (APP_RECOVERY_CONFIRM_MISS_NEED * APP_RECOVERY_PING_GUARD_MS * 1000LL + 30000000LL)

/* Queue residence is not radio time. Allow a missed DATA_REQ before submission;
 * once accepted, the controller may be preparing the next periodic event.
 * Only a submitted Ping without a reply consumes one of the three tries. */
#define APP_RECOVERY_SUBMIT_GUARD_MS    BLE_ESL_AP_SUBMIT_MS
#define APP_RECOVERY_RESPONSE_GUARD_MS  BLE_ESL_AP_RESPONSE_MS
#define APP_RECOVERY_PING_MAX_TRIES      3

typedef enum {
    APP_RECOVERY_PING_ACT_ONLINE = 0,
    APP_RECOVERY_PING_ACT_RETRY,
    APP_RECOVERY_PING_ACT_GIVE_UP,
} app_recovery_ping_action_t;

/**
 * Classify a recovery Ping completion.
 * @param success    true if Basic State / expected response arrived
 * @param tries_done consecutive controller-accepted Pings with no valid response
 */
static inline app_recovery_ping_action_t
app_recovery_policy_on_ping_result(bool success, uint8_t tries_done)
{
    if (success) {
        return APP_RECOVERY_PING_ACT_ONLINE;
    }
    if (tries_done < APP_RECOVERY_PING_MAX_TRIES) {
        return APP_RECOVERY_PING_ACT_RETRY;
    }
    return APP_RECOVERY_PING_ACT_GIVE_UP;
}

static inline void app_recovery_suspect_clear(app_recovery_suspect_state_t *s)
{
    if (s == NULL) {
        return;
    }
    *s = (app_recovery_suspect_state_t) {
        0
    };
}

/**
 * Observe a new suspect advertising hit. Returns true if a verify Ping should
 * be submitted now (first observation or after a completed miss cycle).
 */
static inline bool
app_recovery_suspect_on_adv(app_recovery_suspect_state_t *s,
                            app_recovery_suspect_kind_t kind,
                            int64_t now_us,
                            uint32_t record_generation)
{
    if (s == NULL) {
        return false;
    }
    if (s->advertising_suspect && (s->kind != kind || s->record_generation != record_generation)) {
        app_recovery_suspect_clear(s);
    }
    if (s->advertising_suspect && s->suspect_deadline_us > 0 &&
            now_us >= s->suspect_deadline_us) {
        app_recovery_suspect_clear(s);
    }

    if (!s->advertising_suspect) {
        s->advertising_suspect = true;
        s->kind = kind;
        s->adv_observations = 1;
        s->ping_pending = false;
        s->confirm_misses = 0;
        s->record_generation = record_generation;
        s->suspect_deadline_us = now_us + APP_RECOVERY_CONFIRM_WINDOW_US;
        return true; /* submit first verify ping */
    }

    if (s->adv_observations < 255) {
        s->adv_observations++;
    }
    /* Do not re-submit while a ping is outstanding. */
    if (s->ping_pending) {
        return false;
    }
    /* After a counted miss, allow another verify ping within the window. */
    return s->confirm_misses < APP_RECOVERY_CONFIRM_MISS_NEED;
}

/**
 * Classify a verify-ping completion.
 * @param radio_timeout true only when the ping was successfully sent but no
 *        valid Response-Key/EAD response arrived (not queue busy/cancel).
 */
static inline app_recovery_confirm_decision_t
app_recovery_suspect_on_ping_result(app_recovery_suspect_state_t *s,
                                    uint32_t token,
                                    bool still_online,
                                    bool radio_timeout,
                                    bool success,
                                    int64_t now_us)
{
    if (s == NULL || !s->advertising_suspect) {
        return APP_RECOVERY_CONFIRM_IGNORE;
    }
    if (!s->ping_pending || token != s->suspect_token || !still_online) {
        return APP_RECOVERY_CONFIRM_IGNORE;
    }
    if (s->suspect_deadline_us > 0 && now_us >= s->suspect_deadline_us) {
        app_recovery_suspect_clear(s);
        return APP_RECOVERY_CONFIRM_CLEAR_SUSPECT;
    }

    s->ping_pending = false;

    if (success) {
        app_recovery_suspect_clear(s);
        return APP_RECOVERY_CONFIRM_CLEAR_SUSPECT;
    }
    if (!radio_timeout) {
        /* queue busy / cancel / internal — do not count as radio miss */
        return APP_RECOVERY_CONFIRM_IGNORE;
    }

    if (s->confirm_misses < 255) {
        s->confirm_misses++;
    }
    if (s->adv_observations >= APP_RECOVERY_CONFIRM_ADV_NEED &&
            s->confirm_misses >= APP_RECOVERY_CONFIRM_MISS_NEED) {
        return APP_RECOVERY_CONFIRM_CONFIRMED;
    }
    return APP_RECOVERY_CONFIRM_COUNT_MISS;
}

#ifdef __cplusplus
}
#endif
