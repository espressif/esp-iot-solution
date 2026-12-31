/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <string.h>
#include "sdkconfig.h"
#include "app_inventory.h"

typedef struct {
    uint8_t addr_type;
    uint8_t esl_id;
    uint8_t group_id;
} app_provision_target_t;

/* Missing leaves the caller's default intact. A present field must be one
 * complete unsigned JSON integer, even when it appears inside "tag". */
static inline bool provision_get_byte(const char *json, const char *key, int *out)
{
    const char *p = strstr(json, key);
    if (!p) {
        return true;
    }
    p += strlen(key);
    p += strspn(p, " \t\r\n");
    if (*p++ != ':' || strstr(p, key)) {
        return false;
    }
    p += strspn(p, " \t\r\n");
    if (*p < '0' || *p > '9' || (*p == '0' && p[1] >= '0' && p[1] <= '9')) {
        return false;
    }
    int value = 0;
    do {
        value = value * 10 + (*p++ - '0');
        if (value > UINT8_MAX) {
            return false;
        }
    } while (*p >= '0' && *p <= '9');
    p += strspn(p, " \t\r\n");
    if (*p != ',' && *p != '}') {
        return false;
    }
    *out = value;
    return true;
}

/* Shared by provisioning and commands, including cancel_provision. Validate
 * before narrowing so an invalid selector cannot alias a different Tag. */
static inline bool app_parse_tag_selector(const char *json, int *esl_id, int *group_id)
{
    return provision_get_byte(json, "\"esl_id\"", esl_id) &&
           provision_get_byte(json, "\"group_id\"", group_id) &&
           *group_id < CONFIG_ESL_AP_PAWR_NUM_SUBEVENTS;
}

/* Reprovision never allocates an ID or infers an address type from a scan. */
static inline esp_err_t app_reprovision_parse_target(const char *json, app_provision_target_t *out)
{
    int type = -1, id = -1, group = -1;
    const char *addr = strstr(json, "\"ble_addr\"");
    if (!addr || strstr(addr + 1, "\"ble_addr\"") ||
            !provision_get_byte(json, "\"addr_type\"", &type) || !app_inventory_addr_type_valid(type) ||
            !app_parse_tag_selector(json, &id, &group) ||
            id < 0 || id == BLE_ESL_BROADCAST_ADDRESS || group < 0) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = (app_provision_target_t) {
        .addr_type = (uint8_t)type, .esl_id = (uint8_t)id, .group_id = (uint8_t)group,
    };
    return ESP_OK;
}

static inline esp_err_t app_provision_parse_target(const char *json, const uint8_t addr[6],
                                                   app_provision_target_t *out)
{
    int addr_type = ESP_BLE_CONN_ADDR_PUBLIC, esl_id = -1, group_id = -1;
    if (!app_parse_tag_selector(json, &esl_id, &group_id)) {
        return ESP_ERR_INVALID_ARG;
    }

    const esl_product_tag_wire_t *existing = app_inventory_find_wire_by_addr(addr);
    if (existing && (existing->provision_phase == ESL_PRODUCT_PHASE_PREPARED ||
                     existing->provision_phase == ESL_PRODUCT_PHASE_BONDED ||
                     existing->provision_phase == ESL_PRODUCT_PHASE_CONFIGURED)) {
        if ((group_id >= 0 && group_id != existing->group_id) ||
                (esl_id >= 0 && esl_id != existing->esl_id)) {
            return ESP_ERR_INVALID_ARG;
        }
        group_id = existing->group_id;
        esl_id = existing->esl_id;
        addr_type = existing->addr_type;
    } else if (group_id < 0) {
        group_id = CONFIG_ESL_AP_DEFAULT_GROUP_ID;
    }
    /* An explicit valid type can repair an old record. Never inherit an invalid one. */
    if (!provision_get_byte(json, "\"addr_type\"", &addr_type) || !app_inventory_addr_type_valid(addr_type) ||
            group_id >= CONFIG_ESL_AP_PAWR_NUM_SUBEVENTS || esl_id > 0xfe) {
        return ESP_ERR_INVALID_ARG;
    }
    out->addr_type = (uint8_t)addr_type;
    out->group_id = (uint8_t)group_id;
    if (esl_id < 0) {
        return app_inventory_allocate_esl_id(&out->esl_id, &out->group_id);
    }
    out->esl_id = (uint8_t)esl_id;
    return ESP_OK;
}
