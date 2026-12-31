/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifndef ESL_AP_ARBITER_HOST_TEST
#include "esp_err.h"
#include "ble_esl_common.h"
#else
#ifndef ESP_OK
typedef int esp_err_t;
#define ESP_OK                 0
#define ESP_ERR_INVALID_ARG    0x102
#define ESP_ERR_INVALID_STATE  0x103
#define ESP_ERR_NO_MEM         0x101
#define ESP_ERR_TIMEOUT        0x107
#define ESP_FAIL               -1
#define ESP_ERR_INVALID_RESPONSE 0x108
#endif
#ifndef BLE_ESL_TLV_MAX_SIZE
#define BLE_ESL_TLV_MAX_SIZE   17
#endif
#ifndef BLE_ESL_AP_PAI_MS
#define BLE_ESL_AP_PAI_MS      60000u
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

#ifndef ESL_AP_ARBITER_MAX_GROUPS
#define ESL_AP_ARBITER_MAX_GROUPS      8
#endif

#ifndef ESL_AP_ARBITER_QUEUE_DEPTH
#define ESL_AP_ARBITER_QUEUE_DEPTH     10
#endif

#define ESL_AP_RECOVERY_BATCH_MAX 3

/* After one PAI, queued requests gain at most one scheduling class.
 * Original priorities are preserved for APP precedence and completion. */
typedef enum {
    ESL_AP_ARBITER_PRIO_HEALTH   = 0,   /* weight 1 */
    ESL_AP_ARBITER_PRIO_APP      = 1,   /* weight 2 */
    ESL_AP_ARBITER_PRIO_RECOVERY = 2,   /* weight 4 */
} esl_ap_arbiter_priority_t;

typedef enum {
    ESL_AP_EXPECT_BASIC_STATE = 1,
    ESL_AP_EXPECT_ERROR_OR_BASIC_STATE,
    ESL_AP_EXPECT_COMMAND_SPECIFIC,
} esl_ap_expected_response_t;

typedef struct {
    uint32_t  request_id;
    uint32_t  batch_id; /* Transport ID; independent of individual Tag completion. */
    uint8_t   response_slot;
    uint64_t  boot_id;
    uint32_t  recovery_generation;
    uint32_t  record_generation;
    uint8_t   record_slot;
    uint16_t  esl_addr;
    uint8_t   group_id;
    uint8_t   command_opcode;
    esl_ap_expected_response_t expected_response;
    esl_ap_arbiter_priority_t priority;
    uint32_t  guard_timeout_ms; /* Required, starts when dispatched. */
    uint32_t  response_timeout_ms; /* Nonzero: re-arm once on controller acceptance. */
    bool      submitted; /* Active request accepted by the PAwR controller. */
    bool      offline_probe; /* Health member using spare capacity, not an ONLINE check. */
    uint8_t   params_len;
    uint8_t   params[BLE_ESL_TLV_MAX_SIZE];
} esl_ap_arbiter_request_t;

typedef void (*esl_ap_arbiter_completion_cb_t)(const esl_ap_arbiter_request_t *request,
                                               const uint8_t *data, uint8_t len,
                                               esp_err_t status);

/** Called once when a queued request becomes the group active context (PAwR send). */
typedef void (*esl_ap_arbiter_send_cb_t)(const esl_ap_arbiter_request_t *request);

esp_err_t esl_ap_arbiter_init(esl_ap_arbiter_completion_cb_t completion_cb);
/** Shared by gateway and recovery: submission events only carry group and ID. */
uint32_t esl_ap_arbiter_next_id(void);
bool esl_ap_arbiter_mark_submitted(uint8_t group_id, uint32_t request_id, uint64_t now_ms);
/* The AP event task serializes staging, Profile replacement and rollback.
 * Joined requests retain their queue storage until completion. */
uint8_t esl_ap_arbiter_stage_pings(uint8_t group_id, uint32_t batch_id, uint8_t limit,
                                   esl_ap_arbiter_request_t *out, uint8_t *previous_count);
void esl_ap_arbiter_rollback_pings(uint8_t group_id, uint32_t batch_id, uint8_t previous_count);
bool esl_ap_arbiter_find_response(uint8_t group_id, uint16_t esl_addr, uint32_t batch_id,
                                  uint8_t response_slot, esl_ap_arbiter_request_t *out);
void esl_ap_arbiter_set_send_cb(esl_ap_arbiter_send_cb_t send_cb);
esp_err_t esl_ap_arbiter_submit(const esl_ap_arbiter_request_t *request);
/** Admit an entire periodic Health batch only when the group has no work.
 * The send callback sees one leader, with the other response slots reserved. */
esp_err_t esl_ap_arbiter_submit_health_batch(const esl_ap_arbiter_request_t *requests, uint8_t count);
/** Retire one queued or active Recovery request. Never preempt an APP command. */
void esl_ap_arbiter_cancel_recovery(uint8_t group_id, uint32_t request_id);
esp_err_t esl_ap_arbiter_invalidate_generation(uint8_t group_id, uint16_t esl_addr,
                                               uint32_t before_generation);
bool esl_ap_arbiter_group_busy(uint8_t group_id, esl_ap_arbiter_priority_t *out_active_priority);

/**
 * Inject a response for the active context of group_id (PAwR path / host test).
 * Matches esl_addr + command_opcode + request_id.
 */
esp_err_t esl_ap_arbiter_on_response(uint8_t group_id, uint16_t esl_addr,
                                     uint8_t command_opcode, uint32_t request_id,
                                     const uint8_t *data, uint8_t len);

/**
 * Complete the active request when esl_addr + command_opcode + request_id match.
 * Use non-ESP_OK status for Error responses / send failures.
 */
esp_err_t esl_ap_arbiter_complete(uint8_t group_id, uint16_t esl_addr,
                                  uint8_t command_opcode, uint32_t request_id,
                                  esp_err_t status);

/** Copy the group's active request if any; returns false when idle. */
bool esl_ap_arbiter_peek_active(uint8_t group_id, esl_ap_arbiter_request_t *out);

/** Advance time-based aging and guard timeouts; schedule next if idle. */
void esl_ap_arbiter_tick(uint64_t now_ms);

#ifdef ESL_AP_ARBITER_HOST_TEST
void esl_ap_arbiter_host_reset(void);
uint32_t esl_ap_arbiter_host_queue_depth(uint8_t group_id);
bool esl_ap_arbiter_host_has_active(uint8_t group_id);
esl_ap_arbiter_priority_t esl_ap_arbiter_host_active_priority(uint8_t group_id);
uint32_t esl_ap_arbiter_host_completed_count(esl_ap_arbiter_priority_t prio);
uint32_t esl_ap_arbiter_host_cancelled_count(void);
#endif

#ifdef __cplusplus
}
#endif
