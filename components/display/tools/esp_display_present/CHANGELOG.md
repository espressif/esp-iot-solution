# Changelog

## 2.1.1

- Honor the preferred tile budget for internal RGB888 partial framebuffers.
- Skip prefilled spans during bitmap repair, including partial bytes.
- Reuse rectangle storage and handle disjoint updates directly.

## 2.1.0

- Fix premature Panel IO completion and distinguish allocation failures from queue pressure.
- Reduce TE wakeups and framebuffer repairs. Accelerate single-tile updates on ESP32-S3.
- Add DMA-aware RGB565 tile sizing and optional 32-byte DMA2D bursts on ESP32-S31 (default: 128).
- Support single-backend builds, inline non-TE Panel IO submission and configuration reporting.

## 2.0.0

- Consolidate the presenter facade, resource planner, and single internal
  engine under `esp_display_present`, removing the superseded V2 component and
  private-header dependencies from `esp_lv_present`.
- Move former public geometry headers/types into internal headers; require
  multi-framebuffer scanout for RGB/MIPI (rejecting `NONE` and single-FB
  configurations), and have `AUTO` select double/triple `PARTIAL` against the
  actual driver framebuffer pool. Add `.hw.rgb_bounce_buffer` to declare driver
  bounce-buffer support on IDF versions without a framebuffer-info query.
- Update same-name API behavior from 1.2.2 (see `COMPATIBILITY.md`):
  - `create()`/`open()` and `esp_lv_present_stop()` leave the presenter unbound
    (`released`) so the first rendering worker frame claims single-producer
    ownership cleanly while concurrent producers are still rejected with
    `ESP_ERR_INVALID_STATE`.
  - `commit_frame()` is asynchronous and no longer waits for GRAM/Panel-IO
    transfers to go idle (call `quiesce()` when idle completion is required).
  - Post-`begin` `acquire_buffer()`/`submit_buffer()`/`commit_frame()` failures
    retain the active frame until `cancel_frame()` is called.
- Distinguish accepted transfer/copy errors (`ESP_DISPLAY_PRESENT_FAULT_TRANSFER_FAILED`)
  from genuine timeouts (`ESP_DISPLAY_PRESENT_FAULT_TRANSFER_TIMEOUT`) and expose
  `esp_display_presenter_get_fault_error()` for the original error.
- Track missing regions per physical image instead of multi-generation frame
  history, placing overflow coverage bitmaps in external PSRAM when available
  while preserving seeded pixels and conservative repair.
- Execute all FB copy/rotation work on the single `backend` worker (with inline
  CPU single-tile 0°/180° PARTIAL and 180° FULL conversion), converge non-TE
  Panel IO (`NONE`) on `CALLER` (1 D) or one `BACKGROUND` worker (2 D) with
  bounded two-slot physical staging, and run single-image TE composition on the
  `backend` worker while dual-image TE keeps a dedicated `pixel` worker.
- Support optional SDK DMA2D (`esp_async_color_convert` / legacy `async_memcpy_dma2d`),
  PPA SRM (including rotated/swapped `REGION` staging), and ESP-IDF 6.0 MIPI-DSI
  `on_refresh_done` scanout (waiting an extra refresh boundary on
  `CONFIG_ESP_REV_MIN_FULL >= 300` multi-FB switches) alongside ESP-IDF 6.1+
  `on_frame_buf_complete` / `on_vsync`, plus 1-tick TE window polling fallback
  when `esp_timer_stop_blocking()` is unavailable.
- Update `esp_lv_present` (`^0.2.0`) with zero-copy FULL/DIRECT leasing (including
  deferred DIRECT backpressure retries), zero-fallback pooled PARTIAL leasing,
  and runtime `esp_lv_present_set_rotation()`.
- See `COMPATIBILITY.md`, `docs/MODE_ARCHITECTURE.md`, and `STATE_MACHINE.md`
  for current contracts.

## 1.2.4

- Restore correct partial updates after a cancelled frame or rejected panel submission in framebuffer and TE_SYNC modes.

## 1.2.3 - 2026-11-23

- Fuse RGB565 byte swapping into TE tile copies and software/PPA rotation.
- Retain DMA2D for packed, unrotated TE copies and use software for padded rows.

## 1.2.2 - 2026-11-10

- Fix PPA rotation buffer alignment, capacity, strides and dimension checks.
- Fix TE input setup and automatic polarity detection.

## 1.2.1 - 2026-11-09

- Bound GRAM draw-buffer acquisition to the transfer timeout, retain DMA-owned buffers
  when completion callbacks are missing, and expose the resulting presenter fault.

## 1.2.0 - 2026-10-27

- Add correlated frame receipts, coherent transfer/display status and tracking cancellation.
- Track RGB/MIPI VSYNC on demand and preserve frame IDs across rotation.
- Wake TE at phase boundaries on IDF 6.2+, with callback-safe teardown and edge/tick fallback.

## 1.1.2 - 2026-10-09

- Align renderer buffers and expose their guaranteed base alignment.
- Fix framebuffer retirement races and early RGB completion.

## 1.1.1 - 2026-09-30

- Add a hardware-free panel framebuffer requirement query that shares mode,
  rotation and TE policy validation with presenter creation.
- Remove the LVGL adapter dependency from presenter examples and size the
  benchmark's panel buffers for its supported mode and rotation matrix.
- Recheck TE phase eligibility when a current-scan transfer window opens,
  avoiding an unnecessary wait for the next GPIO edge after fast rendering.
  Keep the existing phase-window bounds and revalidate every wakeup.

## 1.1.0 - 2026-09-28

- Overlap partition and TE tile copies with rendering when a second draw buffer
  is available; worker allocation falls back to synchronous copies.
- Fix RGB panels locking fast producers to every other refresh.
- Speed up `DOUBLE_DIRECT` damage sync and the RGB565 byte swap.

## 1.0.2 - 2026-09-04

- Host the component in esp-iot-solution under `components/display/tools/esp_display_present`.
- Relicense the component to Apache-2.0 to match other esp-iot-solution display tools.
- Add the LVGL present benchmark example and a Unity test app.
- Move the GSP/LVGL presenter handoff into ``examples/display/gui/gsp_lvgl_present_handoff``.
- Add ``esp_lv_present`` as the LVGL binding for this presenter.

## 1.0.1 - 2026-09-03

- Rework TE-synchronized presentation around an inline double-buffer pipeline,
  allowing rendering to overlap an in-flight panel transfer without a worker
  task.
- Share buffer repair, pooled-buffer ownership, and transfer-fence handling
  across framebuffer and TE presentation paths.
- Make presenter quiesce wait safely for the final transfer-complete ISR, which
  prevents Display Off from deadlocking while a frame is in flight.
- Remove the obsolete `te_inline_submit` configuration flag; TE composition now
  uses the inline submission path directly.
- Add an on-target runtime benchmark matrix for every panel-compatible
  presentation mode and rotation, including the LVGL DIRECT contract.
- Harden the GSP/LVGL handoff stress app with bounded transition retries,
  zero-frame detection, and fail-closed presenter ownership.

## 1.0.0 - 2026-08-27

- Initial stable release of the renderer-independent ESP LCD presentation and
  tearing-control component.
