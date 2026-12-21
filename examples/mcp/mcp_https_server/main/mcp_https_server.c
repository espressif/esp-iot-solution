/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "esp_event.h"
#include "esp_https_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "protocol_examples_common.h"
#include "esp_mcp_engine.h"
#include "esp_mcp_http_listener.h"

#if !CONFIG_ESP_HTTPS_SERVER_ENABLE || !CONFIG_MCP_HTTP_AUTH_ENABLE || CONFIG_MCP_HTTP_AUTH_JWT_VERIFY_ENABLE || \
    CONFIG_MCP_HTTP_OAUTH_METADATA_ENABLE || CONFIG_MCP_HTTP_SSE_ENABLE
#error "This example requires HTTPS and preconfigured Bearer authentication with SSE and OAuth metadata disabled"
#endif
#if !CONFIG_EXAMPLE_CONNECT_WIFI || CONFIG_EXAMPLE_CONNECT_ETHERNET || CONFIG_EXAMPLE_CONNECT_THREAD || CONFIG_EXAMPLE_CONNECT_PPP
#error "This example requires Wi-Fi STA as its only network connection"
#endif

static const char *TAG = "mcp_https_server";
extern const uint8_t server_cert_start[] asm("_binary_mcp_server_cert_start");
extern const uint8_t server_cert_end[] asm("_binary_mcp_server_cert_end");
extern const uint8_t server_key_start[] asm("_binary_mcp_server_key_start");
extern const uint8_t server_key_end[] asm("_binary_mcp_server_key_end");

typedef struct {
    uint16_t port;
    const uint8_t *cert;
    size_t cert_len;
    const uint8_t *key;
    size_t key_len;
} mcp_tls_config_t;

static mcp_tls_config_t tls_config = {
    .port = 443,
    .cert = server_cert_start,
    .key = server_key_start,
};

static esp_err_t start_tls_listener(void *ctx, unsigned min_uri_handlers, httpd_handle_t *server)
{
    const mcp_tls_config_t *tls = ctx;
    httpd_ssl_config_t ssl = HTTPD_SSL_CONFIG_DEFAULT();
    ssl.transport_mode = HTTPD_SSL_TRANSPORT_SECURE;
    ssl.port_secure = tls->port;
    ssl.servercert = tls->cert;
    ssl.servercert_len = tls->cert_len;
    ssl.prvtkey_pem = tls->key;
    ssl.prvtkey_len = tls->key_len;
    if (ssl.httpd.max_uri_handlers < min_uri_handlers) {
        ssl.httpd.max_uri_handlers = min_uri_handlers;
    }
    return httpd_ssl_start(server, &ssl);
}

static esp_err_t stop_tls_listener(void *ctx, httpd_handle_t server)
{
    (void)ctx;
    return httpd_ssl_stop(server);
}

static esp_mcp_value_t ping(const esp_mcp_property_list_t *properties)
{
    (void)properties;
    return esp_mcp_value_create_string("pong");
}

static esp_err_t check_route_isolation(void)
{
    // This example owns netif creation and has no local HTTP clients.
    size_t count = esp_netif_get_nr_of_ifs();
    if (count != 0) {
        ESP_LOGE(TAG, "Expected zero ESP-NETIF interfaces during route setup, found %zu", count);
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

void app_main(void)
{
    if (CONFIG_MCP_HTTP_AUTH_BEARER_TOKEN[0] == '\0') {
        ESP_LOGE(TAG, "Set the MCP HTTP Bearer token in menuconfig before starting the example");
        return;
    }

    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    esp_mcp_t *engine = NULL;
    esp_mcp_mgr_handle_t mgr = 0;
    ESP_ERROR_CHECK(esp_mcp_create(&engine));
    httpd_config_t httpd = HTTPD_DEFAULT_CONFIG();
    const esp_mcp_mgr_config_t mgr_config = {
        .transport = esp_mcp_transport_http_server,
        .config = &httpd,
        .instance = engine,
    };
    ESP_ERROR_CHECK(esp_mcp_mgr_init(mgr_config, &mgr));
    ESP_ERROR_CHECK(esp_mcp_mgr_set_server_bearer_token(mgr, CONFIG_MCP_HTTP_AUTH_BEARER_TOKEN));

    esp_mcp_tool_t *tool = esp_mcp_tool_create("ping", "Check that the MCP server is reachable", ping);
    ESP_ERROR_CHECK(tool ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(esp_mcp_add_tool(engine, tool));

    tls_config.cert_len = server_cert_end - server_cert_start;
    tls_config.key_len = server_key_end - server_key_start;
    ESP_ERROR_CHECK(esp_mcp_mgr_set_http_listener(mgr, start_tls_listener, stop_tls_listener, &tls_config, true));

    ESP_ERROR_CHECK(check_route_isolation());
    ESP_LOGI(TAG, "Starting HTTPS listener with zero ESP-NETIF interfaces");
    ESP_ERROR_CHECK(esp_mcp_mgr_start(mgr));
    esp_err_t err = esp_mcp_mgr_register_endpoint(mgr, "mcp", NULL);
    if (err == ESP_OK) {
        err = check_route_isolation();
    }
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "MCP routes registered with zero ESP-NETIF interfaces. Starting Wi-Fi");
        err = example_connect();
    }
    if (err != ESP_OK) {
        ESP_ERROR_CHECK(esp_mcp_mgr_stop(mgr));
        ESP_ERROR_CHECK(err);
    }
    ESP_LOGI(TAG, "MCP HTTPS endpoint is ready on port %u at /mcp", (unsigned)tls_config.port);
}
