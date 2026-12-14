/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include <stdlib.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/parlio_tx.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "rgb_parlio_vsync.h"

#define VSYNC_DMA_ALIGNMENT 16U
#define S31_MAX_TOTAL_COUNT 65536U
#define S31_MAX_HSYNC_CYCLES 128U
#define S31_MAX_VSYNC_LINES 1024U

static const char *TAG = "rgb_parlio_vsync";

struct rgb_parlio_vsync {
    parlio_tx_unit_handle_t tx_unit;
    uint8_t *pattern;
    bool enabled;
};

static bool is_available_output(const esp_lcd_rgb_panel_config_t *panel, gpio_num_t pin)
{
    if (!GPIO_IS_VALID_OUTPUT_GPIO(pin) || pin == panel->hsync_gpio_num ||
            pin == panel->vsync_gpio_num || pin == panel->pclk_gpio_num ||
            pin == panel->de_gpio_num || pin == panel->disp_gpio_num) {
        return false;
    }
    for (size_t i = 0; i < panel->data_width; ++i) {
        if (pin == panel->data_gpio_nums[i]) {
            return false;
        }
    }
    return true;
}

static size_t gcd(size_t a, size_t b)
{
    while (b != 0) {
        size_t remainder = a % b;
        a = b;
        b = remainder;
    }
    return a;
}

esp_err_t rgb_parlio_vsync_stop(rgb_parlio_vsync_handle_t *handle)
{
    ESP_RETURN_ON_FALSE(handle, ESP_ERR_INVALID_ARG, TAG, "missing handle");
    rgb_parlio_vsync_handle_t vsync = *handle;
    if (vsync == NULL) {
        return ESP_OK;
    }
    if (vsync->enabled) {
        ESP_RETURN_ON_ERROR(parlio_tx_unit_disable(vsync->tx_unit), TAG, "stop VSYNC loop");
        vsync->enabled = false;
    }
    if (vsync->tx_unit) {
        ESP_RETURN_ON_ERROR(parlio_del_tx_unit(vsync->tx_unit), TAG, "delete VSYNC TX unit");
    }
    free(vsync->pattern);
    free(vsync);
    *handle = NULL;
    return ESP_OK;
}

esp_err_t rgb_parlio_vsync_start(const rgb_parlio_vsync_config_t *config, rgb_parlio_vsync_handle_t *handle)
{
    ESP_RETURN_ON_FALSE(config && config->rgb_panel && handle, ESP_ERR_INVALID_ARG, TAG, "missing configuration or handle");
    ESP_RETURN_ON_FALSE(*handle == NULL, ESP_ERR_INVALID_STATE, TAG, "VSYNC handle already in use");

    const esp_lcd_rgb_panel_config_t *panel = config->rgb_panel;
    const esp_lcd_rgb_timing_t *timing = &panel->timings;
    ESP_RETURN_ON_FALSE(!panel->flags.refresh_on_demand && !timing->flags.hsync_idle_low,
                        ESP_ERR_NOT_SUPPORTED, TAG, "requires continuous RGB scan and active-low HSYNC");
    ESP_RETURN_ON_FALSE(panel->data_width && panel->data_width <= ESP_LCD_RGB_BUS_WIDTH_MAX &&
                        GPIO_IS_VALID_OUTPUT_GPIO(panel->hsync_gpio_num) &&
                        is_available_output(panel, config->vsync_gpio_num),
                        ESP_ERR_INVALID_ARG, TAG, "invalid RGB bus or conflicting sync pins");

    uint64_t h_total = (uint64_t)config->active_pclk_cycles + timing->hsync_pulse_width +
                       timing->hsync_back_porch + timing->hsync_front_porch;
    uint64_t v_total = (uint64_t)timing->v_res + timing->vsync_pulse_width +
                       timing->vsync_back_porch + timing->vsync_front_porch;
    ESP_RETURN_ON_FALSE(config->active_pclk_cycles && timing->h_res && timing->v_res &&
                        timing->hsync_pulse_width && timing->hsync_pulse_width <= S31_MAX_HSYNC_CYCLES &&
                        timing->vsync_pulse_width && timing->vsync_pulse_width <= S31_MAX_VSYNC_LINES &&
                        h_total <= S31_MAX_TOTAL_COUNT && v_total <= S31_MAX_TOTAL_COUNT &&
                        timing->pclk_hz >= h_total,
                        ESP_ERR_INVALID_ARG, TAG, "RGB timing exceeds S31 limits");
    uint32_t line_hz = timing->pclk_hz / (uint32_t)h_total;
    size_t frame_lines = v_total;

    // Repeat whole frames until the DMA length is aligned. Allow two aligned descriptors.
    const size_t alignment_bits = 8 * VSYNC_DMA_ALIGNMENT;
    size_t pattern_bits = frame_lines * (alignment_bits / gcd(frame_lines, alignment_bits));
    if (pattern_bits < 2 * alignment_bits) {
        pattern_bits *= 2;
    }
    size_t pattern_bytes = pattern_bits / 8;
    rgb_parlio_vsync_handle_t vsync = calloc(1, sizeof(*vsync));
    ESP_RETURN_ON_FALSE(vsync, ESP_ERR_NO_MEM, TAG, "allocate VSYNC handle");
    *handle = vsync;

    esp_err_t ret;
    vsync->pattern = heap_caps_aligned_alloc(VSYNC_DMA_ALIGNMENT, pattern_bytes,
                                             MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    ESP_GOTO_ON_FALSE(vsync->pattern, ESP_ERR_NO_MEM, fail, TAG,
                      "VSYNC DMA allocation failed: %zu lines per frame, %zu bytes required", frame_lines, pattern_bytes);
    bool idle_high = !timing->flags.vsync_idle_low;
    memset(vsync->pattern, idle_high ? 0xFF : 0, pattern_bytes);
    for (size_t frame_start = 0; frame_start < pattern_bits; frame_start += frame_lines) {
        for (size_t line = 0; line < timing->vsync_pulse_width; ++line) {
            size_t bit = frame_start + line;
            vsync->pattern[bit / 8] ^= 1U << (bit % 8);
        }
    }

    parlio_tx_unit_config_t tx_config = {
        .clk_src = PARLIO_CLK_SRC_EXTERNAL,
        .clk_in_gpio_num = panel->hsync_gpio_num,
        .input_clk_src_freq_hz = line_hz,
        .output_clk_freq_hz = line_hz,
        .data_width = 1,
        .clk_out_gpio_num = GPIO_NUM_NC,
        .valid_gpio_num = GPIO_NUM_NC,
        .trans_queue_depth = 1,
        .max_transfer_size = pattern_bytes,
        .dma_burst_size = 8,
        .shift_edge = PARLIO_SHIFT_EDGE_NEG,
        .bit_pack_order = PARLIO_BIT_PACK_ORDER_LSB,
    };
    for (size_t i = 0; i < PARLIO_TX_UNIT_MAX_DATA_WIDTH; ++i) {
        tx_config.data_gpio_nums[i] = GPIO_NUM_NC;
    }
    tx_config.data_gpio_nums[0] = config->vsync_gpio_num;
    const parlio_transmit_config_t transmit_config = {
        .idle_value = idle_high,
        .flags.loop_transmission = true,
    };

    ESP_GOTO_ON_ERROR(parlio_new_tx_unit(&tx_config, &vsync->tx_unit), fail, TAG, "create VSYNC TX unit");
    ESP_GOTO_ON_ERROR(parlio_tx_unit_enable(vsync->tx_unit), fail, TAG, "enable VSYNC TX unit");
    vsync->enabled = true;
    ESP_GOTO_ON_ERROR(parlio_tx_unit_transmit(vsync->tx_unit, vsync->pattern, pattern_bits, &transmit_config),
                      fail, TAG, "arm VSYNC loop");
    ESP_LOGI(TAG, "PARLIO VSYNC on GPIO %d, %zu lines per frame", config->vsync_gpio_num, frame_lines);
    return ESP_OK;

fail:
    rgb_parlio_vsync_stop(handle);
    return ret;
}
