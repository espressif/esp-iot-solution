/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
#ifndef PRESENT_HOST
#include "sdkconfig.h"
#endif
/** @brief Internal compile-time bounds and allocation alignment policy. */
enum {
    PRESENT_BUFFER_ALIGNMENT = 64, /**< Minimum guaranteed buffer base alignment in bytes. */
#if !defined(PRESENT_HOST) && defined(CONFIG_CACHE_L2_CACHE_LINE_SIZE) && (CONFIG_CACHE_L2_CACHE_LINE_SIZE > 64)
    PRESENT_ALLOC_ALIGNMENT = CONFIG_CACHE_L2_CACHE_LINE_SIZE, /**< Internal pixel allocation alignment in bytes. */
#else
    PRESENT_ALLOC_ALIGNMENT = 64, /**< Internal pixel allocation alignment in bytes. */
#endif
    PRESENT_MAX_FRAMES = 32,       /**< Maximum concurrent frame/receipt records. */
    PRESENT_MAX_DAMAGE_AREAS = 32, /**< Maximum damage areas per frame. */
    PRESENT_MAX_TILE_BUFFERS = 16, /**< Maximum partition tile slots. */
    PRESENT_MAX_COPY_JOBS = 64,    /**< Maximum queued copy jobs. */
};
