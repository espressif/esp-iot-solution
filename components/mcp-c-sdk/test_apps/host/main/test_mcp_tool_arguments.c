/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "cJSON.h"
#include "esp_mcp_engine.h"
#include "esp_mcp_property_priv.h"
#include "esp_mcp_tool.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "unity.h"

#define MODERN_META ",\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\",\"io.modelcontextprotocol/clientCapabilities\":{}}"

static atomic_int s_callback_count;
static unsigned int s_request_id;

// ESP-IDF 6.1 exposes the esp_timer header on Linux without a timer implementation.
int64_t __attribute__((weak)) esp_timer_get_time(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        abort();
    }
    return (int64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
}

static esp_mcp_value_t capture_arguments(const esp_mcp_property_list_t *args)
{
    // Serialize the callback's actual arguments, including their values and integer bounds.
    char *json = esp_mcp_property_list_to_json(args);
    atomic_fetch_add(&s_callback_count, 1);
    esp_mcp_value_t result = esp_mcp_value_create_string(json);
    cJSON_free(json);
    return result;
}

static cJSON *rpc(esp_mcp_t *mcp, const char *method, const char *params)
{
    char request[512];
    int len = snprintf(request, sizeof(request),
                       "{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"%s\",\"params\":%s}",
                       ++s_request_id, method, params);
    TEST_ASSERT_TRUE(len > 0 && len < sizeof(request));

    uint8_t *out = NULL;
    uint16_t outlen = 0;
    // A protocol error can return a response even when the handler returns an error.
    esp_mcp_handle_message(mcp, (const uint8_t *)request, len, &out, &outlen);
    TEST_ASSERT_NOT_NULL(out);
    cJSON *root = cJSON_ParseWithLength((const char *)out, outlen);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_free_response(mcp, out));
    TEST_ASSERT_NOT_NULL(root);
    return root;
}

static cJSON *success_result(cJSON *root)
{
    TEST_ASSERT_NULL(cJSON_GetObjectItem(root, "error"));
    cJSON *result = cJSON_GetObjectItem(root, "result");
    TEST_ASSERT_TRUE(cJSON_IsObject(result));
    return result;
}

static cJSON *callback_arguments(cJSON *root, int expected_calls)
{
    cJSON *result = success_result(root);
    TEST_ASSERT_TRUE(cJSON_IsFalse(cJSON_GetObjectItem(result, "isError")));
    const cJSON *content = cJSON_GetArrayItem(cJSON_GetObjectItem(result, "content"), 0);
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(content, "text"));
    TEST_ASSERT_NOT_NULL(text);
    cJSON *properties = cJSON_Parse(text);
    TEST_ASSERT_TRUE(cJSON_IsObject(properties));
    TEST_ASSERT_EQUAL_INT(expected_calls, atomic_load(&s_callback_count));
    cJSON_Delete(root);
    return properties;
}

static void assert_number(const cJSON *obj, const char *key, double value)
{
    const cJSON *item = cJSON_GetObjectItem(obj, key);
    TEST_ASSERT_TRUE_MESSAGE(cJSON_IsNumber(item), key);
    TEST_ASSERT_TRUE_MESSAGE(item->valuedouble == value, key);
}

static void assert_invalid_params(cJSON *root, int expected_calls)
{
    TEST_ASSERT_NULL(cJSON_GetObjectItem(root, "result"));
    assert_number(cJSON_GetObjectItem(root, "error"), "code", -32602);
    TEST_ASSERT_EQUAL_INT(expected_calls, atomic_load(&s_callback_count));
    cJSON_Delete(root);
}

static void assert_brightness(const cJSON *properties, int value, bool defaulted)
{
    const cJSON *brightness = cJSON_GetObjectItem(properties, "brightness");
    assert_number(brightness, "default", value);
    if (defaulted) {
        assert_number(brightness, "minimum", 0);
        assert_number(brightness, "maximum", 100);
    }
}

static void register_light(esp_mcp_t *mcp)
{
    esp_mcp_tool_t *light = esp_mcp_tool_create("light", "Set light color", capture_arguments);
    TEST_ASSERT_NOT_NULL(light);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_tool_add_property(light, esp_mcp_property_create("color", ESP_MCP_PROPERTY_TYPE_STRING)));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_tool_add_property(light, esp_mcp_property_create_with_int_and_range("brightness", 100, 0, 100)));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_add_tool(mcp, light));
}

static void register_defaults(esp_mcp_t *mcp)
{
    esp_mcp_tool_t *defaults = esp_mcp_tool_create("defaults", "All arguments optional", capture_arguments);
    TEST_ASSERT_NOT_NULL(defaults);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_tool_add_property(defaults, esp_mcp_property_create_with_int_and_range("brightness", 100, 0, 100)));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_tool_add_property(defaults, esp_mcp_property_create_with_bool("enabled", true)));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_tool_add_property(defaults, esp_mcp_property_create_with_float("ratio", 1.5f)));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_tool_add_property(defaults, esp_mcp_property_create_with_string("label", "default")));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_tool_add_property(defaults, esp_mcp_property_create_with_array("items", "[1,2]")));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_tool_add_property(defaults, esp_mcp_property_create_with_object("config", "{\"mode\":\"auto\"}")));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_add_tool(mcp, defaults));
}

static esp_mcp_t *create_engine(bool xiaozhi)
{
    esp_mcp_t *mcp = NULL;
    atomic_store(&s_callback_count, 0);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_create(&mcp));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_set_xiaozhi_compatibility(mcp, xiaozhi));
    cJSON *root = rpc(mcp, "initialize",
                      "{\"protocolVersion\":\"2024-11-05\",\"clientInfo\":{\"name\":\"host\",\"version\":\"1\"},\"capabilities\":{}}");
    TEST_ASSERT_EQUAL_STRING("2024-11-05", cJSON_GetStringValue(cJSON_GetObjectItem(success_result(root), "protocolVersion")));
    cJSON_Delete(root);
    return mcp;
}

static void test_tool_schema_and_required_arguments(void)
{
    esp_mcp_t *mcp = create_engine(false);
    register_light(mcp);

    cJSON *root = rpc(mcp, "tools/list", "{}");
    const cJSON *tools = cJSON_GetObjectItem(success_result(root), "tools");
    const cJSON *tool = cJSON_GetArrayItem(tools, 0);
    TEST_ASSERT_EQUAL_STRING("light", cJSON_GetStringValue(cJSON_GetObjectItem(tool, "name")));
    const cJSON *schema = cJSON_GetObjectItem(tool, "inputSchema");
    const cJSON *required = cJSON_GetObjectItem(schema, "required");
    TEST_ASSERT_TRUE(cJSON_IsArray(required));
    TEST_ASSERT_EQUAL_INT(1, cJSON_GetArraySize(required));
    TEST_ASSERT_EQUAL_STRING("color", cJSON_GetStringValue(cJSON_GetArrayItem(required, 0)));
    assert_brightness(cJSON_GetObjectItem(schema, "properties"), 100, true);
    cJSON_Delete(root);

    assert_invalid_params(rpc(mcp, "tools/call", "{\"name\":\"light\",\"arguments\":{}}"), 0);
    assert_invalid_params(rpc(mcp, "tools/call", "{\"name\":\"light\"}"), 0);
    root = rpc(mcp, "tools/call", "{\"name\":\"light\",\"arguments\":{\"color\":\"#FF0000\"}}");
    cJSON *args = callback_arguments(root, 1);
    assert_brightness(args, 100, true);
    cJSON_Delete(args);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_destroy(mcp));
}

static void test_default_arguments_and_explicit_values(void)
{
    esp_mcp_t *mcp = create_engine(false);
    register_defaults(mcp);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_add_tool(mcp, esp_mcp_tool_create("empty", "No arguments", capture_arguments)));

    const char *default_requests[] = {
        "{\"name\":\"defaults\"}",
        "{\"name\":\"defaults\",\"arguments\":{}}",
        "{\"name\":\"defaults\",\"stackSize\":4096}",
    };
    for (size_t i = 0; i < sizeof(default_requests) / sizeof(default_requests[0]); ++i) {
        cJSON *args = callback_arguments(rpc(mcp, "tools/call", default_requests[i]), i + 1);
        assert_brightness(args, 100, true);
        TEST_ASSERT_TRUE(cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(args, "enabled"), "default")));
        assert_number(cJSON_GetObjectItem(args, "ratio"), "default", 1.5);
        TEST_ASSERT_EQUAL_STRING("default", cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(args, "label"), "default")));
        const cJSON *items = cJSON_GetObjectItem(cJSON_GetObjectItem(args, "items"), "default");
        TEST_ASSERT_TRUE(cJSON_IsArray(items));
        TEST_ASSERT_EQUAL_INT(2, cJSON_GetArraySize(items));
        TEST_ASSERT_EQUAL_INT(1, cJSON_GetNumberValue(cJSON_GetArrayItem(items, 0)));
        TEST_ASSERT_EQUAL_INT(2, cJSON_GetNumberValue(cJSON_GetArrayItem(items, 1)));
        const cJSON *config = cJSON_GetObjectItem(cJSON_GetObjectItem(args, "config"), "default");
        TEST_ASSERT_EQUAL_STRING("auto", cJSON_GetStringValue(cJSON_GetObjectItem(config, "mode")));
        cJSON_Delete(args);
    }

    cJSON *args = callback_arguments(rpc(mcp, "tools/call",
                                         "{\"name\":\"defaults\",\"arguments\":{\"brightness\":0,\"enabled\":false,\"label\":\"\"}}"), 4);
    assert_brightness(args, 0, false);
    TEST_ASSERT_TRUE(cJSON_IsFalse(cJSON_GetObjectItem(cJSON_GetObjectItem(args, "enabled"), "default")));
    TEST_ASSERT_EQUAL_STRING("", cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(args, "label"), "default")));
    cJSON_Delete(args);

    args = callback_arguments(rpc(mcp, "tools/call", "{\"name\":\"defaults\",\"arguments\":{\"brightness\":null}}"), 5);
    assert_brightness(args, 0, false);
    cJSON_Delete(args);
    assert_invalid_params(rpc(mcp, "tools/call", "{\"name\":\"defaults\",\"arguments\":null}"), 5);

    args = callback_arguments(rpc(mcp, "tools/call", "{\"name\":\"empty\"}"), 6);
    TEST_ASSERT_NULL(args->child);
    cJSON_Delete(args);
    args = callback_arguments(rpc(mcp, "tools/call", "{\"name\":\"empty\",\"arguments\":{}}"), 7);
    TEST_ASSERT_NULL(args->child);
    cJSON_Delete(args);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_destroy(mcp));
}

static cJSON *task_result(esp_mcp_t *mcp, const char *params, const char *expected_status)
{
    cJSON *root = rpc(mcp, "tools/call", params);
    const cJSON *task = cJSON_GetObjectItem(success_result(root), "task");
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(task, "taskId"));
    TEST_ASSERT_NOT_EMPTY(id);
    char task_params[80];
    int len = snprintf(task_params, sizeof(task_params), "{\"taskId\":\"%s\"}", id);
    TEST_ASSERT_TRUE(len > 0 && len < sizeof(task_params));
    cJSON_Delete(root);

    for (int i = 0; i < 200; ++i) {
        root = rpc(mcp, "tasks/get", task_params);
        const char *status = cJSON_GetStringValue(cJSON_GetObjectItem(success_result(root), "status"));
        TEST_ASSERT_NOT_NULL(status);
        bool terminal = strcmp(status, "completed") == 0 || strcmp(status, "failed") == 0;
        if (terminal) {
            TEST_ASSERT_EQUAL_STRING(expected_status, status);
        }
        cJSON_Delete(root);
        if (terminal) {
            return rpc(mcp, "tasks/result", task_params);
        }
        vTaskDelay(1);
    }
    TEST_FAIL_MESSAGE("Task did not reach completed or failed");
    return NULL;
}

static void test_task_argument_defaults_and_errors(void)
{
    esp_mcp_t *mcp = create_engine(false);
    register_light(mcp);
    register_defaults(mcp);

    assert_invalid_params(task_result(mcp, "{\"name\":\"light\",\"task\":{},\"arguments\":{}}", "failed"), 0);
    assert_invalid_params(task_result(mcp, "{\"name\":\"light\",\"task\":{}}", "failed"), 0);
    cJSON *args = callback_arguments(task_result(mcp, "{\"name\":\"defaults\",\"task\":{}}", "completed"), 1);
    assert_brightness(args, 100, true);
    cJSON_Delete(args);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_destroy(mcp));
}

static void test_ranged_integer_defaults(void)
{
    TEST_ASSERT_NULL(esp_mcp_property_create_with_int_and_range("brightness", -1, 0, 100));
    TEST_ASSERT_NULL(esp_mcp_property_create_with_int_and_range("brightness", 101, 0, 100));

    const int bounds[] = {0, 100};
    for (size_t i = 0; i < sizeof(bounds) / sizeof(bounds[0]); ++i) {
        esp_mcp_t *mcp = create_engine(false);
        esp_mcp_tool_t *tool = esp_mcp_tool_create("light", "Set light brightness", capture_arguments);
        TEST_ASSERT_NOT_NULL(tool);
        TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_tool_add_property(tool, esp_mcp_property_create_with_int_and_range("brightness", bounds[i], 0, 100)));
        TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_add_tool(mcp, tool));

        cJSON *args = callback_arguments(rpc(mcp, "tools/call", "{\"name\":\"light\"}"), 1);
        assert_brightness(args, bounds[i], true);
        cJSON_Delete(args);

        args = callback_arguments(task_result(mcp, "{\"name\":\"light\",\"task\":{}}", "completed"), 2);
        assert_brightness(args, bounds[i], true);
        cJSON_Delete(args);
        TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_destroy(mcp));
    }
}

static esp_mcp_value_t capture_ratio(const esp_mcp_property_list_t *args)
{
    float ratio = esp_mcp_property_list_get_property_float(args, "ratio");
    char json[48];
    snprintf(json, sizeof(json), "{\"ratio\":%g}", ratio);
    atomic_fetch_add(&s_callback_count, 1);
    return esp_mcp_value_create_string(json);
}

static void test_finite_float_defaults(void)
{
    esp_mcp_t *mcp = create_engine(false);
    esp_mcp_tool_t *tool = esp_mcp_tool_create("float_tool", "Float default", capture_ratio);
    TEST_ASSERT_NOT_NULL(tool);

    const float nonfinite[] = {NAN, INFINITY, -INFINITY};
    for (size_t i = 0; i < sizeof(nonfinite) / sizeof(nonfinite[0]); ++i) {
        esp_mcp_property_t *property = esp_mcp_property_create_with_float("ratio", nonfinite[i]);
        TEST_ASSERT_NULL(property);
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_mcp_tool_add_property(tool, property));
    }
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_tool_add_property(tool, esp_mcp_property_create_with_float("ratio", 1.5f)));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_add_tool(mcp, tool));

    cJSON *root = rpc(mcp, "tools/list", "{}");
    const cJSON *tools = cJSON_GetObjectItem(success_result(root), "tools");
    const cJSON *schema = cJSON_GetObjectItem(cJSON_GetArrayItem(tools, 0), "inputSchema");
    const cJSON *ratio = cJSON_GetObjectItem(cJSON_GetObjectItem(schema, "properties"), "ratio");
    TEST_ASSERT_EQUAL_STRING("number", cJSON_GetStringValue(cJSON_GetObjectItem(ratio, "type")));
    assert_number(ratio, "default", 1.5);
    cJSON_Delete(root);

    cJSON *args = callback_arguments(rpc(mcp, "tools/call", "{\"name\":\"float_tool\",\"arguments\":{}}"), 1);
    assert_number(args, "ratio", 1.5);
    cJSON_Delete(args);
    args = callback_arguments(task_result(mcp, "{\"name\":\"float_tool\",\"task\":{}}", "completed"), 2);
    assert_number(args, "ratio", 1.5);
    cJSON_Delete(args);
    args = callback_arguments(rpc(mcp, "tools/call", "{\"name\":\"float_tool\",\"arguments\":{\"ratio\":2.25}}"), 3);
    assert_number(args, "ratio", 2.25);
    cJSON_Delete(args);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_destroy(mcp));
}

static void test_xiaozhi_argument_defaults_and_validation(void)
{
    esp_mcp_t *mcp = create_engine(true);
    register_light(mcp);
    register_defaults(mcp);

    assert_invalid_params(rpc(mcp, "tools/call", "{\"name\":\"light\"}"), 0);
    assert_invalid_params(rpc(mcp, "tools/call", "{\"name\":\"light\"" MODERN_META "}"), 0);
    cJSON *args = callback_arguments(rpc(mcp, "tools/call", "{\"name\":\"defaults\"}"), 1);
    assert_brightness(args, 100, true);
    cJSON_Delete(args);
    args = callback_arguments(rpc(mcp, "tools/call", "{\"name\":\"defaults\"" MODERN_META "}"), 2);
    assert_brightness(args, 100, true);
    cJSON_Delete(args);

    args = callback_arguments(rpc(mcp, "tools/call", "{\"name\":\"defaults\",\"arguments\":{\"brightness\":0}}"), 3);
    assert_brightness(args, 0, false);
    cJSON_Delete(args);
    args = callback_arguments(rpc(mcp, "tools/call", "{\"name\":\"defaults\",\"arguments\":{\"brightness\":0}" MODERN_META "}"), 4);
    assert_brightness(args, 0, false);
    cJSON_Delete(args);

    // Legacy converts fractional numbers to integers. The modern request rejects them.
    args = callback_arguments(rpc(mcp, "tools/call", "{\"name\":\"defaults\",\"arguments\":{\"brightness\":10.5}}"), 5);
    assert_brightness(args, 10, false);
    cJSON_Delete(args);
    assert_invalid_params(rpc(mcp, "tools/call", "{\"name\":\"defaults\",\"arguments\":{\"brightness\":10.5}" MODERN_META "}"), 5);
    assert_invalid_params(rpc(mcp, "tools/call", "{\"name\":\"defaults\",\"arguments\":{\"brightness\":null}}"), 5);
    assert_invalid_params(rpc(mcp, "tools/call", "{\"name\":\"defaults\",\"arguments\":{\"brightness\":null}" MODERN_META "}"), 5);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_destroy(mcp));
}

void run_tool_argument_tests(void)
{
    RUN_TEST(test_tool_schema_and_required_arguments);
    RUN_TEST(test_default_arguments_and_explicit_values);
    RUN_TEST(test_task_argument_defaults_and_errors);
    RUN_TEST(test_ranged_integer_defaults);
    RUN_TEST(test_finite_float_defaults);
    RUN_TEST(test_xiaozhi_argument_defaults_and_validation);
}
