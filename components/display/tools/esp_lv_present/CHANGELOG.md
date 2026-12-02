# Changelog

## 0.2.0 — Unreleased

- Add `esp_lv_present_get_error()` to expose binding-local refresh failures and
  presenter errors on the UI task, including failures that pause LVGL while the
  presenter remains healthy.
- Separate binding layout/path resolution from resource creation, event setup
  and publication; share creation rollback for owned canvases and borrowed FBs.
  Retain startup leases, DIRECT history synchronization and retry timing.

- Add `esp_lv_present_set_rotation()` to preserve UI objects while coordinating
  buffer leases, logical resolution and Presenter geometry/generation. Keep the
  old orientation on pre-transition failure and pause on late rebind failure.

- Bind to esp_display_present 2.x and the single presentation engine.
- Preserve the binding entry points while requiring the present 2.x ownership
  and scanout policies. Do not resolve this release against present 1.x.
- See the sibling component's COMPATIBILITY.md for the source migration boundary.

## 0.1.2 - 2026-10-09

- Fix borrowed buffer alignment, capacity, color format and stride.

## 0.1.1 - 2026-09-30

- Scope IDF atomic-helper warning compatibility to LVGL's FreeRTOS source so
  standalone presenter examples do not need the full LVGL adapter.

## 0.1.0 - 2026-09-04

- Host the component in esp-iot-solution under `components/display/tools/esp_lv_present`.
- Relicense the component to Apache-2.0.
- Add a Unity test app and point examples at `lvgl_present_benchmark` and
  `gsp_lvgl_present_handoff`.
