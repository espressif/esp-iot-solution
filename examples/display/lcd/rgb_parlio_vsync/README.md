| Supported Targets | ESP32-S31 |
| ----------------- | --------- |

# RGB VSYNC with PARLIO

On ESP32-S31, the native RGB VSYNC can pulse twice per frame when the vertical total exceeds 1024 lines. RGB continues to generate PCLK, pixels, DE, and HSYNC. PARLIO uses HSYNC as its clock and streams one VSYNC bit per line from a looping DMA buffer. The example arms PARLIO before starting the RGB scan, using public ESP-IDF APIs.

## Hardware

Use an ESP32-S31 board with PSRAM. A logic analyzer can verify the timing with just the board. Connect the analyzer ground to the board ground.

| Channel | GPIO | Signal |
| ------- | ---- | ------ |
| CH0 | 44 | DE |
| CH1 | 43 | HSYNC |
| CH2 | 42 | Native VSYNC for comparison |
| CH3 | 40 | PARLIO VSYNC for the LCD |

To display color bars, connect a compatible RGB565 panel to GPIO 40 for VSYNC, GPIO 45 for PCLK, and the HSYNC, DE, and data pins in [main.c](main/main.c). Use the panel's own reset, command initialization, and backlight sequence as needed. Set `rgb_config.vsync_gpio_num` to `GPIO_NUM_NC` to disable the comparison output.

## Build and verify

Use ESP-IDF v6.1 or later with the ESP32-S31 target.

```sh
idf.py --preview set-target esp32s31
idf.py -p PORT flash monitor
```

The default timing uses 280 × 1020 active pixels, a 20 MHz PCLK, and 1212 lines per frame. Check for two native VSYNC pulses on GPIO 42 and one PARLIO VSYNC pulse on GPIO 40. The PARLIO pulse lasts 10 HSYNC periods and is followed by 60 lines of back porch before DE. There are 122 front-porch lines after the last active line.

## Reuse

Copy [components/rgb_parlio_vsync](components/rgb_parlio_vsync) into your project's `components` directory and add `rgb_parlio_vsync` to your component's `PRIV_REQUIRES`. Pass the same RGB configuration used to create the panel and a dedicated VSYNC GPIO. Set `active_pclk_cycles` to `h_res * output_bits_per_pixel / data_width`. Use `h_res` for RGB565 on a 16-bit bus and `3 * h_res` for RGB888 on an 8-bit bus.

Call `rgb_parlio_vsync_start()` before `esp_lcd_panel_init()`. Use continuous RGB refresh and active-low HSYNC. To change timing, call `rgb_parlio_vsync_stop()`, recreate the RGB panel, and arm VSYNC again before starting the scan. See [main.c](main/main.c) for the start sequence.

On ESP-IDF v6.1, v6.1.1, and v6.2-beta1, deleting a PARLIO TX unit can disable GPIO0 even when the unit does not use it. This can occur during `rgb_parlio_vsync_stop()` or startup cleanup.

The RGB driver's `on_vsync` callback still comes from LCD_CAM. To synchronize with the VSYNC signal sent to the panel, capture the PARLIO VSYNC output GPIO.
