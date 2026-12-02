[![组件服务](https://components.espressif.com/components/espressif/esp_lvgl_adapter/badge.svg)](https://components.espressif.com/components/espressif/esp_lvgl_adapter)

# ESP LVGL Adapter

[English](README.md) | 中文

## 目录

- [组件说明](#组件说明)
- [添加到工程](#添加到工程)
- [快速开始](#快速开始)
- [使用说明](#使用说明)
  - [决策流程](#决策流程)
  - [显示注册与防撕裂](#显示注册与防撕裂)
  - [缓冲调优](#缓冲调优默认与建议)
  - [硬件初始化](#硬件初始化设置-num_fbs)
  - [常用方案](#常用方案)
  - [任务栈与 PSRAM](#任务栈与-psram)
  - [线程安全](#线程安全)
  - [输入设备](#输入设备)
  - [文件系统桥接](#文件系统桥接可选)
  - [图片解码](#图片解码可选)
  - [FreeType 字体](#freetype-字体可选)
  - [FPS 与 Dummy Draw](#fps-与-dummy-draw)
  - [立即刷新](#立即刷新)
  - [区域对齐（Area Rounding）](#区域对齐area-rounding)
  - [睡眠管理](#睡眠管理)
- [配置项 (Kconfig)](#配置项kconfig)
- [限制与注意事项](#限制与注意事项)
- [反初始化](#反初始化)
- [兼容性](#兼容性)
- [示例](#示例)
- [常见问题](#常见问题)
- [术语表](#术语表)
- [参考](#参考)
- [许可证](#许可证)

---

## 组件说明

`esp_lvgl_adapter` 为 ESP-IDF 工程提供统一的 LVGL 适配层，涵盖显示注册、防撕裂策略、LVGL 线程安全访问，以及文件系统/图片解码/FreeType 字体的可选集成。兼容 LVGL v8 与 v9。

### 特性

- **统一的显示注册接口**：支持 MIPI DSI / RGB / QSPI / SPI / I2C / I80 等多种显示接口
- **防撕裂策略**：提供多种防撕裂模式
- **线程安全**：提供 `lock/unlock` API，保证多线程环境下的安全访问
- **可选模块** (通过 Kconfig 开关控制)：
  - 文件系统桥接 (`esp_lv_fs`)
  - 图片解码 (`esp_lv_decoder`)
  - FreeType 矢量字体
  - FPS 统计、Dummy Draw（不实际输出到显示器）
- **多屏支持**：可同时管理多个显示设备

---

## 添加到工程

### 通过组件服务添加

```sh
idf.py add-dependency "espressif/esp_lvgl_adapter"
```

### 在 `idf_component.yml` 中声明

```yaml
dependencies:
  espressif/esp_lvgl_adapter: "*"
```

### 系统要求

- **ESP-IDF**：>= 5.5.5
- **LVGL**：8.x 或 9.x（自动适配版本）
- **可选依赖**：根据启用的功能需要满足相应的组件依赖

本地 `components/lvgl` 缺少版本元数据时，从标准头文件识别主版本。
非空的 `LVGL_VERSION` 环境变量可覆盖识别结果；无法识别的源码布局会警告并回退到 LVGL 9。

### 构建与运行

```sh
idf.py set-target esp32s3   # 设置目标芯片（或 esp32、esp32c3、esp32p4 等）
idf.py build                # 构建工程
idf.py flash monitor        # 烧录并查看日志
```

---

## 快速开始

以下是一个最小化的使用示例，展示如何初始化适配器并注册显示设备：

```c
#include "esp_lv_adapter.h"  // 包含显示与输入适配接口

void app_main(void)
{
    // 步骤 0: 使用 esp_lcd API 创建面板和面板 IO（此处省略具体实现）
    esp_lcd_panel_handle_t panel = /* ... */;
    esp_lcd_panel_io_handle_t panel_io = /* ... 或 NULL */;

    // 步骤 1: 初始化适配器
    esp_lv_adapter_config_t cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    ESP_ERROR_CHECK(esp_lv_adapter_init(&cfg));

    // 步骤 2: 注册显示设备（根据接口类型选择相应的默认配置宏）
    esp_lv_adapter_display_config_t disp_cfg = ESP_LV_ADAPTER_DISPLAY_RGB_DEFAULT_CONFIG(
        panel,           // LCD 面板句柄
        panel_io,        // LCD 面板 IO 句柄（某些接口可为 NULL）
        800,             // 水平分辨率
        480,             // 垂直分辨率
        ESP_LV_ADAPTER_ROTATE_0 // 旋转角度
    );
    lv_display_t *disp = esp_lv_adapter_register_display(&disp_cfg);
    assert(disp != NULL);

    // 步骤 3: (可选) 注册输入设备
    // 使用 esp_lcd_touch API 创建触摸句柄（此处省略具体实现）
    // esp_lcd_touch_handle_t touch_handle = /* ... */;
    // esp_lv_adapter_touch_config_t touch_cfg = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, touch_handle);
    // lv_indev_t *touch = esp_lv_adapter_register_touch(&touch_cfg);
    // assert(touch != NULL);

    // 步骤 4: 启动适配器任务
    ESP_ERROR_CHECK(esp_lv_adapter_start());

    // 步骤 5: 使用 LVGL API 绘制界面（需要先加锁）
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        lv_obj_t *label = lv_label_create(lv_scr_act());
        lv_label_set_text(label, "Hello LVGL!");
        lv_obj_center(label);
        esp_lv_adapter_unlock();
    }
}
```

---

## 使用说明

本节将指导您在 ESP-IDF 项目中集成 LVGL 适配器。

### 推荐的 SDKCONFIG 配置

在项目的 `sdkconfig.defaults` 中添加以下配置以获得最佳 LVGL 性能：

#### 核心 LVGL 配置

```ini
# FreeRTOS 时钟频率（提高定时器精度）
CONFIG_FREERTOS_HZ=1000

# LVGL 操作系统集成
CONFIG_LV_OS_FREERTOS=y

# 使用标准 C 库函数
CONFIG_LV_USE_CLIB_MALLOC=y
CONFIG_LV_USE_CLIB_STRING=y
CONFIG_LV_USE_CLIB_SPRINTF=y

# 显示刷新率（单位：毫秒，15ms ≈ 66 FPS）
CONFIG_LV_DEF_REFR_PERIOD=15

# 启用样式缓存以提高性能
CONFIG_LV_OBJ_STYLE_CACHE=y
```

#### 多核优化（ESP32-S3/P4）

对于多核芯片，启用并行渲染：

```ini
# 使用 2 个绘制线程以提高性能
CONFIG_LV_DRAW_SW_DRAW_UNIT_CNT=2
```

#### PSRAM 优化（如果可用）

对于带有 PSRAM 的设备，优化缓存和 XIP 设置：

**ESP32-S3：**
```ini
CONFIG_SPIRAM_XIP_FROM_PSRAM=y
CONFIG_ESP32S3_INSTRUCTION_CACHE_32KB=y
CONFIG_ESP32S3_DATA_CACHE_64KB=y
CONFIG_ESP32S3_DATA_CACHE_LINE_64B=y
```

**ESP32-P4：**
```ini
CONFIG_SPIRAM_XIP_FROM_PSRAM=y
CONFIG_CACHE_L2_CACHE_256KB=y
CONFIG_CACHE_L2_CACHE_LINE_128B=y
```

#### 性能优化

```ini
# 启用编译器优化
CONFIG_COMPILER_OPTIMIZATION_PERF=y
```

> **注意**：这些是推荐的基准配置。请根据您的具体需求和可用资源进行调整。

### 决策流程

在开始使用前，请按以下流程做出决策：

1. **选择接口类型**：确定使用的显示接口（MIPI DSI / RGB / QSPI / SPI / I2C / I80）
2. **选择默认配置宏**：根据接口类型选择对应的 `ESP_LV_ADAPTER_DISPLAY_XXX_DEFAULT_CONFIG` 宏
3. **选择合适的防撕裂模式**（仅 RGB/MIPI DSI 接口支持）：
   - 计算所需的帧缓冲数量 (`num_fbs`)
   - 将 `num_fbs` 传入 esp_lcd 面板配置
4. **调节缓冲大小**：根据内存与吞吐需求调整 `buffer_height`

### 显示注册与防撕裂

#### 接口类型与默认配置宏

根据您的显示接口选择对应的配置宏：

| 接口类型 | 默认配置宏 | 默认防撕裂模式 |
|---------|-----------|--------------|
| MIPI DSI | `ESP_LV_ADAPTER_DISPLAY_MIPI_DEFAULT_CONFIG(...)` | `ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT_MIPI_DSI` |
| RGB | `ESP_LV_ADAPTER_DISPLAY_RGB_DEFAULT_CONFIG(...)` | `ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT_RGB` |
| SPI/I2C/I80/QSPI (带 PSRAM) | `ESP_LV_ADAPTER_DISPLAY_SPI_WITH_PSRAM_DEFAULT_CONFIG(...)` | `ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT` (即 `NONE`) |
| SPI/I2C/I80/QSPI (无 PSRAM) | `ESP_LV_ADAPTER_DISPLAY_SPI_WITHOUT_PSRAM_DEFAULT_CONFIG(...)` | `ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT` (即 `NONE`) |
| MONO (单色显示) | `ESP_LV_ADAPTER_DISPLAY_SPI_MONO_DEFAULT_CONFIG(...)` | `ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT` (即 `NONE`) |

**注意**：
- MIPI DSI 和 RGB 支持基于帧缓冲的防撕裂模式
- SPI/I2C/I80/QSPI 等接口在适配器中统称为 "OTHER" 接口，支持 `NONE` 和基于 GPIO 的 `TE_SYNC`
- MONO（单色显示）接口支持 I1 水平平铺 (HTILED) 和垂直平铺 (VTILED) 两种布局，且**支持旋转**

#### 计算帧缓冲数量

在 RGB/MIPI DSI 初始化前，需要计算所需的帧缓冲数量：

```c
uint8_t num_fbs = esp_lv_adapter_get_required_frame_buffer_count(
    ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT_RGB,  // 防撕裂模式
    ESP_LV_ADAPTER_ROTATE_0                // 旋转角度
);
// 将 num_fbs 传入 esp_lcd 面板配置
```

**帧缓冲数量规则**：
- 非 0° 旋转（`DOUBLE_PARTIAL` 除外）或三缓冲模式：需要 **3** 个帧缓冲
- 启用 `ESP_LVGL_ADAPTER_ROTATE_IN_DRAW`（LVGL v9）且旋转的 `DOUBLE_DIRECT`：与未启用时相同，需要 **3** 个帧缓冲；面板等待刷新时 LVGL 在第三个帧缓冲中绘制下一帧（只有 2 个时仍可工作，但每帧都要等待刷新）
- 未旋转的双缓冲模式以及 `DOUBLE_PARTIAL`：需要 **2** 个帧缓冲
- 单缓冲模式：需要 **1** 个帧缓冲

#### 防撕裂模式选择

根据您的应用场景选择合适的防撕裂模式：

| 防撕裂模式 | 适用场景 | 帧缓冲数 | 内存占用 | 支持接口 |
|-----------|---------|---------|---------|---------|
| `TRIPLE_PARTIAL` | 旋转（90°/270°）<br>高分辨率流畅 UI | 3 | 高 | RGB / MIPI DSI |
| `TRIPLE_FULL` | 整屏/大区域刷新<br>内存充足 | 3 | 高 | RGB / MIPI DSI |
| `DOUBLE_FULL` | 大区域刷新<br>内存较紧 | 2，旋转时为 3 | 中 / 高 | RGB / MIPI DSI |
| `DOUBLE_DIRECT` | 小区域更新<br>控件/局部变化 | 2，旋转时为 3 | 中 / 高 | RGB / MIPI DSI |
| `TE_SYNC` | 支持 TE 同步的 SPI/I2C/I80/QSPI 屏幕<br>可选高性能刷新 | 1 或 2 | 低 / 中 | SPI / I2C / I80 / QSPI |
| `NONE` | 静态 UI<br>超低内存 | 1 | 低 | 所有接口 |

**重要限制**：
- RGB/MIPI DSI 在 `TEAR_AVOID_MODE_NONE` 下**不支持旋转**（任何非 0 旋转会被拒绝）
- LVGL 9.0/9.1 在自动 stride 对齐会增加行尾填充时，不支持使用面板帧缓冲区的 FULL/DIRECT 模式；此类配置需使用 LVGL 9.2 或更高版本
- OTHER (SPI/I2C/I80/QSPI) 接口支持 `NONE` 和 `TE_SYNC` 模式；高性能 TE 支持 adapter 旋转，其他配置需使用面板方向并同步调整触摸映射
- MONO (单色显示) 接口**支持软件旋转**（0°/90°/180°/270°），通过 LVGL 进行像素级旋转处理
- `TE_SYNC` 模式要求面板提供 TE 信号并连接到 ESP GPIO。标准模式使用 `ESP_LV_ADAPTER_DISPLAY_SPI_WITH_PSRAM_TE_DEFAULT_CONFIG`；如需让 LVGL 渲染与 TE 同步传输重叠，使用 `ESP_LV_ADAPTER_DISPLAY_SPI_WITH_PSRAM_TE_HIGH_PERFORMANCE_CONFIG`。高性能模式需要 PSRAM 和额外的整帧内存；`examples/display/gui/common` 中兼容的接口默认启用该模式

#### 内存估算

整帧显存大小 ≈ `水平分辨率 × 垂直分辨率 × 每像素字节数`

**示例**（RGB565 格式，2 字节/像素）：
- 800×480 分辨率：≈ 750 KB
- 三缓冲：≈ 2.2 MB
- **结论**：通常需要 PSRAM 支持

### 按需配置诊断

显示注册成功后，可从任务上下文调用：

```c
ESP_ERROR_CHECK(esp_lv_adapter_dump_display_config(disp));
```

该函数自动获取适配器锁，按 INFO 日志级别输出 panel 配置尺寸、LVGL 逻辑尺寸、旋转、
颜色位深、实际渲染模式、已绑定的 panel framebuffer，以及当前 LVGL draw buffer 的容量和
内存位置。panel 的 `payload_bytes_each` 是像素数据大小，draw buffer 的 `capacity_bytes`
是 LVGL 登记容量（v9 单色模式包含调色板），均不代表 heap 实占或显示链路总内存。
v9 的 stride 是当前布局，可随局部刷新变化。异步 TE 的 staging 单独标记；panel 在睡眠解绑期间省略 buffer 明细。
诊断仅在调用时输出，不创建任务，也不改变配置。

### 缓冲调优（默认与建议）

#### 默认 `buffer_height` 值

不同接口的 `buffer_height` 默认值（详见 `esp_lv_adapter_display.h`）：

| 接口类型 | 默认 `buffer_height` | 说明 |
|---------|---------------------|------|
| MIPI DSI | 50 | 中等条带高度 |
| RGB | 50 | 中等条带高度 |
| OTHER + PSRAM | 逻辑整屏高度 | 整屏高度分区，吞吐更高 |
| OTHER 无 PSRAM | 10 | 小条带以节省 RAM |

#### 绘图缓冲区的内存位置

RGB/MIPI DSI 的 `DOUBLE_PARTIAL` 和 `TRIPLE_PARTIAL` 始终使用**一个片内 SRAM LVGL 绘图缓冲区**，
不受 `profile.use_psram` 影响。条带渲染后复制或旋转到面板帧缓冲区，
后者的内存位置由 `esp_lcd` 初始化配置决定。

绘图缓冲区包含 `buffer_height` 个逻辑行，宽度随旋转方向变化。LVGL v9 的行步长
包含对齐填充。以逻辑宽度 480 像素的 RGB565 为例，无填充时 50 行占 48,000 字节。
若 SRAM 分配失败，可减小 `buffer_height`。

#### 调优建议

- **提高 `buffer_height`**：
  - ✅ 提升吞吐量（减少 flush 次数、增大条带）
  - ❌ 增加 RAM 占用
  
- **降低 `buffer_height`**：
  - ✅ 节省 RAM
  - ❌ 增加 flush 次数，可能降低性能

### 硬件初始化：设置 `num_fbs`

在 RGB/MIPI DSI 初始化阶段，需要提前计算并传入面板帧缓冲数量：

```c
// 1. 选择防撕裂模式和旋转角度
esp_lv_adapter_tear_avoid_mode_t tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT_MIPI_DSI;
esp_lv_adapter_rotation_t rotation = ESP_LV_ADAPTER_ROTATE_0;

// 2. 计算所需帧缓冲数量
uint8_t num_fbs = esp_lv_adapter_get_required_frame_buffer_count(tear_avoid_mode, rotation);

// 3. 将 num_fbs 传入 esp_lcd 面板配置
#if SOC_MIPI_DSI_SUPPORTED
esp_lcd_dpi_panel_config_t dpi_cfg = {
    .num_fbs = num_fbs,
    // ... 其他 MIPI DSI DPI 配置
};
#endif

#if SOC_LCDCAM_RGB_LCD_SUPPORTED
esp_lcd_rgb_panel_config_t rgb_cfg = {
    .num_fbs = num_fbs,
    // ... 其他 RGB 配置
};
#endif
```

具体实现请参考示例工程和测试应用中的配置。

### 任务栈与 PSRAM

#### 适配器 LVGL 任务栈

适配器的 LVGL 任务栈默认为 8KB，支持将其放入 PSRAM：

```c
esp_lv_adapter_config_t cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
cfg.stack_in_psram = true;   // 尝试将任务栈放入 PSRAM
ESP_ERROR_CHECK(esp_lv_adapter_init(&cfg));
```

**说明**：
- 默认栈大小：8KB（适合大多数应用）
- 若 PSRAM 不可用会自动回退到片内 RAM
- PSRAM 时延略高于片内 RAM，但对 UI 任务影响小

### 线程安全

LVGL API **不是线程安全的**，多线程访问时必须使用适配器锁：

```c
if (esp_lv_adapter_lock(-1) == ESP_OK) {
    lv_obj_t *btn = lv_btn_create(lv_scr_act());
    lv_obj_set_size(btn, 100, 50);
    esp_lv_adapter_unlock();
}
```

### 输入设备

#### 触摸屏

适配器提供了触摸设备注册的默认配置宏 `ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG`，简化配置过程：

```c
// 使用默认配置宏注册触摸设备
esp_lv_adapter_touch_config_t touch_cfg = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, touch_handle);
lv_indev_t *touch = esp_lv_adapter_register_touch(&touch_cfg);
assert(touch != NULL);
```

**参数说明**：
- `disp`：关联的 LVGL 显示设备
- `touch_handle`：通过 `esp_lcd_touch` API 创建的触摸句柄
- 默认缩放比例：x = 1.0, y = 1.0

如需在 LVGL v9 下为离散控件启用独立多点控制，可额外设置：

```c
touch_cfg.multi_touch.mode = ESP_LV_ADAPTER_TOUCH_MODE_MULTI_CONTROL;
touch_cfg.multi_touch.pointers = 2;
```

`pointers` 至少为 `2`，不能超过 `CONFIG_ESP_LCD_TOUCH_MAX_POINTS`，同时还会受到适配器当前可用 display input slot 数量限制。

#### 旋钮/编码器

需要启用 Kconfig 选项 `ESP_LVGL_ADAPTER_ENABLE_KNOB`。详见 `esp_lv_adapter_input.h`。

#### 按键导航

需要启用 Kconfig 选项 `ESP_LVGL_ADAPTER_ENABLE_BUTTON`。详见 `esp_lv_adapter_input.h`。

### 文件系统桥接（可选）

启用 `ESP_LVGL_ADAPTER_ENABLE_FS` 后，可将 `esp_mmap_assets` 生成的资源分区挂载为 LVGL 文件系统：

```c
#include "esp_lv_fs.h"
#include "esp_mmap_assets.h"

// 1. 创建 mmap 资源句柄
mmap_assets_handle_t assets;
const mmap_assets_config_t mmap_cfg = {
    .partition_label = "assets_A",
    .max_files = MMAP_DRIVE_A_FILES,
    .checksum  = MMAP_DRIVE_A_CHECKSUM,
    .flags = { .mmap_enable = true },
};
ESP_ERROR_CHECK(mmap_assets_new(&mmap_cfg, &assets));

// 2. 挂载为 LVGL 文件系统
esp_lv_fs_handle_t fs_handle;
const fs_cfg_t fs_cfg = {
    .fs_letter = 'A',           // 盘符（A 到 Z）
    .fs_assets = assets,
    .fs_nums = MMAP_DRIVE_A_FILES,
};
ESP_ERROR_CHECK(esp_lv_adapter_fs_mount(&fs_cfg, &fs_handle));

// 3. 在 LVGL 中使用文件路径，如 "A:image.png"
lv_obj_t *img = lv_img_create(lv_scr_act());
lv_img_set_src(img, "A:my_image.png");
```

### 图片解码（可选）

启用 `ESP_LVGL_ADAPTER_ENABLE_DECODER` 后，适配器会集成 `esp_lv_decoder`，支持直接使用 LVGL 图片控件加载各种格式的图片：

```c
// 使用 LVGL 图片控件加载图片
lv_obj_t *img = lv_img_create(lv_scr_act());
lv_img_set_src(img, "I:red_png.png");  // I: 为图片解码器的盘符
```

**支持的格式**：
- 标准格式：JPG、PNG、QOI
- 分片格式：SJPG、SPNG、SQOI（针对嵌入式优化）
- 硬件加速：JPEG、PJPG（如果芯片支持）

**详细说明**：请参考 `components/display/tools/esp_lv_decoder/README.md`

### FreeType 字体（可选）

启用 `ESP_LVGL_ADAPTER_ENABLE_FREETYPE` 并在 LVGL 中开启 FreeType 后，可以从文件或内存加载矢量字体：

```c
#include "esp_lv_adapter.h"

// 从文件加载字体
esp_lv_adapter_ft_font_handle_t fh;
esp_lv_adapter_ft_font_config_t cfg = {
    .name = "F:my_font.ttf",         // 字体文件路径（注意：mmap 资源格式，冒号后不带斜杠）
    .size = 30,                      // 字号
    .style = ESP_LV_ADAPTER_FT_FONT_STYLE_NORMAL,
};
ESP_ERROR_CHECK(esp_lv_adapter_ft_font_init(&cfg, &fh));
const lv_font_t *font30 = esp_lv_adapter_ft_font_get(fh);

// 使用字体
lv_obj_set_style_text_font(label, font30, 0);
```

**堆栈配置**：

| LVGL 版本 | 必要配置 | 说明 |
|----------|---------|------|
| v8 | `CONFIG_ESP_MAIN_TASK_STACK_SIZE=32768` | 字体初始化在调用线程执行 |
| v9 | `CONFIG_LV_DRAW_THREAD_STACK_SIZE=32768` | 字体渲染在绘图线程执行 |

启用 `ESP_LVGL_ADAPTER_FREETYPE_SMALL_RENDER_POOL` 可将 FreeType 的 render pool 从 16KB 降到 4KB；在 LVGL v9 下，这也会去掉 LVGL 对较小绘图线程栈的保守 32KB 构建期提示。

启用 `ESP_LVGL_ADAPTER_FREETYPE_MINIMAL_BUILD` 可在 LVGL v8 和 v9 下减少 FreeType 的 flash 占用。该模式仅保留 LVGL 常见运行时字体路径所需的 `TTF/OTF`、`sfnt`、平滑渲染器以及 CFF/OpenType 相关依赖，并从最终链接结果中裁掉 legacy 字体驱动及可选压缩流/渲染辅助。如果项目依赖 Type1/CID/PFR/Type42/BDF/PCF/FNT、压缩字体流或 SVG/SDF 渲染，请保持关闭。

**限制**：
- LVGL v8：不支持 LVGL 虚拟文件系统（`lv_fs`），需使用直接文件路径或内存缓冲区
- LVGL v9：支持虚拟文件系统路径（如 `"F:font.ttf"`）

### FPS 与 Dummy Draw

#### FPS 统计

需要启用 `ESP_LVGL_ADAPTER_ENABLE_FPS_STATS`。

```c
// 启用 FPS 统计
ESP_ERROR_CHECK(esp_lv_adapter_fps_stats_enable(disp, true));

// 获取当前 FPS
uint32_t fps;
if (esp_lv_adapter_get_fps(disp, &fps) == ESP_OK) {
    printf("Current FPS: %lu\n", fps);
}
```

#### Dummy Draw

Dummy Draw 模式绕过 LVGL 渲染，直接控制显示：

```c
ESP_ERROR_CHECK(esp_lv_adapter_set_dummy_draw(disp, true));
ESP_ERROR_CHECK(esp_lv_adapter_dummy_draw_blit(disp, 0, 0, 800, 480, framebuffer, true));
ESP_ERROR_CHECK(esp_lv_adapter_set_dummy_draw(disp, false));
```

注意：进入 Dummy Draw 模式时，应用需要停止 LVGL 渲染。

完整示例请参考 `examples/display/gui/lvgl_dummy_draw`。

### 立即刷新

强制进行同步刷新：

```c
esp_lv_adapter_refresh_now(disp);
```

### 区域对齐（Area Rounding）

某些显示面板要求绘制区域的宽度和高度必须是特定值的倍数（例如 8 的倍数）。适配器提供了区域对齐回调功能，可以在刷新到硬件之前对绘制区域进行舍入对齐。

**使用场景：**
- 面板硬件要求绘制区域必须对齐到特定边界（如 8 像素对齐）
- 某些 DMA 传输需要对齐的缓冲区大小
- 优化硬件传输效率

**示例代码：**

```c
// 定义对齐回调函数（将区域对齐到 8 的倍数）
void area_rounder_cb(lv_area_t *area, void *user_data)
{
    // 获取对齐值（例如 8）
    uint32_t align = *(uint32_t *)user_data;
    
    // 向下对齐 x1 和 y1
    area->x1 = (area->x1 / align) * align;
    area->y1 = (area->y1 / align) * align;
    
    // 向上对齐 x2 和 y2
    area->x2 = ((area->x2 + align - 1) / align) * align;
    area->y2 = ((area->y2 + align - 1) / align) * align;
}

// 注册对齐回调
uint32_t align_value = 8;  // 对齐到 8 像素
ESP_ERROR_CHECK(esp_lv_adapter_set_area_rounder_cb(disp, area_rounder_cb, &align_value));

// 禁用对齐回调（传入 NULL）
ESP_ERROR_CHECK(esp_lv_adapter_set_area_rounder_cb(disp, NULL, NULL));
```

**注意事项：**
- 回调函数会在每次刷新区域之前被调用
- 回调函数应该修改传入的 `lv_area_t` 结构体以调整区域边界
- 传入 `NULL` 作为回调函数可以禁用区域对齐功能
- `user_data` 参数可以用于传递对齐值或其他配置信息

### 睡眠管理

在保持 UI 状态的同时安全地关闭显示以降低功耗。适配器提供了与 ESP-IDF Light Sleep 配合使用的睡眠机制。

适配器的职责边界刻意保持精简：
- 适配器负责判断 LVGL 何时可以进入睡眠、何时可以恢复
- 应用负责 LCD、背光、触摸供电和板级唤醒源的具体控制
- 适配器不会主动调用 `esp_lcd_panel_disp_sleep()`、`esp_lcd_panel_disp_on_off()` 或板级 LCD deinit/reinit 接口

**手动完整睡眠流程：**

```c
// 进入睡眠
esp_lv_adapter_sleep_prepare();      // 暂停 worker，等待刷新完成
esp_lcd_panel_del(panel);             // 删除硬件
esp_light_sleep_start();              // 进入 Light Sleep（CPU 暂停，外设保持状态）

// Light Sleep 返回后，重新初始化并恢复：
panel = /* 重新初始化 LCD 硬件 */;
esp_lv_adapter_sleep_recover(disp, panel, panel_io);  // 重新绑定面板，恢复 worker
```

**自动睡眠流程：**

```c
esp_lv_adapter_config_t cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
cfg.auto_sleep.enable = true;
cfg.auto_sleep.idle_timeout_ms = 5000;

// 仅暂停的流程：适配器暂停 LVGL，用户回调负责面板休眠/点亮。
cfg.auto_sleep.mode = ESP_LV_ADAPTER_AUTO_SLEEP_MODE_PAUSE;
cfg.auto_sleep.callbacks.on_enter_sleep = panel_sleep_cb;
cfg.auto_sleep.callbacks.on_exit_sleep = panel_wake_cb;

// 用户完全托管流程：回调负责完整的休眠/唤醒/恢复流程。
// cfg.auto_sleep.mode = ESP_LV_ADAPTER_AUTO_SLEEP_MODE_USER;
// cfg.auto_sleep.callbacks.on_enter_sleep = board_light_sleep_cycle_cb;

ESP_ERROR_CHECK(esp_lv_adapter_init(&cfg));
```

**配合 Light Sleep 使用：**

1. **进入睡眠前**：调用 `esp_lv_adapter_sleep_prepare()` 暂停适配器任务并等待当前刷新完成
2. **删除硬件**：调用 `esp_lcd_panel_del()` 释放显示硬件资源
3. **进入 Light Sleep**：调用 `esp_light_sleep_start()`，系统将暂停 CPU 并保持外设状态
4. **唤醒后恢复**：重新初始化 LCD 硬件，然后调用 `esp_lv_adapter_sleep_recover()` 恢复适配器运行

**使用自动睡眠 Pause 模式：**

1. 在 ESP-IDF 中启用 `CONFIG_PM_ENABLE` 和 tickless idle
2. 配置 `cfg.auto_sleep.mode = ESP_LV_ADAPTER_AUTO_SLEEP_MODE_PAUSE`
3. 提供只负责面板或背光状态切换的回调
4. 已注册的触摸/按键/旋钮输入会自动通知适配器；对于自定义唤醒源，调用 `esp_lv_adapter_request_wake()` 或 `esp_lv_adapter_request_wake_from_isr()`

**使用自动睡眠 User 模式：**

1. 配置 `cfg.auto_sleep.mode = ESP_LV_ADAPTER_AUTO_SLEEP_MODE_USER`
2. 在 `on_enter_sleep()` 中执行完整板级流程：
   `esp_lv_adapter_sleep_prepare()` -> LCD deinit -> `esp_light_sleep_start()` -> LCD init -> `esp_lv_adapter_sleep_recover()`
3. 面板和板级相关动作仍放在应用回调中，不放进适配器

**Pause 模式：触摸/按键唤醒**

Pause 模式空闲时释放 `ESP_PM_NO_LIGHT_SLEEP` 锁，系统自动进入 tickless light sleep。从触摸或按键中断唤醒需要两步——缺一不可：

- **MCU 唤醒**（应用）：在 `on_enter_sleep` 中配置 `gpio_wakeup_enable()` + `esp_sleep_enable_gpio_wakeup()`
- **适配器恢复**（内置）：触摸驱动在 ISR 中调用 `esp_lv_adapter_request_wake_from_isr()`；按键/旋钮驱动在 task 回调中调用 `esp_lv_adapter_request_wake()`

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

**主要特性：**
- UI 状态保留（无需重建控件）
- 触摸设备保持注册（需要时单独关闭电源）
- 多屏幕：为每个显示调用 `sleep_recover()`
- 与 Light Sleep 无缝配合，实现低功耗待机

**⚠️ 高级用法：** 可使用 `esp_lv_adapter_pause()`/`resume()` 实现自定义流程，但请勿与 `sleep_prepare()` 混用

### 配合 Tickless 自动 Light Sleep 使用 `pause()` / `resume()`

如果系统已经启用了 tickless 自动 Light Sleep，则可以不手动调用 `esp_light_sleep_start()`，只通过 `esp_lv_adapter_pause()` / `resume()` 让系统自然进入 Light Sleep。

**注意事项：**
- 仅需要暂停 LVGL 并依赖 tickless 自动睡眠时，使用 `esp_lv_adapter_pause()` / `resume()`；如果还要删除并重建 LCD 硬件，请使用 `sleep_prepare()` / `sleep_recover()`
- LVGL v9 改用按需拉取式 `lv_tick_set_cb()`（`esp_timer_dump(stdout)` 中不再存在周期性 `LVGL tick` timer），并在暂停期间自动冻结 tick；LVGL v8 下内部 `LVGL tick` timer 仍会停止（`Period = 0`、`Alarm = 0`）
- 不要将手动 `pause()` 与 `sleep_prepare()` 混用

---

## 配置项 (Kconfig)

通过 `idf.py menuconfig` 可以配置以下选项：

| 配置项 | 说明 |
|-------|------|
| `ESP_LVGL_ADAPTER_ENABLE_FS` | 启用文件系统桥接 (`esp_lv_fs`) |
| `ESP_LVGL_ADAPTER_ENABLE_DECODER` | 启用图片解码 (`esp_lv_decoder`) |
| `ESP_LVGL_ADAPTER_ENABLE_FREETYPE` | 启用 FreeType 矢量字体支持 |
| `ESP_LVGL_ADAPTER_ENABLE_FPS_STATS` | 启用 FPS 统计功能 |
| `ESP_LVGL_ADAPTER_ENABLE_BUTTON` | 启用按键导航输入 |
| `ESP_LVGL_ADAPTER_ENABLE_KNOB` | 启用旋钮/编码器输入 |
| `ESP_LVGL_ADAPTER_PARTIAL_AUX_IMG_CACHE` | 解决局部刷新下的重复解码问题，将图片缓存设置为最大 |
| `ESP_LVGL_ADAPTER_ROTATE_IN_DRAW` | LVGL 9.5/9.6：以面板原生方向绘制旋转后的 `DOUBLE_DIRECT` 显示（见旋转限制） |
| `ESP_LVGL_ADAPTER_ROTATE_IMAGE_CACHE_SIZE_KB` | 不可变旋转图像的可选 PSRAM 预算，默认为 0（关闭） |

**默认任务栈大小**：
- LVGL 适配器任务栈：8KB

---

## 限制与注意事项

### 接口与防撕裂支持

| 接口类型 | 支持的防撕裂模式 |
|---------|----------------|
| RGB / MIPI DSI | `NONE`, `DOUBLE_FULL`, `TRIPLE_FULL`, `DOUBLE_DIRECT`, `DOUBLE_PARTIAL`, `TRIPLE_PARTIAL` |
| OTHER (SPI/I2C/I80/QSPI) | `NONE`、`TE_SYNC` |

### 旋转限制

- **RGB/MIPI DSI**：
  - 在 `TEAR_AVOID_MODE_NONE` 下**不支持旋转**（任何非 0 旋转会被拒绝）
  - 启用 `ESP_LVGL_ADAPTER_ROTATE_IN_DRAW`（LVGL 9.5/9.6，`DOUBLE_DIRECT`）后，LVGL 通过矩阵旋转直接以面板原生方向绘制到面板的帧缓冲中：避免对完整的正向帧再执行一次旋转拷贝。在三个帧缓冲中，LVGL 绘制到既未显示也未等待显示的那一个，因此一帧不必等到面板下一次刷新。需要 `CONFIG_LV_USE_MATRIX` 和 `CONFIG_LV_DRAW_TRANSFORM_USE_MATRIX`。控件由 LVGL 软件渲染器绘制到优先使用内部 RAM 的正向图块，CPU 绘制下一块时由 PPA 将其旋转写入帧缓冲（无 PPA 的芯片由 CPU 旋转）。在双核芯片上且 `LV_DRAW_SW_DRAW_UNIT_CNT` 大于 1 时，图块由两个核心共同绘制。LVGL 任务栈会提升到 `LV_DRAW_THREAD_STACK_SIZE`（使用 FreeType 或 ThorVG 时为 32 KB），因为此时控件在该任务中绘制，而不是在 LVGL 的绘制线程中。Dummy draw 的帧按面板存储方向显示，不做旋转

- **OTHER (SPI/I2C/I80/QSPI)**：
  - `NONE` 和同步 `TE_SYNC` 不执行适配器侧 90°/270° 旋转；需配置面板方向并同步调整触摸映射
  - 高性能异步 `TE_SYNC` 执行适配器侧软件旋转；面板保持原生方向，触摸映射对应逻辑方向

- **MONO (单色显示)**：
  - **完全支持旋转**（0°/90°/180°/270°）
  - 旋转由 LVGL 在软件层面处理
  - 支持 I1 水平平铺 (HTILED) 和垂直平铺 (VTILED) 两种布局
  - 无需额外配置，直接通过 `rotation` 参数设置

### 对象旋转与缩放

rotation-in-draw 的兼容补丁支持 LVGL 9.5.x 和 9.6.x。对其他 LVGL 9 版本启用
该选项会明确报错；关闭该选项时，适配器原有的版本兼容范围保持不变。

对象样式的旋转和缩放（包括父对象及嵌套对象）使用 LVGL 软件位图图层，显示整体的
矩阵旋转仍由 `lv_draw_ortho` 加速。该策略只为本适配器使用软件渲染的
`DOUBLE_DIRECT` RGB/DSI 显示启用，也包括屏幕旋转为 0 的情况，因为矩阵变换编译选项
是全局的。LVGL 中的逐显示策略默认关闭，其他显示保留原有渲染器的矩阵路径。

自定义对象矩阵和 skew 保留原有路径；本补丁不增加通用仿射或 skew 的软件支持。
变换对象的位图图层会增加内存和重采样开销，正确性测试不能作为性能提升测量。
独立软件参考图像、硬件验证及复现步骤见 [host 测试](test_apps/host_ortho/README.md)。

### 工作内存与兼容性钩子

默认图块分配单元为 128 KiB。PPA 与双核流水线最多申请四个单元及对齐空间；
内部内存不足时，将已有单元分成更小的图块。首个单元可回退到 PSRAM。
工作任务栈、适配器任务栈和变换对象的位图图层还会额外使用内存。
下述图像缓存预算只包含对齐后的缓存像素，并非渲染器总内存。
应使用应用实际的字体、图像和控件检查内存峰值及最大空闲内部内存块。

三个构建期辅助脚本分别适配 LVGL 9.5/9.6 的对象图层策略、FreeRTOS 工作任务所有权
和全局 OS 互斥锁清理。改动由适配器编译定义控制，并以原子替换方式安装，
适用于复用的组件缓存。这些钩子依赖 LVGL 内部实现，升级 LVGL 时需要重新检查。
性能取决于工作负载和内存竞争；去掉最终整帧旋转并不消除图块传输或 DIRECT
缓冲同步。像素完全一致及采用明确采样误差界限的测试范围见 host 测试。

### 重复绘制不可变图像

`CONFIG_ESP_LVGL_ADAPTER_ROTATE_IMAGE_CACHE_SIZE_KB` 为不透明、无缩放且像素位于
flash 的图像设置 PSRAM 预算。首次正常绘制，第二次生成旋转后的副本，之后直接拷贝，
适合重复刷新的背景。动态视频和摄像头帧不会因此提速。

默认为 0（关闭）。例如 `2048` 表示所有显示共享最多 2 MiB 的对齐像素分配，包含行和
对齐填充。缓存按最近使用顺序淘汰；内存分配失败或图像超出预算时回退到正常绘制路径。
缓存使用 PSRAM，为绘制图块保留内部 RAM，并在 `lv_deinit()` 时释放。
标记为 `LV_IMAGE_FLAGS_MODIFIABLE` 的图像始终不进入缓存。

双核绘制时，仅用独立互斥锁保护每次文字绘制及其字形位图的使用，避免同时调用不可重入的
字体回调；两个图块中的其他绘制仍并行进行。启用 rotation-in-draw 时，适配器还让已返回的 LVGL FreeRTOS 工作任务
保持挂起，由所属绘制单元统一删除，避免退出时重复删除同一个任务句柄。
`[render_thread_lifecycle]` 目标测试由 pytest 重复执行 16 次，验证初始化与销毁流程。
缓存目标测试配置为 `sdkconfig.ci.rotate_in_draw_cache`，Unity 标签为
`[ortho_cache]`。无需硬件的像素对比和回归测试见
[host runner](test_apps/host_ortho/README.md)。

### 缓冲与渲染模式

- **模式映射**：
  - `DOUBLE_FULL` / `TRIPLE_FULL` → FULL 渲染模式
  - `DOUBLE_DIRECT` → DIRECT 渲染模式
  - `TE_SYNC`：同步模式 → FULL；异步高性能模式 → DIRECT
  - 其余（含 `DOUBLE_PARTIAL`、`TRIPLE_PARTIAL`）→ PARTIAL 渲染模式
  
- **LVGL 绘制缓冲数量**：
  - `DOUBLE_PARTIAL` / `TRIPLE_PARTIAL`：1 块
  - `DOUBLE_FULL` / `DOUBLE_DIRECT` / `TRIPLE_FULL`：2 块
  - `TE_SYNC`：1 块 LVGL 绘制缓冲；异步高性能模式额外使用 1 块 adapter staging 缓冲
  - FULL/DIRECT 模式默认：2 块
  - 其他：1 块
  
- **OTHER + NONE**：
  - 不申请面板帧缓冲
  - 仅使用 LVGL 绘制缓冲的条带方式发送数据

### PPA/DMA2D 加速

- 启用 PPA 加速时，建议设置 `LV_DRAW_SW_DRAW_UNIT_CNT == 1`
- 对于启用 `ESP_LVGL_ADAPTER_ROTATE_IN_DRAW` 旋转的显示，`enable_ppa_accel` 会被忽略（并输出警告）：`lv_draw_ortho` 已使用 PPA 旋转每个图块并填充纯色矩形
- 旋转操作优先使用 PPA；否则使用 CPU 拷贝路径（带缓存局部性的块拷贝）
- 绘制与旋转的输出对齐、缓冲区容量或尺寸不满足 PPA 要求时，自动使用软件路径，无需额外配置。
- **效果与预期**：
  - PPA 可显著降低 CPU 占用
  - 通常不会带来明显的 FPS 提升

---

## 反初始化

关闭 UI 时的推荐资源释放顺序：

```c
// 1. （可选）提前显式注销输入设备。
//    若跳过此步骤，esp_lv_adapter_deinit() 会自动完成清理，
//    并通过各设备类型的专用 unregister 路径释放资源。
esp_lv_adapter_unregister_touch(touch);
// esp_lv_adapter_unregister_encoder(encoder);
// esp_lv_adapter_unregister_navigation_buttons(buttons);

// 2. （可选）提前显式注销显示设备。
//    esp_lv_adapter_unregister_display() 内部会自动 pause 适配器，
//    等待当前 flush 完成后再注销，无需调用方手动 pause。
//    若跳过此步骤，esp_lv_adapter_deinit() 会清理剩余显示设备。
esp_lv_adapter_unregister_display(disp);

// 3. 卸载文件系统（如果使用）
esp_lv_adapter_fs_unmount(fs_handle);
// 释放 mmap 资源
mmap_assets_del(assets);

// 4. 反初始化适配器。
//    内部流程：pause 适配器任务 → 等待所有 flush 完成 →
//    注销剩余输入设备和显示设备 → 停止 tick timer →
//    在适用条件下调用 lv_deinit()。
//    若启用了 FreeType，字体资源会自动清理。
esp_lv_adapter_deinit();
```

---

## 兼容性

- **ESP-IDF**：>= 5.5.5
- **LVGL**：>= 8, < 10（支持 v8 和 v9）

### ESP-IDF 补丁说明

#### PPA 卡死问题修复（ESP32-P4）

如果您在 ESP32-P4 上使用 `ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_PARTIAL` 模式并启用屏幕旋转时遇到画面卡死问题，需要应用以下补丁：

**适用版本**：ESP-IDF `tags/v6.0` (commit `662a3be354759d9487bf4b1a629fadb766cb1800`)

**补丁文件**：`0001-bugfix-ppa-Temporary-fix-for-the-PPA-hang-issue.patch`

**应用方法**：

在 ESP-IDF 仓库根目录下执行：

```bash
cd $IDF_PATH
git apply /path/to/esp_lvgl_adapter/0001-bugfix-ppa-Temporary-fix-for-the-PPA-hang-issue.patch
```

**问题说明**：
- 该补丁修复了 ESP32-P4 在 `ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_PARTIAL` 模式下使能旋转时，PPA 硬件加速导致画面卡死的问题
- 仅影响同时满足以下条件的场景：
  - 使用 ESP32-P4 芯片
  - 使用 `TRIPLE_PARTIAL` 防撕裂模式
  - 启用了屏幕旋转（90°/270°）
- 其他配置组合或芯片不需要此补丁

**验证补丁是否已应用**：

检查 `components/esp_driver_ppa/src/ppa_srm.c` 文件中是否包含以下代码：

```c
ppa_ll_srm_bypass_mb_order(platform->hal.dev, true);
```

---

## 示例

| 示例 | 路径 | 说明 |
|-----|------|------|
| 通用演示 | `examples/display/gui/lvgl_common_demo` | 统一的 LVGL 演示，支持多种接口 |
| 多屏示例 | `examples/display/gui/lvgl_multi_screen` | 多显示器管理示例 |
| 解码演示 | `examples/display/gui/lvgl_decode_image` | 图片解码功能演示 |
| 字体演示 | `examples/display/gui/lvgl_freetype_font` | FreeType 字体加载与使用 |
| Dummy Draw | `examples/display/gui/lvgl_dummy_draw` | Dummy Draw 切换 |

---

## 常见问题

### FreeType 崩溃或显示异常

**解决方法**：
- 确认 LVGL 配置中已启用 FreeType（`CONFIG_LV_USE_FREETYPE=y`）
- 如果使用较小的 LVGL v9 绘图线程栈，启用 `CONFIG_ESP_LVGL_ADAPTER_FREETYPE_SMALL_RENDER_POOL`
- 如果启用了 `CONFIG_ESP_LVGL_ADAPTER_FREETYPE_MINIMAL_BUILD`，确认所用字体格式仍在保留的 TTF/OTF 常见子集内
- LVGL v8：设置 `CONFIG_ESP_MAIN_TASK_STACK_SIZE=32768`
- LVGL v9：设置 `CONFIG_LV_DRAW_THREAD_STACK_SIZE=32768`

### 屏幕撕裂或闪烁

**可能原因**：
- 防撕裂模式选择不当
- 帧缓冲数量不正确
- 旋转配置不当

**解决方法**：
1. 根据应用场景选择合适的防撕裂模式
2. 使用 `esp_lv_adapter_get_required_frame_buffer_count()` 计算正确的帧缓冲数

### 图片解码或文件系统不可用

**可能原因**：
- Kconfig 选项未启用
- 组件依赖缺失
- 资源分区未正确烧录

**解决方法**：
1. 检查相应的 Kconfig 开关
2. 确认 `esp_mmap_assets` 等依赖组件已添加
3. 验证资源分区是否正确打包并烧录到 Flash

### LVGL API 调用崩溃

**可能原因**：
- 在多线程环境中未加锁访问 LVGL API

**解决方法**：
```c
// 所有 LVGL API 调用都必须加锁保护
if (esp_lv_adapter_lock(-1) == ESP_OK) {
    // LVGL API 调用
    esp_lv_adapter_unlock();
}
```

---

## 术语表

| 术语 | 说明 |
|-----|------|
| **面板帧缓冲** | 由显示面板驱动持有的硬件帧缓冲区 |
| **LVGL 绘制缓冲** | LVGL 用于渲染条带或整帧后再刷新到面板的 RAM 区域 |
| **分区刷新** | 仅更新屏幕的部分区域（脏区域）而非整屏刷新 |
| **直写（Direct）** | LVGL 直接渲染到面板帧缓冲，减少内存拷贝；适合小区域刷新 |
| **PPA** | Pixel Processing Accelerator（像素处理加速器），用于硬件加速旋转/缩放/内存拷贝等操作 |
| **防撕裂** | 通过多缓冲等技术避免屏幕更新时出现撕裂现象 |

---

## 参考

- [ESP LV FS 组件文档](../esp_lv_fs/README.md)
- [ESP LV Decoder 组件文档](../esp_lv_decoder/README.md)
- [ESP Mmap Assets 组件文档](../esp_mmap_assets/README.md)

---

## 许可证

Apache-2.0

---

**相关链接**：
- [组件注册中心](https://components.espressif.com/components/espressif/esp_lvgl_adapter)
- [ESP-IDF 官方文档](https://docs.espressif.com/projects/esp-idf/)
- [LVGL 官方文档](https://docs.lvgl.io/)
