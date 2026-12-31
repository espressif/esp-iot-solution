/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdlib.h>
#include "esp_mcp_engine.h"
#include "esp_mcp_mgr.h"
#include "unity.h"

_Static_assert(sizeof(esp_mcp_mgr_handle_t) == sizeof(uintptr_t), "Manager handle must hold a pointer");
_Static_assert(sizeof(esp_mcp_transport_handle_t) == sizeof(uintptr_t), "Transport handle must hold a pointer");

static struct {
    esp_mcp_mgr_handle_t manager;
    bool started;
    bool emitted;
} s_transport;

static esp_err_t transport_init(esp_mcp_mgr_handle_t manager, esp_mcp_transport_handle_t *handle)
{
    s_transport.manager = manager;
    *handle = (esp_mcp_transport_handle_t)&s_transport;
    return ESP_OK;
}

static esp_err_t transport_start(esp_mcp_transport_handle_t handle, void *config)
{
    TEST_ASSERT_TRUE((uintptr_t)handle == (uintptr_t)&s_transport);
    TEST_ASSERT_EQUAL_PTR(&s_transport, config);
    s_transport.started = true;
    return ESP_OK;
}

static esp_err_t transport_stop(esp_mcp_transport_handle_t handle)
{
    TEST_ASSERT_TRUE((uintptr_t)handle == (uintptr_t)&s_transport);
    s_transport.started = false;
    return ESP_OK;
}

static esp_err_t transport_deinit(esp_mcp_transport_handle_t handle)
{
    TEST_ASSERT_TRUE((uintptr_t)handle == (uintptr_t)&s_transport);
    s_transport.manager = 0;
    return ESP_OK;
}

static esp_err_t transport_create_config(const void *config, void **out_config)
{
    (void)config;
    *out_config = &s_transport;
    return ESP_OK;
}

static esp_err_t transport_delete_config(void *config)
{
    TEST_ASSERT_EQUAL_PTR(&s_transport, config);
    return ESP_OK;
}

static esp_err_t transport_register_endpoint(esp_mcp_transport_handle_t handle, const char *name, void *priv)
{
    (void)handle;
    (void)name;
    (void)priv;
    return ESP_ERR_NOT_SUPPORTED;
}

static esp_err_t transport_unregister_endpoint(esp_mcp_transport_handle_t handle, const char *name)
{
    (void)handle;
    (void)name;
    return ESP_ERR_NOT_SUPPORTED;
}

static esp_err_t transport_emit(esp_mcp_transport_handle_t handle, const char *session, const char *message)
{
    (void)session;
    TEST_ASSERT_TRUE((uintptr_t)handle == (uintptr_t)&s_transport);
    TEST_ASSERT_TRUE(s_transport.started);
    TEST_ASSERT_NOT_NULL(message);
    s_transport.emitted = true;
    return ESP_OK;
}

static void test_manager_and_transport_handle_round_trip(void)
{
    esp_mcp_t *engine = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_create(&engine));
    esp_mcp_mgr_config_t config = {
        .instance = engine,
        .transport = {
            .init = transport_init,
            .deinit = transport_deinit,
            .start = transport_start,
            .stop = transport_stop,
            .create_config = transport_create_config,
            .delete_config = transport_delete_config,
            .register_endpoint = transport_register_endpoint,
            .unregister_endpoint = transport_unregister_endpoint,
            .emit_message = transport_emit,
        },
    };
    esp_mcp_mgr_handle_t manager = 0;
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_init(config, &manager));
    TEST_ASSERT_TRUE(manager != 0 && manager == s_transport.manager);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_start(manager));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_notify_progress(engine, "host", 1, 2, NULL));
    TEST_ASSERT_TRUE(s_transport.emitted);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_stop(manager));
    TEST_ASSERT_FALSE(s_transport.started);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_deinit(manager));
    TEST_ASSERT_TRUE(s_transport.manager == 0);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_mcp_notify_progress(engine, "host", 2, 2, NULL));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_destroy(engine));
}

void run_tool_argument_tests(void);

void app_main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_manager_and_transport_handle_round_trip);
    run_tool_argument_tests();
    exit(UNITY_END() == 0 ? EXIT_SUCCESS : EXIT_FAILURE);
}
