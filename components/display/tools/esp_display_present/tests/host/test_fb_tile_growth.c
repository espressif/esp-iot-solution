/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#include "core/present_engine.h"
#include "support/legacy_panel.h"

static size_t largest_block, allocation_limit;
static unsigned rejected;

bool __wrap_present_internal_dma_pool_available(size_t bytes)
{
    return bytes <= largest_block;
}

void *__real_present_alloc_pixels_in(size_t bytes, bool external);
void *__wrap_present_alloc_pixels_in(size_t bytes, bool external)
{
    if (!external && bytes > allocation_limit) {
        ++rejected;
        return NULL;
    }
    return __real_present_alloc_pixels_in(bytes, external);
}

static void check(esp_display_presenter_config_t input, size_t expected_rows, size_t count)
{
    present_resources_t *resources = NULL;
    rejected = 0;
    esp_err_t error = present_resources_create(&input, false, NULL, NULL, &resources);
    if (!expected_rows) {
        assert(error == ESP_ERR_NO_MEM && !resources);
        return;
    }
    assert(error == ESP_OK);
    present_resource_status_t status;
    OK(present_resources_status(resources, &status));
    assert(status.plan.normalized.backend.tile_rows == expected_rows);
    assert(status.plan.tiles.count == count);
    assert(!(status.degradation_flags & ESP_DISPLAY_PRESENT_DEGRADE_TILE_ALLOCATION));
    void *buffers[2];
    size_t actual, bytes;
    OK(esp_display_present_engine_get_draw_buffers(present_resources_presenter(resources), buffers, 2, &actual, &bytes));
    assert(actual == count && bytes == input.width * 2 * expected_rows);
    OK(present_resources_destroy(resources, 1000));
}

int main(void)
{
    struct fake_lcd panel;
    init_panel(&panel);
    panel.physical_width = 16;
    for (unsigned i = 0; i < 3; ++i) {
        free(panel.buffers[i]);
        panel.buffers[i] = aligned_alloc(64, 128);
        assert(panel.buffers[i]);
    }
    esp_display_presenter_config_t input = config(&panel, false);
    input.width = panel.physical_width;
    input.target.drawbuf.lines = 0;
    for (unsigned requested = 0; requested <= 2; ++requested) {
        input.target.drawbuf.buffers = requested;
        size_t count = requested ? requested : 2;
        largest_block = allocation_limit = SIZE_MAX;
        check(input, 4, count);
        largest_block = 64;
        check(input, 2, count);
        assert(!rejected);
        /* Simulate a race after the heap probe. Restore rows before count. */
        largest_block = SIZE_MAX;
        allocation_limit = 64;
        check(input, 2, count);
        assert(rejected);
    }
    input.target.drawbuf.lines = 3;
    check(input, 0, 0);
    allocation_limit = SIZE_MAX;
    check(input, 3, 2);
    input.target.drawbuf.lines = 0;
    input.target.drawbuf.in_psram = true;
    check(input, 2, 2);
    free_panel(&panel);
    return 0;
}
