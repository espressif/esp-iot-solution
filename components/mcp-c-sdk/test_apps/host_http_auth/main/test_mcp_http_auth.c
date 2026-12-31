/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_mcp_data.h"
#include "esp_mcp_engine.h"
#include "esp_mcp_http_listener.h"
#include "esp_mcp_mgr.h"
#include "esp_mcp_tool.h"
#include "sdkconfig.h"
#include "unity.h"

#define MAX_REG_HANDLERS 32
#define MAX_RESP_HDRS    12
#define MAX_RESP_BODY    1024

typedef struct {
    const char *key;
    const char *val;
} kv_t;

typedef struct {
    char key[48];
    char val[384];
} stored_hdr_t;

typedef struct {
    char uri[128];
    httpd_method_t method;
    esp_err_t (*handler)(httpd_req_t *);
    void *user_ctx;
} reg_handler_t;

typedef struct {
    const kv_t *req_hdrs;
    size_t req_hdr_count;
    const char *req_body;
    size_t req_body_offset;
    esp_err_t send_ret;
    esp_err_t hdr_ret;
    int sockfd;
    bool use_explicit_sockfd;

    int send_calls;
    int send_err_calls;
    int recv_calls;
    int async_begin_calls;
    httpd_err_code_t last_err_code;
    char first_status[64];
    char last_status[64];
    char content_type[64];
    char last_hdr_field[48];
    char body[MAX_RESP_BODY];
    long resp_content_len;
    stored_hdr_t resp_hdrs[MAX_RESP_HDRS];
    size_t resp_hdr_count;
} fake_req_ctx_t;

static reg_handler_t s_handlers[MAX_REG_HANDLERS];
static size_t s_handler_count;
static int s_dummy_httpd = 1;
static int64_t s_fake_time_us = 1000000;
static bool s_use_fake_httpd = true;

/* Side-effect counters */
static int s_tool_calls;
static int s_fill_random_calls;
static int s_mgr_req_handle_calls;
static int s_mgr_set_ctx_calls;
static int s_mgr_clear_session_calls;
static int s_sess_close_calls;
static bool s_last_ctx_authenticated;
static char s_last_ctx_subject[64];
static char s_last_ctx_session[64];

static esp_mcp_t *s_engine;
static esp_mcp_mgr_handle_t s_mgr;

static _Atomic(const char *) s_rotate_on_protocol_header;
static const char *s_rotate_on_body_read;
static atomic_int s_injected_update_result;
static SemaphoreHandle_t s_async_completing;
static _Atomic(SemaphoreHandle_t) s_allow_async_complete;
static bool s_fail_next_httpd_stop;
static _Thread_local bool s_measure_allocations;
static _Thread_local unsigned s_allocations;
static _Thread_local unsigned *s_resource_updates;

typedef struct {
    bool check_busy;
    bool fail_begin;
    bool fail_task;
    bool fail_notification;
    SemaphoreHandle_t native_complete_done;
    SemaphoreHandle_t allow_complete_return;
    _Atomic(httpd_req_t *) request;
    atomic_bool fail_stream_write;
    atomic_uint begin_attempts;
    atomic_uint begins;
    atomic_uint completes;
    atomic_uint close_submissions;
    atomic_int set_before_begin;
    atomic_int clear_before_begin;
    atomic_int set_after_begin;
    atomic_int clear_after_begin;
    atomic_bool track_next_connection;
    atomic_uint custom_closes;
    atomic_uint user_releases;
    atomic_uint transport_releases;
    atomic_bool contexts_preserved;
} maintenance_probe_t;

static _Atomic(maintenance_probe_t *) s_maintenance_probe;

void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *ptr, size_t size);
char *__real_strdup(const char *value);
char *__real_strndup(const char *value, size_t size);

void *__wrap_malloc(size_t size)
{
    s_allocations += s_measure_allocations;
    return __real_malloc(size);
}

void *__wrap_calloc(size_t count, size_t size)
{
    s_allocations += s_measure_allocations;
    return __real_calloc(count, size);
}

void *__wrap_realloc(void *ptr, size_t size)
{
    s_allocations += s_measure_allocations;
    return __real_realloc(ptr, size);
}

char *__wrap_strdup(const char *value)
{
    s_allocations += s_measure_allocations;
    return __real_strdup(value);
}

char *__wrap_strndup(const char *value, size_t size)
{
    s_allocations += s_measure_allocations;
    return __real_strndup(value, size);
}

esp_err_t __real_esp_mcp_mgr_emit_message(esp_mcp_mgr_handle_t handle, const char *session_id, const char *message);

esp_err_t __wrap_esp_mcp_mgr_emit_message(esp_mcp_mgr_handle_t handle, const char *session_id, const char *message)
{
    if (s_resource_updates && session_id && strstr(message, "notifications/resources/updated")) {
        (*s_resource_updates)++;
    }
    return __real_esp_mcp_mgr_emit_message(handle, session_id, message);
}

/* Real function prototypes for --wrap pass-through */
extern esp_err_t __real_httpd_start(httpd_handle_t *handle, const httpd_config_t *config);
extern esp_err_t __real_httpd_stop(httpd_handle_t handle);
extern esp_err_t __real_httpd_register_uri_handler(httpd_handle_t handle, const httpd_uri_t *uri_handler);
extern esp_err_t __real_httpd_unregister_uri_handler(httpd_handle_t handle, const char *uri, httpd_method_t method);
extern esp_err_t __real_httpd_unregister_uri(httpd_handle_t handle, const char *uri);
extern size_t __real_httpd_req_get_hdr_value_len(httpd_req_t *r, const char *field);
extern esp_err_t __real_httpd_req_get_hdr_value_str(httpd_req_t *r, const char *field, char *val, size_t val_size);
extern size_t __real_httpd_req_get_url_query_len(httpd_req_t *r);
extern esp_err_t __real_httpd_req_get_url_query_str(httpd_req_t *r, char *buf, size_t buf_len);
extern esp_err_t __real_httpd_query_key_value(const char *qry, const char *key, char *val, size_t val_size);
extern esp_err_t __real_httpd_resp_set_status(httpd_req_t *r, const char *status);
extern esp_err_t __real_httpd_resp_set_type(httpd_req_t *r, const char *type);
extern esp_err_t __real_httpd_resp_set_hdr(httpd_req_t *r, const char *field, const char *value);
extern esp_err_t __real_httpd_resp_send(httpd_req_t *r, const char *buf, ssize_t buf_len);
extern esp_err_t __real_httpd_resp_send_err(httpd_req_t *r, httpd_err_code_t error, const char *msg);
extern esp_err_t __real_httpd_resp_send_chunk(httpd_req_t *r, const char *buf, ssize_t buf_len);
extern int __real_httpd_req_recv(httpd_req_t *r, char *buf, size_t buf_len);
extern esp_err_t __real_httpd_req_async_handler_begin(httpd_req_t *r, httpd_req_t **out);
extern esp_err_t __real_httpd_req_async_handler_complete(httpd_req_t *r);
extern int __real_httpd_req_to_sockfd(httpd_req_t *r);
extern esp_err_t __real_httpd_sess_trigger_close(httpd_handle_t handle, int sockfd);

extern void __real_esp_fill_random(void *buf, size_t len);
extern esp_err_t __real_esp_mcp_mgr_req_handle(esp_mcp_mgr_handle_t handle,
                                               const char *ep_name,
                                               const uint8_t *inbuf,
                                               uint16_t inlen,
                                               uint8_t **outbuf,
                                               uint16_t *outlen);
extern esp_err_t __real_esp_mcp_mgr_set_request_context(esp_mcp_mgr_handle_t handle,
                                                        const char *session_id,
                                                        const char *auth_subject,
                                                        bool is_authenticated);
extern esp_err_t __real_esp_mcp_mgr_clear_session_state(esp_mcp_mgr_handle_t handle,
                                                        const char *session_id);
static int64_t test_wall_clock_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)(ts.tv_nsec / 1000);
}

/* Virtual monotonic clock in fake-HTTPD mode; monotonic wall clock in real-HTTPD mode */
int64_t esp_timer_get_time(void)
{
    if (!s_use_fake_httpd) {
        return test_wall_clock_us();
    }
    return s_fake_time_us;
}

static void reset_side_effect_counters(void)
{
    s_tool_calls = 0;
    s_fill_random_calls = 0;
    s_mgr_req_handle_calls = 0;
    s_mgr_set_ctx_calls = 0;
    s_mgr_clear_session_calls = 0;
    s_sess_close_calls = 0;
    s_last_ctx_authenticated = false;
    s_last_ctx_subject[0] = '\0';
    s_last_ctx_session[0] = '\0';
}

void __wrap_esp_fill_random(void *buf, size_t len)
{
    s_fill_random_calls++;
    __real_esp_fill_random(buf, len);
}

esp_err_t __wrap_esp_mcp_mgr_req_handle(esp_mcp_mgr_handle_t handle,
                                        const char *ep_name,
                                        const uint8_t *inbuf,
                                        uint16_t inlen,
                                        uint8_t **outbuf,
                                        uint16_t *outlen)
{
    s_mgr_req_handle_calls++;
    return __real_esp_mcp_mgr_req_handle(handle, ep_name, inbuf, inlen, outbuf, outlen);
}

esp_err_t __wrap_esp_mcp_mgr_set_request_context(esp_mcp_mgr_handle_t handle,
                                                 const char *session_id,
                                                 const char *auth_subject,
                                                 bool is_authenticated)
{
    if (session_id || auth_subject || is_authenticated) {
        s_mgr_set_ctx_calls++;
        s_last_ctx_authenticated = is_authenticated;
        snprintf(s_last_ctx_subject, sizeof(s_last_ctx_subject), "%s", auth_subject ? auth_subject : "");
        snprintf(s_last_ctx_session, sizeof(s_last_ctx_session), "%s", session_id ? session_id : "");
    }
    return __real_esp_mcp_mgr_set_request_context(handle, session_id, auth_subject, is_authenticated);
}

esp_err_t __wrap_esp_mcp_mgr_clear_session_state(esp_mcp_mgr_handle_t handle,
                                                 const char *session_id)
{
    s_mgr_clear_session_calls++;
    return __real_esp_mcp_mgr_clear_session_state(handle, session_id);
}

static fake_req_ctx_t *req_ctx(httpd_req_t *r)
{
    return r ? (fake_req_ctx_t *)r->sess_ctx : NULL;
}

static httpd_handle_t s_real_httpd_handle;

esp_err_t __wrap_httpd_start(httpd_handle_t *handle, const httpd_config_t *config)
{
    if (!s_use_fake_httpd) {
        esp_err_t ret = __real_httpd_start(handle, config);
        if (ret == ESP_OK && !s_real_httpd_handle) {
            s_real_httpd_handle = *handle;
        }
        return ret;
    }
    (void)config;
    *handle = &s_dummy_httpd;
    return ESP_OK;
}

esp_err_t __wrap_httpd_stop(httpd_handle_t handle)
{
    if (s_fail_next_httpd_stop) {
        s_fail_next_httpd_stop = false;
        return ESP_FAIL;
    }
    if (!s_use_fake_httpd) {
        esp_err_t ret = __real_httpd_stop(handle);
        if (ret == ESP_OK && s_real_httpd_handle == handle) {
            s_real_httpd_handle = NULL;
        }
        return ret;
    }
    (void)handle;
    return ESP_OK;
}

esp_err_t __wrap_httpd_register_uri_handler(httpd_handle_t handle, const httpd_uri_t *uri_handler)
{
    if (!s_use_fake_httpd) {
        return __real_httpd_register_uri_handler(handle, uri_handler);
    }
    (void)handle;
    if (s_handler_count >= MAX_REG_HANDLERS) {
        return ESP_ERR_HTTPD_HANDLERS_FULL;
    }
    reg_handler_t *slot = &s_handlers[s_handler_count++];
    snprintf(slot->uri, sizeof(slot->uri), "%s", uri_handler->uri);
    slot->method = uri_handler->method;
    slot->handler = uri_handler->handler;
    slot->user_ctx = uri_handler->user_ctx;
    return ESP_OK;
}

esp_err_t __wrap_httpd_unregister_uri_handler(httpd_handle_t handle, const char *uri, httpd_method_t method)
{
    if (!s_use_fake_httpd) {
        return __real_httpd_unregister_uri_handler(handle, uri, method);
    }
    (void)handle;
    (void)uri;
    (void)method;
    return ESP_OK;
}

esp_err_t __wrap_httpd_unregister_uri(httpd_handle_t handle, const char *uri)
{
    if (!s_use_fake_httpd) {
        return __real_httpd_unregister_uri(handle, uri);
    }
    (void)handle;
    (void)uri;
    return ESP_OK;
}

static const char *find_req_hdr(httpd_req_t *r, const char *field)
{
    fake_req_ctx_t *ctx = req_ctx(r);
    if (!ctx || !field) {
        return NULL;
    }
    for (size_t i = 0; i < ctx->req_hdr_count; ++i) {
        if (strcasecmp(ctx->req_hdrs[i].key, field) == 0) {
            return ctx->req_hdrs[i].val;
        }
    }
    return NULL;
}

static const char *find_resp_hdr(const fake_req_ctx_t *ctx, const char *field)
{
    if (!ctx || !field) {
        return NULL;
    }
    const char *found = NULL;
    for (size_t i = 0; i < ctx->resp_hdr_count; ++i) {
        if (strcasecmp(ctx->resp_hdrs[i].key, field) == 0) {
            found = ctx->resp_hdrs[i].val;
        }
    }
    return found;
}

size_t __wrap_httpd_req_get_hdr_value_len(httpd_req_t *r, const char *field)
{
    if (strcmp(field, "MCP-Protocol-Version") == 0) {
        const char *token = atomic_exchange(&s_rotate_on_protocol_header, NULL);
        if (token) {
            s_injected_update_result = esp_mcp_mgr_set_server_bearer_token(s_mgr, token);
        }
    }
    if (!s_use_fake_httpd) {
        return __real_httpd_req_get_hdr_value_len(r, field);
    }
    const char *v = find_req_hdr(r, field);
    return v ? strlen(v) : 0;
}

esp_err_t __wrap_httpd_req_get_hdr_value_str(httpd_req_t *r, const char *field, char *val, size_t val_size)
{
    if (!s_use_fake_httpd) {
        return __real_httpd_req_get_hdr_value_str(r, field, val, val_size);
    }
    const char *v = find_req_hdr(r, field);
    if (!v) {
        return ESP_ERR_NOT_FOUND;
    }
    if (strlen(v) + 1 > val_size) {
        return ESP_ERR_HTTPD_RESULT_TRUNC;
    }
    strcpy(val, v);
    return ESP_OK;
}

size_t __wrap_httpd_req_get_url_query_len(httpd_req_t *r)
{
    if (!s_use_fake_httpd) {
        return __real_httpd_req_get_url_query_len(r);
    }
    const char *q = strchr(r->uri, '?');
    return q ? strlen(q + 1) : 0;
}

esp_err_t __wrap_httpd_req_get_url_query_str(httpd_req_t *r, char *buf, size_t buf_len)
{
    if (!s_use_fake_httpd) {
        return __real_httpd_req_get_url_query_str(r, buf, buf_len);
    }
    const char *q = strchr(r->uri, '?');
    if (!q) {
        return ESP_ERR_NOT_FOUND;
    }
    snprintf(buf, buf_len, "%s", q + 1);
    return ESP_OK;
}

esp_err_t __wrap_httpd_query_key_value(const char *qry, const char *key, char *val, size_t val_size)
{
    if (!s_use_fake_httpd) {
        return __real_httpd_query_key_value(qry, key, val, val_size);
    }
    if (!qry || !key || !val || val_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t key_len = strlen(key);
    const char *p = qry;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t part_len = amp ? (size_t)(amp - p) : strlen(p);
        if (part_len > key_len && strncmp(p, key, key_len) == 0 && p[key_len] == '=') {
            size_t vlen = part_len - key_len - 1;
            if (vlen >= val_size) {
                return ESP_ERR_HTTPD_RESULT_TRUNC;
            }
            memcpy(val, p + key_len + 1, vlen);
            val[vlen] = '\0';
            return ESP_OK;
        }
        if (!amp) {
            break;
        }
        p = amp + 1;
    }
    return ESP_ERR_NOT_FOUND;
}

esp_err_t __wrap_httpd_resp_set_status(httpd_req_t *r, const char *status)
{
    if (!s_use_fake_httpd) {
        return __real_httpd_resp_set_status(r, status);
    }
    fake_req_ctx_t *ctx = req_ctx(r);
    if (ctx && status) {
        snprintf(ctx->last_status, sizeof(ctx->last_status), "%s", status);
    }
    return ESP_OK;
}

esp_err_t __wrap_httpd_resp_set_type(httpd_req_t *r, const char *type)
{
    if (!s_use_fake_httpd) {
        return __real_httpd_resp_set_type(r, type);
    }
    fake_req_ctx_t *ctx = req_ctx(r);
    if (ctx && type) {
        snprintf(ctx->content_type, sizeof(ctx->content_type), "%s", type);
    }
    return ESP_OK;
}

esp_err_t __wrap_httpd_resp_set_hdr(httpd_req_t *r, const char *field, const char *value)
{
    if (!s_use_fake_httpd) {
        return __real_httpd_resp_set_hdr(r, field, value);
    }
    fake_req_ctx_t *ctx = req_ctx(r);
    if (!ctx || !field || !value) {
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(ctx->last_hdr_field, sizeof(ctx->last_hdr_field), "%s", field);
    if (ctx->hdr_ret != ESP_OK) {
        return ctx->hdr_ret;
    }
    if (ctx->resp_hdr_count < MAX_RESP_HDRS) {
        stored_hdr_t *slot = &ctx->resp_hdrs[ctx->resp_hdr_count++];
        snprintf(slot->key, sizeof(slot->key), "%s", field);
        snprintf(slot->val, sizeof(slot->val), "%s", value);
    }
    return ESP_OK;
}

esp_err_t __wrap_httpd_resp_send(httpd_req_t *r, const char *buf, ssize_t buf_len)
{
    if (!s_use_fake_httpd) {
        return __real_httpd_resp_send(r, buf, buf_len);
    }
    fake_req_ctx_t *ctx = req_ctx(r);
    if (!ctx) {
        return ESP_OK;
    }
    ctx->send_calls++;
    if (ctx->send_calls == 1) {
        snprintf(ctx->first_status, sizeof(ctx->first_status), "%s",
                 ctx->last_status[0] ? ctx->last_status : HTTPD_200);
    }
    if (buf) {
        size_t len = (buf_len == HTTPD_RESP_USE_STRLEN) ? strlen(buf) : (size_t)buf_len;
        ctx->resp_content_len = (long)len;
        if (len >= sizeof(ctx->body)) {
            len = sizeof(ctx->body) - 1;
        }
        memcpy(ctx->body, buf, len);
        ctx->body[len] = '\0';
    } else {
        ctx->resp_content_len = (buf_len > 0) ? (long)buf_len : 0;
        ctx->body[0] = '\0';
    }
    return ctx->send_ret;
}

esp_err_t __wrap_httpd_resp_send_err(httpd_req_t *r, httpd_err_code_t error, const char *msg)
{
    if (!s_use_fake_httpd) {
        return __real_httpd_resp_send_err(r, error, msg);
    }
    fake_req_ctx_t *ctx = req_ctx(r);
    if (!ctx) {
        return ESP_OK;
    }
    ctx->send_err_calls++;
    ctx->last_err_code = error;
    if (msg) {
        snprintf(ctx->body, sizeof(ctx->body), "%s", msg);
    }
    return ctx->send_ret;
}

esp_err_t __wrap_httpd_resp_send_chunk(httpd_req_t *r, const char *buf, ssize_t buf_len)
{
    if (!s_use_fake_httpd) {
        maintenance_probe_t *probe = s_maintenance_probe;
        if (probe && probe->request == r && probe->fail_stream_write) {
            return ESP_ERR_HTTPD_RESP_SEND;
        }
        return __real_httpd_resp_send_chunk(r, buf, buf_len);
    }
    (void)r;
    (void)buf;
    (void)buf_len;
    return ESP_OK;
}

int __wrap_httpd_req_recv(httpd_req_t *r, char *buf, size_t buf_len)
{
    if (!s_use_fake_httpd) {
        return __real_httpd_req_recv(r, buf, buf_len);
    }
    fake_req_ctx_t *ctx = req_ctx(r);
    if (!ctx || !ctx->req_body) {
        return 0;
    }
    if (s_rotate_on_body_read) {
        const char *token = s_rotate_on_body_read;
        s_rotate_on_body_read = NULL;
        s_injected_update_result = esp_mcp_mgr_set_server_bearer_token(s_mgr, token);
    }
    ctx->recv_calls++;
    size_t total = strlen(ctx->req_body);
    if (ctx->req_body_offset >= total) {
        return 0;
    }
    size_t avail = total - ctx->req_body_offset;
    size_t n = avail < buf_len ? avail : buf_len;
    memcpy(buf, ctx->req_body + ctx->req_body_offset, n);
    ctx->req_body_offset += n;
    return (int)n;
}

esp_err_t __wrap_httpd_req_async_handler_begin(httpd_req_t *r, httpd_req_t **out)
{
    if (!s_use_fake_httpd) {
        maintenance_probe_t *probe = s_maintenance_probe;
        if (!probe) {
            return __real_httpd_req_async_handler_begin(r, out);
        }
        probe->begin_attempts++;
        if (probe->check_busy) {
            probe->set_before_begin = esp_mcp_mgr_set_server_bearer_token(s_mgr, "maintenance-fixture");
            probe->clear_before_begin = esp_mcp_mgr_clear_server_bearer_token(s_mgr);
        }
        if (probe->fail_begin) {
            *out = NULL;
            return ESP_FAIL;
        }
        esp_err_t ret = __real_httpd_req_async_handler_begin(r, out);
        if (ret == ESP_OK) {
            probe->request = *out;
            probe->begins++;
            if (probe->check_busy) {
                probe->set_after_begin = esp_mcp_mgr_set_server_bearer_token(s_mgr, "maintenance-fixture");
                probe->clear_after_begin = esp_mcp_mgr_clear_server_bearer_token(s_mgr);
            }
        }
        return ret;
    }
    fake_req_ctx_t *ctx = req_ctx(r);
    if (ctx) {
        ctx->async_begin_calls++;
    }
    if (out) {
        *out = NULL;
    }
    return ESP_FAIL;
}

esp_err_t __wrap_httpd_req_async_handler_complete(httpd_req_t *r)
{
    if (!s_use_fake_httpd) {
        SemaphoreHandle_t allow_complete = s_allow_async_complete;
        if (allow_complete) {
            xSemaphoreGive(s_async_completing);
            xSemaphoreTake(allow_complete, portMAX_DELAY);
        }
        maintenance_probe_t *probe = s_maintenance_probe;
        if (!probe) {
            return __real_httpd_req_async_handler_complete(r);
        }
        probe->request = NULL;
        esp_err_t ret = __real_httpd_req_async_handler_complete(r);
        probe->completes++;
        if (probe->native_complete_done) {
            xSemaphoreGive(probe->native_complete_done);
            xSemaphoreTake(probe->allow_complete_return, portMAX_DELAY);
        }
        /* On the tested IDF, notification can fail after native complete freed the request. */
        if (ret == ESP_OK && probe->fail_notification) {
            puts("Injected completion notification failure after native request release");
            return ESP_FAIL;
        }
        return ret;
    }
    if (r) {
        free(r);
    }
    return ESP_OK;
}

extern BaseType_t __real_xTaskCreatePinnedToCore(TaskFunction_t entry, const char *name, uint32_t stack,
                                                 void *arg, UBaseType_t priority, TaskHandle_t *task,
                                                 BaseType_t core);

BaseType_t __wrap_xTaskCreatePinnedToCore(TaskFunction_t entry, const char *name, uint32_t stack,
                                          void *arg, UBaseType_t priority, TaskHandle_t *task, BaseType_t core)
{
    maintenance_probe_t *probe = s_maintenance_probe;
    if (probe && probe->fail_task && name && strncmp(name, "mcp_sse", sizeof("mcp_sse") - 1) == 0) {
        return errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY;
    }
    return __real_xTaskCreatePinnedToCore(entry, name, stack, arg, priority, task, core);
}

int __wrap_httpd_req_to_sockfd(httpd_req_t *r)
{
    if (!s_use_fake_httpd) {
        return __real_httpd_req_to_sockfd(r);
    }
    fake_req_ctx_t *ctx = req_ctx(r);
    if (!ctx) {
        return -1;
    }
    if (ctx->use_explicit_sockfd) {
        return ctx->sockfd;
    }
    return (ctx->sockfd >= 0) ? ctx->sockfd : -1;
}

esp_err_t __wrap_httpd_sess_trigger_close(httpd_handle_t handle, int sockfd)
{
    if (!s_use_fake_httpd) {
        maintenance_probe_t *probe = s_maintenance_probe;
        if (probe) {
            probe->close_submissions++;
        }
        return __real_httpd_sess_trigger_close(handle, sockfd);
    }
    (void)handle;
    (void)sockfd;
    s_sess_close_calls++;
    return ESP_OK;
}

static reg_handler_t *find_handler(const char *uri, httpd_method_t method)
{
    char path[128] = {0};
    const char *q = strchr(uri, '?');
    size_t path_len = q ? (size_t)(q - uri) : strlen(uri);
    if (path_len >= sizeof(path)) {
        path_len = sizeof(path) - 1;
    }
    memcpy(path, uri, path_len);
    path[path_len] = '\0';

    for (size_t i = 0; i < s_handler_count; ++i) {
        if (strcmp(s_handlers[i].uri, path) == 0 && s_handlers[i].method == method) {
            return &s_handlers[i];
        }
    }
    return NULL;
}

static esp_mcp_value_t test_tool_cb(const esp_mcp_property_list_t *props)
{
    (void)props;
    s_tool_calls++;
    return esp_mcp_value_create_string("tool-ok");
}

static esp_err_t invoke_route_with_sockfd_len(const char *uri,
                                              httpd_method_t method,
                                              const kv_t *hdrs,
                                              size_t nhdrs,
                                              const char *body,
                                              size_t content_len,
                                              esp_err_t send_ret,
                                              esp_err_t hdr_ret,
                                              int sockfd,
                                              fake_req_ctx_t *ctx)
{
    reg_handler_t *h = find_handler(uri, method);
    TEST_ASSERT_NOT_NULL(h);

    memset(ctx, 0, sizeof(*ctx));
    ctx->req_hdrs = hdrs;
    ctx->req_hdr_count = nhdrs;
    ctx->req_body = body;
    ctx->send_ret = send_ret;
    ctx->hdr_ret = hdr_ret;
    ctx->sockfd = sockfd;
    ctx->use_explicit_sockfd = true;
    ctx->resp_content_len = -1;

    httpd_req_t req;
    memset(&req, 0, sizeof(req));
    req.handle = &s_dummy_httpd;
    req.method = method;
    snprintf((char *)req.uri, sizeof(req.uri), "%s", uri);
    req.content_len = content_len;
    req.user_ctx = h->user_ctx;
    req.sess_ctx = ctx;

    return h->handler(&req);
}

static esp_err_t invoke_route_with_sockfd(const char *uri,
                                          httpd_method_t method,
                                          const kv_t *hdrs,
                                          size_t nhdrs,
                                          const char *body,
                                          esp_err_t send_ret,
                                          esp_err_t hdr_ret,
                                          int sockfd,
                                          fake_req_ctx_t *ctx)
{
    return invoke_route_with_sockfd_len(uri, method, hdrs, nhdrs, body,
                                        body ? strlen(body) : 0,
                                        send_ret, hdr_ret, sockfd, ctx);
}

static esp_err_t invoke_route_ex(const char *uri,
                                 httpd_method_t method,
                                 const kv_t *hdrs,
                                 size_t nhdrs,
                                 const char *body,
                                 esp_err_t send_ret,
                                 esp_err_t hdr_ret,
                                 fake_req_ctx_t *ctx)
{
    return invoke_route_with_sockfd(uri, method, hdrs, nhdrs, body, send_ret, hdr_ret, -1, ctx);
}

static esp_err_t invoke_route(const char *uri,
                              httpd_method_t method,
                              const kv_t *hdrs,
                              size_t nhdrs,
                              const char *body,
                              esp_err_t send_ret,
                              fake_req_ctx_t *ctx)
{
    return invoke_route_ex(uri, method, hdrs, nhdrs, body, send_ret, ESP_OK, ctx);
}

static void setup_server(void)
{
    s_use_fake_httpd = true;
    s_handler_count = 0;
    s_fake_time_us = 1000000;
    reset_side_effect_counters();

    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_create(&s_engine));
    esp_mcp_tool_t *tool = esp_mcp_tool_create("ping_tool", "test tool", test_tool_cb);
    TEST_ASSERT_NOT_NULL(tool);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_add_tool(s_engine, tool));

    httpd_config_t http_cfg = HTTPD_DEFAULT_CONFIG();
    esp_mcp_mgr_config_t mgr_cfg = {
        .transport = esp_mcp_transport_http_server,
        .config = &http_cfg,
        .instance = s_engine,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_init(mgr_cfg, &s_mgr));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_start(s_mgr));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_register_endpoint(s_mgr, "mcp", NULL));
}

static void teardown_server(void)
{
    if (s_mgr) {
        TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_stop(s_mgr));
        TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_deinit(s_mgr));
        s_mgr = 0;
    }
    if (s_engine) {
        TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_destroy(s_engine));
        s_engine = NULL;
    }
}

static void create_initialized_session(const char *auth_hdr,
                                       const char *proto_version,
                                       char out_sid[64])
{
    kv_t hdrs[5];
    size_t nhdrs = 0;
    hdrs[nhdrs++] = (kv_t) {
        "Host", "127.0.0.1"
    };
    hdrs[nhdrs++] = (kv_t) {
        "Content-Type", "application/json"
    };
    hdrs[nhdrs++] = (kv_t) {
        "Accept", "application/json"
    };
    if (auth_hdr) {
        hdrs[nhdrs++] = (kv_t) {
            "Authorization", auth_hdr
        };
    }

    char init_body[256];
    snprintf(init_body, sizeof(init_body),
             "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
             "\"params\":{\"protocolVersion\":\"%s\",\"capabilities\":{},"
             "\"clientInfo\":{\"name\":\"host-test\",\"version\":\"1.0\"}}}",
             proto_version);

    static fake_req_ctx_t ctx;
    TEST_ASSERT_EQUAL(ESP_OK, invoke_route("/mcp", HTTP_POST, hdrs, nhdrs, init_body, ESP_OK, &ctx));
    TEST_ASSERT_EQUAL_INT(1, ctx.send_calls);
    TEST_ASSERT_EQUAL_INT(0, ctx.send_err_calls);

    const char *sid = find_resp_hdr(&ctx, "MCP-Session-Id");
    TEST_ASSERT_NOT_NULL(sid);
    TEST_ASSERT_TRUE(sid[0] != '\0');
    snprintf(out_sid, 64, "%s", sid);

    hdrs[nhdrs++] = (kv_t) {
        "MCP-Session-Id", out_sid
    };
    TEST_ASSERT_EQUAL(ESP_OK, invoke_route("/mcp", HTTP_POST, hdrs, nhdrs,
                                           "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}",
                                           ESP_OK, &ctx));
    TEST_ASSERT_EQUAL_INT(1, ctx.send_calls);
    TEST_ASSERT_EQUAL_INT(0, ctx.send_err_calls);
}

#if CONFIG_MCP_HTTP_AUTH_ENABLE
static void assert_no_downstream_side_effects(const fake_req_ctx_t *ctx)
{
    TEST_ASSERT_EQUAL_INT(0, ctx->async_begin_calls);
    TEST_ASSERT_EQUAL_INT(0, ctx->recv_calls);
    TEST_ASSERT_EQUAL_INT(0, s_fill_random_calls);
    TEST_ASSERT_EQUAL_INT(0, s_mgr_req_handle_calls);
    TEST_ASSERT_EQUAL_INT(0, s_mgr_set_ctx_calls);
    TEST_ASSERT_EQUAL_INT(0, s_tool_calls);
    TEST_ASSERT_EQUAL_INT(0, s_mgr_clear_session_calls);
    TEST_ASSERT_EQUAL_INT(0, s_sess_close_calls);
    TEST_ASSERT_NULL(find_resp_hdr(ctx, "MCP-Session-Id"));
    TEST_ASSERT_NULL(find_resp_hdr(ctx, "MCP-Protocol-Version"));
}

static void assert_zero_side_effects(const fake_req_ctx_t *ctx)
{
    TEST_ASSERT_EQUAL_INT(1, ctx->send_calls + ctx->send_err_calls);
    assert_no_downstream_side_effects(ctx);
}

static void assert_rejection_payload(const fake_req_ctx_t *ctx,
                                     const char *expected_status,
                                     const char *expected_body_substr,
                                     const char *expected_www_auth_substr,
                                     bool expect_empty_body,
                                     bool expect_conn_close)
{
    TEST_ASSERT_EQUAL_STRING(expected_status, ctx->first_status);
    TEST_ASSERT_EQUAL_STRING(expected_status, ctx->last_status);
    if (expect_empty_body) {
        TEST_ASSERT_EQUAL_STRING("", ctx->body);
    } else {
        TEST_ASSERT_NOT_NULL(strstr(ctx->body, expected_body_substr));
    }

    const char *conn_hdr = find_resp_hdr(ctx, "Connection");
    if (expect_conn_close) {
        TEST_ASSERT_NOT_NULL(conn_hdr);
        TEST_ASSERT_EQUAL_STRING("close", conn_hdr);
    } else {
        TEST_ASSERT_NULL(conn_hdr);
    }

    const char *www_auth = find_resp_hdr(ctx, "WWW-Authenticate");
    TEST_ASSERT_NOT_NULL(www_auth);
    TEST_ASSERT_NOT_NULL(strstr(www_auth, "Bearer realm=\"mcp\""));
    TEST_ASSERT_NOT_NULL(strstr(www_auth, "scope=\"mcp:full\""));
#if CONFIG_MCP_HTTP_OAUTH_METADATA_ENABLE
    TEST_ASSERT_NOT_NULL(strstr(www_auth, "resource=\"mcp://esp32\""));
#else
    TEST_ASSERT_NULL(strstr(www_auth, ", resource="));
#endif
    TEST_ASSERT_NOT_NULL(strstr(www_auth, "resource_metadata=\"http://127.0.0.1/.well-known/oauth-protected-resource"));
    if (expected_www_auth_substr) {
        TEST_ASSERT_NOT_NULL(strstr(www_auth, expected_www_auth_substr));
    }
}

static void verify_all_routes_reject(const char *valid_sid,
                                     const char *auth_hdr,
                                     const char *expected_status,
                                     const char *expected_body_substr,
                                     const char *expected_www_auth_substr)
{
    const esp_err_t send_modes[2] = {ESP_OK, ESP_ERR_HTTPD_RESP_SEND};
    const char *tool_call_body =
        "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"ping_tool\",\"arguments\":{}}}";
    const char *init_body =
        "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"initialize\","
        "\"params\":{\"protocolVersion\":\"2025-03-26\",\"capabilities\":{},"
        "\"clientInfo\":{\"name\":\"unauth\",\"version\":\"1.0\"}}}";

    for (size_t m = 0; m < 2; ++m) {
        esp_err_t send_ret = send_modes[m];
        /* Requests carrying unread body close the connection (ESP_FAIL) when send succeeds,
         * and preserve the actual send error code when send fails. */
        esp_err_t body_expected_ret = (send_ret == ESP_OK) ? ESP_FAIL : send_ret;
        static fake_req_ctx_t ctx;

        /* 1. HEAD /mcp with valid session and omitted MCP-Protocol-Version (zero body per RFC 9110) */
        long head_mcp_clen = -1;
        long head_sse_clen = -1;
        {
            kv_t hdrs[3];
            size_t n = 0;
            hdrs[n++] = (kv_t) {
                "Host", "127.0.0.1"
            };
            hdrs[n++] = (kv_t) {
                "MCP-Session-Id", valid_sid
            };
            if (auth_hdr) {
                hdrs[n++] = (kv_t) {
                    "Authorization", auth_hdr
                };
            }
            reset_side_effect_counters();
            esp_err_t ret = invoke_route("/mcp", HTTP_HEAD, hdrs, n, NULL, send_ret, &ctx);
            TEST_ASSERT_EQUAL(send_ret, ret);
            assert_zero_side_effects(&ctx);
            assert_rejection_payload(&ctx, expected_status, expected_body_substr, expected_www_auth_substr, true, false);
            head_mcp_clen = ctx.resp_content_len;
        }

        /* 1b. HEAD /mcp_sse also suppresses JSON body and declares matching Content-Length */
        {
            kv_t hdrs[3];
            size_t n = 0;
            hdrs[n++] = (kv_t) {
                "Host", "127.0.0.1"
            };
            hdrs[n++] = (kv_t) {
                "MCP-Session-Id", valid_sid
            };
            if (auth_hdr) {
                hdrs[n++] = (kv_t) {
                    "Authorization", auth_hdr
                };
            }
            reset_side_effect_counters();
            esp_err_t ret = invoke_route("/mcp_sse", HTTP_HEAD, hdrs, n, NULL, send_ret, &ctx);
            TEST_ASSERT_EQUAL(send_ret, ret);
            assert_zero_side_effects(&ctx);
            assert_rejection_payload(&ctx, expected_status, expected_body_substr, expected_www_auth_substr, true, false);
            head_sse_clen = ctx.resp_content_len;
        }

        /* 2. GET /mcp SSE open attempt */
        {
            kv_t hdrs[4];
            size_t n = 0;
            hdrs[n++] = (kv_t) {
                "Host", "127.0.0.1"
            };
            hdrs[n++] = (kv_t) {
                "Accept", "text/event-stream"
            };
            hdrs[n++] = (kv_t) {
                "MCP-Session-Id", valid_sid
            };
            if (auth_hdr) {
                hdrs[n++] = (kv_t) {
                    "Authorization", auth_hdr
                };
            }
            reset_side_effect_counters();
            esp_err_t ret = invoke_route("/mcp", HTTP_GET, hdrs, n, NULL, send_ret, &ctx);
            TEST_ASSERT_EQUAL(send_ret, ret);
            assert_zero_side_effects(&ctx);
            assert_rejection_payload(&ctx, expected_status, expected_body_substr, expected_www_auth_substr, false, false);
            /* RFC 9110 §8.6: HEAD Content-Length must equal the corresponding GET body length */
            TEST_ASSERT_EQUAL_INT((long)strlen(ctx.body), head_mcp_clen);
            TEST_ASSERT_EQUAL_INT((long)strlen(ctx.body), head_sse_clen);
        }

        /* 3. POST /mcp without session and with body (must close connection, not create session or call tool) */
        {
            kv_t hdrs[4];
            size_t n = 0;
            hdrs[n++] = (kv_t) {
                "Host", "127.0.0.1"
            };
            hdrs[n++] = (kv_t) {
                "Content-Type", "application/json"
            };
            hdrs[n++] = (kv_t) {
                "Accept", "application/json"
            };
            if (auth_hdr) {
                hdrs[n++] = (kv_t) {
                    "Authorization", auth_hdr
                };
            }
            reset_side_effect_counters();
            esp_err_t ret = invoke_route("/mcp", HTTP_POST, hdrs, n, tool_call_body, send_ret, &ctx);
            TEST_ASSERT_EQUAL(body_expected_ret, ret);
            assert_zero_side_effects(&ctx);
            assert_rejection_payload(&ctx, expected_status, expected_body_substr, expected_www_auth_substr, false, true);
        }

        /* 3b. Bodyless POST /mcp (content_len == 0 keeps bodyless rejection path unchanged) */
        {
            kv_t hdrs[4];
            size_t n = 0;
            hdrs[n++] = (kv_t) {
                "Host", "127.0.0.1"
            };
            hdrs[n++] = (kv_t) {
                "Content-Type", "application/json"
            };
            hdrs[n++] = (kv_t) {
                "Accept", "application/json"
            };
            if (auth_hdr) {
                hdrs[n++] = (kv_t) {
                    "Authorization", auth_hdr
                };
            }
            reset_side_effect_counters();
            esp_err_t ret = invoke_route("/mcp", HTTP_POST, hdrs, n, NULL, send_ret, &ctx);
            TEST_ASSERT_EQUAL(send_ret, ret);
            assert_zero_side_effects(&ctx);
            assert_rejection_payload(&ctx, expected_status, expected_body_substr, expected_www_auth_substr, false, false);
        }

        /* 4. POST /mcp initialize SSE upgrade path (must close connection, not open stream or create session) */
        {
            kv_t hdrs[4];
            size_t n = 0;
            hdrs[n++] = (kv_t) {
                "Host", "127.0.0.1"
            };
            hdrs[n++] = (kv_t) {
                "Content-Type", "application/json"
            };
            hdrs[n++] = (kv_t) {
                "Accept", "text/event-stream"
            };
            if (auth_hdr) {
                hdrs[n++] = (kv_t) {
                    "Authorization", auth_hdr
                };
            }
            reset_side_effect_counters();
            esp_err_t ret = invoke_route("/mcp", HTTP_POST, hdrs, n, init_body, send_ret, &ctx);
            TEST_ASSERT_EQUAL(body_expected_ret, ret);
            assert_zero_side_effects(&ctx);
            assert_rejection_payload(&ctx, expected_status, expected_body_substr, expected_www_auth_substr, false, true);
        }

        /* 5. POST /mcp with unknown session (auth rejection must precede 404 session error) */
        {
            kv_t hdrs[5];
            size_t n = 0;
            hdrs[n++] = (kv_t) {
                "Host", "127.0.0.1"
            };
            hdrs[n++] = (kv_t) {
                "Content-Type", "application/json"
            };
            hdrs[n++] = (kv_t) {
                "Accept", "application/json"
            };
            hdrs[n++] = (kv_t) {
                "MCP-Session-Id", "nonexistent-session-id"
            };
            if (auth_hdr) {
                hdrs[n++] = (kv_t) {
                    "Authorization", auth_hdr
                };
            }
            reset_side_effect_counters();
            esp_err_t ret = invoke_route("/mcp", HTTP_POST, hdrs, n, tool_call_body, send_ret, &ctx);
            TEST_ASSERT_EQUAL(body_expected_ret, ret);
            assert_zero_side_effects(&ctx);
            assert_rejection_payload(&ctx, expected_status, expected_body_substr, expected_www_auth_substr, false, true);
        }

        /* 6. Legacy SSE POST /mcp_sse without session (auth rejection must precede 400 missing session) */
        {
            kv_t hdrs[3];
            size_t n = 0;
            hdrs[n++] = (kv_t) {
                "Host", "127.0.0.1"
            };
            hdrs[n++] = (kv_t) {
                "Content-Type", "application/json"
            };
            if (auth_hdr) {
                hdrs[n++] = (kv_t) {
                    "Authorization", auth_hdr
                };
            }
            reset_side_effect_counters();
            esp_err_t ret = invoke_route("/mcp_sse", HTTP_POST, hdrs, n, tool_call_body, send_ret, &ctx);
            TEST_ASSERT_EQUAL(body_expected_ret, ret);
            assert_zero_side_effects(&ctx);
            assert_rejection_payload(&ctx, expected_status, expected_body_substr, expected_www_auth_substr, false, true);
        }

        /* 7. Legacy SSE POST /mcp_sse with valid session (must close connection and not execute tool) */
        {
            kv_t hdrs[4];
            size_t n = 0;
            hdrs[n++] = (kv_t) {
                "Host", "127.0.0.1"
            };
            hdrs[n++] = (kv_t) {
                "Content-Type", "application/json"
            };
            hdrs[n++] = (kv_t) {
                "MCP-Session-Id", valid_sid
            };
            if (auth_hdr) {
                hdrs[n++] = (kv_t) {
                    "Authorization", auth_hdr
                };
            }
            reset_side_effect_counters();
            esp_err_t ret = invoke_route("/mcp_sse", HTTP_POST, hdrs, n, tool_call_body, send_ret, &ctx);
            TEST_ASSERT_EQUAL(body_expected_ret, ret);
            assert_zero_side_effects(&ctx);
            assert_rejection_payload(&ctx, expected_status, expected_body_substr, expected_www_auth_substr, false, true);
        }

        /* 8. DELETE /mcp with valid session (must not delete session) */
        {
            kv_t hdrs[3];
            size_t n = 0;
            hdrs[n++] = (kv_t) {
                "Host", "127.0.0.1"
            };
            hdrs[n++] = (kv_t) {
                "MCP-Session-Id", valid_sid
            };
            if (auth_hdr) {
                hdrs[n++] = (kv_t) {
                    "Authorization", auth_hdr
                };
            }
            reset_side_effect_counters();
            esp_err_t ret = invoke_route("/mcp", HTTP_DELETE, hdrs, n, NULL, send_ret, &ctx);
            TEST_ASSERT_EQUAL(send_ret, ret);
            assert_zero_side_effects(&ctx);
            assert_rejection_payload(&ctx, expected_status, expected_body_substr, expected_www_auth_substr, false, false);
        }
    }
}
static void verify_www_authenticate_hdr_failure_short_circuits(const char *valid_sid)
{
    const char *tool_call_body =
        "{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"ping_tool\",\"arguments\":{}}}";
    const struct {
        const char *uri;
        httpd_method_t method;
        const char *body;
    } routes[] = {
        {"/mcp", HTTP_GET, NULL},
        {"/mcp", HTTP_POST, tool_call_body},
        {"/mcp_sse", HTTP_POST, tool_call_body},
        {"/mcp", HTTP_DELETE, NULL},
    };
    static fake_req_ctx_t ctx;

    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); ++i) {
        kv_t hdrs[4];
        size_t n = 0;
        hdrs[n++] = (kv_t) {
            "Host", "127.0.0.1"
        };
        hdrs[n++] = (kv_t) {
            "MCP-Session-Id", valid_sid
        };
        if (routes[i].method == HTTP_GET) {
            hdrs[n++] = (kv_t) {
                "Accept", "text/event-stream"
            };
        } else if (routes[i].method == HTTP_POST) {
            hdrs[n++] = (kv_t) {
                "Content-Type", "application/json"
            };
            hdrs[n++] = (kv_t) {
                "Accept", "application/json"
            };
        }

        reset_side_effect_counters();
        esp_err_t ret = invoke_route_ex(routes[i].uri, routes[i].method, hdrs, n,
                                        routes[i].body, ESP_OK, ESP_FAIL, &ctx);
        TEST_ASSERT_EQUAL(ESP_FAIL, ret);
        TEST_ASSERT_EQUAL_STRING("WWW-Authenticate", ctx.last_hdr_field);
        TEST_ASSERT_EQUAL_INT(0, ctx.send_calls + ctx.send_err_calls);
        assert_no_downstream_side_effects(&ctx);
    }
}
#endif

#if CONFIG_MCP_HTTP_AUTH_ENABLE && !CONFIG_MCP_HTTP_AUTH_JWT_VERIFY_ENABLE
static void test_bearer_rejection_matrix_and_zero_side_effects(void)
{
    setup_server();
    char valid_sid[64] = {0};
    create_initialized_session("Bearer test-valid-token", "2024-11-05", valid_sid);

    /* Missing credentials -> 401 Unauthorized */
    verify_all_routes_reject(valid_sid, NULL, "401 Unauthorized", "\"authScheme\":\"Bearer\"", NULL);

    /* WWW-Authenticate header set failure -> returns ESP_FAIL and short-circuits with zero side effects */
    verify_www_authenticate_hdr_failure_short_circuits(valid_sid);

    /* Wrong token -> 403 Forbidden + invalid_token */
    verify_all_routes_reject(valid_sid, "Bearer wrong-token", "403 Forbidden",
                             "\"reason\":\"invalid_token\"", "error=\"invalid_token\"");

    /* Non-Bearer scheme -> 403 Forbidden + invalid_token */
    verify_all_routes_reject(valid_sid, "Basic dXNlcjpwYXNz", "403 Forbidden",
                             "\"reason\":\"invalid_token\"", "error=\"invalid_token\"");

#if CONFIG_MCP_HTTP_AUTH_SCOPE_ENABLE
    /* Low-scope token -> 403 Forbidden + scope_insufficient */
    verify_all_routes_reject(valid_sid, "Bearer test-low-scope-token", "403 Forbidden",
                             "\"reason\":\"scope_insufficient\"", "error=\"insufficient_scope\"");
#else
#if defined(CONFIG_MCP_HTTP_AUTH_SCOPE_ENABLE) || defined(CONFIG_MCP_HTTP_AUTH_JWT_VERIFY_ENABLE)
#error "Pure bearer profile must compile out both scope and JWT verification branches"
#endif
    /* Without scope check enabled, low-scope token falls through to invalid_token (not scope_insufficient) */
    verify_all_routes_reject(valid_sid, "Bearer test-low-scope-token", "403 Forbidden",
                             "\"reason\":\"invalid_token\"", "error=\"invalid_token\"");
#endif

    /* Valid session must still be alive after all rejected DELETE/POST/GET/HEAD attempts */
    const kv_t ping_hdrs[] = {
        {"Host", "127.0.0.1"},
        {"Content-Type", "application/json"},
        {"Accept", "application/json"},
        {"Authorization", "Bearer test-valid-token"},
        {"MCP-Session-Id", valid_sid},
    };
    static fake_req_ctx_t ctx;
    reset_side_effect_counters();
    TEST_ASSERT_EQUAL(ESP_OK, invoke_route("/mcp", HTTP_POST, ping_hdrs, 5,
                                           "{\"jsonrpc\":\"2.0\",\"id\":99,\"method\":\"ping\",\"params\":{}}",
                                           ESP_OK, &ctx));
    TEST_ASSERT_EQUAL_INT(1, ctx.send_calls);
    TEST_ASSERT_EQUAL_INT(0, ctx.send_err_calls);
    TEST_ASSERT_EQUAL_INT(1, s_mgr_req_handle_calls);
    TEST_ASSERT_EQUAL_STRING("2024-11-05", find_resp_hdr(&ctx, "MCP-Protocol-Version"));

    teardown_server();
}

static void test_rejected_requests_do_not_renew_session_ttl(void)
{
    setup_server();
    s_fake_time_us = 1000000LL; /* t = 1000 ms */

    char sid[64] = {0};
    create_initialized_session("Bearer test-valid-token", "2025-03-26", sid);

    /* Advance to t = 4000 ms (3000 ms elapsed < 5000 ms TTL) */
    s_fake_time_us = 4000000LL;
    verify_all_routes_reject(sid, "Bearer wrong-token", "403 Forbidden",
                             "\"reason\":\"invalid_token\"", "error=\"invalid_token\"");

    /* Advance to t = 7000 ms (6000 ms since create > 5000 ms TTL,
     * but only 3000 ms since rejected requests -> would still be alive if renewed!) */
    s_fake_time_us = 7000000LL;
    const kv_t auth_ping_hdrs[] = {
        {"Host", "127.0.0.1"},
        {"Content-Type", "application/json"},
        {"Accept", "application/json"},
        {"Authorization", "Bearer test-valid-token"},
        {"MCP-Session-Id", sid},
    };
    static fake_req_ctx_t ctx;
    reset_side_effect_counters();
    esp_err_t ret = invoke_route("/mcp", HTTP_POST, auth_ping_hdrs, 5,
                                 "{\"jsonrpc\":\"2.0\",\"id\":100,\"method\":\"ping\",\"params\":{}}",
                                 ESP_OK, &ctx);
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, ret);
    TEST_ASSERT_EQUAL_INT(1, ctx.send_err_calls);
    TEST_ASSERT_EQUAL(HTTPD_404_NOT_FOUND, ctx.last_err_code);
    TEST_ASSERT_EQUAL_INT(0, s_mgr_req_handle_calls);

    /* Positive control: an authorized request at t+3000 ms DOES renew TTL past t+6000 ms */
    char sid2[64] = {0};
    create_initialized_session("Bearer test-valid-token", "2025-03-26", sid2);
    s_fake_time_us = 10000000LL; /* +3000 ms */
    const kv_t auth_ping2_hdrs[] = {
        {"Host", "127.0.0.1"},
        {"Content-Type", "application/json"},
        {"Accept", "application/json"},
        {"Authorization", "Bearer test-valid-token"},
        {"MCP-Session-Id", sid2},
    };
    TEST_ASSERT_EQUAL(ESP_OK, invoke_route("/mcp", HTTP_POST, auth_ping2_hdrs, 5,
                                           "{\"jsonrpc\":\"2.0\",\"id\":101,\"method\":\"ping\",\"params\":{}}",
                                           ESP_OK, &ctx));
    TEST_ASSERT_EQUAL_INT(1, ctx.send_calls);
    TEST_ASSERT_EQUAL_INT(0, ctx.send_err_calls);

    s_fake_time_us = 13000000LL; /* +6000 ms from create, +3000 ms from renewal */
    TEST_ASSERT_EQUAL(ESP_OK, invoke_route("/mcp", HTTP_POST, auth_ping2_hdrs, 5,
                                           "{\"jsonrpc\":\"2.0\",\"id\":102,\"method\":\"ping\",\"params\":{}}",
                                           ESP_OK, &ctx));
    TEST_ASSERT_EQUAL_INT(1, ctx.send_calls);
    TEST_ASSERT_EQUAL_INT(0, ctx.send_err_calls);

    teardown_server();
}

static void test_valid_requests_and_public_routes_work(void)
{
    setup_server();
    char valid_sid[64] = {0};
    create_initialized_session("Bearer test-valid-token", "2024-11-05", valid_sid);

    static fake_req_ctx_t ctx;
#if CONFIG_MCP_HTTP_OAUTH_METADATA_ENABLE
    const kv_t host_only[] = {{"Host", "127.0.0.1"}};
    /* Public OAuth discovery routes require no auth */
    TEST_ASSERT_EQUAL(ESP_OK, invoke_route("/.well-known/oauth-protected-resource", HTTP_GET,
                                           host_only, 1, NULL, ESP_OK, &ctx));
    TEST_ASSERT_EQUAL_INT(1, ctx.send_calls);
    TEST_ASSERT_NOT_NULL(strstr(ctx.body, "\"resource\":\"mcp://esp32\""));
    TEST_ASSERT_EQUAL(ESP_OK, invoke_route("/.well-known/oauth-authorization-server", HTTP_GET,
                                           host_only, 1, NULL, ESP_OK, &ctx));
    TEST_ASSERT_EQUAL_INT(1, ctx.send_calls);
    TEST_ASSERT_NOT_NULL(strstr(ctx.body, "\"jwks_uri\""));
#else
    TEST_ASSERT_NULL(find_handler("/.well-known/oauth-protected-resource", HTTP_GET));
    TEST_ASSERT_NULL(find_handler("/.well-known/oauth-authorization-server", HTTP_GET));
#endif

#if CONFIG_MCP_HTTP_CORS_ENABLE
    /* Public CORS OPTIONS preflight requires no auth */
    const kv_t cors_hdrs[] = {
        {"Host", "127.0.0.1"},
        {"Origin", "http://127.0.0.1"},
    };
    TEST_ASSERT_EQUAL(ESP_OK, invoke_route("/mcp", HTTP_OPTIONS, cors_hdrs, 2, NULL, ESP_OK, &ctx));
    TEST_ASSERT_EQUAL_INT(1, ctx.send_calls);
    TEST_ASSERT_EQUAL_STRING("204 No Content", ctx.last_status);
    TEST_ASSERT_NOT_NULL(find_resp_hdr(&ctx, "Access-Control-Allow-Methods"));
#else
    TEST_ASSERT_NULL(find_handler("/mcp", HTTP_OPTIONS));
#endif

    /* Valid HEAD reaches handler and reuses negotiated session protocol version */
    const kv_t head_hdrs[] = {
        {"Host", "127.0.0.1"},
        {"Authorization", "Bearer test-valid-token"},
        {"MCP-Session-Id", valid_sid},
    };
    TEST_ASSERT_EQUAL(ESP_OK, invoke_route("/mcp", HTTP_HEAD, head_hdrs, 3, NULL, ESP_OK, &ctx));
    TEST_ASSERT_EQUAL_INT(1, ctx.send_calls);
    TEST_ASSERT_EQUAL_STRING("204 No Content", ctx.last_status);
    TEST_ASSERT_EQUAL_STRING("2024-11-05", find_resp_hdr(&ctx, "MCP-Protocol-Version"));
    TEST_ASSERT_NOT_NULL(find_resp_hdr(&ctx, "Allow"));

    /* Valid POST tools/call executes tool with authenticated context */
    const kv_t post_hdrs[] = {
        {"Host", "127.0.0.1"},
        {"Content-Type", "application/json"},
        {"Accept", "application/json"},
        {"Authorization", "Bearer test-valid-token"},
        {"MCP-Session-Id", valid_sid},
    };
    const char *call_body =
        "{\"jsonrpc\":\"2.0\",\"id\":20,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"ping_tool\",\"arguments\":{}}}";
    reset_side_effect_counters();
    TEST_ASSERT_EQUAL(ESP_OK, invoke_route("/mcp", HTTP_POST, post_hdrs, 5, call_body, ESP_OK, &ctx));
    TEST_ASSERT_EQUAL_INT(1, ctx.send_calls);
    TEST_ASSERT_EQUAL_INT(1, s_mgr_req_handle_calls);
    TEST_ASSERT_EQUAL_INT(1, s_tool_calls);
    TEST_ASSERT_TRUE(s_last_ctx_authenticated);
    TEST_ASSERT_EQUAL_STRING("bearer", s_last_ctx_subject);
    TEST_ASSERT_NOT_NULL(strstr(ctx.body, "tool-ok"));

    /* Valid GET SSE reaches httpd_req_async_handler_begin */
    const kv_t get_hdrs[] = {
        {"Host", "127.0.0.1"},
        {"Accept", "text/event-stream"},
        {"Authorization", "Bearer test-valid-token"},
        {"MCP-Session-Id", valid_sid},
    };
    reset_side_effect_counters();
    (void)invoke_route("/mcp", HTTP_GET, get_hdrs, 4, NULL, ESP_OK, &ctx);
    TEST_ASSERT_EQUAL_INT(1, ctx.async_begin_calls);

    /* Valid legacy SSE POST reaches engine and executes tool */
    const kv_t sse_post_hdrs[] = {
        {"Host", "127.0.0.1"},
        {"Content-Type", "application/json"},
        {"Authorization", "Bearer test-valid-token"},
        {"MCP-Session-Id", valid_sid},
    };
    reset_side_effect_counters();
    TEST_ASSERT_EQUAL(ESP_OK, invoke_route("/mcp_sse", HTTP_POST, sse_post_hdrs, 4,
                                           "{\"jsonrpc\":\"2.0\",\"id\":21,\"method\":\"tools/call\","
                                           "\"params\":{\"name\":\"ping_tool\",\"arguments\":{}}}",
                                           ESP_OK, &ctx));
    TEST_ASSERT_EQUAL_INT(1, s_mgr_req_handle_calls);
    TEST_ASSERT_EQUAL_INT(1, s_tool_calls);

    /* Valid DELETE removes session and clears engine session state */
    const kv_t del_hdrs[] = {
        {"Host", "127.0.0.1"},
        {"Authorization", "Bearer test-valid-token"},
        {"MCP-Session-Id", valid_sid},
    };
    reset_side_effect_counters();
    TEST_ASSERT_EQUAL(ESP_OK, invoke_route("/mcp", HTTP_DELETE, del_hdrs, 3, NULL, ESP_OK, &ctx));
    TEST_ASSERT_EQUAL_INT(1, ctx.send_calls);
    TEST_ASSERT_EQUAL_STRING(HTTPD_200, ctx.last_status);
    TEST_ASSERT_EQUAL_INT(1, s_mgr_clear_session_calls);

    /* Subsequent authorized POST with deleted session returns 404 */
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, invoke_route("/mcp", HTTP_POST, post_hdrs, 5, call_body, ESP_OK, &ctx));
    TEST_ASSERT_EQUAL_INT(1, ctx.send_err_calls);
    TEST_ASSERT_EQUAL(HTTPD_404_NOT_FOUND, ctx.last_err_code);

    teardown_server();
}

static uint16_t pick_free_loopback_port(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return 0;
    }

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    socklen_t len = sizeof(addr);
    uint16_t port = 0;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
            getsockname(fd, (struct sockaddr *)&addr, &len) == 0) {
        port = ntohs(addr.sin_port);
    }
    close(fd);
    return port;
}

typedef struct {
    const char *operation;
    int error;
    size_t sent;
} tcp_io_result_t;

typedef enum {
    CLIENT_FAULT_NONE,
    CLIENT_FAULT_CONNECT,
    CLIENT_FAULT_SEND,
} client_fault_t;

typedef struct {
    int64_t deadline;
    atomic_bool done;
    atomic_bool cancelled;
    client_fault_t fault;
    tcp_io_result_t result;
    int connection;
    const char *stage;
    int open_fds;
} client_io_t;

static int tcp_io_error(int64_t deadline, const atomic_bool *cancelled)
{
    if (cancelled && atomic_load(cancelled)) {
        return ECANCELED;
    }
    return test_wall_clock_us() >= deadline ? ETIMEDOUT : 0;
}

static int tcp_wait_ready(int fd, short events, int64_t deadline, const atomic_bool *cancelled)
{
    struct pollfd pfd = { .fd = fd, .events = events };
    for (;;) {
        int err = tcp_io_error(deadline, cancelled);
        if (err != 0) {
            return err;
        }
        int64_t left_ms = (deadline - test_wall_clock_us() + 999) / 1000;
        if (left_ms <= 0) {
            return ETIMEDOUT;
        }
        int rc = poll(&pfd, 1, left_ms > 20 ? 20 : (int)left_ms);
        if (rc > 0) {
            return 0;
        }
        if (rc < 0 && errno != EINTR) {
            return errno;
        }
    }
}

static tcp_io_result_t try_connect_loopback(uint16_t port, int *out_fd, int64_t deadline,
                                            const atomic_bool *cancelled, bool fail_connect)
{
    *out_fd = -1;
    tcp_io_result_t result = { .operation = "socket", .error = tcp_io_error(deadline, cancelled) };
    if (result.error != 0) {
        return result;
    }
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        result.error = errno;
        return result;
    }

    const struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    result.operation = "connect";
    const int rc = fail_connect ? -1 : connect(fd, (const struct sockaddr *)&addr, sizeof(addr));
    if (rc < 0) {
        result.error = fail_connect ? ECONNREFUSED : errno;
        if (result.error == EINPROGRESS || result.error == EALREADY || result.error == EINTR) {
            result.error = tcp_wait_ready(fd, POLLOUT, deadline, cancelled);
            if (result.error == 0) {
                socklen_t len = sizeof(result.error);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &result.error, &len) < 0) {
                    result.error = errno;
                }
            }
        }
    }
    if (result.error == 0 && fcntl(fd, F_SETFL, 0) < 0) {
        result.operation = "fcntl";
        result.error = errno;
    }
    if (result.error != 0) {
        close(fd);
    } else {
        *out_fd = fd;
    }
    return result;
}

static tcp_io_result_t try_tcp_send_all(int fd, const char *data, size_t len, int64_t deadline,
                                        const atomic_bool *cancelled, bool fail_after_partial_write)
{
    tcp_io_result_t result = { .operation = "send" };
    while (result.sent < len) {
        result.error = tcp_io_error(deadline, cancelled);
        if (result.error != 0) {
            break;
        }
        size_t remaining = len - result.sent;
        if (fail_after_partial_write) {
            if (result.sent != 0) {
                result.error = EPIPE;
                break;
            }
            remaining = remaining > 8 ? 8 : remaining;
        }

        ssize_t n = send(fd, data + result.sent, remaining, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n > 0) {
            result.sent += (size_t)n;
            continue;
        }
        const int error = n == 0 ? EIO : errno;
        if (error == EINTR) {
            continue;
        }
        result.error = (error == EAGAIN || error == EWOULDBLOCK)
                       ? tcp_wait_ready(fd, POLLOUT, deadline, cancelled) : error;
        if (result.error != 0) {
            break;
        }
    }
    return result;
}

static void assert_tcp_io(tcp_io_result_t result)
{
    char msg[160];
    snprintf(msg, sizeof(msg), "%s failed: errno=%d (%s), sent=%zu",
             result.operation, result.error, strerror(result.error), result.sent);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, result.error, msg);
}

static int connect_loopback(uint16_t port)
{
    int fd;
    assert_tcp_io(try_connect_loopback(port, &fd, test_wall_clock_us() + 2000000LL, NULL, false));
    return fd;
}

static void tcp_send_all(int fd, const char *data, size_t len)
{
    assert_tcp_io(try_tcp_send_all(fd, data, len, test_wall_clock_us() + 2000000LL, NULL, false));
}

static bool client_connect(client_io_t *io, uint16_t port, int connection, int *fd)
{
    io->stage = "open";
    io->connection = connection;
    io->result = try_connect_loopback(port, fd, io->deadline, &io->cancelled,
                                      io->fault == CLIENT_FAULT_CONNECT && connection == 2);
    if (io->result.error == 0) {
        io->open_fds++;
        return true;
    }
    return false;
}

static bool client_send(client_io_t *io, int fd, int connection, const char *stage,
                        const char *data, size_t len)
{
    io->stage = stage;
    io->connection = connection;
    io->result = try_tcp_send_all(fd, data, len, io->deadline, &io->cancelled,
                                  io->fault == CLIENT_FAULT_SEND && connection == 1);
    return io->result.error == 0;
}

static void client_finish(client_io_t *io, int fds[], size_t count)
{
    for (size_t i = 0; i < count; i++) {
        if (fds[i] >= 0 && close(fds[i]) == 0) {
            io->open_fds--;
        }
    }
    int completion_error = tcp_io_error(io->deadline, &io->cancelled);
    if (io->result.error == 0 && completion_error != 0) {
        io->result = (tcp_io_result_t) {
            .operation = "wait", .error = completion_error
        };
        io->stage = "completion";
    }
    atomic_store(&io->done, true);
}

static int run_client(client_io_t *io, void *(*entry)(void *), void *ctx)
{
    io->deadline = test_wall_clock_us() + 10000000LL;
    pthread_t thread;
    int ret = pthread_create(&thread, NULL, entry, ctx);
    if (ret != 0) {
        return ret;
    }
    while (!atomic_load(&io->done)) {
        if (test_wall_clock_us() >= io->deadline) {
            atomic_store(&io->cancelled, true);
        }
        vTaskDelay(1);
    }
    return pthread_join(thread, NULL);
}

static client_fault_t requested_client_fault(const char *connect_case, const char *send_case)
{
    const char *fault = getenv("MCP_HOST_TEST_CLIENT_IO_FAULT");
    if (fault && strcmp(fault, connect_case) == 0) {
        return CLIENT_FAULT_CONNECT;
    }
    if (fault && strcmp(fault, send_case) == 0) {
        return CLIENT_FAULT_SEND;
    }
    return CLIENT_FAULT_NONE;
}

static void assert_client_io(const client_io_t *io, int thread_ret)
{
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, thread_ret, "client pthread create or join failed");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, io->open_fds, "client leaked sockets");
    if (io->result.error != 0) {
        char msg[192];
        snprintf(msg, sizeof(msg), "client %s (%s, connection %d): errno=%d (%s), sent=%zu",
                 io->result.operation, io->stage, io->connection, io->result.error,
                 strerror(io->result.error), io->result.sent);
        TEST_FAIL_MESSAGE(msg);
    }
    TEST_ASSERT_FALSE_MESSAGE(atomic_load(&io->cancelled), "client thread timed out");
}

static bool parse_content_length_hdr(const char *raw_hdrs, long *out_len)
{
    const char *p = strstr(raw_hdrs, "Content-Length:");
    if (!p) {
        return false;
    }
    p += strlen("Content-Length:");
    while (*p == ' ') {
        p++;
    }
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (!end || end == p) {
        return false;
    }
    *out_len = v;
    return true;
}

static ssize_t tcp_read_headers_exact(int fd, char *buf, size_t cap, int timeout_ms)
{
    int64_t deadline = test_wall_clock_us() + (int64_t)timeout_ms * 1000LL;
    int tick_ms = (portTICK_PERIOD_MS > 0) ? (int)portTICK_PERIOD_MS : 10;
    int max_iters = (timeout_ms / tick_ms) + 20;
    int iters = 0;
    size_t total = 0;
    while (total + 1 < cap && iters < max_iters) {
        char c = 0;
        ssize_t n = recv(fd, &c, 1, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            iters++;
            if (test_wall_clock_us() >= deadline || iters >= max_iters) {
                break;
            }
            vTaskDelay(1);
            continue;
        }
        if (n <= 0) {
            break;
        }
        buf[total++] = c;
        buf[total] = '\0';
        if (total >= 4 && memcmp(buf + total - 4, "\r\n\r\n", 4) == 0) {
            return (ssize_t)total;
        }
    }
    return (ssize_t)total;
}

static ssize_t tcp_read_until_close(int fd,
                                    char *buf,
                                    size_t cap,
                                    int timeout_ms,
                                    bool *out_closed,
                                    bool *out_reset)
{
    if (out_closed) {
        *out_closed = false;
    }
    if (out_reset) {
        *out_reset = false;
    }
    int64_t deadline = test_wall_clock_us() + (int64_t)timeout_ms * 1000LL;
    int tick_ms = (portTICK_PERIOD_MS > 0) ? (int)portTICK_PERIOD_MS : 10;
    int max_iters = (timeout_ms / tick_ms) + 20;
    int iters = 0;
    size_t total = 0;
    while (total + 1 < cap && iters < max_iters) {
        ssize_t n = recv(fd, buf + total, cap - 1 - total, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            iters++;
            if (test_wall_clock_us() >= deadline || iters >= max_iters) {
                return (ssize_t)total;
            }
            vTaskDelay(1);
            continue;
        }
        if (n == 0) {
            if (out_closed) {
                *out_closed = true;
            }
            return (ssize_t)total;
        }
        if (n < 0 && errno == ECONNRESET) {
            if (out_closed) {
                *out_closed = true;
            }
            if (out_reset) {
                *out_reset = true;
            }
            return (ssize_t)total;
        }
        if (n < 0) {
            return (ssize_t)total;
        }
        total += (size_t)n;
        buf[total] = '\0';
    }
    return (ssize_t)total;
}

static void create_loopback_tcp_pair(int *out_server_fd, int *out_client_fd)
{
    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    TEST_ASSERT_TRUE(listen_fd >= 0);

    int one = 1;
    (void)setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    TEST_ASSERT_EQUAL_INT(0, bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)));
    TEST_ASSERT_EQUAL_INT(0, listen(listen_fd, 1));

    socklen_t addr_len = sizeof(addr);
    TEST_ASSERT_EQUAL_INT(0, getsockname(listen_fd, (struct sockaddr *)&addr, &addr_len));

    int client_fd = connect_loopback(ntohs(addr.sin_port));
    int server_fd = accept(listen_fd, NULL, NULL);
    close(listen_fd);
    TEST_ASSERT_TRUE(server_fd >= 0);

    *out_server_fd = server_fd;
    *out_client_fd = client_fd;
}

static const char *s_negative_self_test_mode;

static void test_negative_self_check(void)
{
    const char *mode = s_negative_self_test_mode;
    TEST_ASSERT_NOT_NULL(mode);

    if (strcmp(mode, "sigpipe") == 0) {
        int server_fd = -1;
        int client_fd = -1;
        create_loopback_tcp_pair(&server_fd, &client_fd);
        close(server_fd);
        /* Trigger EPIPE on loopback without killing the process with SIGPIPE */
        static char chunk[1024];
        memset(chunk, 'x', sizeof(chunk));
        for (int i = 0; i < 16; ++i) {
            tcp_send_all(client_fd, chunk, sizeof(chunk));
            vTaskDelay(1);
        }
        close(client_fd);
        TEST_FAIL_MESSAGE("expected tcp_send_all to fail diagnosably on closed peer");
    } else {
        TEST_FAIL_MESSAGE("unknown MCP_HOST_TEST_NEGATIVE mode");
    }
}

static void require_real_httpd_released(void)
{
    if (s_real_httpd_handle || s_mgr || s_engine) {
        fprintf(stderr, "HTTPD teardown failed: live handles remain (httpd=%d, manager=%d, engine=%d)\n",
                !!s_real_httpd_handle, !!s_mgr, !!s_engine);
        exit(EXIT_FAILURE);
    }
}

/* Defer Unity until the caller has released any fixture-specific resources. */
static esp_err_t try_stop_real_httpd_server(void)
{
    esp_err_t first_error = ESP_OK;
    if (s_real_httpd_handle) {
        first_error = esp_mcp_mgr_stop(s_mgr);
        if (first_error != ESP_OK && esp_mcp_mgr_stop(s_mgr) != ESP_OK) {
            return first_error;
        }
    }
    if (s_mgr && !s_real_httpd_handle) {
        esp_err_t ret = esp_mcp_mgr_deinit(s_mgr);
        if (ret != ESP_OK) {
            return ret;
        }
        s_mgr = 0;
    }
    if (s_engine && !s_mgr) {
        esp_err_t ret = esp_mcp_destroy(s_engine);
        if (ret != ESP_OK) {
            return ret;
        }
        s_engine = NULL;
    }
    s_use_fake_httpd = true;
    return first_error;
}

static void stop_real_httpd_server(void)
{
    esp_err_t ret = try_stop_real_httpd_server();
    require_real_httpd_released();
    TEST_ASSERT_EQUAL(ESP_OK, ret);
}

static esp_err_t init_real_httpd_server(httpd_config_t *cfg)
{
    require_real_httpd_released();
    esp_err_t ret = esp_event_loop_create_default();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        return ret;
    }
    s_use_fake_httpd = false;
    reset_side_effect_counters();

    cfg->server_port = pick_free_loopback_port();
    cfg->ctrl_port = pick_free_loopback_port();
    if (cfg->server_port == 0 || cfg->ctrl_port == 0) {
        return ESP_FAIL;
    }
    cfg->recv_wait_timeout = 3;
    cfg->send_wait_timeout = 3;
    cfg->max_open_sockets = 6;
    cfg->max_uri_handlers = 20;

    ret = esp_mcp_create(&s_engine);
    if (ret != ESP_OK) {
        return ret;
    }
    esp_mcp_tool_t *tool = esp_mcp_tool_create("ping_tool", "test tool", test_tool_cb);
    if (!tool) {
        return ESP_ERR_NO_MEM;
    }
    ret = esp_mcp_add_tool(s_engine, tool);
    if (ret != ESP_OK) {
        esp_mcp_tool_destroy(tool);
        return ret;
    }

    esp_mcp_mgr_config_t mgr_cfg = {
        .transport = esp_mcp_transport_http_server,
        .config = cfg,
        .instance = s_engine,
    };
    return esp_mcp_mgr_init(mgr_cfg, &s_mgr);
}

static esp_err_t try_start_real_httpd_server(httpd_config_t *cfg)
{
    esp_err_t ret = init_real_httpd_server(cfg);
    if (ret == ESP_OK) {
        ret = esp_mcp_mgr_start(s_mgr);
    }
    if (ret == ESP_OK) {
        ret = esp_mcp_mgr_register_endpoint(s_mgr, "mcp", NULL);
    }
    return ret;
}

static uint16_t start_real_httpd_server_ex(httpd_open_func_t open_fn, httpd_close_func_t close_fn)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.open_fn = open_fn;
    cfg.close_fn = close_fn;
    esp_err_t ret = try_start_real_httpd_server(&cfg);
    if (ret != ESP_OK) {
        stop_real_httpd_server();
        TEST_ASSERT_EQUAL(ESP_OK, ret);
    }
    return cfg.server_port;
}

static uint16_t start_real_httpd_server(void)
{
    return start_real_httpd_server_ex(NULL, NULL);
}

typedef struct {
    uint16_t port;
    bool partial_body;
    bool keep_client_open;
    bool send_late_tail;
    client_io_t io;
    int64_t fd2_after_fd1_ms;
    bool fd1_had_401;
    bool fd1_had_json;
    bool fd1_closed;
    bool fd1_reset;
    bool fd2_had_204;
    bool fd2_followup_ok;
    bool late_tail_sent_ok;
} real_httpd_concurrent_ctx_t;

static ssize_t poll_read_headers_exact(const client_io_t *io, int fd, char *buf, size_t cap, int timeout_ms)
{
    int64_t dl = test_wall_clock_us() + (int64_t)timeout_ms * 1000LL;
    if (dl > io->deadline) {
        dl = io->deadline;
    }
    size_t tot = 0;
    while (tot + 1 < cap) {
        if (tcp_wait_ready(fd, POLLIN, dl, &io->cancelled) != 0) {
            break;
        }
        int qa = 1;
        (void)setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &qa, sizeof(qa));
        char ch;
        ssize_t r = recv(fd, &ch, 1, MSG_DONTWAIT);
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            continue;
        }
        if (r <= 0) {
            break;
        }
        buf[tot++] = ch;
        buf[tot] = '\0';
        if (tot >= 4 && memcmp(buf + tot - 4, "\r\n\r\n", 4) == 0) {
            return (ssize_t)tot;
        }
    }
    return (ssize_t)tot;
}

static ssize_t poll_read_until_eof(const client_io_t *io, int fd, char *buf, size_t cap, int timeout_ms, bool *closed, bool *reset)
{
    *closed = false;
    *reset = false;
    int64_t dl = test_wall_clock_us() + (int64_t)timeout_ms * 1000LL;
    if (dl > io->deadline) {
        dl = io->deadline;
    }
    size_t tot = 0;
    while (tot + 1 < cap) {
        if (tcp_wait_ready(fd, POLLIN, dl, &io->cancelled) != 0) {
            break;
        }
        ssize_t r = recv(fd, buf + tot, cap - 1 - tot, MSG_DONTWAIT);
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            continue;
        }
        if (r == 0) {
            *closed = true;
            return (ssize_t)tot;
        }
        if (r < 0 && errno == ECONNRESET) {
            *closed = true;
            *reset = true;
            return (ssize_t)tot;
        }
        if (r < 0) {
            break;
        }
        tot += (size_t)r;
        buf[tot] = '\0';
    }
    return (ssize_t)tot;
}

static void *real_httpd_concurrent_client_thread(void *arg)
{
    real_httpd_concurrent_ctx_t *c = (real_httpd_concurrent_ctx_t *)arg;
    int fds[] = { -1, -1 };
    if (!client_connect(&c->io, c->port, 1, &fds[0]) ||
            !client_connect(&c->io, c->port, 2, &fds[1])) {
        goto cleanup;
    }
    int fd1 = fds[0];
    int fd2 = fds[1];
    int one = 1;
    (void)setsockopt(fd1, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    (void)setsockopt(fd2, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    /* Warm up both connections so both are accepted in httpd's session table before testing. */
    char warmup[256];
    int wlen = snprintf(warmup, sizeof(warmup),
                        "HEAD /mcp HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nAuthorization: Bearer test-valid-token\r\n\r\n",
                        c->port);
    char whdr[512] = {0};
    if (!client_send(&c->io, fd1, 1, "warmup", warmup, (size_t)wlen)) {
        goto cleanup;
    }
    (void)poll_read_headers_exact(&c->io, fd1, whdr, sizeof(whdr), 500);
    memset(whdr, 0, sizeof(whdr));
    if (!client_send(&c->io, fd2, 2, "warmup", warmup, (size_t)wlen)) {
        goto cleanup;
    }
    (void)poll_read_headers_exact(&c->io, fd2, whdr, sizeof(whdr), 500);

    const char *body =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
        "\"params\":{\"protocolVersion\":\"2025-03-26\",\"capabilities\":{},"
        "\"clientInfo\":{\"name\":\"concurrent\",\"version\":\"1\"}}}";
    size_t body_len = strlen(body);
    size_t declared_len = c->partial_body ? (body_len + 64) : body_len;
    char req1[512];
    int r1len = snprintf(req1, sizeof(req1),
                         "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                         "Content-Type: application/json\r\nAccept: application/json\r\n"
                         "Content-Length: %zu\r\n\r\n%s",
                         c->port, declared_len, body);
    char req2[256];
    int r2len = snprintf(req2, sizeof(req2),
                         "HEAD /mcp HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nAuthorization: Bearer test-valid-token\r\n\r\n",
                         c->port);

    /* Send rejected POST on fd1 (keeping fd1 write side open) and authorized HEAD on fd2
     * together so both sockets are ready in the same httpd select() pass. */
    if (!client_send(&c->io, fd1, 1, "request", req1, (size_t)r1len)) {
        goto cleanup;
    }
    if (!client_send(&c->io, fd2, 2, "request", req2, (size_t)r2len)) {
        goto cleanup;
    }

    char hdr1[1024] = {0};
    char hdr2[1024] = {0};
    size_t h1 = 0, h2 = 0;
    bool h1_done = false, h2_done = false;
    int64_t t_fd1_401 = 0;
    int64_t t_fd2_204 = 0;
    int64_t dl = test_wall_clock_us() + 1000000LL;
    while ((!h1_done || !h2_done) && tcp_io_error(dl, &c->io.cancelled) == 0) {
        struct pollfd pfds[2] = {
            { .fd = h1_done ? -1 : fd1, .events = POLLIN },
            { .fd = h2_done ? -1 : fd2, .events = POLLIN },
        };
        int pr = poll(pfds, 2, 20);
        if (pr <= 0) {
            continue;
        }
        if (!h1_done && (pfds[0].revents & POLLIN)) {
            int qa = 1;
            (void)setsockopt(fd1, IPPROTO_TCP, TCP_QUICKACK, &qa, sizeof(qa));
            char ch;
            while (h1 + 1 < sizeof(hdr1) && recv(fd1, &ch, 1, MSG_DONTWAIT) == 1) {
                hdr1[h1++] = ch;
                hdr1[h1] = '\0';
                if (h1 >= 4 && memcmp(hdr1 + h1 - 4, "\r\n\r\n", 4) == 0) {
                    h1_done = true;
                    t_fd1_401 = test_wall_clock_us();
                    break;
                }
            }
        }
        if (!h2_done && (pfds[1].revents & POLLIN)) {
            int qa = 1;
            (void)setsockopt(fd2, IPPROTO_TCP, TCP_QUICKACK, &qa, sizeof(qa));
            char ch;
            while (h2 + 1 < sizeof(hdr2) && recv(fd2, &ch, 1, MSG_DONTWAIT) == 1) {
                hdr2[h2++] = ch;
                hdr2[h2] = '\0';
                if (h2 >= 4 && memcmp(hdr2 + h2 - 4, "\r\n\r\n", 4) == 0) {
                    h2_done = true;
                    t_fd2_204 = test_wall_clock_us();
                    break;
                }
            }
        }
    }

    c->fd1_had_401 = (h1_done && strstr(hdr1, "HTTP/1.1 401 Unauthorized") != NULL &&
                      strstr(hdr1, "Connection: close\r\n") != NULL);
    c->fd2_had_204 = (h2_done && strncmp(hdr2, "HTTP/1.1 204 No Content\r\n", 25) == 0);
    c->fd2_after_fd1_ms = (h1_done && h2_done) ? ((t_fd2_204 - t_fd1_401) / 1000) : 9999;

    char body1[512] = {0};
    bool closed = false;
    bool reset = false;
    (void)poll_read_until_eof(&c->io, fd1, body1, sizeof(body1), 500, &closed, &reset);
    long length = 0;
    c->fd1_had_json = parse_content_length_hdr(hdr1, &length) && length > 0 &&
                      strlen(body1) == (size_t)length && body1[length - 1] == '}' &&
                      strstr(body1, "\"jsonrpc\":\"2.0\"") != NULL;
    c->fd1_closed = closed;
    c->fd1_reset = reset;

    c->fd2_followup_ok = true;
    c->late_tail_sent_ok = true;
    if (c->keep_client_open) {
        /* Keep the client open while checking progress on the second connection. */
        if (c->send_late_tail) {
            usleep(40000);
            char tail[64];
            memset(tail, 'z', sizeof(tail));
            c->late_tail_sent_ok = client_send(&c->io, fd1, 1, "late tail", tail, sizeof(tail));
            if (!c->late_tail_sent_ok) {
                goto cleanup;
            }
        } else {
            usleep(60000);
            char follow1[512] = {0};
            if (!client_send(&c->io, fd2, 2, "request", req2, (size_t)r2len)) {
                goto cleanup;
            }
            ssize_t fn1 = poll_read_headers_exact(&c->io, fd2, follow1, sizeof(follow1), 500);
            usleep(80000);
            char follow2[512] = {0};
            if (!client_send(&c->io, fd2, 2, "request", req2, (size_t)r2len)) {
                goto cleanup;
            }
            ssize_t fn2 = poll_read_headers_exact(&c->io, fd2, follow2, sizeof(follow2), 500);
            c->fd2_followup_ok = (fn1 > 0 && strncmp(follow1, "HTTP/1.1 204 No Content\r\n", 25) == 0 &&
                                  fn2 > 0 && strncmp(follow2, "HTTP/1.1 204 No Content\r\n", 25) == 0);
        }
    }

cleanup:
    client_finish(&c->io, fds, sizeof(fds) / sizeof(fds[0]));
    return NULL;
}

/* Both connections are established before the rejected request.
 * - On ESP-IDF's Linux target, the 10 ms FreeRTOS tick SIGALRM interrupts blocking
 *   recv() with EINTR, which httpd_default_recv() treats as a socket error, so
 *   httpd_req_delete() purge aborts in ~10 ms even without the fix; and the Linux
 *   FreeRTOS select() wrapper polls idle sockets every 10 ticks (100 ms). The concurrent
 *   pthread check below therefore arms both accepted connections before the select() pass
 *   to measure fd2 latency directly relative to fd1's 401 without simulator poll noise.
 */
static void test_real_httpd_reject_close_concurrent_clients(void)
{
    uint16_t port = start_real_httpd_server();

    /* Concurrent two-connection check (full body & partial in-flight body):
     * fd1 keeps its write side open after a rejected POST while already-connected fd2
     * sends an authorized HEAD /mcp; fd2 must respond promptly (< 30 ms after fd1's 401)
     * without being stalled by fd1's rejected-close wait. */
    real_httpd_concurrent_ctx_t full_case = {
        .port = port,
        .io.fault = requested_client_fault("concurrent-connect", "concurrent-send"),
    };
    const int full_case_ret = run_client(&full_case.io, real_httpd_concurrent_client_thread, &full_case);
    real_httpd_concurrent_ctx_t partial_case = {
        .port = port,
        .partial_body = true,
        .keep_client_open = true,
        .send_late_tail = false,
    };
    const int partial_case_ret = run_client(&partial_case.io, real_httpd_concurrent_client_thread, &partial_case);
    real_httpd_concurrent_ctx_t late_tail_case = {
        .port = port,
        .partial_body = true,
        .keep_client_open = true,
        .send_late_tail = true,
    };
    const int late_tail_case_ret = run_client(&late_tail_case.io, real_httpd_concurrent_client_thread, &late_tail_case);
    stop_real_httpd_server();

    assert_client_io(&full_case.io, full_case_ret);
    TEST_ASSERT_TRUE(full_case.fd1_had_401);
    TEST_ASSERT_TRUE(full_case.fd1_had_json);
    TEST_ASSERT_TRUE(full_case.fd1_closed);
    TEST_ASSERT_FALSE(full_case.fd1_reset);
    TEST_ASSERT_TRUE(full_case.fd2_had_204);
    TEST_ASSERT_TRUE_MESSAGE(full_case.fd2_after_fd1_ms < 30,
                             "fd2 was stalled by full-body rejected POST");

    assert_client_io(&partial_case.io, partial_case_ret);
    TEST_ASSERT_TRUE(partial_case.fd1_had_401);
    TEST_ASSERT_TRUE(partial_case.fd1_had_json);
    TEST_ASSERT_TRUE(partial_case.fd1_closed);
    TEST_ASSERT_FALSE(partial_case.fd1_reset);
    TEST_ASSERT_TRUE(partial_case.fd2_had_204);
    TEST_ASSERT_TRUE(partial_case.fd2_followup_ok);
    TEST_ASSERT_TRUE_MESSAGE(partial_case.fd2_after_fd1_ms < 30,
                             "fd2 was stalled by offloaded partial-body rejected POST");

    assert_client_io(&late_tail_case.io, late_tail_case_ret);
    TEST_ASSERT_TRUE(late_tail_case.fd1_had_401);
    TEST_ASSERT_TRUE(late_tail_case.fd1_had_json);
    TEST_ASSERT_TRUE(late_tail_case.fd1_closed);
    TEST_ASSERT_FALSE(late_tail_case.fd1_reset);
    TEST_ASSERT_TRUE(late_tail_case.fd2_had_204);
    TEST_ASSERT_TRUE(late_tail_case.late_tail_sent_ok);
    TEST_ASSERT_TRUE_MESSAGE(late_tail_case.fd2_after_fd1_ms < 30,
                             "fd2 was stalled by offloaded late-tail rejected POST");

}

static void test_real_httpd_post_unread_body_closes_without_stalling(void)
{
    uint16_t port = start_real_httpd_server();

    /* Normal-body unauthorized POST /mcp and POST /mcp_sse (headers + 4 KB body in
     * separate sends so unread body sits in the kernel receive queue) must deliver
     * 1x complete 401 response and close cleanly with FIN (not RST). */
    const char *paths[2] = {"/mcp", "/mcp_sse"};
    static char body_buf[4097];
    memset(body_buf, 'b', 4096);
    body_buf[4096] = '\0';
    static char req_buf[512];
    static char resp_buf[2048];
    for (int i = 0; i < 2; ++i) {
        int fd = connect_loopback(port);
        int one = 1;
        (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        int hdr_len = snprintf(req_buf, sizeof(req_buf),
                               "POST %s HTTP/1.1\r\n"
                               "Host: 127.0.0.1:%u\r\n"
                               "Content-Type: application/json\r\n"
                               "Accept: application/json\r\n"
                               "Content-Length: %zu\r\n"
                               "\r\n",
                               paths[i], port, strlen(body_buf));
        tcp_send_all(fd, req_buf, (size_t)hdr_len);
        tcp_send_all(fd, body_buf, strlen(body_buf));

        bool peer_closed = false;
        bool peer_reset = false;
        memset(resp_buf, 0, sizeof(resp_buf));
        ssize_t n = tcp_read_until_close(fd, resp_buf, sizeof(resp_buf), 800, &peer_closed, &peer_reset);
        close(fd);

        TEST_ASSERT_TRUE(n > 0);
        TEST_ASSERT_TRUE(peer_closed);
        TEST_ASSERT_FALSE(peer_reset);
        TEST_ASSERT_NOT_NULL(strstr(resp_buf, "HTTP/1.1 401 Unauthorized"));
        TEST_ASSERT_NOT_NULL(strstr(resp_buf, "WWW-Authenticate: Bearer realm=\"mcp\""));
        TEST_ASSERT_NOT_NULL(strstr(resp_buf, "Connection: close\r\n"));
        TEST_ASSERT_NOT_NULL(strstr(resp_buf, "\"jsonrpc\":\"2.0\""));
        TEST_ASSERT_NULL(strstr(resp_buf + 12, "HTTP/1.1 "));
        TEST_ASSERT_EQUAL_INT(0, s_mgr_req_handle_calls);
    }

    /* Partial 1MB-body unauthorized POST closes after the offloaded bounded wait
     * and allows a 2nd connection's authorized POST to succeed promptly. */
    int fd1 = connect_loopback(port);
    int req1_len = snprintf(req_buf, sizeof(req_buf),
                            "POST /mcp HTTP/1.1\r\n"
                            "Host: 127.0.0.1:%u\r\n"
                            "Content-Type: application/json\r\n"
                            "Accept: application/json\r\n"
                            "Content-Length: 1000000\r\n"
                            "\r\n{\"partial\":true",
                            port);
    tcp_send_all(fd1, req_buf, (size_t)req1_len);

    bool peer_closed1 = false;
    bool peer_reset1 = false;
    memset(resp_buf, 0, sizeof(resp_buf));
    ssize_t n1 = tcp_read_until_close(fd1, resp_buf, sizeof(resp_buf), 800, &peer_closed1, &peer_reset1);
    TEST_ASSERT_TRUE(n1 > 0);
    TEST_ASSERT_TRUE(peer_closed1);
    TEST_ASSERT_FALSE(peer_reset1);
    TEST_ASSERT_NOT_NULL(strstr(resp_buf, "HTTP/1.1 401 Unauthorized"));
    TEST_ASSERT_NOT_NULL(strstr(resp_buf, "WWW-Authenticate: Bearer realm=\"mcp\""));
    TEST_ASSERT_NOT_NULL(strstr(resp_buf, "Connection: close\r\n"));
    TEST_ASSERT_NOT_NULL(strstr(resp_buf, "\"jsonrpc\":\"2.0\""));

    /* 2nd connection with valid authorized POST succeeds promptly */
    int fd2 = connect_loopback(port);
    const char *init_body =
        "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"initialize\","
        "\"params\":{\"protocolVersion\":\"2025-03-26\",\"capabilities\":{},"
        "\"clientInfo\":{\"name\":\"real-httpd\",\"version\":\"1.0\"}}}";
    int req2_len = snprintf(req_buf, sizeof(req_buf),
                            "POST /mcp HTTP/1.1\r\n"
                            "Host: 127.0.0.1:%u\r\n"
                            "Content-Type: application/json\r\n"
                            "Accept: application/json\r\n"
                            "Authorization: Bearer test-valid-token\r\n"
                            "Content-Length: %zu\r\n"
                            "\r\n%s",
                            port, strlen(init_body), init_body);
    tcp_send_all(fd2, req_buf, (size_t)req2_len);

    static char hdr2[1024];
    memset(hdr2, 0, sizeof(hdr2));
    ssize_t n2 = tcp_read_headers_exact(fd2, hdr2, sizeof(hdr2), 800);
    close(fd2);
    close(fd1);

    TEST_ASSERT_TRUE(n2 > 0);
    TEST_ASSERT_TRUE(strncmp(hdr2, "HTTP/1.1 200 OK\r\n", 17) == 0);
    TEST_ASSERT_EQUAL_INT(1, s_mgr_req_handle_calls);

    stop_real_httpd_server();
}

static atomic_int s_head_server_fd = -1;
static atomic_int s_head_send_mode;
static int s_head_send_calls;

enum {
    HEAD_SEND_NORMAL,
    HEAD_SEND_SPLIT,
    HEAD_SEND_FAIL,
    HEAD_SEND_FAIL_PARTIAL,
};

static int head_test_send(httpd_handle_t hd, int fd, const char *buf, size_t len, int flags)
{
    (void)hd;
    int mode = atomic_load(&s_head_send_mode);
    if (mode == HEAD_SEND_FAIL || (mode == HEAD_SEND_FAIL_PARTIAL && s_head_send_calls++ > 0)) {
        return HTTPD_SOCK_ERR_FAIL;
    }
    if (mode != HEAD_SEND_NORMAL && len > 8) {
        len = 8;
    }
    int written = send(fd, buf, len, flags | MSG_NOSIGNAL);
    return written < 0 ? HTTPD_SOCK_ERR_FAIL : written;
}

static esp_err_t head_test_open(httpd_handle_t hd, int fd)
{
    atomic_store(&s_head_server_fd, fd);
    s_head_send_calls = 0;
    return httpd_sess_set_send_override(hd, fd, head_test_send);
}

#ifdef CONFIG_HTTPD_SERVER_EVENT_POST_TIMEOUT
ESP_EVENT_DEFINE_BASE(MCP_TEST_HTTPD_EVENT);

enum {
    MCP_TEST_HTTPD_FENCE,
};

typedef struct {
    int32_t id;
    int fd;
    int data_len;
} head_send_event_t;

typedef struct {
    size_t count;
    head_send_event_t entries[2];
} head_event_sequence_t;

typedef struct {
    head_event_sequence_t pending;
    head_event_sequence_t snapshot;
    SemaphoreHandle_t fence;
    esp_event_handler_instance_t httpd_handler;
    esp_event_handler_instance_t fence_handler;
} head_events_t;
#endif

typedef struct {
    uint16_t port;
    int fd;
    bool omit_origin;
    const char *failure;
    int failure_line;
#ifdef CONFIG_HTTPD_SERVER_EVENT_POST_TIMEOUT
    head_events_t events;
#endif
} head_fixture_t;

/* Capture failures while callbacks and sockets are live. Unity runs after teardown. */
static bool head_expect(head_fixture_t *fixture, bool passed, const char *expr, int line)
{
    if (!passed && !fixture->failure) {
        fixture->failure = expr;
        fixture->failure_line = line;
    }
    return passed;
}

#define HEAD_EXPECT(fixture, expr) head_expect((fixture), (expr), #expr, __LINE__)

#ifdef CONFIG_HTTPD_SERVER_EVENT_POST_TIMEOUT
static void head_event_handler(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    head_events_t *events = arg;
    if (base == MCP_TEST_HTTPD_EVENT) {
        // The default event loop is the sole writer. Publish a snapshot at the fence.
        events->snapshot = events->pending;
        events->pending.count = 0;
        xSemaphoreGive(events->fence);
        return;
    }

    head_send_event_t entry = { .id = id, .fd = -1, .data_len = -1 };
    if (id == HTTP_SERVER_EVENT_HEADERS_SENT) {
        if (event_data) {
            entry.fd = *(const int *)event_data;
        }
    } else if (id == HTTP_SERVER_EVENT_SENT_DATA) {
        if (event_data) {
            const esp_http_server_event_data *data = event_data;
            entry.fd = data->fd;
            entry.data_len = data->data_len;
        }
    } else {
        return;
    }

    size_t index = events->pending.count++;
    if (index < sizeof(events->pending.entries) / sizeof(events->pending.entries[0])) {
        events->pending.entries[index] = entry;
    }
}

static void head_send_fence(void *arg)
{
    (void)arg;
    // Runs on HTTPD after the response has attempted both event posts.
    (void)esp_event_post(MCP_TEST_HTTPD_EVENT, MCP_TEST_HTTPD_FENCE, NULL, 0, pdMS_TO_TICKS(1000));
}

static bool head_wait_events(head_fixture_t *fixture)
{
    return HEAD_EXPECT(fixture, httpd_queue_work(s_real_httpd_handle, head_send_fence, NULL) == ESP_OK) &&
           HEAD_EXPECT(fixture, xSemaphoreTake(fixture->events.fence, pdMS_TO_TICKS(2000)) == pdTRUE);
}

static bool head_watch_events(head_fixture_t *fixture)
{
    head_events_t *events = &fixture->events;
    events->fence = xSemaphoreCreateBinary();
    if (!HEAD_EXPECT(fixture, events->fence != NULL) ||
            !HEAD_EXPECT(fixture, esp_event_handler_instance_register(ESP_HTTP_SERVER_EVENT, ESP_EVENT_ANY_ID,
                                                                      head_event_handler, events, &events->httpd_handler) == ESP_OK) ||
            !HEAD_EXPECT(fixture, esp_event_handler_instance_register(MCP_TEST_HTTPD_EVENT, MCP_TEST_HTTPD_FENCE,
                                                                      head_event_handler, events, &events->fence_handler) == ESP_OK)) {
        return false;
    }
    // Discard events queued by an earlier test before opening the first client.
    return head_wait_events(fixture);
}

static bool head_unregister(head_fixture_t *fixture, esp_event_base_t base, int32_t id,
                            esp_event_handler_instance_t *instance)
{
    if (*instance && !HEAD_EXPECT(fixture, esp_event_handler_instance_unregister(base, id, *instance) == ESP_OK)) {
        return false;
    }
    *instance = NULL;
    return true;
}

static void head_check_events(head_fixture_t *fixture, size_t count, int bytes)
{
    if (!head_wait_events(fixture)) {
        return;
    }
    const head_event_sequence_t *sequence = &fixture->events.snapshot;
    if (!HEAD_EXPECT(fixture, sequence->count == count) || count == 0) {
        return;
    }
    const int fd = atomic_load(&s_head_server_fd);
    HEAD_EXPECT(fixture, fd >= 0);
    HEAD_EXPECT(fixture, sequence->entries[0].id == HTTP_SERVER_EVENT_HEADERS_SENT);
    HEAD_EXPECT(fixture, sequence->entries[0].fd == fd);
    HEAD_EXPECT(fixture, sequence->entries[1].id == HTTP_SERVER_EVENT_SENT_DATA);
    HEAD_EXPECT(fixture, sequence->entries[1].fd == fd);
    if (bytes < 0) {
        // Native HTTPD can report the representation length even though HEAD sends no body.
        printf("HEAD rejection: native SENT_DATA.data_len=%d\n", sequence->entries[1].data_len);
    } else {
        HEAD_EXPECT(fixture, sequence->entries[1].data_len == bytes);
    }
}
#endif

static bool head_fixture_start(head_fixture_t *fixture, uint16_t max_resp_headers)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.open_fn = head_test_open;
    cfg.max_resp_headers = max_resp_headers;

    if (!HEAD_EXPECT(fixture, try_start_real_httpd_server(&cfg) == ESP_OK)) {
        return false;
    }
    fixture->port = cfg.server_port;
#ifdef CONFIG_HTTPD_SERVER_EVENT_POST_TIMEOUT
    return head_watch_events(fixture);
#else
    return true;
#endif
}

static void head_close_client(head_fixture_t *fixture)
{
    if (fixture->fd >= 0) {
        HEAD_EXPECT(fixture, close(fixture->fd) == 0);
        fixture->fd = -1;
    }
}

static void head_fixture_finish(head_fixture_t *fixture)
{
    head_close_client(fixture);
    atomic_store(&s_head_send_mode, HEAD_SEND_NORMAL);

    HEAD_EXPECT(fixture, try_stop_real_httpd_server() == ESP_OK);

#ifdef CONFIG_HTTPD_SERVER_EVENT_POST_TIMEOUT
    // Unregister before releasing the callback context.
    bool detached = head_unregister(fixture, MCP_TEST_HTTPD_EVENT, MCP_TEST_HTTPD_FENCE,
                                    &fixture->events.fence_handler);
    detached = head_unregister(fixture, ESP_HTTP_SERVER_EVENT, ESP_EVENT_ANY_ID,
                               &fixture->events.httpd_handler) && detached;
    if (!detached) {
        // The loop is local to the test app. Deleting it also detaches any remaining callback.
        esp_err_t ret = esp_event_loop_delete_default();
        HEAD_EXPECT(fixture, ret == ESP_OK || ret == ESP_ERR_INVALID_STATE);
    }
    if (fixture->events.fence) {
        vSemaphoreDelete(fixture->events.fence);
    }
#endif

    require_real_httpd_released();
    if (fixture->failure) {
        UNITY_TEST_FAIL(fixture->failure_line, fixture->failure);
    }
}

static bool head_connect(head_fixture_t *fixture)
{
    const tcp_io_result_t result = try_connect_loopback(fixture->port, &fixture->fd,
                                                        test_wall_clock_us() + 2000000LL, NULL, false);
    return HEAD_EXPECT(fixture, result.error == 0);
}

static int count_response_headers(const char *response, const char *name)
{
    int count = 0;
    size_t len = strlen(name);
    const char *line = strstr(response, "\r\n");
    while (line && line[2] != '\r') {
        line += 2;
        if (strncasecmp(line, name, len) == 0 && line[len] == ':') {
            count++;
        }
        line = strstr(line, "\r\n");
    }
    return count;
}

static bool send_head_test_request(head_fixture_t *fixture, const char *path, const char *method,
                                   const char *auth, bool with_body)
{
    char origin[64] = {0};
    if (!fixture->omit_origin) {
        snprintf(origin, sizeof(origin), "Origin: http://127.0.0.1:%u\r\n", fixture->port);
    }
    char request[512];
    int len = snprintf(request, sizeof(request),
                       "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                       "%sMCP-Protocol-Version: 2025-03-26\r\n%s%s",
                       method, path, fixture->port, origin, auth,
                       with_body ? "Content-Length: 1\r\n\r\nx" : "\r\n");
    if (!HEAD_EXPECT(fixture, len > 0 && (size_t)len < sizeof(request))) {
        return false;
    }
    const tcp_io_result_t result = try_tcp_send_all(fixture->fd, request, (size_t)len,
                                                    test_wall_clock_us() + 2000000LL, NULL, false);
    return HEAD_EXPECT(fixture, result.error == 0);
}

static bool head_read_headers(head_fixture_t *fixture, char *headers, size_t capacity)
{
    const ssize_t len = tcp_read_headers_exact(fixture->fd, headers, capacity, 1000);
    return HEAD_EXPECT(fixture, len >= 4 && memcmp(headers + len - 4, "\r\n\r\n", 4) == 0);
}

static size_t read_reject_body(int fd, char *body, size_t expected)
{
    size_t total = 0;
    int64_t deadline = test_wall_clock_us() + 1000000LL;
    while (total < expected && tcp_wait_ready(fd, POLLIN, deadline, NULL) == 0) {
        ssize_t n = recv(fd, body + total, expected - total, MSG_DONTWAIT);
        if (n > 0) {
            total += (size_t)n;
        } else if (n == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
            break;
        }
    }
    body[total] = '\0';
    return total;
}

static void head_check_keepalive(head_fixture_t *fixture, const char *path)
{
    static char headers[1024];
    if (send_head_test_request(fixture, path, "HEAD", "Authorization: Bearer test-valid-token\r\n", false) &&
            head_read_headers(fixture, headers, sizeof(headers))) {
        HEAD_EXPECT(fixture, strncmp("HTTP/1.1 204 No Content\r\n", headers, 25) == 0);
        HEAD_EXPECT(fixture, count_response_headers(headers, "MCP-Protocol-Version") == 1);
    }
}

static void head_check_rejection_pair(head_fixture_t *fixture, const char *path, const char *auth,
                                      const char *status)
{
    static char get_hdr[1024], head_hdr[1024], body[1024];
    long content_len = -1;
    if (!head_connect(fixture) ||
            !send_head_test_request(fixture, path, "GET", auth, false) ||
            !head_read_headers(fixture, get_hdr, sizeof(get_hdr))) {
        return;
    }
    HEAD_EXPECT(fixture, strncmp(status, get_hdr, strlen(status)) == 0);
    HEAD_EXPECT(fixture, count_response_headers(get_hdr, "Content-Length") == 1);
    if (!HEAD_EXPECT(fixture, parse_content_length_hdr(get_hdr, &content_len)) ||
            !HEAD_EXPECT(fixture, content_len > 0 && content_len < (long)sizeof(body)) ||
            !HEAD_EXPECT(fixture, read_reject_body(fixture->fd, body, (size_t)content_len) == (size_t)content_len)) {
        return;
    }
    HEAD_EXPECT(fixture, strstr(body, "\"jsonrpc\":\"2.0\"") != NULL);
#ifdef CONFIG_HTTPD_SERVER_EVENT_POST_TIMEOUT
    head_check_events(fixture, 2, (int)content_len);
    if (fixture->failure) {
        return;
    }
#endif

    atomic_store(&s_head_send_mode, HEAD_SEND_SPLIT);
    if (!send_head_test_request(fixture, path, "HEAD", auth, false) ||
            !head_read_headers(fixture, head_hdr, sizeof(head_hdr))) {
        return;
    }
    HEAD_EXPECT(fixture, strcmp(get_hdr, head_hdr) == 0);
    HEAD_EXPECT(fixture, count_response_headers(head_hdr, "Content-Length") == 1);
    HEAD_EXPECT(fixture, count_response_headers(head_hdr, "Transfer-Encoding") == 0);
    HEAD_EXPECT(fixture, count_response_headers(head_hdr, "WWW-Authenticate") == 1);
    HEAD_EXPECT(fixture, count_response_headers(head_hdr, "MCP-Protocol-Version") == 0);
#if CONFIG_MCP_HTTP_CORS_ENABLE
    HEAD_EXPECT(fixture, count_response_headers(head_hdr, "Access-Control-Allow-Origin") == !fixture->omit_origin);
    HEAD_EXPECT(fixture, count_response_headers(head_hdr, "Access-Control-Expose-Headers") == !fixture->omit_origin);
#endif
#ifdef CONFIG_HTTPD_SERVER_EVENT_POST_TIMEOUT
    head_check_events(fixture, 2, -1);
    if (fixture->failure) {
        return;
    }
#endif
    char extra;
    ssize_t n = recv(fixture->fd, &extra, 1, MSG_DONTWAIT);
    HEAD_EXPECT(fixture, n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK));

    atomic_store(&s_head_send_mode, HEAD_SEND_NORMAL);
    head_check_keepalive(fixture, path);
#ifdef CONFIG_HTTPD_SERVER_EVENT_POST_TIMEOUT
    head_check_events(fixture, 2, 0);
#endif
    head_close_client(fixture);
}

static void test_real_httpd_head_rejection_zero_body_and_keepalive_reuse(void)
{
    head_fixture_t fixture = { .fd = -1 };
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    if (head_fixture_start(&fixture, config.max_resp_headers)) {
        const char *paths[] = { "/mcp", "/mcp_sse" };
        const char *auth[] = { "", "Authorization: Bearer wrong-token\r\n" };
        const char *status[] = { "HTTP/1.1 401 Unauthorized\r\n", "HTTP/1.1 403 Forbidden\r\n" };
        for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]) && !fixture.failure; i++) {
            for (size_t a = 0; a < sizeof(auth) / sizeof(auth[0]) && !fixture.failure; a++) {
                fixture.omit_origin = false;
                head_check_rejection_pair(&fixture, paths[i], auth[a], status[a]);
                if (!fixture.failure) {
                    fixture.omit_origin = true;
                    head_check_rejection_pair(&fixture, paths[i], auth[a], status[a]);
                }
            }
        }
    }
    head_fixture_finish(&fixture);
}

static void test_real_httpd_head_send_failure(void)
{
    head_fixture_t fixture = { .fd = -1 };
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    if (head_fixture_start(&fixture, config.max_resp_headers)) {
        for (int mode = HEAD_SEND_FAIL; mode <= HEAD_SEND_FAIL_PARTIAL && !fixture.failure; mode++) {
            atomic_store(&s_head_send_mode, mode);
            if (head_connect(&fixture) && send_head_test_request(&fixture, "/mcp", "HEAD", "", false)) {
                char response[64] = {0};
                bool closed;
                ssize_t received = tcp_read_until_close(fixture.fd, response, sizeof(response), 1000, &closed, NULL);
                HEAD_EXPECT(&fixture, closed);
                HEAD_EXPECT(&fixture, received == (mode == HEAD_SEND_FAIL ? 0 : 8));
#ifdef CONFIG_HTTPD_SERVER_EVENT_POST_TIMEOUT
                head_check_events(&fixture, 0, 0);
#endif
                head_close_client(&fixture);
            }
        }
    }
    head_fixture_finish(&fixture);
}

static bool head_quota_response(head_fixture_t *fixture, const char *method, bool enough,
                                char *response, size_t capacity)
{
    if (!head_connect(fixture) || !send_head_test_request(fixture, "/mcp", method, "", true)) {
        return false;
    }

    bool closed;
    ssize_t received = tcp_read_until_close(fixture->fd, response, capacity, 1000, &closed, NULL);
    HEAD_EXPECT(fixture, closed);
    HEAD_EXPECT(fixture, enough ? received > 0 : received == 0);
    long content_len = 0;
    if (enough) {
        char *body = strstr(response, "\r\n\r\n");
        if (HEAD_EXPECT(fixture, body != NULL) &&
                HEAD_EXPECT(fixture, parse_content_length_hdr(response, &content_len))) {
            HEAD_EXPECT(fixture, content_len > 0);
            HEAD_EXPECT(fixture, strncmp(response, "HTTP/1.1 401 Unauthorized\r\n", 27) == 0);
            HEAD_EXPECT(fixture, count_response_headers(response, "Connection") == 1);
            HEAD_EXPECT(fixture, count_response_headers(response, "Content-Length") == 1);
            HEAD_EXPECT(fixture, strlen(body + 4) == (strcmp(method, "HEAD") == 0 ? 0 : (size_t)content_len));
            *(body + 4) = '\0';
        }
    }
#ifdef CONFIG_HTTPD_SERVER_EVENT_POST_TIMEOUT
    head_check_events(fixture, enough ? 2 : 0, strcmp(method, "HEAD") == 0 ? -1 : (int)content_len);
#endif
    head_close_client(fixture);
    return !fixture->failure;
}

static void test_real_httpd_head_rejection_header_quota(void)
{
    // Challenge and Connection, plus the two same-origin CORS headers when enabled.
#if CONFIG_MCP_HTTP_CORS_ENABLE
    const uint16_t required = 4;
#else
    const uint16_t required = 2;
#endif
    static char get_response[1536], head_response[1536];
    for (uint16_t quota = required - 1; quota <= required; quota++) {
        head_fixture_t fixture = { .fd = -1 };
        const bool enough = quota == required;
        if (head_fixture_start(&fixture, quota) &&
                head_quota_response(&fixture, "GET", enough, get_response, sizeof(get_response)) &&
                head_quota_response(&fixture, "HEAD", enough, head_response, sizeof(head_response)) && enough) {
            HEAD_EXPECT(&fixture, strcmp(get_response, head_response) == 0);
        }
        head_fixture_finish(&fixture);
    }
}

#undef HEAD_EXPECT

static volatile int s_real_httpd_open_fd = -1;
static int s_real_httpd_open_nodelay_value = 1;

static esp_err_t test_nodelay_open_fn(httpd_handle_t hd, int sockfd)
{
    (void)hd;
    s_real_httpd_open_fd = sockfd;
    int val = s_real_httpd_open_nodelay_value;
    return (setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &val, sizeof(val)) == 0) ? ESP_OK : ESP_FAIL;
}

static void test_real_httpd_preserves_caller_tcp_nodelay(void)
{
    const int initial_vals[2] = {0, 1};
    static char req_buf[256];
    static char hdr[1024];

    for (int k = 0; k < 2; ++k) {
        s_real_httpd_open_fd = -1;
        s_real_httpd_open_nodelay_value = initial_vals[k];
        uint16_t port = start_real_httpd_server_ex(test_nodelay_open_fn, NULL);

        int fd = connect_loopback(port);
        int req1_len = snprintf(req_buf, sizeof(req_buf),
                                "HEAD /mcp HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n\r\n", port);
        tcp_send_all(fd, req_buf, (size_t)req1_len);
        memset(hdr, 0, sizeof(hdr));
        TEST_ASSERT_TRUE(tcp_read_headers_exact(fd, hdr, sizeof(hdr), 800) > 0);
        TEST_ASSERT_NOT_NULL(strstr(hdr, "HTTP/1.1 401 Unauthorized"));

        int srv_fd = s_real_httpd_open_fd;
        TEST_ASSERT_TRUE(srv_fd >= 0);
        int nodelay_after = -1;
        socklen_t optlen = sizeof(nodelay_after);
        TEST_ASSERT_EQUAL_INT(0, getsockopt(srv_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay_after, &optlen));
        TEST_ASSERT_EQUAL_INT(initial_vals[k], nodelay_after);

        /* Follow up with an authorized HEAD on the same keep-alive connection. */
        int req2_len = snprintf(req_buf, sizeof(req_buf),
                                "HEAD /mcp HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                                "Authorization: Bearer test-valid-token\r\n\r\n", port);
        tcp_send_all(fd, req_buf, (size_t)req2_len);
        memset(hdr, 0, sizeof(hdr));
        TEST_ASSERT_TRUE(tcp_read_headers_exact(fd, hdr, sizeof(hdr), 800) > 0);
        TEST_ASSERT_TRUE(strncmp(hdr, "HTTP/1.1 204 No Content\r\n", 25) == 0);

        nodelay_after = -1;
        optlen = sizeof(nodelay_after);
        TEST_ASSERT_EQUAL_INT(0, getsockopt(srv_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay_after, &optlen));
        TEST_ASSERT_EQUAL_INT(initial_vals[k], nodelay_after);

        close(fd);
        stop_real_httpd_server();
    }
}

static int s_custom_close_send_ret = 0;
static int s_custom_close_send_errno = 0;
static int s_custom_close_calls = 0;

static int test_custom_transport_send(httpd_handle_t hd, int sockfd, const char *buf, size_t buf_len, int flags)
{
    (void)hd;
    ssize_t r = send(sockfd, buf, buf_len, flags | MSG_NOSIGNAL);
    if (r < 0) {
        return (errno == EAGAIN || errno == EINTR) ? HTTPD_SOCK_ERR_TIMEOUT : HTTPD_SOCK_ERR_FAIL;
    }
    return (int)r;
}

static int test_custom_transport_recv(httpd_handle_t hd, int sockfd, char *buf, size_t buf_len, int flags)
{
    (void)hd;
    ssize_t r = recv(sockfd, buf, buf_len, flags);
    if (r < 0) {
        return (errno == EAGAIN || errno == EINTR) ? HTTPD_SOCK_ERR_TIMEOUT : HTTPD_SOCK_ERR_FAIL;
    }
    return (int)r;
}

static esp_err_t test_custom_transport_open_fn(httpd_handle_t hd, int sockfd)
{
    esp_err_t ret = httpd_sess_set_send_override(hd, sockfd, test_custom_transport_send);
    if (ret != ESP_OK) {
        return ret;
    }
    return httpd_sess_set_recv_override(hd, sockfd, test_custom_transport_recv);
}

/* Non-draining close_fn mirroring custom transports that emit closing frames via the
 * public httpd_socket_send() API (requires caller send_override to remain intact). */
static void test_custom_transport_close_fn(httpd_handle_t hd, int sockfd)
{
    s_custom_close_calls++;
    static const char trailer[] = "CUSTOM-CLOSE-TRAILER\r\n";
    errno = 0;
    int r = httpd_socket_send(hd, sockfd, trailer, sizeof(trailer) - 1, 0);
    s_custom_close_send_ret = r;
    s_custom_close_send_errno = errno;
    close(sockfd);
}

static void test_real_httpd_custom_transport_close_fn_sends_trailer(void)
{
    const char *request_body =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
        "\"params\":{\"protocolVersion\":\"2025-03-26\",\"capabilities\":{},"
        "\"clientInfo\":{\"name\":\"custom-transport\",\"version\":\"1.0\"}}}";
    TEST_ASSERT_TRUE(strlen(request_body) > 128);

    static char response[2048];
    s_custom_close_calls = 0;
    uint16_t port = start_real_httpd_server_ex(test_custom_transport_open_fn, test_custom_transport_close_fn);
    int fd = connect_loopback(port);
    char req_buf[512];
    int req_len = snprintf(req_buf, sizeof(req_buf),
                           "POST /mcp HTTP/1.1\r\n"
                           "Host: 127.0.0.1:%u\r\n"
                           "Content-Type: application/json\r\n"
                           "Accept: application/json\r\n"
                           "Content-Length: %zu\r\n\r\n%s",
                           port, strlen(request_body), request_body);
    tcp_send_all(fd, req_buf, (size_t)req_len);

    bool closed, reset;
    ssize_t received = tcp_read_until_close(fd, response, sizeof(response), 1000, &closed, &reset);
    close(fd);
    stop_real_httpd_server();

    TEST_ASSERT_TRUE(closed);
    TEST_ASSERT_FALSE(reset);
    TEST_ASSERT_EQUAL_INT(1, s_custom_close_calls);
    TEST_ASSERT_EQUAL_INT(22, s_custom_close_send_ret);
    TEST_ASSERT_EQUAL_INT(0, s_custom_close_send_errno);
    TEST_ASSERT_EQUAL_INT(0, s_mgr_req_handle_calls);
    TEST_ASSERT_TRUE(received > 0);
    TEST_ASSERT_NOT_NULL(strstr(response, "HTTP/1.1 401 Unauthorized"));
    TEST_ASSERT_NOT_NULL(strstr(response, "WWW-Authenticate: Bearer"));
    TEST_ASSERT_NOT_NULL(strstr(response, "Connection: close"));
    long length = 0;
    TEST_ASSERT_TRUE(parse_content_length_hdr(response, &length));
    TEST_ASSERT_TRUE(length > 0);
    const char *end = strstr(response, "\r\n\r\n");
    TEST_ASSERT_NOT_NULL(end);
    const char *body = end + 4;
    TEST_ASSERT_EQUAL_INT(received, body - response + length + 22);
    TEST_ASSERT_NOT_NULL(strstr(body, "\"jsonrpc\":\"2.0\""));
    TEST_ASSERT_EQUAL_CHAR('}', body[length - 1]);
    TEST_ASSERT_EQUAL_STRING("CUSTOM-CLOSE-TRAILER\r\n", body + length);
}
#endif

#if CONFIG_MCP_HTTP_AUTH_ENABLE && CONFIG_MCP_HTTP_AUTH_JWT_VERIFY_ENABLE && !CONFIG_MCP_HTTP_AUTH_JWT_VERIFY_SIGNATURE
static void b64url_encode(const char *in, char *out, size_t out_sz)
{
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t len = strlen(in);
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = ((uint32_t)(uint8_t)in[i]) << 16;
        if (i + 1 < len) {
            v |= ((uint32_t)(uint8_t)in[i + 1]) << 8;
        }
        if (i + 2 < len) {
            v |= (uint32_t)(uint8_t)in[i + 2];
        }
        if (o + 4 >= out_sz) {
            break;
        }
        out[o++] = tbl[(v >> 18) & 0x3F];
        out[o++] = tbl[(v >> 12) & 0x3F];
        if (i + 1 < len) {
            out[o++] = tbl[(v >> 6) & 0x3F];
        }
        if (i + 2 < len) {
            out[o++] = tbl[v & 0x3F];
        }
    }
    out[o] = '\0';
}

static void build_bearer_jwt(const char *header_json, const char *payload_json, char *out, size_t out_sz)
{
    char h_b64[256] = {0};
    char p_b64[512] = {0};
    b64url_encode(header_json, h_b64, sizeof(h_b64));
    b64url_encode(payload_json, p_b64, sizeof(p_b64));
    snprintf(out, out_sz, "Bearer %s.%s.fakesig", h_b64, p_b64);
}

static void test_jwt_rejection_short_circuit_and_valid_jwt(void)
{
    setup_server();
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_mcp_mgr_set_server_bearer_token(s_mgr, "test-token"));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_mcp_mgr_clear_server_bearer_token(s_mgr));
    int64_t now = (int64_t)time(NULL);

    static char payload_good[256];
    static char payload_expired[256];
    static char payload_low_scope[256];
    snprintf(payload_good, sizeof(payload_good),
             "{\"iss\":\"https://example.local\",\"aud\":\"mcp://esp32\",\"sub\":\"jwt-alice\","
             "\"scope\":\"mcp:full\",\"exp\":%lld,\"nbf\":%lld,\"iat\":%lld}",
             (long long)(now + 3600), (long long)(now - 60), (long long)(now - 60));
    snprintf(payload_expired, sizeof(payload_expired),
             "{\"iss\":\"https://example.local\",\"aud\":\"mcp://esp32\",\"sub\":\"jwt-alice\","
             "\"scope\":\"mcp:full\",\"exp\":%lld,\"nbf\":%lld,\"iat\":%lld}",
             (long long)(now - 3600), (long long)(now - 7200), (long long)(now - 7200));
    snprintf(payload_low_scope, sizeof(payload_low_scope),
             "{\"iss\":\"https://example.local\",\"aud\":\"mcp://esp32\",\"sub\":\"jwt-alice\","
             "\"scope\":\"mcp:read\",\"exp\":%lld,\"nbf\":%lld,\"iat\":%lld}",
             (long long)(now + 3600), (long long)(now - 60), (long long)(now - 60));

    static char jwt_good[1024];
    static char jwt_expired[1024];
    static char jwt_missing_kid[1024];
    static char jwt_low_scope[1024];
    build_bearer_jwt("{\"alg\":\"RS256\",\"kid\":\"k1\"}", payload_good, jwt_good, sizeof(jwt_good));
    build_bearer_jwt("{\"alg\":\"RS256\",\"kid\":\"k1\"}", payload_expired, jwt_expired, sizeof(jwt_expired));
    build_bearer_jwt("{\"alg\":\"RS256\"}", payload_good, jwt_missing_kid, sizeof(jwt_missing_kid));
    build_bearer_jwt("{\"alg\":\"RS256\",\"kid\":\"k1\"}", payload_low_scope, jwt_low_scope, sizeof(jwt_low_scope));

    char valid_sid[64] = {0};
    create_initialized_session(jwt_good, "2024-11-05", valid_sid);

    /* Missing token -> 401 */
    verify_all_routes_reject(valid_sid, NULL, "401 Unauthorized", "\"authScheme\":\"Bearer\"", NULL);

    /* WWW-Authenticate header set failure -> returns ESP_FAIL and short-circuits */
    verify_www_authenticate_hdr_failure_short_circuits(valid_sid);

    /* Malformed JWT -> 403 invalid_token */
    verify_all_routes_reject(valid_sid, "Bearer not-a-jwt", "403 Forbidden",
                             "\"reason\":\"invalid_token\"", "error=\"invalid_token\"");

    /* Expired JWT -> 403 invalid_token */
    verify_all_routes_reject(valid_sid, jwt_expired, "403 Forbidden",
                             "\"reason\":\"invalid_token\"", "error=\"invalid_token\"");

    /* Missing kid JWT -> 403 invalid_token */
    verify_all_routes_reject(valid_sid, jwt_missing_kid, "403 Forbidden",
                             "\"reason\":\"invalid_token\"", "error=\"invalid_token\"");

    /* Insufficient scope JWT -> 403 scope_insufficient */
    verify_all_routes_reject(valid_sid, jwt_low_scope, "403 Forbidden",
                             "\"reason\":\"scope_insufficient\"", "error=\"insufficient_scope\"");

    /* Valid JWT executes tool with subject from JWT 'sub' claim */
    const kv_t post_hdrs[] = {
        {"Host", "127.0.0.1"},
        {"Content-Type", "application/json"},
        {"Accept", "application/json"},
        {"Authorization", jwt_good},
        {"MCP-Session-Id", valid_sid},
    };
    static fake_req_ctx_t ctx;
    reset_side_effect_counters();
    TEST_ASSERT_EQUAL(ESP_OK, invoke_route("/mcp", HTTP_POST, post_hdrs, 5,
                                           "{\"jsonrpc\":\"2.0\",\"id\":30,\"method\":\"tools/call\","
                                           "\"params\":{\"name\":\"ping_tool\",\"arguments\":{}}}",
                                           ESP_OK, &ctx));
    TEST_ASSERT_EQUAL_INT(1, ctx.send_calls);
    TEST_ASSERT_EQUAL_INT(1, s_tool_calls);
    TEST_ASSERT_TRUE(s_last_ctx_authenticated);
    TEST_ASSERT_EQUAL_STRING("jwt-alice", s_last_ctx_subject);
    TEST_ASSERT_NOT_NULL(strstr(ctx.body, "tool-ok"));

    teardown_server();
}
#endif

#if CONFIG_MCP_HTTP_AUTH_ENABLE && CONFIG_MCP_HTTP_AUTH_JWT_VERIFY_ENABLE && CONFIG_MCP_HTTP_AUTH_JWT_VERIFY_SIGNATURE
/* Offline ES256 (P-256) test fixtures matching CONFIG_MCP_HTTP_AUTH_JWKS_JSON_OVERRIDE (kid="k1", exp=2100-01-01). */
static const char *s_jwt_sig_good =
    "Bearer eyJhbGciOiJFUzI1NiIsImtpZCI6ImsxIn0."
    "eyJpc3MiOiJodHRwczovL2V4YW1wbGUubG9jYWwiLCJhdWQiOiJtY3A6Ly9lc3AzMiIsInN1YiI6Imp3dC1zaWctYWxpY2UiLCJzY29wZSI6Im1jcDpmdWxsIiwiZXhwIjo0MTAyNDQ0ODAwLCJuYmYiOjE3MDAwMDAwMDAsImlhdCI6MTcwMDAwMDAwMH0."
    "eqFfLwBu28KaZ9JSZ4i7cqOUInh2dbGDSSDpWmUnT86vif1aA6ltXb5sxjwntpeMepX18N5eJthlbmyXpI7nYg";

static const char *s_jwt_sig_bad =
    "Bearer eyJhbGciOiJFUzI1NiIsImtpZCI6ImsxIn0."
    "eyJpc3MiOiJodHRwczovL2V4YW1wbGUubG9jYWwiLCJhdWQiOiJtY3A6Ly9lc3AzMiIsInN1YiI6Imp3dC1zaWctYWxpY2UiLCJzY29wZSI6Im1jcDpmdWxsIiwiZXhwIjo0MTAyNDQ0ODAwLCJuYmYiOjE3MDAwMDAwMDAsImlhdCI6MTcwMDAwMDAwMH0."
    "eqFfLwBu28KaZ9JSZ4i7cqOUInh2dbGDSSDpWmUnT86vif1aA6ltXb5sxjwntpeMepX18N5eJthlbmyXpI7nYw";

static const char *s_jwt_sig_bad_kid =
    "Bearer eyJhbGciOiJFUzI1NiIsImtpZCI6ImstbWlzc2luZyJ9."
    "eyJpc3MiOiJodHRwczovL2V4YW1wbGUubG9jYWwiLCJhdWQiOiJtY3A6Ly9lc3AzMiIsInN1YiI6Imp3dC1zaWctYWxpY2UiLCJzY29wZSI6Im1jcDpmdWxsIiwiZXhwIjo0MTAyNDQ0ODAwLCJuYmYiOjE3MDAwMDAwMDAsImlhdCI6MTcwMDAwMDAwMH0."
    "bJs9z9GQ8p_oG09kIUgtiQVLtlE0qoEtri0PT1mUigKHZJ5UKisVNZ0FwJpKRmrg7VfGdFSKk3tg-1Z1r509xQ";

static const char *s_jwt_sig_low_scope =
    "Bearer eyJhbGciOiJFUzI1NiIsImtpZCI6ImsxIn0."
    "eyJpc3MiOiJodHRwczovL2V4YW1wbGUubG9jYWwiLCJhdWQiOiJtY3A6Ly9lc3AzMiIsInN1YiI6Imp3dC1zaWctYWxpY2UiLCJzY29wZSI6Im1jcDpyZWFkIiwiZXhwIjo0MTAyNDQ0ODAwLCJuYmYiOjE3MDAwMDAwMDAsImlhdCI6MTcwMDAwMDAwMH0."
    "MaTWEIskovDmIV5fSCZnxyDD6ruWbJAnEXdHQuXOgaEV58V7snlEMjQaBMg7Gmy_On0Sfk1zBKlBubpKKdbweA";

static void test_jwt_signature_verification_rejection_and_valid_jwt(void)
{
    setup_server();
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_mcp_mgr_set_server_bearer_token(s_mgr, "test-token"));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_mcp_mgr_clear_server_bearer_token(s_mgr));

    char valid_sid[64] = {0};
    create_initialized_session(s_jwt_sig_good, "2024-11-05", valid_sid);

    /* Missing token -> 401 */
    verify_all_routes_reject(valid_sid, NULL, "401 Unauthorized", "\"authScheme\":\"Bearer\"", NULL);

    /* WWW-Authenticate header failure -> short-circuits with zero side effects */
    verify_www_authenticate_hdr_failure_short_circuits(valid_sid);

    /* Valid claims with invalid ES256 signature -> 403 invalid_token, zero side effects */
    verify_all_routes_reject(valid_sid, s_jwt_sig_bad, "403 Forbidden",
                             "\"reason\":\"invalid_token\"", "error=\"invalid_token\"");

    /* Unknown kid -> 403 invalid_token, zero side effects */
    verify_all_routes_reject(valid_sid, s_jwt_sig_bad_kid, "403 Forbidden",
                             "\"reason\":\"invalid_token\"", "error=\"invalid_token\"");

    /* Insufficient scope -> 403 scope_insufficient, zero side effects.
     * Note: esp_mcp_http_verify_jwt_skeleton() checks scope before signature verification
     * (existing production order), so signature rejection itself is covered by s_jwt_sig_bad
     * and s_jwt_sig_bad_kid above. */
    verify_all_routes_reject(valid_sid, s_jwt_sig_low_scope, "403 Forbidden",
                             "\"reason\":\"scope_insufficient\"", "error=\"insufficient_scope\"");

    /* Validly signed ES256 JWT reaches handler and executes tool */
    const kv_t post_hdrs[] = {
        {"Host", "127.0.0.1"},
        {"Content-Type", "application/json"},
        {"Accept", "application/json"},
        {"Authorization", s_jwt_sig_good},
        {"MCP-Session-Id", valid_sid},
    };
    static fake_req_ctx_t ctx;
    reset_side_effect_counters();
    TEST_ASSERT_EQUAL(ESP_OK, invoke_route("/mcp", HTTP_POST, post_hdrs, 5,
                                           "{\"jsonrpc\":\"2.0\",\"id\":31,\"method\":\"tools/call\","
                                           "\"params\":{\"name\":\"ping_tool\",\"arguments\":{}}}",
                                           ESP_OK, &ctx));
    TEST_ASSERT_EQUAL_INT(1, ctx.send_calls);
    TEST_ASSERT_EQUAL_INT(1, s_tool_calls);
    TEST_ASSERT_TRUE(s_last_ctx_authenticated);
    TEST_ASSERT_EQUAL_STRING("jwt-sig-alice", s_last_ctx_subject);
    TEST_ASSERT_NOT_NULL(strstr(ctx.body, "tool-ok"));

    teardown_server();
}
#endif

#if !CONFIG_MCP_HTTP_AUTH_ENABLE
static void test_auth_off_anonymous_passthrough(void)
{
    setup_server();
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_mcp_mgr_set_server_bearer_token(s_mgr, "test-token"));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_mcp_mgr_clear_server_bearer_token(s_mgr));
    char valid_sid[64] = {0};
    create_initialized_session(NULL, "2025-03-26", valid_sid);

    static fake_req_ctx_t ctx;

    /* Anonymous HEAD */
    const kv_t head_hdrs[] = {{"Host", "127.0.0.1"}};
    TEST_ASSERT_EQUAL(ESP_OK, invoke_route("/mcp", HTTP_HEAD, head_hdrs, 1, NULL, ESP_OK, &ctx));
    TEST_ASSERT_EQUAL_INT(1, ctx.send_calls);
    TEST_ASSERT_EQUAL_STRING("204 No Content", ctx.last_status);

    /* Anonymous GET SSE reaches async stream begin */
    const kv_t get_hdrs[] = {
        {"Host", "127.0.0.1"},
        {"Accept", "text/event-stream"},
        {"MCP-Session-Id", valid_sid},
    };
    reset_side_effect_counters();
    (void)invoke_route("/mcp", HTTP_GET, get_hdrs, 3, NULL, ESP_OK, &ctx);
    TEST_ASSERT_EQUAL_INT(1, ctx.async_begin_calls);

    /* Anonymous POST tools/call passes through with subject "anonymous" */
    const kv_t post_hdrs[] = {
        {"Host", "127.0.0.1"},
        {"Content-Type", "application/json"},
        {"Accept", "application/json"},
        {"MCP-Session-Id", valid_sid},
    };
    reset_side_effect_counters();
    TEST_ASSERT_EQUAL(ESP_OK, invoke_route("/mcp", HTTP_POST, post_hdrs, 4,
                                           "{\"jsonrpc\":\"2.0\",\"id\":40,\"method\":\"tools/call\","
                                           "\"params\":{\"name\":\"ping_tool\",\"arguments\":{}}}",
                                           ESP_OK, &ctx));
    TEST_ASSERT_EQUAL_INT(1, ctx.send_calls);
    TEST_ASSERT_EQUAL_INT(1, s_tool_calls);
    TEST_ASSERT_TRUE(s_last_ctx_authenticated);
    TEST_ASSERT_EQUAL_STRING("anonymous", s_last_ctx_subject);
    TEST_ASSERT_NOT_NULL(strstr(ctx.body, "tool-ok"));

    /* Anonymous legacy SSE POST executes tool */
    const kv_t sse_hdrs[] = {
        {"Host", "127.0.0.1"},
        {"Content-Type", "application/json"},
        {"MCP-Session-Id", valid_sid},
    };
    reset_side_effect_counters();
    TEST_ASSERT_EQUAL(ESP_OK, invoke_route("/mcp_sse", HTTP_POST, sse_hdrs, 3,
                                           "{\"jsonrpc\":\"2.0\",\"id\":41,\"method\":\"tools/call\","
                                           "\"params\":{\"name\":\"ping_tool\",\"arguments\":{}}}",
                                           ESP_OK, &ctx));
    TEST_ASSERT_EQUAL_INT(1, s_mgr_req_handle_calls);
    TEST_ASSERT_EQUAL_INT(1, s_tool_calls);

    /* Anonymous DELETE removes session */
    const kv_t del_hdrs[] = {
        {"Host", "127.0.0.1"},
        {"MCP-Session-Id", valid_sid},
    };
    reset_side_effect_counters();
    TEST_ASSERT_EQUAL(ESP_OK, invoke_route("/mcp", HTTP_DELETE, del_hdrs, 2, NULL, ESP_OK, &ctx));
    TEST_ASSERT_EQUAL_INT(1, ctx.send_calls);
    TEST_ASSERT_EQUAL_STRING(HTTPD_200, ctx.last_status);
    TEST_ASSERT_EQUAL_INT(1, s_mgr_clear_session_calls);

    teardown_server();
}
#endif

#if CONFIG_MCP_HTTP_AUTH_ENABLE && !CONFIG_MCP_HTTP_AUTH_JWT_VERIFY_ENABLE
#define INITIAL_AUTH "Bearer " CONFIG_MCP_HTTP_AUTH_BEARER_TOKEN
#define ROTATED_TOKEN "rotated-fixture-token"
#define ROTATED_AUTH "Bearer " ROTATED_TOKEN

static const char s_runtime_initialize[] =
    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
    "\"params\":{\"protocolVersion\":\"2025-03-26\",\"capabilities\":{},"
    "\"clientInfo\":{\"name\":\"runtime-test\",\"version\":\"1.0\"}}}";
static const char s_runtime_tools[] = "{\"jsonrpc\":\"2.0\",\"id\":23,\"method\":\"tools/list\"}";

static const fake_req_ctx_t *runtime_head(const char *auth)
{
    static fake_req_ctx_t ctx;
    const kv_t headers[] = {{"Host", "127.0.0.1"}, {"Authorization", auth}};
    reset_side_effect_counters();
    TEST_ASSERT_EQUAL(ESP_OK, invoke_route("/mcp", HTTP_HEAD, headers, auth ? 2 : 1, NULL, ESP_OK, &ctx));
    return &ctx;
}

static void expect_runtime_head(const char *auth, const char *status)
{
    const fake_req_ctx_t *ctx = runtime_head(auth);
    TEST_ASSERT_EQUAL_STRING(status, ctx->last_status);
    TEST_ASSERT_EQUAL_STRING("", ctx->body);
    if (strcmp(status, "204 No Content") == 0) {
        TEST_ASSERT_EQUAL_INT(1, ctx->send_calls);
        TEST_ASSERT_NULL(find_resp_hdr(ctx, "MCP-Session-Id"));
    } else {
        assert_zero_side_effects(ctx);
    }
}

static void runtime_post(const char *auth, const char *sid, const char *body, fake_req_ctx_t *ctx)
{
    const kv_t headers[] = {
        {"Host", "127.0.0.1"}, {"Authorization", auth}, {"Content-Type", "application/json"},
        {"Accept", "application/json"}, {"MCP-Session-Id", sid},
    };
    invoke_route("/mcp", HTTP_POST, headers, sid ? 5 : 4, body, ESP_OK, ctx);
}

static void test_runtime_token_auth_and_session_atomicity(void)
{
    setup_server();
    expect_runtime_head(INITIAL_AUTH, "204 No Content");
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_set_server_bearer_token(s_mgr, ROTATED_TOKEN));
    expect_runtime_head(INITIAL_AUTH, "403 Forbidden");
    expect_runtime_head(ROTATED_AUTH, "204 No Content");
    puts("HEAD rotation: old -> 403 Forbidden, new -> 204 No Content");

    char token[ESP_MCP_SERVER_BEARER_TOKEN_MAX_LEN + 2];
    memset(token, 'a', sizeof(token));
    token[sizeof(token) - 2] = '\0';
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_set_server_bearer_token(s_mgr, token));
    char auth[sizeof(token) + sizeof("Bearer ")];
    snprintf(auth, sizeof(auth), "Bearer %s", token);
    char sid[64];
    create_initialized_session(auth, "2025-03-26", sid);

    memset(token, 'b', sizeof(token) - 1);
    token[sizeof(token) - 1] = '\0';
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE, esp_mcp_mgr_set_server_bearer_token(s_mgr, token));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_mcp_mgr_set_server_bearer_token(s_mgr, ""));
    expect_runtime_head(auth, "204 No Content");
    static fake_req_ctx_t ctx;
    runtime_post(auth, sid, s_runtime_tools, &ctx);
    TEST_ASSERT_NOT_NULL(strstr(ctx.body, "ping_tool"));

    char wrong[sizeof(auth) + 1];
    snprintf(wrong, sizeof(wrong), "%sx", auth);
    expect_runtime_head(wrong, "403 Forbidden");
    strcpy(wrong, auth);
    wrong[strlen(wrong) - 1] = 'c';
    expect_runtime_head(wrong, "403 Forbidden");
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_clear_server_bearer_token(s_mgr));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_clear_server_bearer_token(s_mgr));
    expect_runtime_head(auth, "403 Forbidden");
    expect_runtime_head(INITIAL_AUTH, "403 Forbidden");
    expect_runtime_head(NULL, "401 Unauthorized");

    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_set_server_bearer_token(s_mgr, "r"));
    expect_runtime_head("Bearer r", "204 No Content");
    runtime_post("Bearer r", sid, s_runtime_tools, &ctx);
    TEST_ASSERT_EQUAL(HTTPD_404_NOT_FOUND, ctx.last_err_code);
#if !CONFIG_MCP_HTTP_SSE_ENABLE
    const kv_t get_headers[] = {{"Host", "127.0.0.1"}, {"Authorization", "Bearer r"}};
    invoke_route("/mcp", HTTP_GET, get_headers, 2, NULL, ESP_OK, &ctx);
    TEST_ASSERT_EQUAL_STRING("405 Method Not Allowed", ctx.last_status);
    TEST_ASSERT_EQUAL_INT(0, ctx.async_begin_calls);
    const kv_t post_headers[] = {
        {"Host", "127.0.0.1"}, {"Authorization", "Bearer r"},
        {"Content-Type", "application/json"}, {"Accept", "text/event-stream"},
    };
    invoke_route("/mcp", HTTP_POST, post_headers, 4, s_runtime_initialize, ESP_OK, &ctx);
    TEST_ASSERT_EQUAL_STRING("406 Not Acceptable", ctx.last_status);
    TEST_ASSERT_EQUAL_INT(0, ctx.async_begin_calls);
    TEST_ASSERT_NULL(find_handler("/mcp_sse", HTTP_GET));
    TEST_ASSERT_NULL(find_handler("/mcp_sse", HTTP_POST));
#endif
    teardown_server();
    setup_server();
    expect_runtime_head(INITIAL_AUTH, "204 No Content");
    teardown_server();
}

#if CONFIG_MCP_HTTP_AUTH_SCOPE_ENABLE
static void test_runtime_rejects_reserved_scope_token(void)
{
    const char *low_auth = "Bearer " CONFIG_MCP_HTTP_AUTH_LOW_SCOPE_TOKEN;
    setup_server();
    char sid[64];
    create_initialized_session(INITIAL_AUTH, "2025-03-26", sid);
    esp_err_t result = esp_mcp_mgr_set_server_bearer_token(s_mgr, CONFIG_MCP_HTTP_AUTH_LOW_SCOPE_TOKEN);
    printf("Reserved low-scope token setter returned %s\n", esp_err_to_name(result));
    if (result != ESP_ERR_INVALID_ARG) {
        teardown_server();
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, result);
    }
    expect_runtime_head(INITIAL_AUTH, "204 No Content");
    static fake_req_ctx_t ctx;
    runtime_post(INITIAL_AUTH, sid, s_runtime_tools, &ctx);
    TEST_ASSERT_NOT_NULL(strstr(ctx.body, "ping_tool"));
    runtime_post(low_auth, sid, s_runtime_tools, &ctx);
    TEST_ASSERT_EQUAL_STRING("403 Forbidden", ctx.last_status);
    TEST_ASSERT_NOT_NULL(strstr(ctx.body, "\"reason\":\"scope_insufficient\""));

    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_clear_server_bearer_token(s_mgr));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_mcp_mgr_set_server_bearer_token(s_mgr, CONFIG_MCP_HTTP_AUTH_LOW_SCOPE_TOKEN));
    expect_runtime_head(INITIAL_AUTH, "403 Forbidden");
    teardown_server();
}
#endif

static void verify_retired_initialize_cleanup(const char *rotation_point)
{
    static fake_req_ctx_t ctx;
    s_injected_update_result = ESP_FAIL;
    runtime_post(INITIAL_AUTH, NULL, s_runtime_initialize, &ctx);
    TEST_ASSERT_EQUAL(ESP_OK, s_injected_update_result);
    TEST_ASSERT_NOT_NULL(strstr(ctx.body, "\"serverInfo\""));
    const char *header = find_resp_hdr(&ctx, "MCP-Session-Id");
    TEST_ASSERT_NOT_NULL(header);
    char sid[64];
    snprintf(sid, sizeof(sid), "%s", header);

    uint8_t *response = NULL;
    uint16_t response_len = 0;
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_set_request_context(s_engine, sid, "bearer", true));
    esp_mcp_handle_message(s_engine, (const uint8_t *)s_runtime_tools, strlen(s_runtime_tools), &response, &response_len);
    TEST_ASSERT_NOT_NULL(response);
    bool engine_session_cleared = strstr((const char *)response, "initialize must be first interaction") != NULL;
    printf("Rotation %s: initialize completed; engine tools/list -> %s\n", rotation_point, (const char *)response);
    esp_mcp_mgr_req_destroy_response(s_mgr, response);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_set_request_context(s_engine, NULL, NULL, false));
    runtime_post(ROTATED_AUTH, sid, s_runtime_tools, &ctx);
    httpd_err_code_t reuse_error = ctx.last_err_code;
    printf("Rotation %s: reuse of retired HTTP session -> %s\n", rotation_point,
           reuse_error == HTTPD_404_NOT_FOUND ? "404 Not Found" : "expected 404 Not Found");
    teardown_server();
    TEST_ASSERT_EQUAL(HTTPD_404_NOT_FOUND, reuse_error);
    TEST_ASSERT_TRUE_MESSAGE(engine_session_cleared, "Retired engine session must require initialize");
}

static void test_admitted_initialize_cleans_transient_session(void)
{
    setup_server();
    s_rotate_on_protocol_header = ROTATED_TOKEN;
    verify_retired_initialize_cleanup("before session registration");
}

static void test_admitted_initialize_cleans_session_retired_during_body_read(void)
{
    setup_server();
    s_rotate_on_body_read = ROTATED_TOKEN;
    verify_retired_initialize_cleanup("during body read");
}

typedef struct {
    const char *token;
    esp_err_t result;
} validator_bearer_update_t;

static esp_err_t update_bearer_in_validator(const esp_mcp_request_context_t *context, void *user_ctx)
{
    (void)context;
    validator_bearer_update_t *update = user_ctx;
    update->result = update->token ? esp_mcp_mgr_set_server_bearer_token(s_mgr, update->token)
                     : esp_mcp_mgr_clear_server_bearer_token(s_mgr);
    return ESP_OK;
}

static void verify_bearer_update_rejected_in_validator(const char *token)
{
    setup_server();
    validator_bearer_update_t update = {.token = token, .result = ESP_FAIL};
    esp_mcp_tool_t *tool = esp_mcp_tool_create("credential_tool", "credential test", test_tool_cb);
    TEST_ASSERT_NOT_NULL(tool);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_tool_set_request_validator(tool, update_bearer_in_validator, &update));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_add_tool(s_engine, tool));

    char sid[64];
    create_initialized_session(INITIAL_AUTH, "2025-03-26", sid);
    expect_runtime_head(INITIAL_AUTH, "204 No Content");
    expect_runtime_head(ROTATED_AUTH, "403 Forbidden");
    static fake_req_ctx_t ctx;
    runtime_post(INITIAL_AUTH, sid, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"credential_tool\",\"arguments\":{}}}", &ctx);
    TEST_ASSERT_NOT_NULL(strstr(ctx.body, "tool-ok"));

    runtime_post(INITIAL_AUTH, sid, s_runtime_tools, &ctx);
    bool session_usable = strstr(ctx.body, "credential_tool") != NULL;
    char old_status[sizeof(ctx.last_status)];
    snprintf(old_status, sizeof(old_status), "%s", runtime_head(INITIAL_AUTH)->last_status);
    const char *new_status = runtime_head(ROTATED_AUTH)->last_status;
    printf("Validator %s -> %s; original credential -> %s; replacement -> %s; existing session -> %s\n",
           token ? "set" : "clear", esp_err_to_name(update.result), old_status, new_status,
           session_usable ? "tools/list succeeded" : "tools/list rejected");
    teardown_server();
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, update.result);
    TEST_ASSERT_EQUAL_STRING("204 No Content", old_status);
    TEST_ASSERT_EQUAL_STRING("403 Forbidden", new_status);
    TEST_ASSERT_TRUE(session_usable);
}

static void test_sync_validator_cannot_rotate_bearer_token(void)
{
    verify_bearer_update_rejected_in_validator(ROTATED_TOKEN);
}

static void test_sync_validator_cannot_clear_bearer_token(void)
{
    verify_bearer_update_rejected_in_validator(NULL);
}

static void test_runtime_updates_remove_subscriptions_without_allocating(void)
{
    setup_server();
    esp_mcp_resource_t *resource = esp_mcp_resource_create("test://resource", "resource", NULL, NULL, NULL, NULL, NULL);
    TEST_ASSERT_NOT_NULL(resource);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_add_resource(s_engine, resource));

    for (unsigned clear = 0; clear < 2; ++clear) {
        const char *auth = clear ? ROTATED_AUTH : INITIAL_AUTH;
        for (unsigned session = 0; session < 2; ++session) {
            char sid[64];
            create_initialized_session(auth, "2025-03-26", sid);
            static fake_req_ctx_t ctx;
            runtime_post(auth, sid, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"resources/subscribe\","
                         "\"params\":{\"uri\":\"test://resource\"}}", &ctx);
            TEST_ASSERT_NOT_NULL(strstr(ctx.body, "\"result\":{}"));
        }
        unsigned notifications = 0;
        s_resource_updates = &notifications;
        esp_err_t remove_result = esp_mcp_remove_resource(s_engine, resource);
        s_resource_updates = NULL;
        TEST_ASSERT_EQUAL(ESP_OK, remove_result);
        TEST_ASSERT_EQUAL_UINT(2, notifications);
        TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_add_resource(s_engine, resource));

        s_allocations = 0;
        s_measure_allocations = true;
        esp_err_t update_result = clear ? esp_mcp_mgr_clear_server_bearer_token(s_mgr)
                                  : esp_mcp_mgr_set_server_bearer_token(s_mgr, ROTATED_TOKEN);
        s_measure_allocations = false;
        TEST_ASSERT_EQUAL(ESP_OK, update_result);
        TEST_ASSERT_EQUAL_UINT(0, s_allocations);
        notifications = 0;
        s_resource_updates = &notifications;
        remove_result = esp_mcp_remove_resource(s_engine, resource);
        s_resource_updates = NULL;
        TEST_ASSERT_EQUAL(ESP_OK, remove_result);
        TEST_ASSERT_EQUAL_UINT(0, notifications);
        TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_add_resource(s_engine, resource));
    }
    teardown_server();
}

static void write_runtime_request(int fd, uint16_t port, const char *path, const char *method,
                                  const char *accept, const char *auth, const char *sid,
                                  const char *last_id, const char *body)
{
    char req[1024];
    int len = snprintf(req, sizeof(req),
                       "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nAuthorization: %s\r\n"
                       "Accept: %s\r\nContent-Type: application/json\r\n"
                       "%s%s%s%s%s%sContent-Length: %zu\r\n\r\n%s",
                       method, path, port, auth, accept,
                       sid ? "MCP-Session-Id: " : "", sid ? sid : "", sid ? "\r\n" : "",
                       last_id ? "Last-Event-ID: " : "", last_id ? last_id : "", last_id ? "\r\n" : "",
                       body ? strlen(body) : 0, body ? body : "");
    TEST_ASSERT_TRUE(len > 0 && len < sizeof(req));
    tcp_send_all(fd, req, (size_t)len);
}

static int send_runtime_request(uint16_t port, const char *method, const char *auth, const char *sid,
                                const char *last_id, const char *body, char headers[1024])
{
    int fd = connect_loopback(port);
    write_runtime_request(fd, port, "/mcp", method,
                          strcmp(method, "GET") == 0 ? "text/event-stream" : "application/json",
                          auth, sid, last_id, body);
    TEST_ASSERT_TRUE(tcp_read_headers_exact(fd, headers, 1024, 2000) > 0);
    return fd;
}

static void expect_tcp_head(uint16_t port, const char *auth, const char *status)
{
    char headers[1024];
    close(send_runtime_request(port, "HEAD", auth, NULL, NULL, NULL, headers));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, status), headers);
}

static uint16_t start_other_runtime_instance(esp_mcp_t **engine, esp_mcp_mgr_handle_t *manager)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = pick_free_loopback_port();
    cfg.ctrl_port = pick_free_loopback_port();
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_create(engine));
    esp_mcp_mgr_config_t config = {.transport = esp_mcp_transport_http_server, .config = &cfg, .instance = *engine};
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_init(config, manager));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_start(*manager));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_register_endpoint(*manager, "mcp", NULL));
    return cfg.server_port;
}

static void stop_other_runtime_instance(esp_mcp_t *engine, esp_mcp_mgr_handle_t manager)
{
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_stop(manager));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_deinit(manager));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_destroy(engine));
}

static void test_running_instances_use_separate_tokens(void)
{
    uint16_t a = start_real_httpd_server();
    esp_mcp_t *engine_b = NULL;
    esp_mcp_mgr_handle_t manager_b = 0;
    uint16_t b = start_other_runtime_instance(&engine_b, &manager_b);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_set_server_bearer_token(manager_b, "second-instance"));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_set_server_bearer_token(s_mgr, ROTATED_TOKEN));
    expect_tcp_head(a, ROTATED_AUTH, "204 No Content");
    expect_tcp_head(a, "Bearer second-instance", "403 Forbidden");
    expect_tcp_head(b, "Bearer second-instance", "204 No Content");
    expect_tcp_head(b, ROTATED_AUTH, "403 Forbidden");
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_clear_server_bearer_token(s_mgr));
    expect_tcp_head(a, ROTATED_AUTH, "403 Forbidden");
    expect_tcp_head(b, "Bearer second-instance", "204 No Content");

    stop_other_runtime_instance(engine_b, manager_b);
    stop_real_httpd_server();
}

static void read_runtime_session_id(const char *headers, char sid[64])
{
    const char *header = strstr(headers, "MCP-Session-Id: ");
    TEST_ASSERT_NOT_NULL(header);
    TEST_ASSERT_EQUAL_INT(1, sscanf(header, "MCP-Session-Id: %63s", sid));
}

static void notify_tcp_session_initialized(uint16_t port, const char *auth, const char *sid)
{
    char headers[1024];
    close(send_runtime_request(port, "POST", auth, sid, NULL,
                               "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}", headers));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "202 Accepted"), headers);
}

static void initialize_tcp_session(uint16_t port, const char *auth, char sid[64])
{
    char headers[1024];
    close(send_runtime_request(port, "POST", auth, NULL, NULL, s_runtime_initialize, headers));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "200 OK"), headers);
    read_runtime_session_id(headers, sid);
    notify_tcp_session_initialized(port, auth, sid);
}

static void expect_tcp_tools_list(uint16_t port, const char *auth, const char *sid, unsigned request_id)
{
    char request[80];
    snprintf(request, sizeof(request), "{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"tools/list\"}", request_id);
    char headers[1024];
    int fd = send_runtime_request(port, "POST", auth, sid, NULL, request, headers);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "200 OK"), headers);

    char body[1024];
    long length;
    TEST_ASSERT_TRUE(parse_content_length_hdr(headers, &length));
    TEST_ASSERT_TRUE(length > 0 && length < (long)sizeof(body));
    int64_t deadline = test_wall_clock_us() + 2000000;
    size_t received = 0;
    while (received < (size_t)length) {
        TEST_ASSERT_EQUAL_INT(0, tcp_wait_ready(fd, POLLIN, deadline, NULL));
        ssize_t count = recv(fd, body + received, (size_t)length - received, 0);
        TEST_ASSERT_TRUE(count > 0);
        received += (size_t)count;
    }
    close(fd);
    body[received] = '\0';
    char response_id[32];
    snprintf(response_id, sizeof(response_id), "\"id\":%u,", request_id);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(body, response_id), body);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(body, "\"result\":{\"tools\":"), body);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(body, "\"name\":\"ping_tool\""), body);
}

#if !CONFIG_MCP_HTTP_AUTH_SCOPE_ENABLE || CONFIG_MCP_HTTP_SSE_ENABLE
static const struct {
    const char *token;
    const char *description;
} s_malformed_runtime_tokens[] = {
    {"syntax-fixture\n", "trailing LF"},
    {"syntax-fixture\r", "lone CR"},
    {"syntax-fixture\r\n", "CRLF"},
    {"syntax fixture", "embedded space"},
    {"syntax\tfixture", "tab"},
    {" syntax-fixture", "leading space"},
    {"syntax-fixture ", "trailing space"},
    {"syntax:fixture", "colon"},
    {"syntax@fixture", "at sign"},
    {"syntax-\x80", "non-ASCII byte"},
    {"=", "padding only"},
    {"=syntax-fixture", "leading padding"},
    {"syntax=fixture1", "data after padding"},
};
#endif

#if !CONFIG_MCP_HTTP_AUTH_SCOPE_ENABLE
static void test_runtime_token_rejects_malformed_syntax(void)
{
    uint16_t port = start_real_httpd_server();
    for (unsigned i = 0; i < sizeof(s_malformed_runtime_tokens) / sizeof(s_malformed_runtime_tokens[0]); ++i) {
        char sid[64];
        initialize_tcp_session(port, INITIAL_AUTH, sid);
        TEST_ASSERT_EQUAL_MESSAGE(ESP_ERR_INVALID_ARG,
                                  esp_mcp_mgr_set_server_bearer_token(s_mgr, s_malformed_runtime_tokens[i].token),
                                  s_malformed_runtime_tokens[i].description);
        expect_tcp_head(port, INITIAL_AUTH, "204 No Content");
        expect_tcp_tools_list(port, INITIAL_AUTH, sid, 100 + i);
    }

    char token[ESP_MCP_SERVER_BEARER_TOKEN_MAX_LEN + 2];
    memset(token, 'a', sizeof(token) - 1);
    token[sizeof(token) - 1] = '\0';
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_mcp_mgr_set_server_bearer_token(s_mgr, ""));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE, esp_mcp_mgr_set_server_bearer_token(s_mgr, token));
    token[0] = ':';
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE, esp_mcp_mgr_set_server_bearer_token(s_mgr, token));
    token[0] = 'a';
    token[sizeof(token) - 2] = '\0';
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_set_server_bearer_token(s_mgr, token));
    stop_real_httpd_server();
}
#endif

static void test_runtime_token_rotates_with_valid_syntax(void)
{
    uint16_t port = start_real_httpd_server();
    char max_auth[sizeof("Bearer ") + ESP_MCP_SERVER_BEARER_TOKEN_MAX_LEN] = "Bearer ";
    memset(max_auth + sizeof("Bearer ") - 1, 'Z', ESP_MCP_SERVER_BEARER_TOKEN_MAX_LEN);
    const char *const authorizations[] = {
        "Bearer r", "Bearer aZ0-._~+/", "Bearer padded=", "Bearer padded==", "Bearer padded===", max_auth,
    };
    char sid[64];
    const char *old_auth = INITIAL_AUTH;
    initialize_tcp_session(port, old_auth, sid);
    for (unsigned i = 0; i < sizeof(authorizations) / sizeof(authorizations[0]); ++i) {
        const char *auth = authorizations[i];
        TEST_ASSERT_EQUAL_MESSAGE(ESP_OK, esp_mcp_mgr_set_server_bearer_token(s_mgr, auth + sizeof("Bearer ") - 1), auth);
        expect_tcp_head(port, old_auth, "403 Forbidden");
        expect_tcp_head(port, auth, "204 No Content");
        char headers[1024];
        close(send_runtime_request(port, "POST", auth, sid, NULL, s_runtime_tools, headers));
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "404 Not Found"), headers);
        initialize_tcp_session(port, auth, sid);
        expect_tcp_tools_list(port, auth, sid, 300 + i);
        old_auth = auth;
    }
    stop_real_httpd_server();
}

#if CONFIG_MCP_HTTP_SSE_ENABLE
static void emit_runtime_event(const char *sid, const char *marker)
{
    char message[128];
    snprintf(message, sizeof(message), "{\"jsonrpc\":\"2.0\",\"method\":\"%s\"}", marker);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_emit_message(s_mgr, sid, message));
}

static void wait_runtime_event(int fd, const char *marker, char buffer[2048])
{
    int64_t deadline = test_wall_clock_us() + 2000000;
    size_t size = 0;
    do {
        TEST_ASSERT_EQUAL_INT(0, tcp_wait_ready(fd, POLLIN, deadline, NULL));
        ssize_t received = recv(fd, buffer + size, 2047 - size, 0);
        TEST_ASSERT_TRUE(received > 0);
        size += (size_t)received;
        buffer[size] = '\0';
    } while (!strstr(buffer, marker));
}

typedef enum {
    MAINT_GET,
    MAINT_LEGACY_GET,
    MAINT_POST,
} maintenance_entry_t;

static const char *const s_entry_names[] = {"GET", "legacy GET", "initialize POST"};

static int connect_maintenance_stream(uint16_t port, maintenance_entry_t entry, const char *auth,
                                      const char *sid, const char *cursor)
{
    int fd = connect_loopback(port);
    write_runtime_request(fd, port, entry == MAINT_LEGACY_GET ? "/mcp_sse" : "/mcp",
                          entry == MAINT_POST ? "POST" : "GET", "text/event-stream", auth, sid,
                          cursor, entry == MAINT_POST ? s_runtime_initialize : NULL);
    return fd;
}

static void expect_busy_update(const char *phase)
{
    esp_err_t set_result = esp_mcp_mgr_set_server_bearer_token(s_mgr, "busy-maintenance-fixture");
    esp_err_t clear_result = esp_mcp_mgr_clear_server_bearer_token(s_mgr);
    printf("Maintenance %s: set=%s clear=%s\n", phase,
           esp_err_to_name(set_result), esp_err_to_name(clear_result));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, set_result);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, clear_result);
}

static void assert_reserved_update_results(const maintenance_probe_t *probe)
{
    printf("Reserved before native begin: set=%s clear=%s\n",
           esp_err_to_name(probe->set_before_begin), esp_err_to_name(probe->clear_before_begin));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, probe->set_before_begin);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, probe->clear_before_begin);
    if (probe->begins) {
        printf("Reserved after native begin: set=%s clear=%s\n",
               esp_err_to_name(probe->set_after_begin), esp_err_to_name(probe->clear_after_begin));
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, probe->set_after_begin);
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, probe->clear_after_begin);
    }
}

static void finish_maintenance_stream(int fd, const char *sid, maintenance_probe_t *probe)
{
    s_async_completing = xSemaphoreCreateBinary();
    SemaphoreHandle_t allow_native_complete = xSemaphoreCreateBinary();
    probe->native_complete_done = xSemaphoreCreateBinary();
    probe->allow_complete_return = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(s_async_completing);
    TEST_ASSERT_NOT_NULL(allow_native_complete);
    TEST_ASSERT_NOT_NULL(probe->native_complete_done);
    TEST_ASSERT_NOT_NULL(probe->allow_complete_return);
    s_allow_async_complete = allow_native_complete;

    /* Model the next write failure after an ordinary subscriber disconnect. */
    probe->fail_stream_write = true;
    close(fd);
    emit_runtime_event(sid, "finish-stream");
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(s_async_completing, pdMS_TO_TICKS(2500)));
    TEST_ASSERT_EQUAL_UINT(0, probe->custom_closes);
    TEST_ASSERT_EQUAL_UINT(0, probe->user_releases);
    TEST_ASSERT_EQUAL_UINT(0, probe->transport_releases);
    expect_busy_update("worker waiting to complete");
    s_allow_async_complete = NULL;
    xSemaphoreGive(allow_native_complete);

    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(probe->native_complete_done, pdMS_TO_TICKS(2500)));
    expect_busy_update("native complete done, SDK call still in progress");
    TEST_ASSERT_EQUAL_UINT(0, probe->close_submissions);
    xSemaphoreGive(probe->allow_complete_return);
    /* The caller waits for SDK completion before disposing of the probe and gates. */
    vSemaphoreDelete(allow_native_complete);
    vSemaphoreDelete(s_async_completing);
    s_async_completing = NULL;
}

static void retry_maintenance_update(bool clear, const char *token)
{
    int64_t deadline = test_wall_clock_us() + 2000000;
    esp_err_t ret;
    do {
        ret = clear ? esp_mcp_mgr_clear_server_bearer_token(s_mgr)
              : esp_mcp_mgr_set_server_bearer_token(s_mgr, token);
        if (ret != ESP_ERR_INVALID_STATE) {
            break;
        }
        vTaskDelay(1);
    } while (test_wall_clock_us() < deadline);
    printf("Maintenance retry after handback: %s\n", esp_err_to_name(ret));
    TEST_ASSERT_EQUAL(ESP_OK, ret);
}

static void test_runtime_token_checks_syntax_before_sse_busy(void)
{
    uint16_t port = start_real_httpd_server();
    char sid[64];
    initialize_tcp_session(port, INITIAL_AUTH, sid);
    maintenance_probe_t probe = {0};
    s_maintenance_probe = &probe;
    char headers[1024];
    int fd = send_runtime_request(port, "GET", INITIAL_AUTH, sid, NULL, NULL, headers);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "text/event-stream"), headers);
    char stream[2048];
    wait_runtime_event(fd, "\ndata:\n\n", stream);

    char previous_event_id[64] = "";
    for (unsigned i = 0; i < sizeof(s_malformed_runtime_tokens) / sizeof(s_malformed_runtime_tokens[0]); ++i) {
        TEST_ASSERT_EQUAL_MESSAGE(ESP_ERR_INVALID_ARG,
                                  esp_mcp_mgr_set_server_bearer_token(s_mgr, s_malformed_runtime_tokens[i].token),
                                  s_malformed_runtime_tokens[i].description);
        expect_tcp_head(port, INITIAL_AUTH, "204 No Content");
        expect_tcp_tools_list(port, INITIAL_AUTH, sid, 200 + i);

        char marker[32], event_data[100];
        snprintf(marker, sizeof(marker), "token-syntax-%u", i);
        snprintf(event_data, sizeof(event_data), "data: {\"jsonrpc\":\"2.0\",\"method\":\"%s\"}\n", marker);
        emit_runtime_event(sid, marker);
        wait_runtime_event(fd, event_data, stream);
        const char *id = strstr(stream, "id: ");
        TEST_ASSERT_NOT_NULL(id);
        char event_id[64];
        TEST_ASSERT_EQUAL_INT(1, sscanf(id, "id: %63s", event_id));
        TEST_ASSERT_TRUE(strcmp(previous_event_id, event_id) != 0);
        strcpy(previous_event_id, event_id);
    }
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_mcp_mgr_set_server_bearer_token(s_mgr, ROTATED_TOKEN));

    finish_maintenance_stream(fd, sid, &probe);
    retry_maintenance_update(false, ROTATED_TOKEN);
    s_maintenance_probe = NULL;
    vSemaphoreDelete(probe.native_complete_done);
    vSemaphoreDelete(probe.allow_complete_return);
    stop_real_httpd_server();
}

static void count_custom_release(void *ctx)
{
    atomic_fetch_add((atomic_uint *)ctx, 1);
}

static esp_err_t maintenance_custom_open(httpd_handle_t server, int fd)
{
    esp_err_t ret = test_custom_transport_open_fn(server, fd);
    maintenance_probe_t *probe = s_maintenance_probe;
    if (ret == ESP_OK && probe && atomic_exchange(&probe->track_next_connection, false)) {
        httpd_sess_set_ctx(server, fd, &probe->user_releases, count_custom_release);
        httpd_sess_set_transport_ctx(server, fd, &probe->transport_releases, count_custom_release);
    }
    return ret;
}

static void maintenance_custom_close(httpd_handle_t server, int fd)
{
    maintenance_probe_t *probe = s_maintenance_probe;
    if (probe && httpd_sess_get_transport_ctx(server, fd) == &probe->transport_releases) {
        probe->contexts_preserved = httpd_sess_get_ctx(server, fd) == &probe->user_releases &&
                                    probe->user_releases == 0 && probe->transport_releases == 0;
        probe->custom_closes++;
    }
    close(fd);
}

static void verify_maintenance_busy(maintenance_entry_t entry)
{
    bool custom = entry == MAINT_LEGACY_GET;
    uint16_t port = custom ? start_real_httpd_server_ex(maintenance_custom_open, maintenance_custom_close)
                    : start_real_httpd_server();
    char sid[64] = {0};
    if (entry != MAINT_POST) {
        initialize_tcp_session(port, INITIAL_AUTH, sid);
    }

    maintenance_probe_t probe = {.check_busy = true, .fail_notification = custom, .track_next_connection = custom};
    s_maintenance_probe = &probe;
    int fd = connect_maintenance_stream(port, entry, INITIAL_AUTH, sid[0] ? sid : NULL, NULL);
    char headers[1024];
    TEST_ASSERT_TRUE(tcp_read_headers_exact(fd, headers, sizeof(headers), 2000) > 0);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "text/event-stream"), headers);
    if (entry == MAINT_POST) {
        read_runtime_session_id(headers, sid);
        notify_tcp_session_initialized(port, INITIAL_AUTH, sid);
    }
    assert_reserved_update_results(&probe);

    char stream[2048];
    emit_runtime_event(sid, "cursor-event");
    wait_runtime_event(fd, "cursor-event", stream);
    const char *id = strstr(stream, "id: ");
    TEST_ASSERT_NOT_NULL(id);
    char cursor[64];
    TEST_ASSERT_EQUAL_INT(1, sscanf(id, "id: %63s", cursor));

    expect_busy_update(s_entry_names[entry]);
    esp_err_t same_result = strlen(CONFIG_MCP_HTTP_AUTH_BEARER_TOKEN) > ESP_MCP_SERVER_BEARER_TOKEN_MAX_LEN
                            ? ESP_ERR_INVALID_SIZE : ESP_OK;
    TEST_ASSERT_EQUAL(same_result,
                      esp_mcp_mgr_set_server_bearer_token(s_mgr, CONFIG_MCP_HTTP_AUTH_BEARER_TOKEN));
#if CONFIG_MCP_HTTP_AUTH_SCOPE_ENABLE
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_mcp_mgr_set_server_bearer_token(s_mgr, CONFIG_MCP_HTTP_AUTH_LOW_SCOPE_TOKEN));
#endif

    expect_tcp_head(port, INITIAL_AUTH, "204 No Content");
    expect_tcp_head(port, ROTATED_AUTH, "403 Forbidden");
    int other = send_runtime_request(port, "POST", INITIAL_AUTH, sid, NULL, s_runtime_tools, headers);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "200 OK"), headers);
    wait_runtime_event(other, "ping_tool", stream);
    close(other);
    if (custom) {
        unsigned attempts = probe.begin_attempts;
        other = connect_loopback(port);
        write_runtime_request(other, port, "/mcp_sse", "POST", "application/json",
                              INITIAL_AUTH, sid, NULL, "{\"jsonrpc\":\"2.0\",\"id\":24,\"method\":\"tools/list\"}");
        TEST_ASSERT_TRUE(tcp_read_headers_exact(other, headers, sizeof(headers), 2000) > 0);
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "202 Accepted"), headers);
        close(other);
        wait_runtime_event(fd, "ping_tool", stream);
        TEST_ASSERT_EQUAL_UINT(attempts, probe.begin_attempts);
    }
    if (entry == MAINT_GET) {
        esp_mcp_t *other_engine = NULL;
        esp_mcp_mgr_handle_t other_mgr = 0;
        uint16_t other_port = start_other_runtime_instance(&other_engine, &other_mgr);
        TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_set_server_bearer_token(other_mgr, "other-maintenance"));
        expect_tcp_head(other_port, "Bearer other-maintenance", "204 No Content");
        TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_clear_server_bearer_token(other_mgr));
        stop_other_runtime_instance(other_engine, other_mgr);
    }
    emit_runtime_event(sid, "maintenance-replay");
    wait_runtime_event(fd, "maintenance-replay", stream);

    finish_maintenance_stream(fd, sid, &probe);
    maintenance_probe_t replay_probe = {0};
    if (entry == MAINT_GET) {
        s_maintenance_probe = &replay_probe;
        int replay = connect_maintenance_stream(port, entry, INITIAL_AUTH, sid, cursor);
        TEST_ASSERT_TRUE(tcp_read_headers_exact(replay, headers, sizeof(headers), 2000) > 0);
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "text/event-stream"), headers);
        wait_runtime_event(replay, "maintenance-replay", stream);
        finish_maintenance_stream(replay, sid, &replay_probe);
    }

    bool clear = entry == MAINT_POST;
    retry_maintenance_update(clear, ROTATED_TOKEN);
    TEST_ASSERT_EQUAL_UINT(probe.begins, probe.completes);
    TEST_ASSERT_EQUAL_UINT(0, probe.close_submissions);
    expect_tcp_head(port, INITIAL_AUTH, "403 Forbidden");
    if (clear) {
        TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_clear_server_bearer_token(s_mgr));
        expect_tcp_head(port, ROTATED_AUTH, "403 Forbidden");
        TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_set_server_bearer_token(s_mgr, ROTATED_TOKEN));
    }
    expect_tcp_head(port, ROTATED_AUTH, "204 No Content");
    close(send_runtime_request(port, "GET", ROTATED_AUTH, sid, cursor, NULL, headers));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "404 Not Found"), headers);

    if (custom) {
        TEST_ASSERT_TRUE(probe.contexts_preserved);
        TEST_ASSERT_EQUAL_UINT(1, probe.custom_closes);
        TEST_ASSERT_EQUAL_UINT(1, probe.user_releases);
        TEST_ASSERT_EQUAL_UINT(1, probe.transport_releases);
    }
    s_maintenance_probe = NULL;
    vSemaphoreDelete(probe.native_complete_done);
    vSemaphoreDelete(probe.allow_complete_return);
    if (entry == MAINT_GET) {
        TEST_ASSERT_EQUAL_UINT(1, replay_probe.completes);
        vSemaphoreDelete(replay_probe.native_complete_done);
        vSemaphoreDelete(replay_probe.allow_complete_return);

        initialize_tcp_session(port, ROTATED_AUTH, sid);
        maintenance_probe_t new_probe = {0};
        s_maintenance_probe = &new_probe;
        int next = connect_maintenance_stream(port, entry, ROTATED_AUTH, sid, cursor);
        TEST_ASSERT_TRUE(tcp_read_headers_exact(next, headers, sizeof(headers), 2000) > 0);
        TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_set_server_bearer_token(s_mgr, ROTATED_TOKEN));
        emit_runtime_event(sid, "new-generation");
        wait_runtime_event(next, "new-generation", stream);
        TEST_ASSERT_NULL(strstr(stream, "maintenance-replay"));
        finish_maintenance_stream(next, sid, &new_probe);
        retry_maintenance_update(true, NULL);
        s_maintenance_probe = NULL;
        vSemaphoreDelete(new_probe.native_complete_done);
        vSemaphoreDelete(new_probe.allow_complete_return);
    }
    stop_real_httpd_server();
}

static void test_maintenance_waits_for_all_sse_entries(void)
{
    verify_maintenance_busy(MAINT_GET);
    verify_maintenance_busy(MAINT_LEGACY_GET);
    verify_maintenance_busy(MAINT_POST);
}

static void test_maintenance_commit_precedes_old_sse_reservation(void)
{
    uint16_t port = start_real_httpd_server();
    for (maintenance_entry_t entry = MAINT_GET; entry <= MAINT_POST; ++entry) {
        TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_set_server_bearer_token(s_mgr, "old-fixture"));
        char headers[1024];
        int peer = send_runtime_request(port, "HEAD", "Bearer old-fixture", NULL, NULL, NULL, headers);
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "204 No Content"), headers);
        maintenance_probe_t probe = {0};
        s_maintenance_probe = &probe;
        s_injected_update_result = ESP_FAIL;
        s_rotate_on_protocol_header = ROTATED_TOKEN;
        int fd = connect_maintenance_stream(port, entry, "Bearer old-fixture", NULL, NULL);
        TEST_ASSERT_TRUE(tcp_read_headers_exact(fd, headers, sizeof(headers), 2000) > 0);
        close(fd);
        s_maintenance_probe = NULL;
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "403 Forbidden"), headers);
        TEST_ASSERT_EQUAL(ESP_OK, s_injected_update_result);
        TEST_ASSERT_EQUAL_UINT(0, probe.begin_attempts);
        write_runtime_request(peer, port, "/mcp", "HEAD", "application/json", ROTATED_AUTH, NULL, NULL, NULL);
        TEST_ASSERT_TRUE(tcp_read_headers_exact(peer, headers, sizeof(headers), 2000) > 0);
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "204 No Content"), headers);
        close(peer);
        printf("Maintenance committed first (%s): old snapshot skipped native begin\n", s_entry_names[entry]);
    }
    stop_real_httpd_server();
}

static void test_maintenance_releases_failed_sse_reservations(void)
{
    for (maintenance_entry_t entry = MAINT_GET; entry <= MAINT_POST; ++entry) {
        uint16_t port = start_real_httpd_server();
        for (unsigned fail_task = 0; fail_task <= 1; ++fail_task) {
            TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_set_server_bearer_token(s_mgr, "old-fixture"));
            char sid[64] = {0};
            if (entry != MAINT_POST) {
                initialize_tcp_session(port, "Bearer old-fixture", sid);
            }
            maintenance_probe_t probe = {.check_busy = true, .fail_begin = !fail_task, .fail_task = fail_task};
            s_maintenance_probe = &probe;
            int fd = connect_maintenance_stream(port, entry, "Bearer old-fixture", sid[0] ? sid : NULL, NULL);
            char response[1024] = {0};
            bool disconnected = false;
            tcp_read_until_close(fd, response, sizeof(response), 2500, &disconnected, NULL);
            close(fd);
            s_maintenance_probe = NULL;

            TEST_ASSERT_TRUE(disconnected);
            if (!fail_task) {
                TEST_ASSERT_NOT_NULL_MESSAGE(strstr(response, "503 Service Unavailable"), response);
            }
            assert_reserved_update_results(&probe);
            TEST_ASSERT_EQUAL_UINT(1, probe.begin_attempts);
            TEST_ASSERT_EQUAL_UINT(fail_task, probe.begins);
            TEST_ASSERT_EQUAL_UINT(fail_task, probe.completes);
            TEST_ASSERT_EQUAL_UINT(0, probe.close_submissions);
            TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_set_server_bearer_token(s_mgr, ROTATED_TOKEN));
            expect_tcp_head(port, ROTATED_AUTH, "204 No Content");
            printf("Maintenance rollback (%s, %s): begin=%u complete=%u\n", s_entry_names[entry],
                   fail_task ? "task failure" : "begin failure", atomic_load(&probe.begins),
                   atomic_load(&probe.completes));
        }
        stop_real_httpd_server();
    }
}

static void count_listener_release(void *arg)
{
    unsigned *releases = arg;
    (*releases)++;
}

static void test_stop_retries_after_async_timeout_and_listener_failure(void)
{
    unsigned releases = 0;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.global_user_ctx = &releases;
    config.global_user_ctx_free_fn = count_listener_release;
    TEST_ASSERT_EQUAL(ESP_OK, try_start_real_httpd_server(&config));
    char sid[64];
    initialize_tcp_session(config.server_port, INITIAL_AUTH, sid);
    char headers[1024];
    int fd = send_runtime_request(config.server_port, "GET", INITIAL_AUTH, sid, NULL, NULL, headers);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "text/event-stream"), headers);

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_mcp_mgr_deinit(s_mgr));
    /* Resource broadcasts traverse the retained engine binding and reach the open stream. */
    esp_mcp_resource_t *resource = esp_mcp_resource_create("test://binding", "binding", NULL, NULL, NULL, NULL, NULL);
    TEST_ASSERT_NOT_NULL(resource);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_add_resource(s_engine, resource));
    char stream[2048];
    wait_runtime_event(fd, "notifications/resources/list_changed", stream);

    s_async_completing = xSemaphoreCreateBinary();
    s_allow_async_complete = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(s_async_completing);
    TEST_ASSERT_NOT_NULL(s_allow_async_complete);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, esp_mcp_mgr_stop(s_mgr));
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(s_async_completing, 0));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_mcp_mgr_deinit(s_mgr));
    TEST_ASSERT_EQUAL_UINT(0, releases);

    xSemaphoreGive(s_allow_async_complete);
    s_fail_next_httpd_stop = true;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_mcp_mgr_stop(s_mgr));
    TEST_ASSERT_EQUAL_UINT(0, releases);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_mcp_mgr_deinit(s_mgr));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_stop(s_mgr));
    TEST_ASSERT_EQUAL_UINT(1, releases);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_mcp_mgr_stop(s_mgr));
    close(fd);
    stop_real_httpd_server();
    TEST_ASSERT_EQUAL_UINT(1, releases);
    vSemaphoreDelete(s_allow_async_complete);
    vSemaphoreDelete(s_async_completing);
    s_allow_async_complete = NULL;
    s_async_completing = NULL;
}
#endif
#endif

#if CONFIG_MCP_HTTP_AUTH_ENABLE && !CONFIG_MCP_HTTP_AUTH_JWT_VERIFY_ENABLE
typedef struct {
    httpd_config_t config;
    httpd_handle_t server;
    const httpd_uri_t *extra_route;
    unsigned min_uri_handlers;
    unsigned route_limit;
    unsigned starts;
    unsigned stops;
    esp_err_t start_error;
    bool empty_start;
    bool fail_stop;
} listener_fixture_t;

/* Stock HTTPD stands in for the application TLS backend in this Host test. */
static esp_err_t fixture_listener_start(void *ctx, unsigned min_uri_handlers, httpd_handle_t *server)
{
    listener_fixture_t *fixture = ctx;
    fixture->starts++;
    fixture->min_uri_handlers = min_uri_handlers;
    if (*server || fixture->server) {
        return ESP_ERR_INVALID_STATE;
    }
    if (fixture->start_error != ESP_OK || fixture->empty_start) {
        return fixture->start_error;
    }
    httpd_config_t config = fixture->config;
    if (fixture->route_limit) {
        config.max_uri_handlers = fixture->route_limit;
    }
    esp_err_t ret = httpd_start(server, &config);
    if (ret == ESP_OK && fixture->extra_route) {
        ret = httpd_register_uri_handler(*server, fixture->extra_route);
        if (ret != ESP_OK) {
            TEST_ASSERT_EQUAL(ESP_OK, httpd_stop(*server));
            *server = NULL;
        }
    }
    fixture->server = *server;
    return ret;
}

static esp_err_t fixture_listener_stop(void *ctx, httpd_handle_t server)
{
    listener_fixture_t *fixture = ctx;
    fixture->stops++;
    if (!server || server != fixture->server || fixture->fail_stop) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = httpd_stop(server);
    if (ret == ESP_OK) {
        fixture->server = NULL;
    }
    return ret;
}

#if CONFIG_MCP_HTTP_OAUTH_METADATA_ENABLE
static esp_err_t listener_extra_handler(httpd_req_t *req)
{
    return httpd_resp_send(req, NULL, 0);
}

static void expect_listener_response(uint16_t port, const char *path, const char *method, const char *status)
{
    char headers[1024];
    int fd = connect_loopback(port);
    write_runtime_request(fd, port, path, method, "application/json", INITIAL_AUTH, NULL, NULL, NULL);
    ssize_t received = tcp_read_headers_exact(fd, headers, sizeof(headers), 2000);
    close(fd);
    TEST_ASSERT_GREATER_THAN(0, received);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, status), headers);
}

static void test_listener_route_ownership(void)
{
    const char *global = "/.well-known/oauth-protected-resource";
    const char *owned = "mcp/.well-known/oauth-protected-resource";
    const httpd_uri_t extra = { .uri = "/discard", .method = HTTP_PUT, .handler = listener_extra_handler };
    listener_fixture_t fixture = { .config = HTTPD_DEFAULT_CONFIG(), .route_limit = 32, .extra_route = &extra };
    TEST_ASSERT_EQUAL(ESP_OK, init_real_httpd_server(&fixture.config));
    TEST_ASSERT_EQUAL(ESP_OK,
                      esp_mcp_mgr_set_http_listener(s_mgr, fixture_listener_start, fixture_listener_stop, &fixture, false));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_start(s_mgr));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_register_endpoint(s_mgr, owned, NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, esp_mcp_mgr_unregister_endpoint(s_mgr, global + 1));

    // The second metadata variant for /mcp collides with the independent endpoint.
    TEST_ASSERT_EQUAL(ESP_ERR_HTTPD_HANDLER_EXISTS, esp_mcp_mgr_register_endpoint(s_mgr, "mcp", NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, esp_mcp_mgr_unregister_endpoint(s_mgr, "mcp"));

    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_register_endpoint(s_mgr, "discard", NULL));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_unregister_endpoint(s_mgr, "discard"));

    // Open client traffic only after all routing work is complete.
    uint16_t port = fixture.config.server_port;
    expect_listener_response(port, global, "GET", "200 OK");
    expect_listener_response(port, "/mcp/.well-known/oauth-protected-resource", "HEAD", "204 No Content");
    expect_listener_response(port, "/.well-known/oauth-protected-resource/mcp", "GET", "404 Not Found");
    expect_listener_response(port, "/mcp", "HEAD", "404 Not Found");
    expect_listener_response(port, "/discard", "HEAD", "405 Method Not Allowed");
    expect_listener_response(port, "/discard", "PUT", "200 OK");
    expect_listener_response(port, "/.well-known/oauth-protected-resource/discard", "GET", "404 Not Found");
    stop_real_httpd_server();
}

static void test_listener_metadata_rollback_and_retry(void)
{
    listener_fixture_t fixture = { .config = HTTPD_DEFAULT_CONFIG(), .route_limit = 1 };
    TEST_ASSERT_EQUAL(ESP_OK, init_real_httpd_server(&fixture.config));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED,
                      esp_mcp_mgr_set_http_listener(s_mgr, fixture_listener_start, fixture_listener_stop, &fixture, true));
    TEST_ASSERT_EQUAL(ESP_OK,
                      esp_mcp_mgr_set_http_listener(s_mgr, fixture_listener_start, fixture_listener_stop, &fixture, false));

    TEST_ASSERT_EQUAL(ESP_ERR_HTTPD_HANDLERS_FULL, esp_mcp_mgr_start(s_mgr));
    TEST_ASSERT_NULL(fixture.server);
    TEST_ASSERT_EQUAL_UINT(1, fixture.stops);

    fixture.fail_stop = true;
    TEST_ASSERT_EQUAL(ESP_ERR_HTTPD_HANDLERS_FULL, esp_mcp_mgr_start(s_mgr));
    TEST_ASSERT_NOT_NULL(fixture.server);
    TEST_ASSERT_EQUAL_UINT(2, fixture.stops);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_mcp_mgr_start(s_mgr));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_mcp_mgr_deinit(s_mgr));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_mcp_mgr_register_endpoint(s_mgr, "mcp", NULL));
    fixture.fail_stop = false;
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_stop(s_mgr));
    TEST_ASSERT_EQUAL_UINT(3, fixture.stops);

    fixture.route_limit = 0;
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_start(s_mgr));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_register_endpoint(s_mgr, "mcp", NULL));
    expect_tcp_head(fixture.config.server_port, INITIAL_AUTH, "204 No Content");
    stop_real_httpd_server();
}
#else
static void test_https_listener_lifecycle_and_json(void)
{
    listener_fixture_t fixture = { .config = HTTPD_DEFAULT_CONFIG() };
    TEST_ASSERT_EQUAL(ESP_OK, init_real_httpd_server(&fixture.config));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_mcp_mgr_set_http_listener(s_mgr, fixture_listener_start, NULL, &fixture, true));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_mcp_mgr_set_http_listener(s_mgr, NULL, fixture_listener_stop, &fixture, true));
    TEST_ASSERT_EQUAL(ESP_OK,
                      esp_mcp_mgr_set_http_listener(s_mgr, fixture_listener_start, fixture_listener_stop, &fixture, true));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      esp_mcp_mgr_set_http_listener(s_mgr, fixture_listener_start, fixture_listener_stop, &fixture, true));

    fixture.start_error = ESP_ERR_NO_MEM;
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, esp_mcp_mgr_start(s_mgr));
    TEST_ASSERT_NULL(fixture.server);
    TEST_ASSERT_EQUAL_UINT(0, fixture.stops);
    fixture.start_error = ESP_OK;
    fixture.empty_start = true;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_mcp_mgr_start(s_mgr));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_mcp_mgr_stop(s_mgr));
    fixture.empty_start = false;

    fixture.route_limit = 2;
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_start(s_mgr));
    TEST_ASSERT_EQUAL(ESP_ERR_HTTPD_HANDLERS_FULL, esp_mcp_mgr_register_endpoint(s_mgr, "mcp", NULL));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_stop(s_mgr));
    fixture.route_limit = 0;
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_start(s_mgr));
    TEST_ASSERT_EQUAL_UINT(fixture.config.max_uri_handlers, fixture.min_uri_handlers);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_mcp_mgr_start(s_mgr));
    TEST_ASSERT_EQUAL_UINT(4, fixture.starts);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_register_endpoint(s_mgr, "mcp", NULL));

    uint16_t port = fixture.config.server_port;
    char headers[1024];
    close(send_runtime_request(port, "HEAD", "", NULL, NULL, NULL, headers));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "401 Unauthorized"), headers);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "WWW-Authenticate: Bearer realm=\"mcp\""), headers);
    TEST_ASSERT_NULL_MESSAGE(strstr(headers, "resource_metadata="), headers);

    char sid[64];
    initialize_tcp_session(port, INITIAL_AUTH, sid);
    const char *call = "{\"jsonrpc\":\"2.0\",\"id\":81,\"method\":\"tools/call\","
                       "\"params\":{\"name\":\"ping_tool\",\"arguments\":{}}}";
    close(send_runtime_request(port, "POST", ROTATED_AUTH, sid, NULL, call, headers));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "403 Forbidden"), headers);
    TEST_ASSERT_EQUAL_INT(0, s_tool_calls);
    expect_tcp_tools_list(port, INITIAL_AUTH, sid, 82);
    close(send_runtime_request(port, "GET", INITIAL_AUTH, NULL, NULL, NULL, headers));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "405 Method Not Allowed"), headers);

    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_set_server_bearer_token(s_mgr, ROTATED_TOKEN));
    expect_tcp_head(port, INITIAL_AUTH, "403 Forbidden");
    close(send_runtime_request(port, "POST", ROTATED_AUTH, sid, NULL, s_runtime_tools, headers));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "404 Not Found"), headers);
    initialize_tcp_session(port, ROTATED_AUTH, sid);
    expect_tcp_tools_list(port, ROTATED_AUTH, sid, 83);

    fixture.fail_stop = true;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_mcp_mgr_stop(s_mgr));
    TEST_ASSERT_NOT_NULL(fixture.server);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_mcp_mgr_deinit(s_mgr));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_mcp_mgr_start(s_mgr));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_mcp_mgr_unregister_endpoint(s_mgr, "mcp"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_mcp_mgr_set_server_bearer_token(s_mgr, INITIAL_AUTH + 7));
    fixture.fail_stop = false;
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_stop(s_mgr));
    TEST_ASSERT_EQUAL_UINT(3, fixture.stops);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_start(s_mgr));
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_register_endpoint(s_mgr, "mcp", NULL));
    close(send_runtime_request(port, "POST", ROTATED_AUTH, sid, NULL, s_runtime_tools, headers));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "404 Not Found"), headers);
    initialize_tcp_session(port, ROTATED_AUTH, sid);
    expect_tcp_tools_list(port, ROTATED_AUTH, sid, 84);
    TEST_ASSERT_EQUAL(ESP_OK, esp_mcp_mgr_clear_server_bearer_token(s_mgr));
    expect_tcp_head(port, ROTATED_AUTH, "403 Forbidden");
    stop_real_httpd_server();
}

static void test_default_http_retains_bearer_discovery_hint(void)
{
    uint16_t port = start_real_httpd_server();
    char headers[1024];
    close(send_runtime_request(port, "HEAD", "", NULL, NULL, NULL, headers));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "401 Unauthorized"), headers);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(headers, "resource_metadata=\"http://"), headers);
    stop_real_httpd_server();
}
#endif
#endif

void app_main(void)
{
    /* Ignore SIGPIPE so client sends on closed test sockets yield EPIPE and a
     * Unity diagnostic + summary instead of killing the test process by signal. */
    (void)signal(SIGPIPE, SIG_IGN);

    UNITY_BEGIN();
#if CONFIG_MCP_HTTP_AUTH_ENABLE && !CONFIG_MCP_HTTP_AUTH_JWT_VERIFY_ENABLE
    s_negative_self_test_mode = getenv("MCP_HOST_TEST_NEGATIVE");
    if (s_negative_self_test_mode && s_negative_self_test_mode[0]) {
        RUN_TEST(test_negative_self_check);
        exit(UNITY_END() == 0 ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    RUN_TEST(test_runtime_token_auth_and_session_atomicity);
#if CONFIG_MCP_HTTP_OAUTH_METADATA_ENABLE
    RUN_TEST(test_listener_route_ownership);
    RUN_TEST(test_listener_metadata_rollback_and_retry);
#else
    RUN_TEST(test_https_listener_lifecycle_and_json);
    RUN_TEST(test_default_http_retains_bearer_discovery_hint);
#endif
#if CONFIG_MCP_HTTP_AUTH_SCOPE_ENABLE
    RUN_TEST(test_runtime_rejects_reserved_scope_token);
#endif
    RUN_TEST(test_admitted_initialize_cleans_transient_session);
    RUN_TEST(test_admitted_initialize_cleans_session_retired_during_body_read);
    RUN_TEST(test_sync_validator_cannot_rotate_bearer_token);
    RUN_TEST(test_sync_validator_cannot_clear_bearer_token);
    RUN_TEST(test_runtime_updates_remove_subscriptions_without_allocating);
    RUN_TEST(test_running_instances_use_separate_tokens);
#if !CONFIG_MCP_HTTP_AUTH_SCOPE_ENABLE
    RUN_TEST(test_runtime_token_rejects_malformed_syntax);
#endif
    RUN_TEST(test_runtime_token_rotates_with_valid_syntax);
#if CONFIG_MCP_HTTP_SSE_ENABLE
    RUN_TEST(test_runtime_token_checks_syntax_before_sse_busy);
    RUN_TEST(test_maintenance_waits_for_all_sse_entries);
    RUN_TEST(test_maintenance_commit_precedes_old_sse_reservation);
    RUN_TEST(test_maintenance_releases_failed_sse_reservations);
    RUN_TEST(test_stop_retries_after_async_timeout_and_listener_failure);
#endif
    /* The original suite uses the short default credential and legacy SSE URI. */
#if CONFIG_MCP_HTTP_SSE_ENABLE
    const bool legacy_routes_enabled = true;
#else
    const bool legacy_routes_enabled = false;
#endif
    if (legacy_routes_enabled && strcmp(INITIAL_AUTH, "Bearer test-valid-token") == 0) {
        RUN_TEST(test_bearer_rejection_matrix_and_zero_side_effects);
        RUN_TEST(test_rejected_requests_do_not_renew_session_ttl);
        RUN_TEST(test_valid_requests_and_public_routes_work);
        RUN_TEST(test_real_httpd_reject_close_concurrent_clients);
        RUN_TEST(test_real_httpd_post_unread_body_closes_without_stalling);
        RUN_TEST(test_real_httpd_head_rejection_zero_body_and_keepalive_reuse);
        RUN_TEST(test_real_httpd_head_send_failure);
        RUN_TEST(test_real_httpd_head_rejection_header_quota);
        RUN_TEST(test_real_httpd_preserves_caller_tcp_nodelay);
        RUN_TEST(test_real_httpd_custom_transport_close_fn_sends_trailer);
    }
#elif CONFIG_MCP_HTTP_AUTH_ENABLE && CONFIG_MCP_HTTP_AUTH_JWT_VERIFY_ENABLE && !CONFIG_MCP_HTTP_AUTH_JWT_VERIFY_SIGNATURE
    RUN_TEST(test_jwt_rejection_short_circuit_and_valid_jwt);
#elif CONFIG_MCP_HTTP_AUTH_ENABLE && CONFIG_MCP_HTTP_AUTH_JWT_VERIFY_ENABLE && CONFIG_MCP_HTTP_AUTH_JWT_VERIFY_SIGNATURE
    RUN_TEST(test_jwt_signature_verification_rejection_and_valid_jwt);
#else
    RUN_TEST(test_auth_off_anonymous_passthrough);
#endif
    exit(UNITY_END() == 0 ? EXIT_SUCCESS : EXIT_FAILURE);
}
