/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "esp_http_server.h"
#include "esp_mcp_mgr.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Start a dedicated listener with at least min_uri_handlers route slots.
 * On success, return a non-NULL HTTPD handle for SDK route registration.
 * On failure, clean up backend resources and leave *server NULL.
 *
 * On stock ESP-IDF v5.4 through v5.4.3, v5.5 through v5.5.3, and v6.0,
 * httpd_ssl_start() may retain TLS allocations if the underlying HTTP server
 * fails to start after the TLS context is created. No usable handle is returned.
 * Keep the listener isolated and unpublished. Use a backend with TLS
 * start-failure cleanup for in-process startup retries.
 */
typedef esp_err_t (*esp_mcp_http_listener_start_t)(void *ctx, unsigned min_uri_handlers, httpd_handle_t *server);

/**
 * Stop the same listener and release its HTTPD resources. On failure, the
 * handle must remain valid for another stop attempt.
 */
typedef esp_err_t (*esp_mcp_http_listener_stop_t)(void *ctx, httpd_handle_t server);

/**
 * @brief Configure an application-owned listener backend for the built-in HTTP server.
 *
 * Call once after manager init and before the first start attempt. The manager
 * config still requires an httpd_config_t. Only its URI capacity is used by
 * the custom listener. Pass https=true for TLS so Bearer challenges omit HTTP
 * resource discovery URLs. HTTPS requires OAuth metadata to be disabled.
 *
 * Serialize configuration, endpoint registration, start, stop and deinit in
 * the application. The SDK has exclusive lifecycle and routing control over
 * the returned handle. The application owns ctx and its dependencies through
 * deinit, including across failed stop attempts. Callbacks run without the SDK
 * transport lock. Do not reenter lifecycle APIs or stop from the HTTPD task
 * or an SDK request/engine callback. The SDK drain timeout precedes the
 * backend stop, which may block independently.
 *
 * Before start, isolate the listener from all request sources, including IPv6,
 * local clients and direct application dispatch. Maintain isolation through
 * global route setup and all endpoint registration or removal. Publish only
 * after all required routes are installed. After publication, change routes
 * only by stopping successfully, restoring isolation and starting a new listener.
 * The application is responsible for enforcing isolation and publication.
 *
 * If route setup fails, keep the listener isolated and unpublished. Retry a
 * failed stop on the retained listener before restarting or deinitializing.
 * On stock ESP-IDF v5.4 through v5.4.5, v5.5 through v5.5.5, and v6.0 through
 * v6.0.2, HTTPD URI allocation failure may prevent recovery through ordinary stop or retry.
 * Rollback for recoverable capacity errors covers a separate failure path.
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG for a missing manager or callback,
 *         ESP_ERR_INVALID_STATE after configuration or a start attempt,
 *         ESP_ERR_NOT_SUPPORTED for a different transport or HTTPS with metadata.
 *         Start and stop propagate callback errors. Start returns ESP_ERR_INVALID_STATE
 *         if the callback reports success without a handle, or the route error
 *         if start-time route registration fails.
 */
esp_err_t esp_mcp_mgr_set_http_listener(esp_mcp_mgr_handle_t handle,
                                        esp_mcp_http_listener_start_t start,
                                        esp_mcp_http_listener_stop_t stop,
                                        void *ctx, bool https);

#ifdef __cplusplus
}
#endif
