[![Component Registry](https://components.espressif.com/components/espressif/esp_lvgl_adapter/badge.svg)](https://components.espressif.com/components/espressif/esp_lvgl_adapter)

# ESP LVGL Adapter

English | [中文](README_CN.md)

## Table of Contents

- [Overview](#overview)
- [Add to Project](#add-to-project)
- [Quick Start](#quick-start)
- [Usage](#usage)
  - [Decision Flow](#decision-flow)
  - [Display Registration and Tearing](#display-registration-and-tearing)
  - [Buffer Tuning](#buffer-tuning-defaults-and-tips)
  - [Hardware Initialization](#hardware-initialization-pass-num_fbs)
  - [Common Recipes](#common-recipes)
  - [Task Stack & PSRAM](#task-stack--psram)
  - [Thread-Safe LVGL Access](#thread-safe-lvgl-access)
  - [Input Devices](#input-devices)
  - [Filesystem Bridge](#filesystem-bridge-optional)
  - [Image Decoding](#image-decoding-optional)
  - [FreeType Fonts](#freetype-fonts-optional)
  - [FPS Statistics and Dummy Draw](#fps-statistics-and-dummy-draw)
  - [Immediate Refresh](#immediate-refresh)
  - [Area Rounding](#area-rounding)
  - [Sleep Management](#sleep-management)
- [Configuration (Kconfig)](#configuration-kconfig)
- [Limitations & Notes](#limitations--notes)
- [Deinitialization](#deinitialization)
- [Compatibility](#compatibility)
- [Examples](#examples)
- [Troubleshooting](#troubleshooting)
- [Glossary](#glossary)
- [See Also](#see-also)
- [License](#license)

---

## Overview

`esp_lvgl_adapter` provides a runtime-managed LVGL integration for ESP-IDF projects. It unifies display registration, tearing control, thread-safe LVGL access, and optional integration with filesystem, image decoding, and FreeType fonts. It supports LVGL v8 and v9.

### Features

- **Unified display registration**: Supports MIPI DSI / RGB / QSPI / SPI / I2C / I80 interfaces
- **Tearing control**: Multiple tearing modes
- **Thread safety**: Lock/unlock APIs for safe multi-threaded LVGL access
- **Optional modules** (via Kconfig):
  - Filesystem bridge (`esp_lv_fs`)
  - Image decoder (`esp_lv_decoder`)
  - FreeType vector font loader
  - FPS statistics, Dummy Draw (headless rendering)
- **Multi-display support**: Manage multiple displays simultaneously

---

## Add to Project

### Via Component Service

This component is available from Espressif's component service. Add it to your project with:

```sh
idf.py add-dependency "espressif/esp_lvgl_adapter"
```

### In `idf_component.yml`

Alternatively, declare it in your component manifest:

```yaml
dependencies:
  espressif/esp_lvgl_adapter: "*"
```

### Requirements

- **ESP-IDF**: >= 5.5.5
- **LVGL**: 8.x or 9.x (auto-detected)
- **Optional dependencies**: Required only if corresponding Kconfig options are enabled

Local `components/lvgl` sources without version metadata are detected from standard
headers. A non-empty `LVGL_VERSION` environment variable overrides detection;
unrecognized source layouts warn and fall back to LVGL 9.

### Build and Run

```sh
idf.py set-target esp32s3   # Set target chip (or esp32, esp32c3, esp32p4, etc.)
idf.py build                # Build the project
idf.py flash monitor        # Flash and monitor
```

---

## Quick Start

Here's a minimal example showing how to initialize the adapter and register a display:

```c
#include "esp_lv_adapter.h"  // Includes display & input adapters

void app_main(void)
{
    // Step 0: Create your esp_lcd panel and (optionally) panel_io with esp_lcd APIs
    esp_lcd_panel_handle_t panel = /* ... */;
    esp_lcd_panel_io_handle_t panel_io = /* ... or NULL */;

    // Step 1: Initialize the adapter
    esp_lv_adapter_config_t cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    ESP_ERROR_CHECK(esp_lv_adapter_init(&cfg));

    // Step 2: Register a display (choose macro by interface)
    esp_lv_adapter_display_config_t disp_cfg = ESP_LV_ADAPTER_DISPLAY_RGB_DEFAULT_CONFIG(
        panel,           // LCD panel handle
        panel_io,        // LCD panel IO handle (can be NULL for some interfaces)
        800,             // Horizontal resolution
        480,             // Vertical resolution
        ESP_LV_ADAPTER_ROTATE_0 // Rotation
    );
    lv_display_t *disp = esp_lv_adapter_register_display(&disp_cfg);
    assert(disp != NULL);

    // Step 3: (Optional) Register input device(s)
    // Create touch handle using esp_lcd_touch API (implementation omitted here)
    // esp_lcd_touch_handle_t touch_handle = /* ... */;
    // esp_lv_adapter_touch_config_t touch_cfg = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, touch_handle);
    // lv_indev_t *touch = esp_lv_adapter_register_touch(&touch_cfg);
    // assert(touch != NULL);

    // Step 4: Start the adapter task
    ESP_ERROR_CHECK(esp_lv_adapter_start());

    // Step 5: Draw with LVGL (guarded by adapter lock for thread safety)
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        lv_obj_t *label = lv_label_create(lv_scr_act());
        lv_label_set_text(label, "Hello LVGL!");
        lv_obj_center(label);
        esp_lv_adapter_unlock();
    }
}
```

---

## Usage

This section guides you through integrating the LVGL adapter with ESP-IDF projects.

### Recommended SDKCONFIG Settings

Add these configurations to your project's `sdkconfig.defaults` for optimal LVGL performance:

#### Core LVGL Configurations

```ini
# FreeRTOS tick rate (improves timer precision)
CONFIG_FREERTOS_HZ=1000

# LVGL OS integration
CONFIG_LV_OS_FREERTOS=y

# Use standard C library functions
CONFIG_LV_USE_CLIB_MALLOC=y
CONFIG_LV_USE_CLIB_STRING=y
CONFIG_LV_USE_CLIB_SPRINTF=y

# Display refresh rate (in milliseconds, 15ms ≈ 66 FPS)
CONFIG_LV_DEF_REFR_PERIOD=15

# Enable style caching for better performance
CONFIG_LV_OBJ_STYLE_CACHE=y
```

#### Multi-core Optimization (ESP32-S3/P4)

For chips with multiple cores, enable parallel rendering:

```ini
# Use 2 drawing threads for better performance
CONFIG_LV_DRAW_SW_DRAW_UNIT_CNT=2
```

#### PSRAM Optimization (When Available)

For devices with PSRAM, optimize cache and XIP settings:

**ESP32-S3:**
```ini
CONFIG_SPIRAM_XIP_FROM_PSRAM=y
CONFIG_ESP32S3_INSTRUCTION_CACHE_32KB=y
CONFIG_ESP32S3_DATA_CACHE_64KB=y
CONFIG_ESP32S3_DATA_CACHE_LINE_64B=y
```

**ESP32-P4:**
```ini
CONFIG_SPIRAM_XIP_FROM_PSRAM=y
CONFIG_CACHE_L2_CACHE_256KB=y
CONFIG_CACHE_L2_CACHE_LINE_128B=y
```

#### Performance Optimization

```ini
# Enable compiler optimizations
CONFIG_COMPILER_OPTIMIZATION_PERF=y
```

> **Note**: These are recommended baseline settings. Adjust based on your specific requirements and available resources.

### Decision Flow

Before starting, make these decisions:

1. **Pick interface type**: Determine your display interface (MIPI DSI / RGB / QSPI / SPI / I2C / I80)
2. **Pick default macro**: Select corresponding `ESP_LV_ADAPTER_DISPLAY_XXX_DEFAULT_CONFIG` macro
3. **Pick appropriate tearing mode** (RGB/MIPI DSI only):
   - Compute required frame buffer count (`num_fbs`)
   - Pass `num_fbs` to esp_lcd panel config
4. **Tune buffer size**: Adjust `buffer_height` based on memory vs throughput needs

### Display Registration and Tearing

#### Interface Types and Default Macros

Choose the configuration macro based on your display interface:

| Interface Type | Default Config Macro | Default Tearing Mode |
|---------------|---------------------|---------------------|
| MIPI DSI | `ESP_LV_ADAPTER_DISPLAY_MIPI_DEFAULT_CONFIG(...)` | `ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT_MIPI_DSI` |
| RGB | `ESP_LV_ADAPTER_DISPLAY_RGB_DEFAULT_CONFIG(...)` | `ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT_RGB` |
| SPI/I2C/I80/QSPI (with PSRAM) | `ESP_LV_ADAPTER_DISPLAY_SPI_WITH_PSRAM_DEFAULT_CONFIG(...)` | `ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT` (i.e., `NONE`) |
| SPI/I2C/I80/QSPI (without PSRAM) | `ESP_LV_ADAPTER_DISPLAY_SPI_WITHOUT_PSRAM_DEFAULT_CONFIG(...)` | `ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT` (i.e., `NONE`) |
| MONO (Monochrome) | `ESP_LV_ADAPTER_DISPLAY_SPI_MONO_DEFAULT_CONFIG(...)` | `ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT` (i.e., `NONE`) |

**Notes**:
- MIPI DSI and RGB support framebuffer-based tearing modes
- SPI/I2C/I80/QSPI are collectively called "OTHER" interfaces in the adapter and support `NONE` and GPIO-based `TE_SYNC`
- MONO (Monochrome) interface supports I1 horizontal tiled (HTILED) and vertical tiled (VTILED) layouts, and **supports rotation**

#### Computing Frame Buffer Count

For RGB/MIPI DSI, compute required frame buffers early before hardware initialization:

```c
uint8_t num_fbs = esp_lv_adapter_get_required_frame_buffer_count(
    ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT_RGB,  // Tearing mode
    ESP_LV_ADAPTER_ROTATE_0                // Rotation
);
// Pass num_fbs to your esp_lcd panel config
```

**Frame Buffer Count Rules**:
- Non-zero rotation (except `DOUBLE_PARTIAL`) or triple-buffer modes: **3** frame buffers
- `DOUBLE_DIRECT` with `ESP_LVGL_ADAPTER_ROTATE_IN_DRAW` (LVGL 9.5/9.6), rotated: **3**, as without the option; LVGL draws the next frame into the third while the panel waits for its refresh (with 2 it works, and each frame waits for that refresh)
- Double-buffer modes without rotation, and `DOUBLE_PARTIAL`: **2** frame buffers
- Single-buffer mode: **1** frame buffer

#### Tearing Modes: Selector

Choose the appropriate tearing mode based on your use case:

| Tearing Mode | Use Case | Frame Buffers | Memory | Supported Interfaces |
|-------------|----------|---------------|--------|---------------------|
| `TRIPLE_PARTIAL` | 90°/270° rotation<br>High-res smooth UI | 3 | High | RGB / MIPI DSI |
| `TRIPLE_FULL` | Full-screen/large-area updates<br>Plenty of RAM | 3 | High | RGB / MIPI DSI |
| `DOUBLE_FULL` | Large-area updates<br>Tighter RAM | 2, or 3 with rotation | Medium / High | RGB / MIPI DSI |
| `DOUBLE_DIRECT` | Small-area updates<br>Widget/UI deltas | 2, or 3 with rotation | Medium / High | RGB / MIPI DSI |
| `TE_SYNC` | TE-synchronized SPI/I2C/I80/QSPI displays<br>Optional high-performance refresh | 1 or 2 | Low / Medium | SPI / I2C / I80 / QSPI |
| `NONE` | Static UI<br>Ultra-low RAM | 1 | Low | All interfaces |

**Important Limitations**:
- RGB/MIPI DSI with `TEAR_AVOID_MODE_NONE` **forbids rotation** (any non-zero rotation is rejected)
- LVGL 9.0/9.1 reject FULL/DIRECT panel frame buffers when automatic stride alignment would add row padding; use LVGL 9.2 or later for these configurations
- OTHER (SPI/I2C/I80/QSPI) interfaces support `NONE` and `TE_SYNC` modes; high-performance TE supports adapter rotation, while other configurations require panel orientation and matching touch mapping
- MONO (Monochrome) interface **supports software rotation** (0°/90°/180°/270°) with pixel-level rotation handled by LVGL
- `TE_SYNC` mode requires a panel TE signal connected to an ESP GPIO. Use `ESP_LV_ADAPTER_DISPLAY_SPI_WITH_PSRAM_TE_DEFAULT_CONFIG` for the standard mode, or `ESP_LV_ADAPTER_DISPLAY_SPI_WITH_PSRAM_TE_HIGH_PERFORMANCE_CONFIG` to overlap LVGL rendering with TE-synchronized transfer. The high-performance mode requires PSRAM and additional full-frame memory; compatible interfaces in `examples/display/gui/common` enable it by default

#### Memory Estimation

Full-frame buffer size ≈ `horizontal_res × vertical_res × bytes_per_pixel`

**Example** (RGB565 format, 2 bytes/pixel):
- 800×480 resolution: ≈ 750 KB
- Triple buffering: ≈ 2.2 MB
- **Conclusion**: PSRAM is typically required

### On-demand Configuration Diagnostics

After registering a display, call from task context:

```c
ESP_ERROR_CHECK(esp_lv_adapter_dump_display_config(disp));
```

The function acquires the adapter lock and logs at INFO level: configured panel geometry,
LVGL logical resolution, rotation, color depth, actual render mode, bound panel framebuffers,
and current LVGL draw-buffer capacities and memory locations. Panel `payload_bytes_each`
describes pixel data; draw-buffer `capacity_bytes` is the capacity registered with LVGL
(including the palette for v9 monochrome). Neither is heap allocation size or total display
memory usage. The v9 stride describes the current layout and may change after a partial refresh.
Async TE staging is identified separately; buffer details are omitted while
the panel is detached for sleep. The call creates no task and does not change configuration.

### Buffer Tuning (Defaults and Tips)

#### Default `buffer_height` Values

Default `buffer_height` for each interface (see `esp_lv_adapter_display.h`):

| Interface Type | Default `buffer_height` | Description |
|---------------|------------------------|-------------|
| MIPI DSI | 50 | Medium stripe height |
| RGB | 50 | Medium stripe height |
| OTHER with PSRAM | Full logical height | Full-height partial refresh, better throughput |
| OTHER without PSRAM | 10 | Small stripe to save RAM |

#### Draw-buffer Memory Placement

RGB/MIPI DSI `DOUBLE_PARTIAL` and `TRIPLE_PARTIAL` always use one LVGL draw buffer
in **internal SRAM**, regardless of `profile.use_psram`. Rendered stripes are copied
or rotated into panel frame buffers, whose placement is set during `esp_lcd`
initialization.

The buffer holds `buffer_height` logical rows. Its width follows the rotation,
and LVGL v9 includes any row padding in the stride. For 480 logical pixels in RGB565
without padding, 50 rows use 48,000 bytes. Reduce `buffer_height` if SRAM allocation fails.

#### Tuning Tips

- **Increase `buffer_height`**:
  - ✅ Improves throughput (fewer flushes, larger stripes)
  - ❌ Increases RAM usage
  
- **Decrease `buffer_height`**:
  - ✅ Saves RAM
  - ❌ More flushes, may reduce performance
  
### Hardware Initialization: Pass `num_fbs`

For RGB/MIPI DSI, compute panel frame buffer count early and pass into esp_lcd configs:

```c
// 1. Choose tearing mode and rotation
esp_lv_adapter_tear_avoid_mode_t tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT_MIPI_DSI;
esp_lv_adapter_rotation_t rotation = ESP_LV_ADAPTER_ROTATE_0;

// 2. Compute required frame buffer count
uint8_t num_fbs = esp_lv_adapter_get_required_frame_buffer_count(tear_avoid_mode, rotation);

// 3. Pass num_fbs to esp_lcd panel config
#if SOC_MIPI_DSI_SUPPORTED
esp_lcd_dpi_panel_config_t dpi_cfg = {
    .num_fbs = num_fbs,
    // ... other MIPI DSI DPI config fields
};
#endif

#if SOC_LCDCAM_RGB_LCD_SUPPORTED
esp_lcd_rgb_panel_config_t rgb_cfg = {
    .num_fbs = num_fbs,
    // ... other RGB config fields
};
#endif
```

See examples and test apps for real configurations.

### Task Stack & PSRAM

#### Adapter LVGL Task Stack

The adapter's LVGL task stack defaults to 8KB and supports placement in PSRAM:

```c
esp_lv_adapter_config_t cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
cfg.stack_in_psram = true;   // Try placing adapter task stack in PSRAM
ESP_ERROR_CHECK(esp_lv_adapter_init(&cfg));
```

**Notes**:
- Default stack size: 8KB (suitable for most applications)
- Falls back to internal RAM if PSRAM is unavailable
- PSRAM has slightly higher latency than internal RAM, but minimal impact on UI tasks

### Thread-Safe LVGL Access

LVGL APIs are **not thread-safe**. Guard all LVGL calls with the adapter's lock:

```c
if (esp_lv_adapter_lock(-1) == ESP_OK) {
    lv_obj_t *btn = lv_btn_create(lv_scr_act());
    lv_obj_set_size(btn, 100, 50);
    esp_lv_adapter_unlock();
}
```

### Input Devices

#### Touch

The adapter provides a default configuration macro `ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG` to simplify touch device registration:

```c
// Register touch device using default configuration macro
esp_lv_adapter_touch_config_t touch_cfg = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, touch_handle);
lv_indev_t *touch = esp_lv_adapter_register_touch(&touch_cfg);
assert(touch != NULL);
```

**Parameters**:
- `disp`: Associated LVGL display device
- `touch_handle`: Touch handle created via `esp_lcd_touch` API
- Default scale factors: x = 1.0, y = 1.0

Both default and custom touch reads retry `ESP_ERR_NOT_FINISHED` up to three times, including in IRQ mode.
Failed recovery cancels the contact without a click and suppresses it until a valid release.
Return `ESP_OK` with zero points for a valid release; other read errors release the touch.

To enable independent multi-touch control for discrete widgets on LVGL v9:

```c
touch_cfg.multi_touch.mode = ESP_LV_ADAPTER_TOUCH_MODE_MULTI_CONTROL;
touch_cfg.multi_touch.pointers = 2;
```

`pointers` must be at least `2`, must not exceed `CONFIG_ESP_LCD_TOUCH_MAX_POINTS`, and is also limited by the remaining display input slots managed by the adapter.

#### Encoder/Knob

Requires Kconfig option `ESP_LVGL_ADAPTER_ENABLE_KNOB`. See `esp_lv_adapter_input.h` for `esp_lv_adapter_encoder_config_t`.

#### Navigation Buttons

Requires Kconfig option `ESP_LVGL_ADAPTER_ENABLE_BUTTON`. Use `esp_lv_adapter_register_navigation_buttons()`.

### Filesystem Bridge (Optional)

If `ESP_LVGL_ADAPTER_ENABLE_FS` is enabled, mount a memory-mapped asset partition as an LVGL drive. Indexing comes from `esp_mmap_assets`.

```c
#include "esp_lv_fs.h"
#include "esp_mmap_assets.h"

// 1. Create mmap assets handle
mmap_assets_handle_t assets;
const mmap_assets_config_t mmap_cfg = {
    .partition_label = "assets_A",
    .max_files = MMAP_DRIVE_A_FILES,
    .checksum  = MMAP_DRIVE_A_CHECKSUM,
    .flags = { .mmap_enable = true },
};
ESP_ERROR_CHECK(mmap_assets_new(&mmap_cfg, &assets));

// 2. Mount as LVGL filesystem
esp_lv_fs_handle_t fs_handle;
const fs_cfg_t fs_cfg = {
    .fs_letter = 'A',           // Drive letter (A to Z)
    .fs_assets = assets,
    .fs_nums = MMAP_DRIVE_A_FILES,
};
ESP_ERROR_CHECK(esp_lv_adapter_fs_mount(&fs_cfg, &fs_handle));

// 3. Use file paths in LVGL, e.g., "A:my_image.png"
lv_obj_t *img = lv_img_create(lv_scr_act());
lv_img_set_src(img, "A:my_image.png");
```

### Image Decoding (Optional)

Enable `ESP_LVGL_ADAPTER_ENABLE_DECODER` to integrate `esp_lv_decoder` with LVGL. Use LVGL image widgets as usual; load from the mounted drive:

```c
// Use LVGL image widget to load images
lv_obj_t *img = lv_img_create(lv_scr_act());
lv_img_set_src(img, "I:red_png.png");  // I: is the decoder drive letter
```

**Supported Formats**:
- Standard: JPG, PNG, QOI
- Split formats: SJPG, SPNG, SQOI (optimized for embedded systems)
- Hardware acceleration: JPEG, PJPG (if chip supports)

**Details**: Refer to `components/display/tools/esp_lv_decoder/README.md`

### FreeType Fonts (Optional)

Enable `ESP_LVGL_ADAPTER_ENABLE_FREETYPE` and ensure LVGL FreeType is enabled. Then initialize fonts from file or memory:

```c
#include "esp_lv_adapter.h" // FreeType APIs under this header

// Load font from file
esp_lv_adapter_ft_font_handle_t fh;
esp_lv_adapter_ft_font_config_t cfg = {
    .name = "F:my_font.ttf",         // Font file path (Note: no slash after colon for mmap assets)
    .size = 30,                      // Font size
    .style = ESP_LV_ADAPTER_FT_FONT_STYLE_NORMAL,
};
ESP_ERROR_CHECK(esp_lv_adapter_ft_font_init(&cfg, &fh));
const lv_font_t *font30 = esp_lv_adapter_ft_font_get(fh);

// Use the font
lv_obj_set_style_text_font(label, font30, 0);
```

**Stack Configuration**:

| LVGL Version | Required Setting | Explanation |
|--------------|------------------|-------------|
| v8 | Ensure the caller task has enough stack | Font initialization runs on calling thread |
| v9 | Ensure LVGL draw threads have enough stack | Font rendering runs on draw threads |

Enable `ESP_LVGL_ADAPTER_FREETYPE_SMALL_RENDER_POOL` to reduce FreeType's render pool from 16KB to 4KB. With LVGL v9, this also removes LVGL's conservative 32KB build-time diagnostic when a smaller draw-thread stack is configured.

Enable `ESP_LVGL_ADAPTER_FREETYPE_MINIMAL_BUILD` to reduce FreeType flash usage on both LVGL v8 and v9 by keeping only the common LVGL runtime font path (`TTF/OTF`, `sfnt`, `smooth` renderer, CFF/OpenType helpers) and dropping legacy font drivers plus optional compressed stream/renderer helpers from the final linked image. Keep this disabled if your project depends on Type1/CID/PFR/Type42/BDF/PCF/FNT fonts, compressed font streams, or SVG/SDF rendering.

Enable `ESP_LVGL_ADAPTER_LVGL_THREAD_STACK_IN_PSRAM` only after validating PSRAM stack safety for the target. This experimental option moves LVGL-created FreeRTOS thread stacks, including LVGL v9 draw threads, to PSRAM.

**Limitations**:
- LVGL v8: Does not support LVGL virtual filesystem (`lv_fs`), use direct file paths or memory buffers
- LVGL v9: Supports virtual filesystem paths (e.g., `"F:font.ttf"`)

### FPS Statistics and Dummy Draw

#### FPS Statistics

Requires `ESP_LVGL_ADAPTER_ENABLE_FPS_STATS`.

```c
// Enable FPS statistics
ESP_ERROR_CHECK(esp_lv_adapter_fps_stats_enable(disp, true));

// Get current FPS
uint32_t fps;
if (esp_lv_adapter_get_fps(disp, &fps) == ESP_OK) {
    printf("Current FPS: %lu\n", fps);
}
```

#### Dummy Draw

Dummy Draw mode bypasses LVGL rendering for direct display control:

```c
ESP_ERROR_CHECK(esp_lv_adapter_set_dummy_draw(disp, true));
ESP_ERROR_CHECK(esp_lv_adapter_dummy_draw_blit(disp, 0, 0, 800, 480, framebuffer, true));
ESP_ERROR_CHECK(esp_lv_adapter_set_dummy_draw(disp, false));
```

Note: When entering Dummy Draw mode, the application must stop LVGL rendering.

See `examples/display/gui/lvgl_dummy_draw` for details.

### Immediate Refresh

Force a synchronous refresh:

```c
esp_lv_adapter_refresh_now(disp);
```

### Area Rounding

Some display panels require that drawing areas must be aligned to specific boundaries (e.g., width/height must be multiples of 8). The adapter provides an area rounding callback feature that allows rounding the drawing area before flushing to hardware.

**Use Cases:**
- Panel hardware requires drawing areas to be aligned to specific boundaries (e.g., 8-pixel alignment)
- Some DMA transfers require aligned buffer sizes
- Optimize hardware transfer efficiency

**Example Code:**

```c
// Define rounding callback function (align area to multiples of 8)
void area_rounder_cb(lv_area_t *area, void *user_data)
{
    // Get alignment value (e.g., 8)
    uint32_t align = *(uint32_t *)user_data;
    
    // Round down x1 and y1
    area->x1 = (area->x1 / align) * align;
    area->y1 = (area->y1 / align) * align;
    
    // Round up x2 and y2
    area->x2 = ((area->x2 + align - 1) / align) * align;
    area->y2 = ((area->y2 + align - 1) / align) * align;
}

// Register rounding callback
uint32_t align_value = 8;  // Align to 8 pixels
ESP_ERROR_CHECK(esp_lv_adapter_set_area_rounder_cb(disp, area_rounder_cb, &align_value));

// Disable rounding callback (pass NULL)
ESP_ERROR_CHECK(esp_lv_adapter_set_area_rounder_cb(disp, NULL, NULL));
```

**Notes:**
- The callback function is called before each area flush
- The callback function should modify the passed `lv_area_t` structure to adjust area boundaries
- Pass `NULL` as the callback function to disable area rounding
- The `user_data` parameter can be used to pass alignment values or other configuration information

### Sleep Management

Safely power down displays while preserving UI state to reduce power consumption. The adapter provides a sleep mechanism that works seamlessly with ESP-IDF Light Sleep.

The adapter boundary is intentionally narrow:
- The adapter decides when LVGL can sleep or wake.
- The application decides what to do with the LCD, backlight, touch power, and board-specific wake sources.
- The adapter does not call `esp_lcd_panel_disp_sleep()`, `esp_lcd_panel_disp_on_off()`, or board LCD deinit/reinit APIs for you.

**Manual Full Sleep Flow:**

```c
// Enter sleep
esp_lv_adapter_sleep_prepare();      // Pauses worker, waits for flush
esp_lcd_panel_del(panel);             // Delete hardware
esp_light_sleep_start();              // Enter Light Sleep (CPU paused, peripherals maintained)

// After Light Sleep returns, reinitialize and recover:
panel = /* reinit LCD hardware */;
esp_lv_adapter_sleep_recover(disp, panel, panel_io);  // Rebinds panel, resumes worker
```

**Auto Sleep Flow:**

```c
esp_lv_adapter_config_t cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
cfg.auto_sleep.enable = true;
cfg.auto_sleep.idle_timeout_ms = 5000;

// Pause-only flow: adapter pauses LVGL, user callback handles panel blank/sleep.
cfg.auto_sleep.mode = ESP_LV_ADAPTER_AUTO_SLEEP_MODE_PAUSE;
cfg.auto_sleep.callbacks.on_enter_sleep = panel_sleep_cb;
cfg.auto_sleep.callbacks.on_exit_sleep = panel_wake_cb;

// User-managed flow: callback performs the complete sleep/deinit/wake/recover sequence.
// cfg.auto_sleep.mode = ESP_LV_ADAPTER_AUTO_SLEEP_MODE_USER;
// cfg.auto_sleep.callbacks.on_enter_sleep = board_light_sleep_cycle_cb;

ESP_ERROR_CHECK(esp_lv_adapter_init(&cfg));
```

**Using with Light Sleep:**

1. **Before entering sleep**: Call `esp_lv_adapter_sleep_prepare()` to pause the adapter task and wait for current flush to complete
2. **Delete hardware**: Call `esp_lcd_panel_del()` to release display hardware resources
3. **Enter Light Sleep**: Call `esp_light_sleep_start()`, which pauses the CPU while maintaining peripheral state
4. **Recover after wake-up**: Reinitialize LCD hardware, then call `esp_lv_adapter_sleep_recover()` to resume adapter operation

**Using Auto Sleep Pause Mode:**

1. Enable `CONFIG_PM_ENABLE` and tickless idle in ESP-IDF
2. Configure `cfg.auto_sleep.mode = ESP_LV_ADAPTER_AUTO_SLEEP_MODE_PAUSE`
3. Provide callbacks that only manage panel or backlight state
4. Registered touch/button/knob inputs automatically notify the adapter on activity; for custom wake sources call `esp_lv_adapter_request_wake()` or `esp_lv_adapter_request_wake_from_isr()`

**Using Auto Sleep User Mode:**

1. Configure `cfg.auto_sleep.mode = ESP_LV_ADAPTER_AUTO_SLEEP_MODE_USER`
2. Implement `on_enter_sleep()` to run your full board flow:
   `esp_lv_adapter_sleep_prepare()` -> LCD deinit -> `esp_light_sleep_start()` -> LCD init -> `esp_lv_adapter_sleep_recover()`
3. Keep panel-specific or board-specific actions in the application callback, not in the adapter

**PAUSE Mode: Touch/Button Wake**

PAUSE mode releases `ESP_PM_NO_LIGHT_SLEEP` when idle; the system enters tickless light sleep automatically. Waking from a touch or button interrupt requires two steps — both are required:

- **MCU wake** (app): configure `gpio_wakeup_enable()` + `esp_sleep_enable_gpio_wakeup()` in `on_enter_sleep`
- **Adapter resume** (built-in): touch drivers call `esp_lv_adapter_request_wake_from_isr()` from ISR; button/knob drivers call `esp_lv_adapter_request_wake()` from their task callbacks

```c
static void panel_sleep_cb(void *user_data)
{
    bsp_display_backlight_off();
    gpio_wakeup_enable(TOUCH_INT_GPIO, GPIO_INTR_LOW_LEVEL);
    esp_sleep_enable_gpio_wakeup();
}

static void panel_wake_cb(void *user_data)
{
    gpio_wakeup_disable(TOUCH_INT_GPIO);
    bsp_display_backlight_on();
}
```

**Key Features:**
- UI state preserved (no need to recreate widgets)
- Touch inputs remain registered (power down separately if needed)
- Multi-display: call `sleep_recover()` for each display
- Seamless integration with Light Sleep for low-power standby

**⚠️ Advanced:** Use `esp_lv_adapter_pause()`/`resume()` for custom flows, but do NOT mix with `sleep_prepare()`

### Using `pause()` / `resume()` with Tickless Auto Light Sleep

If tickless auto Light Sleep is enabled, `esp_lv_adapter_pause()` / `resume()` can be used without calling `esp_light_sleep_start()` manually.

**Notes:**
- Use `pause()` / `resume()` for pause-only auto sleep flows; use `sleep_prepare()` / `sleep_recover()` when LCD hardware must be deleted and recreated
- On LVGL v9, ticks are read on demand via `lv_tick_set_cb()` (no periodic `LVGL tick` timer in `esp_timer_dump(stdout)`) and freeze automatically while paused; on LVGL v8, the internal `LVGL tick` timer is stopped (`Period = 0`, `Alarm = 0`)
- Do not mix manual `pause()` with `sleep_prepare()`

---

## Configuration (Kconfig)

Configure via `idf.py menuconfig`:

| Option | Description |
|--------|-------------|
| `ESP_LVGL_ADAPTER_ENABLE_FS` | Enable filesystem bridge (`esp_lv_fs`) |
| `ESP_LVGL_ADAPTER_ENABLE_DECODER` | Enable image decoder (`esp_lv_decoder`) |
| `ESP_LVGL_ADAPTER_ENABLE_FREETYPE` | Enable FreeType vector font support |
| `ESP_LVGL_ADAPTER_ENABLE_FPS_STATS` | Enable FPS monitoring APIs |
| `ESP_LVGL_ADAPTER_ENABLE_BUTTON` | Enable navigation button input support |
| `ESP_LVGL_ADAPTER_ENABLE_KNOB` | Enable rotary encoder input support |
| `ESP_LVGL_ADAPTER_PARTIAL_AUX_IMG_CACHE` | Resolve repeated decoding issues in partial modes by setting image cache to max |
| `ESP_LVGL_ADAPTER_ROTATE_IN_DRAW` | LVGL 9.5/9.6: draw a rotated `DOUBLE_DIRECT` display in the panel's orientation (see Rotation Limitations) |
| `ESP_LVGL_ADAPTER_ROTATE_IMAGE_CACHE_SIZE_KB` | Optional PSRAM budget for immutable rotated images; zero disables it (default) |

**Default Task Stack Size**:
- LVGL adapter task stack: 8KB

---

## Limitations & Notes

### Interface and Tearing Mode Support

| Interface Type | Supported Tearing Modes |
|---------------|------------------------|
| RGB / MIPI DSI | `NONE`, `DOUBLE_FULL`, `TRIPLE_FULL`, `DOUBLE_DIRECT`, `DOUBLE_PARTIAL`, `TRIPLE_PARTIAL` |
| OTHER (SPI/I2C/I80/QSPI) | `NONE`, `TE_SYNC` |

### Rotation Limitations

- **RGB/MIPI DSI**:
  - `TEAR_AVOID_MODE_NONE` **forbids rotation** (any non-zero rotation is rejected)
  - With `ESP_LVGL_ADAPTER_ROTATE_IN_DRAW` (LVGL 9.5/9.6, `DOUBLE_DIRECT`), LVGL draws the rotated UI straight into the panel's frame buffers in the panel's orientation, through LVGL's matrix rotation, avoiding a separate rotation of the completed upright frame. Of the three frame buffers, LVGL draws into the one neither on screen nor waiting to be, so a frame is not held back until the panel's next refresh. Requires `CONFIG_LV_USE_MATRIX` and `CONFIG_LV_DRAW_TRANSFORM_USE_MATRIX`. Widgets are drawn by LVGL's software renderer into an upright tile, preferably in internal RAM, which the PPA rotates into the frame buffer while the CPU draws the next one (the CPU rotates on chips without a PPA). With `LV_DRAW_SW_DRAW_UNIT_CNT` above 1 on a dual-core chip, the tiles are painted on both cores. The LVGL task's stack is raised to `LV_DRAW_THREAD_STACK_SIZE` (32 KB with FreeType or ThorVG), because widgets are then drawn on that task rather than on LVGL's draw threads. Dummy-draw frames are shown as the panel stores them, not rotated. LVGL's own copies between the frame buffers (it keeps them in step at the start of each DIRECT refresh, with the CPU, even when nothing will be drawn) are made by `lv_draw_ortho` instead: written down, then only what the next frame does not draw is copied, by the PPA, at that frame's start; LVGL is not patched. A large picture stored in flash is drawn through the tiles rather than read by the PPA, which reads flash more slowly than the CPU

- **OTHER (SPI/I2C/I80/QSPI)**:
  - `NONE` and synchronous `TE_SYNC` do not apply adapter-side 90°/270° rotation; configure panel orientation and matching touch mapping
  - High-performance asynchronous `TE_SYNC` applies adapter-side software rotation; keep the panel in native orientation and map touch coordinates to the logical orientation

- **MONO (Monochrome)**:
  - **Fully supports rotation** (0°/90°/180°/270°)
  - Rotation is handled at the software level by LVGL
  - Supports both I1 horizontal tiled (HTILED) and vertical tiled (VTILED) layouts
  - No additional configuration needed, just set via the `rotation` parameter

### Object rotation and scaling

The compatibility hooks support LVGL 9.5.x and 9.6.x. Enabling this option
with another LVGL 9 version fails configuration explicitly; leaving it disabled
retains the adapter's existing version compatibility.

Object-style rotation and scale, including transformed parents and nested objects,
use LVGL's software bitmap layers on this adapter's software `DOUBLE_DIRECT`
RGB/DSI displays. This includes screen rotation 0: the matrix-transform build
option is global, so an unrotated display also needs the object policy. The
screen's matrix rotation still goes through `lv_draw_ortho`.

The per-display policy defaults to false in LVGL and is enabled only for these
adapter displays. Other displays keep their renderer's matrix path. Custom object
matrices and skew stay on their existing path; general affine/skew software support
is not added. Bitmap layers need additional memory and resampling time for
transformed objects, so correctness checks are not speed measurements.

Independent pixel regressions and hardware validation are documented in
[the host tests](test_apps/host_ortho/README.md).

### Working memory and compatibility hooks

The default tile allocation block is 128 KiB. The PPA/two-core pipeline requests
up to four blocks plus alignment padding; when fewer internal blocks are
available, it shares them into smaller tiles. The first block can fall back to
PSRAM. Worker stacks, the adapter task stack and transformed-object bitmap layers
add memory beyond these tiles. The optional image-cache budget below covers
aligned cached pixels, not total renderer memory. Check both peak memory and the
largest free internal block with the application's fonts, images and widgets.

Three build-time helpers adapt supported LVGL 9.5/9.6 sources: object-layer
selection, FreeRTOS worker ownership and global OS-mutex cleanup. Their changes
are guarded by adapter build definitions and installed atomically for reused
component caches. These hooks use LVGL internals and require review when upgrading
LVGL. Performance depends on the workload and memory contention; avoiding the
final frame-rotation pass does not remove tile transfers or DIRECT-buffer
synchronization. See the host tests for exact and bounded pixel-comparison cases.

### Repeated images with rotation-in-draw

`CONFIG_ESP_LVGL_ADAPTER_ROTATE_IMAGE_CACHE_SIZE_KB` sets a maximum PSRAM
budget for opaque, unscaled images whose pixels are in flash. The first draw
uses the normal path; the second builds a rotated copy, and later draws copy
that buffer without another rotation. This targets repeatedly redrawn backgrounds.
It does not increase the frame rate of changing video or camera images.

The cache is off by default. For example, `2048` allows at most 2 MiB of aligned
pixel allocations, shared across displays. A 1280x720 RGB565 background needs
about 1.76 MiB plus row/alignment padding. Least recently used images are evicted;
allocation failure or an image exceeding the budget uses the normal path.
Cached pixels use PSRAM, preserving internal RAM for rendering tiles, and are
freed when LVGL is deinitialized. Images marked `LV_IMAGE_FLAGS_MODIFIABLE`
are always excluded.

With two rendering cores, a dedicated mutex serializes each text draw, including
consumption of its glyph bitmaps, so application font callbacks need not be
reentrant. Other drawing in both tiles remains parallel.

With rotation-in-draw enabled, the adapter also keeps completed LVGL FreeRTOS worker tasks suspended until
their owner deletes them. This prevents a returning SW worker from deleting its
own task just before the SW-unit destructor deletes the same handle.

The cache-enabled target test uses `sdkconfig.ci.rotate_in_draw_cache` and the
`[ortho_cache]` Unity tag. For pixel comparisons and regression reproduction
without a board, see [the host runner](test_apps/host_ortho/README.md). The
`[render_thread_lifecycle]` target test is run 16 times by its pytest case to
exercise repeated adapter initialization and teardown.

### Buffering and Render Modes

- **Mode Mapping**:
  - `DOUBLE_FULL` / `TRIPLE_FULL` → FULL render mode
  - `DOUBLE_DIRECT` → DIRECT render mode
  - `TE_SYNC`: synchronous mode → FULL; asynchronous high-performance mode → DIRECT
  - Others (incl. `DOUBLE_PARTIAL`, `TRIPLE_PARTIAL`) → PARTIAL render mode
  
- **LVGL Draw Buffer Count**:
  - `DOUBLE_PARTIAL` / `TRIPLE_PARTIAL`: 1 buffer
  - `DOUBLE_FULL` / `DOUBLE_DIRECT` / `TRIPLE_FULL`: 2 buffers
  - `TE_SYNC`: 1 LVGL draw buffer; asynchronous high-performance mode adds 1 adapter staging buffer
  - FULL/DIRECT default: 2 buffers
  - Otherwise: 1 buffer
  
- **OTHER + NONE**:
  - No panel frame buffers requested
  - Adapter sends partial stripes from LVGL draw buffer

### PPA/DMA2D Acceleration

- `profile.enable_ppa_accel` enables PPA drawing only for that display. Unowned offscreen tasks use software; set the draw descriptor's `base.obj` to its owning object when drawing to a canvas.
- On a display rotated with `ESP_LVGL_ADAPTER_ROTATE_IN_DRAW`, `enable_ppa_accel` is ignored (with a warning): `lv_draw_ortho` already uses the PPA there to rotate each tile and fill plain rectangles.
- LVGL v9 accelerates straight ARGB8888 images onto RGB565/RGB888 and large single-color A8 masks. Non-normal blend modes, images with separate masks and premultiplied formats use software.
- Measured size cutoffs keep small draws and SRAM copies/fills on software; large PSRAM copies remain eligible. LVGL v8 also uses software for byte-swapped RGB565, transparent targets and custom pixel callbacks.
- Shared drawing clients and previous blend handlers are released or restored when the last accelerated display is removed.
- LVGL v9 PPA drawing requires `LV_DRAW_SW_DRAW_UNIT_CNT == 1`.
- Rotation uses PPA when possible; otherwise CPU copy with cache-friendly blocks
- Drawing and rotation automatically use software when output alignment, buffer capacity or dimensions do not meet PPA requirements; no extra configuration is needed.
- **Effect**:
  - PPA reduces CPU load
  - Usually does not deliver noticeable FPS gains

---

## Deinitialization

Recommended cleanup order when shutting down UI:

```c
// 1. (Optional) Explicitly unregister input devices ahead of deinit.
//    If skipped, esp_lv_adapter_deinit() handles this automatically
//    via each device type's dedicated unregister path.
esp_lv_adapter_unregister_touch(touch);
// esp_lv_adapter_unregister_encoder(encoder);
// esp_lv_adapter_unregister_navigation_buttons(buttons);

// 2. (Optional) Explicitly unregister display(s) ahead of deinit.
//    esp_lv_adapter_unregister_display() internally pauses the adapter,
//    waits for the current flush to complete, then unregisters safely.
//    If skipped, esp_lv_adapter_deinit() clears remaining displays.
esp_lv_adapter_unregister_display(disp);

// 3. Unmount filesystem(s) (if used)
esp_lv_adapter_fs_unmount(fs_handle);
// Release mmap assets
mmap_assets_del(assets);

// 4. Deinitialize adapter.
//    Internally: pauses the adapter task, waits for all pending flushes
//    to complete, unregisters any remaining input devices and displays,
//    stops the LVGL tick timer, and calls lv_deinit() where applicable.
//    FreeType fonts are auto-cleaned if enabled.
esp_lv_adapter_deinit();
```

---

## Compatibility

- **ESP-IDF**: >= 5.5.5
- **LVGL**: >= 8, < 10 (v8/v9 supported)

### ESP-IDF Patches

#### PPA Freeze Fix (ESP32-P4)

If you encounter display freeze when using `ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_PARTIAL` mode with screen rotation enabled on ESP32-P4, you need to apply the following patch:

**Target Version**: ESP-IDF `tags/v6.0` (commit `662a3be354759d9487bf4b1a629fadb766cb1800`)

**Patch File**: `0001-bugfix-ppa-Temporary-fix-for-the-PPA-hang-issue.patch`

**How to Apply**:

In your ESP-IDF repository root directory:

```bash
cd $IDF_PATH
git apply /path/to/esp_lvgl_adapter/0001-bugfix-ppa-Temporary-fix-for-the-PPA-hang-issue.patch
```

**Issue Description**:
- This patch fixes a display freeze issue on ESP32-P4 when using `ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_PARTIAL` mode with rotation enabled, caused by PPA hardware acceleration
- Only affects scenarios that meet ALL of the following conditions:
  - Using ESP32-P4 chip
  - Using `TRIPLE_PARTIAL` tear avoidance mode
  - Screen rotation enabled (90°/270°)
- Not required for other configuration combinations or chips

**Verify Patch Applied**:

Check if `components/esp_driver_ppa/src/ppa_srm.c` contains the following code:

```c
ppa_ll_srm_bypass_mb_order(platform->hal.dev, true);
```

---

## Examples

| Example | Path | Description |
|---------|------|-------------|
| Common demo | `examples/display/gui/lvgl_common_demo` | Unified LVGL demo supporting multiple LCD interfaces |
| Multiple displays | `examples/display/gui/lvgl_multi_screen` | Multi-display management |
| Image decoding | `examples/display/gui/lvgl_decode_image` | Image decoder showcase |
| FreeType fonts | `examples/display/gui/lvgl_freetype_font` | FreeType font loading and usage |
| Dummy Draw | `examples/display/gui/lvgl_dummy_draw` | Dummy Draw switching |

---

## Troubleshooting

### FreeType Crashes or Renders Incorrectly

**Solutions**:
- Ensure LVGL FreeType is enabled (`CONFIG_LV_USE_FREETYPE=y`)
- If using a smaller LVGL v9 draw-thread stack, enable `CONFIG_ESP_LVGL_ADAPTER_FREETYPE_SMALL_RENDER_POOL`.
- If using `CONFIG_ESP_LVGL_ADAPTER_FREETYPE_MINIMAL_BUILD`, verify the font format is still within the retained TTF/OTF-focused subset.
- If crashes persist, increase the caller task stack on LVGL v8 or `CONFIG_LV_DRAW_THREAD_STACK_SIZE` on LVGL v9.

### Screen Tearing or Flicker

**Possible Causes**:
- Inappropriate tearing mode
- Incorrect frame buffer count
- Improper rotation config

**Solutions**:
1. Choose appropriate tearing mode based on use case
2. Use `esp_lv_adapter_get_required_frame_buffer_count()` to compute correct frame buffer count

### Decoder or FS Not Working

**Possible Causes**:
- Kconfig options not enabled
- Component dependencies missing
- Asset partition not flashed

**Solutions**:
1. Verify corresponding Kconfig options
2. Ensure dependencies like `esp_mmap_assets` are added
3. Verify asset partition is properly packed and flashed

### LVGL Object API Crashes

**Possible Cause**:
- Accessing LVGL APIs without lock in multi-threaded environment

**Solution**:
```c
// All LVGL API calls must be protected by lock
if (esp_lv_adapter_lock(-1) == ESP_OK) {
    // LVGL API calls
    esp_lv_adapter_unlock();
}
```

---

## Glossary

| Term | Description |
|------|-------------|
| **Panel frame buffers** | Hardware frame buffers owned by the panel driver |
| **LVGL draw buffer** | RAM used by LVGL to render stripes/frames before flush |
| **Partial refresh** | Updating a sub-region (dirty area) of the screen instead of full screen |
| **Direct mode** | LVGL renders directly to the frame buffer (reduced copies; suited to small-area updates) |
| **PPA** | Pixel Processing Accelerator used for hardware-accelerated rotate/scale/memcpy-like operations |
| **Tearing** | Visual artifact when screen updates while being scanned; mitigated by buffering strategies |

---

## See Also

- [ESP LV FS Component](../esp_lv_fs/README.md)
- [ESP LV Decoder Component](../esp_lv_decoder/README.md)
- [ESP Mmap Assets Component](../esp_mmap_assets/README.md)

---

## License

Apache-2.0

---

**Related Links**:
- [Component Registry](https://components.espressif.com/components/espressif/esp_lvgl_adapter)
- [ESP-IDF Documentation](https://docs.espressif.com/projects/esp-idf/)
- [LVGL Documentation](https://docs.lvgl.io/)
