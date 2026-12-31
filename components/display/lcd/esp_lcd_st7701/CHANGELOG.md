# ChangeLog

## Unreleased

### Enhancements:

* Allow MIPI panels to skip software reset and the page-0/MADCTL/COLMOD preamble independently

## v2.0.3 - 2026-10-10

### Bugfix:

* Log the RGB panel pointer before freeing it during deletion, fixing GCC 15 use-after-free build errors when debug logging is enabled.

## v2.0.2~2 - 2026-05-28

### Changes:

* Add esp32s31 target support for RGB interface

## v2.0.2 - 2025-12-10

### Changes:

* Start from esp-idf v6.0, DMA2D can only be enable by calling `esp_lcd_dpi_panel_enable_dma2d`

## v2.0.1 - 2025-11-12

* Updated MIPI-DSI structs for IDF6

## v2.0.0 - 2025-10-29

### Changes:

* Compatible with ESP-IDF v6.0

## v1.1.4 - 2025-09-15

### Changes:

* Updated phy_clk_src default value from MIPI_DSI_PHY_CLK_SRC_DEFAULT to 0

## v1.1.3 - 2025-6-23

### bugfix：

*  Fixed the log TAG issue

## v1.1.2 - 2025-04-03

### bugfix:

* Fixed the issue where the ST7701 RGB interface mirror and swap were ineffective

## v1.1.1 - 2024-11-10

### bugfix:

* Modified the order of reading the ID register

## v1.1.0 - 2024-05-06

### Enhancements:

* Support MIPI-DSI interface

## v1.0.1 - 2024-03-25

### bugfix

* Fix the `mirror` function

## v1.0.0 - 2023-11-03

### bugfix

* Fix the incompatible dependent version of ESP-IDF
* Fix missing dependency of `cmake_utilities` component
* Check conflicting commands between initialization sequence and driver

## v0.0.2 - 2023-10-26

### Enhancements:

* Support to mirror by command

## v0.0.1 - 2023-09-12

### Enhancements:

* Implement the driver for the ST7701(S) LCD controller
* Support RGB interface
