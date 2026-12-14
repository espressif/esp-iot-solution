/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
#include "esp_display_present_draw_types.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Read-only pixel source descriptor. */
typedef struct {
    const void *pixels;                  /**< Source pixel buffer base pointer. */
    size_t capacity_bytes;               /**< Total readable capacity in bytes. */
    esp_display_present_layout_t layout; /**< Source dimensions, stride, format, and byte order. */
} esp_display_present_source_t;

/** @brief Bounded pixel copy/rotate/byte-swap operation descriptor. */
typedef struct {
    esp_display_present_source_t src;  /**< Read-only source surface. */
    esp_display_present_surface_t dst; /**< Writable destination surface. */
    esp_display_present_rect_t src_area; /**< Source sub-rectangle to copy. */
    uint32_t dst_x;                      /**< Destination X origin in pixels. */
    uint32_t dst_y;                      /**< Destination Y origin in pixels. */
    esp_display_present_engine_rotation_t rotation; /**< Clockwise rotation around @c src_area before placing at dst. */
} esp_display_present_copy_request_t;

/**
 * @brief Optional blocking pixel executor callback.
 *
 * On return, all hardware/CPU reads and writes must have ended even on failure.
 * NULL uses the CPU reference implementation.
 */
typedef esp_err_t (*esp_display_present_pixel_execute_fn)(void *user, const esp_display_present_copy_request_t *request);

/** @brief Opaque instance-scoped copy generation token (0 is invalid). */
typedef struct {
    uint64_t value; /**< Token value. */
} esp_display_present_copy_ticket_t;

/** @brief Copy job lifecycle state. */
typedef enum {
    ESP_DISPLAY_PRESENT_COPY_QUEUED,    /**< Waiting in queue for worker execution. */
    ESP_DISPLAY_PRESENT_COPY_RUNNING,   /**< Currently executing on worker/submitter. */
    ESP_DISPLAY_PRESENT_COPY_SUCCEEDED, /**< Completed with ESP_OK. */
    ESP_DISPLAY_PRESENT_COPY_FAILED,    /**< Completed with a non-OK error or canceled. */
} esp_display_present_copy_state_t;

/** @brief Observed copy job state and completion result. */
typedef struct {
    esp_display_present_copy_state_t state; /**< Current job state. */
    esp_err_t result;                       /**< Operation result (valid in terminal states). */
    bool fault_pending;                     /**< Hardware failure detected while access may continue. */
} esp_display_present_copy_status_t;

/**
 * @brief Completion/fault callback invoked outside engine spinlocks.
 */
typedef bool (*esp_display_present_pixel_event_fn)(void *user, esp_display_present_copy_ticket_t ticket,
                                                   const esp_display_present_copy_status_t *status, bool from_isr);

/** @brief Pixel copy queue configuration used by TE composition. */
typedef struct {
    size_t max_jobs;                              /**< Bounded completion records (1..PRESENT_MAX_COPY_JOBS). */
    esp_display_present_pixel_event_fn on_event;  /**< Optional completion/fault notification. */
    void *user;                                   /**< User context passed to @c on_event / @c on_work. */
    bool asynchronous;                            /**< True for FIFO queued execution; false for synchronous CPU execution. */
    bool external_worker;                         /**< True for queue without dedicated task (requires asynchronous and on_work). */
    void (*on_work)(void *user);                  /**< Wake external consumer (must not execute or block). */
    esp_display_present_pixel_execute_fn execute; /**< Optional blocking executor on submitter or worker. */
    void *execute_user;                           /**< User context passed to @c execute. */
} esp_display_present_pixel_config_t;

#ifdef __cplusplus
}
#endif
