/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdint.h>
#include "bq27220_dm.h"

typedef struct {
    const char *class;
    const char *subclass;
    uint16_t    address;
    bq27220_data_memory_name_t name;
    const char *type;
} bq27220_data_memory_entry_t;

extern const bq27220_data_memory_entry_t bq27220_dm_table[BQ_DM_COUNT];
