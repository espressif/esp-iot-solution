/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include <stdint.h>
#include <string.h>
#include "esp_err.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_rgb.h"
#include "rgb_parlio_vsync.h"

#define LCD_PIN_PARLIO_VSYNC GPIO_NUM_40

static rgb_parlio_vsync_handle_t vsync;

static const esp_lcd_rgb_panel_config_t rgb_config = {
    .clk_src = LCD_CLK_SRC_DEFAULT,
    .timings = {
        .pclk_hz = 20000000,
        .h_res = 280,
        .v_res = 1020,
        .hsync_pulse_width = 4,
        .hsync_back_porch = 20,
        .hsync_front_porch = 24,
        .vsync_pulse_width = 10,
        .vsync_back_porch = 60,
        .vsync_front_porch = 122,
    },
    .data_width = 16,
    .in_color_format = LCD_COLOR_FMT_RGB565,
    .out_color_format = LCD_COLOR_FMT_RGB565,
    .data_gpio_nums = {8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 33, 34, 35, 36},
    .pclk_gpio_num = GPIO_NUM_45,
    .hsync_gpio_num = GPIO_NUM_43,
    .vsync_gpio_num = GPIO_NUM_42, // Scope reference. The panel uses the PARLIO output.
    .de_gpio_num = GPIO_NUM_44,
    .disp_gpio_num = GPIO_NUM_NC,
    .flags.fb_in_psram = true,
};

static void draw_rgb565_color_bars(esp_lcd_panel_handle_t panel)
{
    static const uint16_t colors[] = {0xFFFF, 0xFFE0, 0x07FF, 0x07E0, 0xF81F, 0xF800, 0x001F, 0x0000};
    const size_t width = rgb_config.timings.h_res;
    const size_t height = rgb_config.timings.v_res;
    const size_t color_count = sizeof(colors) / sizeof(colors[0]);
    void *frame_buffer = NULL;
    ESP_ERROR_CHECK(esp_lcd_rgb_panel_get_frame_buffer(panel, 1, &frame_buffer));
    uint16_t *pixels = frame_buffer;
    for (size_t x = 0; x < width; ++x) {
        pixels[x] = colors[x * color_count / width];
    }
    for (size_t y = 1; y < height; ++y) {
        memcpy(pixels + y * width, pixels, width * sizeof(*pixels));
    }
    ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel, 0, 0, width, height, frame_buffer));
}

void app_main(void)
{
    esp_lcd_panel_handle_t panel = NULL;
    ESP_ERROR_CHECK(esp_lcd_new_rgb_panel(&rgb_config, &panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));

    const rgb_parlio_vsync_config_t vsync_config = {
        .rgb_panel = &rgb_config,
        .vsync_gpio_num = LCD_PIN_PARLIO_VSYNC,
        .active_pclk_cycles = rgb_config.timings.h_res, // RGB565 on a 16-bit bus.
    };
    // Arm PARLIO before panel initialization emits the first HSYNC.
    ESP_ERROR_CHECK(rgb_parlio_vsync_start(&vsync_config, &vsync));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
    draw_rgb565_color_bars(panel);
}
