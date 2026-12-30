/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "esl_product_types.h"
#include "ble_esl_ap.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t app_recovery_init(void);

/**
 * Start hard-reboot recovery after inventory restore_runtime.
 * Generates boot_id, enters RECOVERING (or READY if no eligible tags).
 */
esp_err_t app_recovery_start(void);

/** Inventory blob unreadable: FAILED(retryable=false, INVENTORY_UNREADABLE). */
void app_recovery_set_inventory_unreadable(void);

/** Do not attempt recovery against an unknown bond set. */
void app_recovery_set_key_store_unavailable(void);

uint64_t app_recovery_boot_id(void);
void app_recovery_get_lifecycle_status(esl_ap_lifecycle_status_t *out);
bool app_recovery_is_healthy(void);
bool app_recovery_is_degraded(void);

/** The single recovery ACL, through both PAST completion and disconnect. */
bool app_recovery_tx_busy(void);

/** ACL or protected confirmation work; excludes local-error backoff. */
bool app_recovery_radio_busy(void);

/** True while NUS must stay stopped to avoid racing recovery PAwR/AUX_CONNECT. */
bool app_recovery_blocks_gateway(void);

/** Pause proactive recovery (provision / unassociate). */
void app_recovery_set_paused(bool paused);

/**
 * Classify advertising from a known identity. Only a fresh connectable
 * Unsynchronized report can authorize a recovery ACL.
 * @return true if recovery consumed the scan (matched inventory identity)
 */
bool app_recovery_on_scan(const ble_esl_ap_scan_result_t *scan);

/** Validate before mutating the application context or inventory. */
bool app_recovery_matches_connection(const ble_esl_ap_conn_info_t *info);
void app_recovery_on_acl_established(const ble_esl_ap_conn_info_t *info);

/**
 * @return true if this connection belongs to the recovery ACL transaction
 */
bool app_recovery_on_connected(const ble_esl_ap_conn_info_t *info);

/** Consume only a GAP failure for the current Recovery connection attempt. */
bool app_recovery_on_connect_failed(const ble_esl_ap_connect_failed_t *info);

/**
 * @return true if disconnect was for the recovery transaction
 */
bool app_recovery_on_disconnected(const ble_esl_ap_disconn_info_t *info);

/**
 * Absolute Time write result for the active recovery tag.
 * @return true if recovery owned this write completion
 */
bool app_recovery_on_abs_time_written(const ble_esl_ap_abs_time_written_t *info);

/**
 * PAST / Update Complete result for the active recovery tag.
 * @return true if recovery owned this synchronize completion
 */
bool app_recovery_on_synchronized(const ble_esl_ap_synchronized_t *info);

/** Feed PAwR responses into the arbiter (call from RESPONSE event path). */
void app_recovery_on_pawr_response(const esl_ap_response_t *resp);

/** Record controller submission for unicast; complete broadcasts on submission. */
void app_recovery_on_pawr_submitted(const esp_ble_eslp_ap_pawr_submitted_t *event);

/** Run connect/sync timeout body on app_esl_ap_task (posted from esp_timer). */
void app_recovery_handle_connect_timeout(void);

/** Run periodic recovery tick body on app_esl_ap_task (posted from esp_timer). */
void app_recovery_handle_tick(void);

/** Timer trigger on the AP event task; coalesce ticks during a group sweep. */
void app_recovery_start_health_round(void);

/** Submit a health Ping through the arbiter (single-flight). */
esp_err_t app_recovery_submit_health_ping(uint8_t esl_id, uint8_t group_id,
                                          uint8_t record_slot, uint32_t record_generation);

#ifdef __cplusplus
}
#endif
