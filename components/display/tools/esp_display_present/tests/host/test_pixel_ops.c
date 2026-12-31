/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#include "pixel/present_pixel_ops.h"
#include <assert.h>
#include <string.h>

/* Exercise the aligned pairs, mixed alignments and odd tails. */
static void check_swap_rows(void)
{
    _Alignas(4) uint16_t source[24], destination[24], expected[24];
    for (unsigned width = 1; width <= 21; ++width) {
        for (unsigned mode = 0; mode < 6; ++mode) {
            unsigned from = mode & 1U;
            unsigned to = mode < 4 ? mode >> 1 : from;
            uint16_t *output = mode < 4 ? destination : source;
            for (unsigned i = 0; i < 24; ++i) {
                source[i] = (uint16_t)(0x80ffU + i * 0x103U);
            }
            memset(destination, 0xa5, sizeof(destination));
            memcpy(expected, output, sizeof(expected));
            for (unsigned x = 0; x < width; ++x) {
                uint16_t v = source[from + x];
                expected[to + x] = (uint16_t)((v >> 8) | (v << 8));
            }
            esp_display_present_copy_request_t request = {
                .src = {source + from, sizeof(source) - from * 2, {width, 1, width * 2, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE}},
                .dst = {output + to, sizeof(destination) - to * 2, {width, 1, width * 2, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_SWAPPED}},
                .src_area = {0, 0, width, 1},
            };
            assert(esp_display_present_pixel_execute_cpu(&request) == ESP_OK);
            assert(!memcmp(output, expected, sizeof(expected)));
        }
    }
}

/* Links only the stateless implementation: no OS/worker/engine library. */
int main(void)
{
    check_swap_rows();
    const uint16_t source[] = {0x1234, 0x2345, 0x3456, 0x4567, 0x5678, 0x6789};
    uint16_t destination[6] = {0};
    esp_display_present_copy_request_t request = {
        .src = {
            .pixels = source, .capacity_bytes = sizeof(source),
            .layout = {3, 2, 6, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE}
        },
        .dst = {
            .pixels = destination, .capacity_bytes = sizeof(destination),
            .layout = {2, 3, 4, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_SWAPPED}
        },
        .src_area = {0, 0, 3, 2}, .rotation = ESP_DISPLAY_PRESENT_ENGINE_ROTATE_90,
    };
    const uint16_t expected[] = {0x6745, 0x3412, 0x7856, 0x4523, 0x8967, 0x5634};
    assert(esp_display_present_pixel_execute_cpu(&request) == ESP_OK);
    assert(!memcmp(destination, expected, sizeof(expected)));
    esp_display_present_rect_t physical;
    assert(esp_display_present_rotate_rect(3, 2, request.rotation, &request.src_area, &physical) == ESP_OK);
    assert(physical.x == 0 && physical.y == 0 && physical.width == 2 && physical.height == 3);
    uint32_t x, y;
    assert(esp_display_present_unrotate_point(3, 2, request.rotation, 0, 2, &x, &y) == ESP_OK);
    assert(x == 2 && y == 1);

    /* Rejection must preserve the destination; no speculative partial writes. */
    request.dst.capacity_bytes--;
    assert(esp_display_present_pixel_execute_cpu(&request) == ESP_ERR_INVALID_ARG);
    assert(!memcmp(destination, expected, sizeof(expected)));
    request.dst.capacity_bytes++;
    /* A packed RGB888 span of (2^33 + 1) * 2^31 wraps to 2^31 on
     * 64-bit hosts. Validate only, without touching the claimed span. */
    esp_display_present_copy_request_t huge = request;
    huge.rotation = ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0;
    huge.src.layout.width = 0xAAAAAAABU;
    huge.src.layout.height = 0x80000000U;
    huge.src.layout.stride_bytes = (size_t)huge.src.layout.width * 3U;
    huge.src.layout.format = ESP_DISPLAY_PRESENT_FORMAT_RGB888;
    huge.src.capacity_bytes = SIZE_MAX;
    huge.src.pixels = destination;
    huge.dst.layout = huge.src.layout;
    huge.dst.capacity_bytes = SIZE_MAX;
    assert(esp_display_present_pixel_validate_request(&huge) == ESP_ERR_INVALID_ARG);
    request.rotation = ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0;
    request.src = (esp_display_present_source_t) {
        destination, sizeof(destination), request.dst.layout
    };
    request.src_area = (esp_display_present_rect_t) {
        0, 0, 2, 3
    };
    request.dst.layout.byte_order = ESP_DISPLAY_PRESENT_ORDER_NATIVE;
    const uint16_t native[] = {0x4567, 0x1234, 0x5678, 0x2345, 0x6789, 0x3456};
    assert(esp_display_present_pixel_execute_cpu(&request) == ESP_OK);
    assert(!memcmp(destination, native, sizeof(native)));
    return 0;
}
