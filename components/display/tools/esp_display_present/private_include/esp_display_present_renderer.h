/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
#include "esp_display_present_renderer_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Private engine renderer interface shared by esp_display_present and esp_lv_present.
 *
 * All calls are serialized on the bound producer task.
 */

/** @brief Inspect pool addresses and writable capacity per slot (writes still require a lease). */
esp_err_t esp_display_present_engine_get_draw_buffers(esp_display_present_engine_t *presenter, void **out_buffers,
                                                      size_t capacity, size_t *count, size_t *bytes);
/** @brief Query backend capabilities seen by the bound renderer. */
esp_err_t esp_display_present_engine_get_caps(esp_display_present_engine_t *presenter, esp_display_present_backend_caps_t *caps);

/** @brief Pump pending backend work when needed; definite TE rejection may retry on a later edge. */
esp_err_t esp_display_present_engine_service(esp_display_present_engine_t *presenter);
/** @brief Reap completed receipts and report lifecycle state without granting leases. */
esp_err_t esp_display_present_engine_get_status(esp_display_present_engine_t *presenter, esp_display_present_engine_status_t *status);

/** @brief Begin a new frame within the configured wait budget; timeout leaves prior state intact. */
esp_err_t esp_display_present_engine_begin_next_frame(esp_display_present_engine_t *presenter,
                                                      const esp_display_present_frame_request_t *request);
/** @brief Poll frame admission without sleeping. NOT_FINISHED is backpressure,
 * not a timeout/fault. Exclusive producer use; does not change the default budget. */
esp_err_t esp_display_present_engine_try_begin_next_frame(esp_display_present_engine_t *presenter,
                                                          const esp_display_present_frame_request_t *request);
/** @brief Poll the active frame's write lease; NOT_FINISHED retains the open frame. */
esp_err_t esp_display_present_engine_try_acquire_buffer(esp_display_present_engine_t *presenter,
                                                        esp_display_present_lease_t *lease);
/** @brief Read the immutable frame admission budget on the bound producer task. */
esp_err_t esp_display_present_engine_get_frame_timeout(esp_display_present_engine_t *presenter, uint32_t *timeout_ms);
/** @brief Acquire a writable surface lease for the active frame. */
esp_err_t esp_display_present_engine_acquire_buffer(esp_display_present_engine_t *presenter, esp_display_present_lease_t *lease);
/** @brief Submit the rendered region of an acquired lease. */
esp_err_t esp_display_present_engine_submit_buffer(esp_display_present_engine_t *presenter, const esp_display_present_lease_t *lease,
                                                   const esp_display_present_engine_area_t *area, size_t stride_bytes);
/**
 * @brief Record an actually written region on an acquired persistent canvas without consuming the lease.
 *
 * On failure, the write lease remains held by the caller and the frame must either retry with valid
 * arguments or abort via cancel_frame().
 */
esp_err_t esp_display_present_engine_report_dirty(esp_display_present_engine_t *presenter, const esp_display_present_lease_t *lease,
                                                  const esp_display_present_engine_area_t *area);
/**
 * @brief Hand off a persistent canvas write lease after drawing finishes (before commit_frame()).
 *
 * On success, @p lease is released back to present. On failure (e.g. ESP_ERR_NOT_SUPPORTED when
 * dirty-rect capacity or overlap-splitting overflows with @c source_valid == false), the write lease
 * remains held: the caller may retry with @c source_valid == true (when the entire canvas holds
 * valid pixels) or cancel the frame via cancel_frame(); retrying with @c source_valid == false is
 * deterministically rejected.
 */
esp_err_t esp_display_present_engine_submit_canvas(esp_display_present_engine_t *presenter, const esp_display_present_lease_t *lease,
                                                   const esp_display_present_canvas_submit_t *submit);
/**
 * @brief Copy an external source region into the presenter, synchronously finishing all reads from @p submit->pixels before returning.
 *
 * In FULL/DIRECT modes, the internally held canvas lease stays active across calls until
 * @p submit->is_last succeeds; on any FULL/DIRECT failure (including @c is_last == true), that
 * internal lease remains held until retried or aborted via cancel_frame(). In PARTITION mode,
 * transient tile leases are cancelled automatically before returning an error (partial-band
 * frame failures are not idempotently retryable and the frame must be cancelled via cancel_frame()).
 */
esp_err_t esp_display_present_engine_submit_copy(esp_display_present_engine_t *presenter,
                                                 const esp_display_present_copy_submit_t *submit);
/** @brief Seal the active frame and schedule backend copies/scanout; optional coverage is metadata only. */
esp_err_t esp_display_present_engine_commit_frame(esp_display_present_engine_t *presenter, const esp_display_present_frame_coverage_t *coverage);
/** @brief Cancel the active frame and release any held write lease; timeout keeps the frame context for retry. */
esp_err_t esp_display_present_engine_cancel_frame(esp_display_present_engine_t *presenter);

/** @brief Expand logical damage against physical panel region constraints before drawing. */
esp_err_t esp_display_present_engine_resolve_render_area(esp_display_present_engine_t *presenter,
                                                         const esp_display_present_rect_t *area, esp_display_present_rect_t *out);
/** @brief Query the active logical-to-physical engine rotation. */
esp_err_t esp_display_present_engine_get_rotation(esp_display_present_engine_t *presenter, esp_display_present_engine_rotation_t *out);
/**
 * @brief Predict target backend caps for @p rotation without draining or mutating engine state.
 *
 * Advisory layout prediction only; does not reserve resources or guarantee that subsequent
 * renderer storage allocation or set_rotation() will succeed.
 */
esp_err_t esp_display_present_engine_preview_rotation(esp_display_present_engine_t *presenter,
                                                      esp_display_present_engine_rotation_t rotation,
                                                      esp_display_present_backend_caps_t *out_caps);
/**
 * @brief Drain pending frames and reconfigure logical orientation without changing physical panel axes.
 *
 * Detach and recreate any renderer bound to old caps; forces a full redraw.
 */
esp_err_t esp_display_present_engine_set_rotation(esp_display_present_engine_t *presenter,
                                                  esp_display_present_engine_rotation_t rotation, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
