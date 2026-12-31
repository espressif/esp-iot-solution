/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
#include "esp_display_present_draw_types.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Return true when rectangle @p a completely contains @p b. */
static inline bool present_rect_contains(esp_display_present_rect_t a, esp_display_present_rect_t b)
{
    return b.x >= a.x && b.y >= a.y && b.x - a.x <= a.width && b.y - a.y <= a.height &&
           b.width <= a.width - (b.x - a.x) && b.height <= a.height - (b.y - a.y);
}

/** @brief Return true when rectangles @p a and @p b have a non-empty intersection. */
static inline bool present_rect_overlap(esp_display_present_rect_t a, esp_display_present_rect_t b)
{
    return (uint64_t)a.x < (uint64_t)b.x + b.width && (uint64_t)b.x < (uint64_t)a.x + a.width &&
           (uint64_t)a.y < (uint64_t)b.y + b.height && (uint64_t)b.y < (uint64_t)a.y + a.height;
}

/** @brief Merge @p b into @p a when both share one axis span and touch or overlap on the other (exact union). */
static inline bool present_rect_merge_adjacent(esp_display_present_rect_t *a, esp_display_present_rect_t b)
{
    if (a->x == b.x && a->width == b.width) {
        uint32_t ay2 = a->y + a->height, by2 = b.y + b.height;
        if (b.y <= ay2 && a->y <= by2) {
            uint32_t y1 = a->y < b.y ? a->y : b.y;
            uint32_t y2 = ay2 > by2 ? ay2 : by2;
            a->y = y1;
            a->height = y2 - y1;
            return true;
        }
    }
    if (a->y == b.y && a->height == b.height) {
        uint32_t ax2 = a->x + a->width, bx2 = b.x + b.width;
        if (b.x <= ax2 && a->x <= bx2) {
            uint32_t x1 = a->x < b.x ? a->x : b.x;
            uint32_t x2 = ax2 > bx2 ? ax2 : bx2;
            a->x = x1;
            a->width = x2 - x1;
            return true;
        }
    }
    return false;
}

#ifdef __cplusplus
}
#endif
