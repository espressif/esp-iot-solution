# ESP32 MCP C SDK

[![Component Registry](https://components.espressif.com/components/espressif/mcp-c-sdk/badge.svg)](https://components.espressif.com/components/espressif/mcp-c-sdk)
[![ESP-IDF Version](https://img.shields.io/badge/ESP--IDF-v5.4%2B-blue)](https://github.com/espressif/esp-idf)
[![License: Apache-2.0](https://img.shields.io/badge/License-Apache%202.0-yellow.svg)](https://opensource.org/licenses/Apache-2.0)

[English](README.md) | **中文**

一个为 ESP32 设备实现的完整的 **模型上下文协议 (MCP)** C SDK，为 AI 应用程序与 ESP32 设备的集成提供标准化方式。该组件使您的 ESP32 能够暴露工具和功能，供 AI 代理和应用程序发现和使用。

## 📋 协议与兼容性

- **MCP 协议版本（默认目标）**: `2025-11-25`
- **兼容旧版本**: 仍保留 `2024-11-05` legacy HTTP transport（通过 Kconfig 选择）
- **JSON-RPC 版本**: `2.0`
- **支持的方法**:
  - `initialize` - 初始化 MCP 会话并协商能力
  - `tools/list` - 列出可用工具，支持基于游标的分页
  - `tools/call` - 使用提供的参数执行工具（支持 `params.task` 的异步任务模式）
  - `resources/list`, `resources/read` - 资源发现与读取
  - `prompts/list`, `prompts/get` - Prompt 发现与获取
  - `completion/complete` - 参数补全（可选 provider）
  - `logging/setLevel` - 配置日志等级（用于通知推送）
  - `tasks/list`, `tasks/get`, `tasks/result`, `tasks/cancel` - 实验性 Tasks API（异步执行工具）
  - `ping` - 健康检查端点（MCP 2025：返回 `{}`）
- **支持的能力**:
  - ✅ **工具 (Tools)**: 完整支持工具注册、列表和执行
  - ✅ **资源/Prompt/补全**: 支持对应模块与 methods
  - ✅ **Tasks（实验性）**: 异步工具调用 + 轮询
  - ✅ **游标分页 (Cursor Pagination)**: 支持分页工具列表
  - ✅ **参数验证 (Parameter Validation)**: 内置类型检查和范围约束验证
  - ⚠️ **Streamable HTTP（MCP 2025-11-25）**: 当前已支持 POST；在未启用 SSE 时 GET 返回 405
  - ⚠️ **鉴权（resource server）**: OAuth resource-server 元数据端点尚未完整实现

## 小智按请求 metadata 兼容

保留现有 MCP `2025-11-25` 会话 API，同时支持小智 `2026-07-28` 的 **discovery 和 tools 子集**；本次没有把 HTTP transport 或所有 MCP 方法迁移到该版本。

小智模式默认关闭。在启动专用小智 transport 前调用 `esp_mcp_set_xiaozhi_compatibility(mcp, true)`。`esp_xiaozhi` 在聊天期间启用该模式，停止或启动失败时恢复借用引擎原先的模式。需要同时提供通用 MCP 和小智 transport 时，分别使用独立引擎实例。通用参数转换、分页、resources、prompts 和 tasks 保留现有行为。

通过 `esp_mcp_set_xiaozhi_server_identity()` 提供外部 Board 名称和固件版本，作为小智 serverInfo。引擎复制字符串，NULL 恢复应用 descriptor 默认值，不改变通用 serverInfo。

`server/discover`、`tools/list`、`tools/call` 每次请求通过 `params._meta` 携带 `io.modelcontextprotocol/protocolVersion` 和 `io.modelcontextprotocol/clientCapabilities`。小智模式支持 `2026-07-28` 和 `2024-11-05`，两版都允许在 initialize 前调用工具、复用请求 ID。新版响应包含 `resultType: complete` 和 server metadata；discovery/list 响应有 60 秒 private TTL。小智请求不修改通用 initialize 状态或请求 ID 缓存。

`esp_mcp_tool_create_with_context()` 提供借用的请求 metadata、session 和认证主体；回调结束后仍需使用的字段必须复制。`esp_mcp_tool_set_required_capabilities_json()` 声明客户端能力要求，`esp_mcp_tool_set_request_validator()` 校验扩展值，`esp_mcp_tool_set_user_only()` 控制列表可见性。以上配置及 `esp_mcp_set_extensions_json()` 应在处理请求前设置。HTTP 鉴权机制保持原样，metadata 不能作为身份认证。

小智新版工具错误使用 `result.isError`，旧版使用 JSON-RPC `-32603`。旧版图片内容使用上游 JSON 字符串包装，新版使用直接字段。上述约定仅用于显式启用小智兼容模式的引擎，原有工具回调继续保留。

## 🌟 特性

- **🚀 简洁 API**：直观的工具注册和管理接口
- **🔧 动态注册**：运行时注册工具，支持灵活的参数模式
- **📦 模块化设计**：独立组件，易于集成到现有项目
- **🌐 HTTP 传输**：内置 HTTP 服务端/客户端传输，基于 JSON-RPC 2.0
- **📡 Streamable HTTP（MCP 2025-11-25）**：渐进支持，当前服务端以 HTTP POST JSON-RPC 为主
- **🔐 OAuth 资源服务器鉴权（可选）**：规划中/部分支持
- **🔌 自定义传输**：通过回调函数支持自定义传输实现
- **📊 类型安全**：全面的数据类型支持（布尔、整数、浮点、字符串、数组、对象）
- **🛡️ 内存安全**：自动内存管理和清理
- **✅ 参数验证**：内置参数验证和范围约束
- **🔒 线程安全**：所有链表操作都有 mutex 保护，适用于多线程环境
- **🎯 MCP 兼容**：完全符合 MCP 规范

## 🧱 架构与命名（统一三层体系）

本 SDK 遵循 **（管理/路由）-（transport）-（协议语义/工具调度）** 三层统一命名体系：

- **管理/路由层**：`esp_mcp_mgr_*`（init/start/stop、endpoint 路由、与 transport 交互）
- **传输层**：`esp_mcp_transport_*`（具体 transport，如 HTTP server/client）
- **协议语义/工具调度层（engine）**：`esp_mcp_*`（JSON-RPC、initialize、tools/list、tools/call 等）

## 📡 MCP Client（主动发起请求）

当 ESP 作为 **MCP client** 调用远端 MCP server 时：

- 使用 **manager 出站 API**：`esp_mcp_mgr_req_perform()`
- 使用 **内置 HTTP client transport**：`esp_mcp_transport_http_client`（见 `esp_mcp_transport_http_client.h`）
- 可选使用 **client 便捷封装**：`esp_mcp_client_*`（见 `esp_mcp_client.h`）

## 📦 安装

### 使用 ESP Component Registry（推荐）

```bash
idf.py add-dependency "espressif/mcp-c-sdk=*"
```

### 手动安装

```bash
cd your_project/components
git clone https://github.com/espressif/esp-iot-solution.git
cd esp-iot-solution/components
cp -r mcp-c-sdk your_project/components/
```

## 🚀 快速开始

### 服务器模式

```c
#include "esp_mcp_engine.h"
#include "esp_mcp_mgr.h"
#include "esp_mcp_tool.h"
#include "esp_mcp_property.h"
// 传输/管理层（esp_mcp_mgr_*）在 esp_mcp_mgr.h
// 协议引擎层（esp_mcp_*）在 esp_mcp_engine.h

// 工具回调函数
static esp_mcp_value_t set_volume_callback(const esp_mcp_property_list_t* properties)
{
    // 从属性列表获取音量参数
    int volume = esp_mcp_property_list_get_property_int(properties, "volume");
    
    if (volume < 0 || volume > 100) {
        ESP_LOGE(TAG, "无效的音量值: %d", volume);
        return esp_mcp_value_create_bool(false);
    }
    
    // 设置设备音量
    current_volume = volume;
    ESP_LOGI(TAG, "音量设置为: %d", current_volume);
    
    return esp_mcp_value_create_bool(true);
}

void app_main(void)
{
    // 初始化 Wi-Fi (使用 example_connect)
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(example_connect());
    
    // 创建 MCP 服务器
    esp_mcp_t *mcp = NULL;
    ESP_ERROR_CHECK(esp_mcp_create(&mcp));
    
    // 创建带回调的工具
    esp_mcp_tool_t *tool = esp_mcp_tool_create(
        "audio.set_volume",
        "设置音频扬声器音量（0-100）",
        set_volume_callback
    );
    
    // 添加带范围验证的音量属性（0-100）
    esp_mcp_tool_add_property(tool, 
        esp_mcp_property_create_with_range("volume", 0, 100));
    
    // 注册工具到服务器
    ESP_ERROR_CHECK(esp_mcp_add_tool(mcp, tool));
    
    // 初始化并启动 MCP（使用 HTTP 传输）
    esp_mcp_mgr_handle_t mcp_handle = 0;
    esp_mcp_mgr_config_t config = MCP_SERVER_DEFAULT_CONFIG();
    config.instance = mcp;
    
    ESP_ERROR_CHECK(esp_mcp_mgr_init(config, &mcp_handle));
    ESP_ERROR_CHECK(esp_mcp_mgr_start(mcp_handle));
    
    ESP_LOGI(TAG, "MCP 服务器已在端口 80 启动");
}
```

### 客户端模式

```c
#include "esp_mcp_engine.h"
#include "esp_mcp_mgr.h"
#include "esp_http_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <stdatomic.h>
// 客户端模式需要包含 esp_mcp_mgr.h 和 esp_http_client.h

static SemaphoreHandle_t resp_sem = NULL;
static atomic_int pending_responses = 0;

// 响应回调函数
static esp_err_t resp_cb(bool is_error, const char *ep_name, const char *resp_json, void *user_ctx)
{
    if (is_error) {
        ESP_LOGE(TAG, "请求失败: ep_name=%s", ep_name ? ep_name : "<null>");
    } else {
        ESP_LOGI(TAG, "收到响应: ep_name=%s, resp_json=%s", ep_name ? ep_name : "<null>", resp_json ? resp_json : "<empty>");
    }
    
    // 释放响应 JSON 和端点名称（回调负责释放该内存）
    if (resp_json) {
        free((void *)resp_json);
    }
    if (ep_name) {
        free((void *)ep_name);
    }
    
    // 递减请求计数（响应已收到，请求完成）
    atomic_fetch_sub(&pending_responses, 1);
    
    // 通知等待的线程
    SemaphoreHandle_t sem = resp_sem;
    if (sem) {
        xSemaphoreGive(sem);
    }
    
    return ESP_OK;
}

void app_main(void)
{
    // 初始化 Wi-Fi (使用 example_connect)
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(example_connect());
    
    // 创建 MCP 实例（客户端也需要）
    esp_mcp_t *mcp = NULL;
    ESP_ERROR_CHECK(esp_mcp_create(&mcp));
    
    // 配置 HTTP 客户端传输
    char base_url[128] = {0};
    snprintf(base_url, sizeof(base_url), "http://%s:%d", CONFIG_MCP_REMOTE_HOST, CONFIG_MCP_REMOTE_PORT);
    
    esp_http_client_config_t httpc_cfg = {
        .url = base_url,
        .timeout_ms = 5000,
    };
    
    // 初始化 MCP 管理器（客户端模式）
    esp_mcp_mgr_config_t mgr_cfg = {
        .transport = esp_mcp_transport_http_client,  // 使用 HTTP 客户端传输
        .config = &httpc_cfg,
        .instance = mcp,
    };
    
    esp_mcp_mgr_handle_t mgr = 0;
    ESP_ERROR_CHECK(esp_mcp_mgr_init(mgr_cfg, &mgr));
    ESP_ERROR_CHECK(esp_mcp_mgr_start(mgr));
    ESP_ERROR_CHECK(esp_mcp_mgr_register_endpoint(mgr, "mcp", NULL));
    
    // 创建信号量用于响应同步
    resp_sem = xSemaphoreCreateCounting(10, 0);
    ESP_ERROR_CHECK(resp_sem ? ESP_OK : ESP_ERR_NO_MEM);
    atomic_store(&pending_responses, 0);
    
    // 发送 initialize 请求
    esp_mcp_mgr_req_t req = {
        .ep_name = "mcp",
        .cb = resp_cb,
        .user_ctx = NULL,
        .u.init = {
            .protocol_version = "2024-11-05",
            .name = "mcp_client",
            .version = "0.1.0"
        },
    };
    atomic_fetch_add(&pending_responses, 1);
    ESP_ERROR_CHECK(esp_mcp_mgr_post_info_init(mgr, &req));
    
    // 发送 tools/list 请求
    req.u.list.cursor = NULL;
    req.u.list.limit = -1;
    atomic_fetch_add(&pending_responses, 1);
    ESP_ERROR_CHECK(esp_mcp_mgr_post_tools_list(mgr, &req));
    
    // 发送 tools/call 请求
    req.u.call.tool_name = "get_device_status";
    req.u.call.args_json = "{}";
    atomic_fetch_add(&pending_responses, 1);
    ESP_ERROR_CHECK(esp_mcp_mgr_post_tools_call(mgr, &req));
    
    // 等待所有响应完成（带超时）
    const int timeout_ms = 30000; // 30 秒超时
    TickType_t start_tick = xTaskGetTickCount();
    while (atomic_load(&pending_responses) > 0) {
        TickType_t elapsed_ticks = xTaskGetTickCount() - start_tick;
        int elapsed_ms = (int)(elapsed_ticks * portTICK_PERIOD_MS);
        if (elapsed_ms >= timeout_ms) {
            break;
        }
        int remaining_ms = timeout_ms - elapsed_ms;
        int wait_ms = (remaining_ms > 1000) ? 1000 : remaining_ms;
        xSemaphoreTake(resp_sem, pdMS_TO_TICKS(wait_ms));
    }
    int remaining = atomic_load(&pending_responses);
    if (remaining > 0) {
        ESP_LOGW(TAG, "等待 %d 个待处理响应超时", remaining);
    } else {
        ESP_LOGI(TAG, "所有响应已接收");
    }
    
    // 清理：先停止管理器，再删除信号量
    ESP_ERROR_CHECK(esp_mcp_mgr_stop(mgr));
    ESP_ERROR_CHECK(esp_mcp_mgr_deinit(mgr));
    ESP_ERROR_CHECK(esp_mcp_destroy(mcp));
    
    // 在删除信号量前将其置为 NULL，防止延迟回调使用已释放的信号量
    SemaphoreHandle_t local_sem = resp_sem;
    resp_sem = NULL;
    if (local_sem) {
        vSemaphoreDelete(local_sem);
    }
}
```

## 🔧 核心 API

### 服务器生命周期

```c
// 创建 MCP 服务器实例
esp_err_t esp_mcp_create(esp_mcp_t **server);

// 使用传输配置初始化 MCP
esp_err_t esp_mcp_mgr_init(esp_mcp_mgr_config_t *config, esp_mcp_mgr_handle_t *handle);

// 启动 MCP 服务器（启动 HTTP 服务器）
esp_err_t esp_mcp_mgr_start(esp_mcp_mgr_handle_t handle);

// 停止 MCP 服务器
esp_err_t esp_mcp_mgr_stop(esp_mcp_mgr_handle_t handle);

// 清理 MCP 并释放资源
esp_err_t esp_mcp_mgr_deinit(esp_mcp_mgr_handle_t handle);

// 销毁 MCP 服务器并释放所有资源
esp_err_t esp_mcp_destroy(esp_mcp_t *mcp);
```

### 工具注册

```c
// 创建工具
esp_mcp_tool_t *esp_mcp_tool_create(
    const char *name,
    const char *description,
    esp_mcp_tool_callback_t callback
);

// 向工具添加属性
esp_err_t esp_mcp_tool_add_property(
    esp_mcp_tool_t *tool,
    esp_mcp_property_t *property
);

// 向服务器添加工具
esp_err_t esp_mcp_add_tool(
    esp_mcp_t *mcp,
    esp_mcp_tool_t *tool
);

// 从服务器移除工具
esp_err_t esp_mcp_remove_tool(
    esp_mcp_t *mcp,
    esp_mcp_tool_t *tool
);
```

### 属性管理

```c
// 创建不同类型的属性
esp_mcp_property_t* esp_mcp_property_create_with_bool(const char* name, bool default_value);
esp_mcp_property_t* esp_mcp_property_create_with_int(const char* name, int default_value);
esp_mcp_property_t* esp_mcp_property_create_with_float(const char* name, float default_value);
esp_mcp_property_t* esp_mcp_property_create_with_string(const char* name, const char* default_value);
esp_mcp_property_t* esp_mcp_property_create_with_array(const char* name, const char* default_value);
esp_mcp_property_t* esp_mcp_property_create_with_object(const char* name, const char* default_value);

// 创建带范围验证的属性
esp_mcp_property_t* esp_mcp_property_create_with_range(const char* name, int min_value, int max_value);

// 创建带默认值和范围的属性
esp_mcp_property_t* esp_mcp_property_create_with_int_and_range(
    const char* name, 
    int default_value, 
    int min_value, 
    int max_value
);

// 销毁属性
esp_err_t esp_mcp_property_destroy(esp_mcp_property_t* property);

// 从列表获取属性值（线程安全）
int esp_mcp_property_list_get_property_int(const esp_mcp_property_list_t* list, const char* name);
float esp_mcp_property_list_get_property_float(const esp_mcp_property_list_t* list, const char* name);
bool esp_mcp_property_list_get_property_bool(const esp_mcp_property_list_t* list, const char* name);
const char* esp_mcp_property_list_get_property_string(const esp_mcp_property_list_t* list, const char* name);
const char* esp_mcp_property_list_get_property_array(const esp_mcp_property_list_t* list, const char* name);
const char* esp_mcp_property_list_get_property_object(const esp_mcp_property_list_t* list, const char* name);
```

### 值创建

```c
// 创建不同类型的 MCP 值
esp_mcp_value_t esp_mcp_value_create_bool(bool value);
esp_mcp_value_t esp_mcp_value_create_int(int value);
esp_mcp_value_t esp_mcp_value_create_float(float value);
esp_mcp_value_t esp_mcp_value_create_string(const char* value);
```

### 资源 / Prompt / 补全 / 任务

```c
#include "esp_mcp_resource.h"
#include "esp_mcp_prompt.h"
#include "esp_mcp_completion.h"

// 1) 注册资源（resources/list, resources/read）
static esp_err_t read_device_info(const char *uri, char **out_mime, char **out_text, char **out_blob, void *ctx)
{
    (void)uri;
    (void)ctx;
    *out_mime = strdup("application/json");
    *out_text = strdup("{\"model\":\"esp32\",\"fw\":\"1.0.0\"}");
    *out_blob = NULL;
    if (!*out_mime || !*out_text) {
        if (*out_mime) {
          free(*out_mime);
        }

        if (*out_text) {
          free(*out_text);
        }
        *out_mime = NULL;
        *out_text = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_mcp_resource_t *res = esp_mcp_resource_create(
    "device://info", "device.info", "Device Info",
    "设备基础信息", "application/json",
    read_device_info, NULL);
ESP_ERROR_CHECK(esp_mcp_add_resource(mcp, res));

// 2) 注册 Prompt（prompts/list, prompts/get）
static esp_err_t render_prompt(const char *args_json, char **out_desc, char **out_msgs, void *ctx)
{
    (void)args_json;
    (void)ctx;
    *out_desc = strdup("健康检查 Prompt");
    *out_msgs = strdup("[{\"role\":\"user\",\"content\":{\"type\":\"text\",\"text\":\"检查系统健康状态\"}}]");
    if (!*out_desc || !*out_msgs) {
        if (*out_desc) {
          free(*out_desc);
        }

        if (*out_msgs) {
          free(*out_msgs);
        }
        *out_desc = NULL;
        *out_msgs = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_mcp_prompt_t *prompt = esp_mcp_prompt_create(
    "health.check", "Health Check", "用于健康检查的 Prompt",
    NULL, render_prompt, NULL);
ESP_ERROR_CHECK(esp_mcp_add_prompt(mcp, prompt));

// 3) 注册补全 provider（completion/complete）
static esp_err_t complete_arg(const char *ref_type, const char *name_or_uri,
                              const char *arg_name, const char *arg_value,
                              const char *ctx_args_json, cJSON **out_result, void *ctx)
{
    (void)ref_type; (void)name_or_uri; (void)arg_name; (void)arg_value; (void)ctx_args_json; (void)ctx;
    *out_result = cJSON_Parse("{\"completion\":{\"values\":[\"low\",\"medium\",\"high\"],\"hasMore\":false}}");
    return *out_result ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_mcp_completion_provider_t *provider = esp_mcp_completion_provider_create(complete_arg, NULL);
ESP_ERROR_CHECK(esp_mcp_set_completion_provider(mcp, provider));

// 4) 任务 API 为引擎内建：tools/call 配合 params.task=true 使用，
//    包括 tasks/list、tasks/get、tasks/result、tasks/cancel
```

### 客户端 API

```c
// 执行出站 MCP 请求（客户端模式）
// 通过配置的传输层发送 JSON-RPC 请求到远程 MCP 服务器端点
// @param handle MCP 传输管理器句柄
// @param ep_name 端点名称（例如 "mcp_server"）
// @param tool_name 工具名称（用于日志记录，可为 NULL）
// @param req_id 请求 ID
// @param inbuf 输入缓冲区，包含 MCP 协议消息（JSON-RPC 请求）
// @param inlen 输入缓冲区长度（字节）
// @param cb 响应回调函数，当收到响应时调用
// @param user_ctx 用户上下文，传递给回调函数
// @return ESP_OK 请求执行成功；ESP_ERR_INVALID_ARG 无效参数；ESP_ERR_NOT_SUPPORTED 传输不支持出站请求
esp_err_t esp_mcp_mgr_req_perform(esp_mcp_mgr_handle_t handle,
                                   const char *ep_name, const char *tool_name, uint16_t req_id,
                                   const uint8_t *inbuf, uint16_t inlen,
                                   esp_mcp_mgr_resp_cb_t cb, void *user_ctx);

// HTTP 客户端传输初始化函数
// 在 esp_mcp_mgr_config_t 中使用 esp_mcp_transport_http_client 作为传输
extern const esp_mcp_transport_t esp_mcp_transport_http_client;

// 构建并发送 initialize 请求到远程 MCP 服务器
// @param handle MCP 传输管理器句柄
// @param req 请求结构，包含端点名称、回调和初始化参数（protocol_version, name, version）
// @return ESP_OK 请求发送成功；ESP_ERR_INVALID_ARG 无效参数；ESP_ERR_NOT_SUPPORTED 传输不支持出站请求
esp_err_t esp_mcp_mgr_post_info_init(esp_mcp_mgr_handle_t handle, const esp_mcp_mgr_req_t *req);

// 构建并发送 tools/list 请求到远程 MCP 服务器
// @param handle MCP 传输管理器句柄
// @param req 请求结构，包含端点名称、回调和可选的游标（用于分页）
// @return ESP_OK 请求发送成功；ESP_ERR_INVALID_ARG 无效参数；ESP_ERR_NOT_SUPPORTED 传输不支持出站请求
esp_err_t esp_mcp_mgr_post_tools_list(esp_mcp_mgr_handle_t handle, const esp_mcp_mgr_req_t *req);

// 构建并发送 tools/call 请求到远程 MCP 服务器
// @param handle MCP 传输管理器句柄
// @param req 请求结构，包含端点名称、回调、工具名称和参数 JSON
// @return ESP_OK 请求发送成功；ESP_ERR_INVALID_ARG 无效参数（包括缺少 tool_name）；ESP_ERR_NOT_SUPPORTED 传输不支持出站请求
esp_err_t esp_mcp_mgr_post_tools_call(esp_mcp_mgr_handle_t handle, const esp_mcp_mgr_req_t *req);

// 响应回调类型
// @param is_error true 表示传输/协议解析失败或服务器返回错误
// @param ep_name 端点名称（可能为 NULL）；回调负责释放该内存
// @param resp_json 响应 JSON 体（错误时可能为 NULL）；回调负责释放该内存
// @param user_ctx 发送请求时提供的用户上下文
typedef esp_err_t (*esp_mcp_mgr_resp_cb_t)(bool is_error, const char *ep_name, const char *resp_json, void *user_ctx);
```

## 📊 示例

### 服务器示例

组件在 `examples/mcp/mcp_server/` 中包含完整示例，演示：

- Wi-Fi 连接设置
- MCP 服务器初始化和配置
- 各种参数类型的工具注册
- 属性验证（范围约束）
- 不同数据类型（布尔、整数、字符串、数组、对象）
- 设备状态报告
- 设置设备参数

### 运行示例

```bash
cd examples/mcp/mcp_server
idf.py set-target esp32
idf.py menuconfig  # 配置 Wi-Fi 凭据
idf.py build flash monitor
```

### 示例工具

示例实现了几个工具：

1. **get_device_status** - 获取完整的设备状态（音频、屏幕等）
2. **audio.set_volume** - 设置音频音量（0-100），带范围验证
3. **screen.set_brightness** - 设置屏幕亮度（0-100）
4. **screen.set_theme** - 设置屏幕主题（亮色/暗色）
5. **screen.set_hsv** - 以 HSV 格式设置屏幕颜色（数组参数）
6. **screen.set_rgb** - 以 RGB 格式设置屏幕颜色（对象参数）

### 客户端使用示例

组件在 `examples/mcp/mcp_client/` 中包含完整客户端示例，演示：

- Wi-Fi 连接设置
- MCP 客户端初始化和配置
- HTTP 客户端传输配置
- 发送 initialize 请求
- 发送 tools/list 请求
- 发送 tools/call 请求
- 处理异步响应回调
- 同步等待多个响应

#### 客户端示例代码片段

```c
#include "esp_mcp_engine.h"
#include "esp_mcp_mgr.h"
#include "esp_http_client.h"

// 配置 HTTP 客户端传输
esp_http_client_config_t httpc_cfg = {
    .url = "http://192.168.1.100:80",  // 远程 MCP 服务器地址
    .timeout_ms = 5000,
};

esp_mcp_mgr_config_t mgr_cfg = {
    .transport = esp_mcp_transport_http_client,  // 使用 HTTP 客户端传输
    .config = &httpc_cfg,
    .instance = mcp,
};

// 初始化并启动客户端
esp_mcp_mgr_handle_t mgr = 0;
esp_mcp_mgr_init(mgr_cfg, &mgr);
esp_mcp_mgr_start(mgr);
esp_mcp_mgr_register_endpoint(mgr, "mcp", NULL);

// 发送工具调用请求
esp_mcp_mgr_req_t req = {
    .ep_name = "mcp",
    .cb = resp_cb,  // 响应回调函数
    .user_ctx = NULL,
    .u.call = {
        .tool_name = "get_device_status",
        .args_json = "{}"
    },
};
esp_mcp_mgr_post_tools_call(mgr, &req);
```

## 🧪 测试

使用任何 MCP 兼容客户端或 `curl` 测试您的 MCP 服务器：

> **注意**：JSON-RPC 请求中的 `id` 支持 **数字** 和 **字符串** 两种类型；请求 `id` 不能为 `null`。

### 列出可用工具

```bash
curl -X POST http://your-esp32-ip/mcp \
  -H "Content-Type: application/json" \
  -d '{
    "jsonrpc": "2.0",
    "id": 1,
    "method": "tools/list",
    "params": {}
  }'
```

### 调用工具

```bash
curl -X POST http://your-esp32-ip/mcp \
  -H "Content-Type: application/json" \
  -d '{
    "jsonrpc": "2.0",
    "id": 2,
    "method": "tools/call",
    "params": {
      "name": "audio.set_volume",
      "arguments": {
        "volume": 75
      }
    }
  }'
```

### 获取设备状态

```bash
curl -X POST http://your-esp32-ip/mcp \
  -H "Content-Type: application/json" \
  -d '{
    "jsonrpc": "2.0",
    "id": 3,
    "method": "tools/call",
    "params": {
      "name": "self.get_device_status",
      "arguments": {}
    }
  }'
```

## 🔌 传输支持

### 内置传输

- **HTTP 服务端传输**：由 `MCP_TRANSPORT_HTTP_SERVER` 控制
  - 基于 HTTP POST 的 JSON-RPC 2.0
  - MCP endpoint 同时注册 GET；未启用 SSE 时 GET 返回 405
  - 默认端点：`/mcp`
  - 可配置端口（默认：80）
  - 请求 `id` 支持 number/string（request 的 null id 非法）
  - 可选 Bearer 鉴权：`MCP_HTTP_AUTH_ENABLE` + `MCP_HTTP_AUTH_BEARER_TOKEN`
  - 当 `CONFIG_MCP_HTTP_AUTH_JWT_VERIFY_ENABLE` 未开启时，Bearer token 必须与 `CONFIG_MCP_HTTP_AUTH_BEARER_TOKEN` 完全一致
  - OAuth protected-resource 元数据：`/.well-known/oauth-protected-resource`（`MCP_HTTP_OAUTH_METADATA_ENABLE`）
- **Streamable HTTP（服务端）行为矩阵**（与 `esp_mcp_http_server.c` 实现一致；OAuth 交互细节此处从略）：

  注册端点名 `ep_name`（如 `mcp`）时：

  | 路径 | 方法 | 注册条件 |
  | --- | --- | --- |
  | `/{ep_name}` | POST、GET、HEAD、DELETE、OPTIONS（若 `CONFIG_MCP_HTTP_CORS_ENABLE`） | 启用 HTTP 服务端传输时始终注册 |
  | `/{ep_name}_sse` | POST、GET、HEAD、DELETE、OPTIONS（若 CORS + SSE） | 仅当 `CONFIG_MCP_HTTP_SSE_ENABLE` |

  - **HEAD** `/{ep_name}`（及 `_sse`）：返回 **`204 No Content`**，带 **`Allow`**（启用 CORS 时含 **`OPTIONS`**）；校验 Origin、鉴权及 **`MCP-Protocol-Version`** 与其它方法一致，不建立 SSE 正文。

  - **`CONFIG_MCP_HTTP_CORS_ENABLE`**：浏览器预检走 `OPTIONS`；当存在 `Origin` 且与 `Host` 匹配（与 DNS 重绑定校验一致）时，**POST / GET / DELETE** 成功响应会带 `Access-Control-Allow-Origin`，并通过 `Access-Control-Expose-Headers` 暴露 **`MCP-Session-Id`**、**`MCP-Protocol-Version`**，便于浏览器端读取；开启 CORS 时 **SSE（GET 流）** 同样会加上述头。

  **POST `/{ep_name}`（主 JSON-RPC）**

  - `Content-Type` 须包含 `application/json`。
  - `Accept` 协商（与常见 Streamable HTTP 宿主对齐；无法满足时用 **`406 Not Acceptable`** 及简短纯文本说明，而非 `400`）：
    - `CONFIG_MCP_HTTP_SSE_ENABLE` **关闭**：可省略 `Accept`；若带该头，须允许 `application/json`（含 `*/*` 等通配），否则 **`406`**。
    - **开启**：可省略 `Accept`；若带该头，须包含 **`application/json` 和/或 `text/event-stream`**，否则 **`406`**。解析请求体后，**仅** `text/event-stream`（不含 JSON）仅允许用于 **`initialize`**（统一 POST 路径上的 SSE 升级）；其它方法仍须能接受 JSON，否则 **`406`**。
  - 常见成功：`200` + JSON 正文；可带 `MCP-Session-Id`、`MCP-Protocol-Version` 等响应头。
  - 若引擎无序列化响应体：返回 **`202 Accepted`** 且正文为空。
  - 请求体有大小上限（源码中 `MAX_CONTENT_LEN`，当前为 1 MiB）。

  **POST `/{ep_name}_sse`（仅 SSE 编译开启）**

  - “仅 SSE 路径”的 POST：`Accept` 可省略（省略时按 JSON 处理）；若带 `Accept`，须包含 `application/json` 或 `text/event-stream`。
  - 须绑定已有会话：`MCP-Session-Id` 头或 `sessionId` 查询参数。
  - 若 JSON-RPC 产生响应，会**推送到该会话已建立的 SSE 连接**；HTTP 层返回 **`202 Accepted`** 且**空正文**；若无活跃 SSE 客户端则 **`503`**（`No active SSE client`）。

  **GET `/{ep_name}` 或 `/{ep_name}_sse`**

  - `CONFIG_MCP_HTTP_SSE_ENABLE` 关闭：**`405`**，正文 `SSE stream is not enabled`。
  - 开启：`Accept` 须含 `text/event-stream`，否则 **`406`**；建立长连接 SSE（异步 handler），支持 **`Last-Event-ID`** 重放（深度等见 `MCP_HTTP_SSE_REPLAY_DEPTH`）；异步启动失败 **`503`**。

  **DELETE `/{ep_name}` 或 `/{ep_name}_sse`**

  - 需要 `MCP-Session-Id`；清理会话与对应 SSE 历史并断开连接。未知会话 **`404`**，成功 **`200`**。

  - 客户端仍可每次请求携带 `Accept: application/json, text/event-stream`，以利于代理兼容与未来行为。

- **HTTP 客户端传输**：由 `MCP_TRANSPORT_HTTP_CLIENT` 控制
  - 通过 HTTP POST 发起出站 MCP 请求
  - 默认发送 `Accept: application/json, text/event-stream`
  - 默认发送 `MCP-Protocol-Version` 请求头

### HTTP 服务端集成

**拒绝含未读正文的请求。** 发送鉴权拒绝响应后，MCP 在 HTTPD 任务内尽力丢弃已到达的数据。最多尝试读取 256 次，每次最多 256 字节，总量不超过 `min(Content-Length, 64 KiB)`。随后请求处理函数返回错误，由 HTTPD 删除会话并跳过对剩余正文的读取。

仅当 `httpd_config_t.open_fn` 和 `close_fn` 均未配置时，MCP 才选择默认 TCP 路径。另行设置会话收发回调时，请显式配置至少一个钩子，以选用自定义路径，避开默认 TCP 的 `shutdown(SHUT_WR)` 和原始 `recv()`。默认 TCP 的丢弃操作本身不投递事件。自定义接收回调必须遵守非阻塞模式，在暂无数据或 TLS 返回 `WANT_READ` 等重试状态时立即返回。避免在该回调中等待后续数据、锁、事件入队或对端确认。

**自定义传输的关闭与送达。** MCP 保留写端和原会话发送回调。HTTPD 在释放会话上下文前调用 `close_fn`，此时 socket 可能已失效。仅在 socket 有效时按协议需要通过传输层的发送路径写出终止帧，例如 TLS `close_notify`。处理部分写入和发送失败，并在 socket 仍有效时关闭它。回调只直接清理自身的私有对象。已注册的用户及传输会话上下文由 HTTPD 通过已登记的释放函数清理。如需提前释放，将相应 setter（`httpd_sess_set_ctx()` 或 `httpd_sess_set_transport_ctx()`）的上下文参数设为 `NULL`，由 HTTPD 执行一次释放。回调返回后，异步任务不得继续使用这些会话状态。

写入成功表示本地传输层已接受数据。请求数据仍未读完时，立即关闭可能触发 TCP 复位，导致已排队的响应截断或终止帧丢失。高时延或迟到的正文分段会增加这一风险。宿主测试中，自定义 TCP 传输在单向 0–10 ms 时延下完整交付了所测的中小正文请求的响应。64 KiB 和 65537 B 的自然突发在单向 10 ms 下出现响应截断和终止帧丢失。70 KB 和 200 KB 的自然突发在单向 2、5、10 ms 下也出现同样的情况。附加时延为 0 ms 时也偶有截断，或在收齐 JSON 响应后缺失终止帧，主要集中在最大几档的突发。如果集成要求在高时延链路上可靠交付大请求的终止帧，请在传输层提供交付机制，并在目标链路上验证。

**HTTPD 与 HTTPS 事件队列。** 每个 HTTPD 实例使用单一任务处理会话。正常请求通过 `httpd_req_recv()` 读取正文时可投递 `HTTP_SERVER_EVENT_ON_DATA`。使用 ESP-IDF 的 `esp_https_server` 时，`httpd_ssl_recv()` 回调在正常读取和拒绝清理时都可投递 `HTTPS_SERVER_EVENT_ON_DATA`。HTTPD 生命周期事件也会投递到默认事件循环。启用事件时，单次投递默认等待队列空间最多 2000 ms。超时设为 `-1` 时可无限等待。队列满时，该任务的等待会延后其他连接的响应。队列持续饱和时，拒绝清理的等待可能随每次最多 256 字节的读取而累加。

如果要求在事件队列满时其他会话仍可继续处理，请在同时提供两个开关的版本上关闭两类事件（`CONFIG_HTTPD_ENABLE_EVENTS` 和 `CONFIG_ESP_HTTPS_SERVER_EVENTS`），或将 `CONFIG_HTTPD_SERVER_EVENT_POST_TIMEOUT` 和 `CONFIG_ESP_HTTPS_SERVER_EVENT_POST_TIMEOUT` 都设为 `0`，并接受队列满时丢弃事件。TLS 运算、握手和应用回调仍可能耗时。

**HEAD 鉴权拒绝。** 受保护路由使用原生 `httpd_resp_send(req, NULL, payload_len)`，线上正文为零字节，`Content-Length` 与同条件的 `GET` 一致。在 ESP-IDF v5.4.5、v5.5.6 和 v6.1 上，原生 `HTTP_SERVER_EVENT_SENT_DATA` 事件的 `data_len` 仍报告声明的表示长度。

### 自定义传输

SDK 通过 `esp_mcp_mgr_config_t.transport` 提供的传输函数表 `esp_mcp_transport_t` 支持自定义传输实现。

## 📖 文档

- [用户指南](https://docs.espressif.com/projects/esp-iot-solution/zh_CN/latest/ai/mcp.html)

## 🤝 贡献

欢迎贡献！请随时提交 Pull Request。

## 📄 许可证

本项目采用 Apache License 2.0 许可证 - 查看 [LICENSE](license.txt) 文件了解详情。

## 🔗 相关链接

- [模型上下文协议规范](https://modelcontextprotocol.io/)
- [ESP-IDF](https://github.com/espressif/esp-idf)
- [ESP-IoT-Solution](https://github.com/espressif/esp-iot-solution)

## 🔒 线程安全

所有链表操作（工具和属性）都是线程安全的，并通过 mutex 保护：

- **工具列表操作**：所有工具列表操作都受 mutex 保护
  - 添加工具 - 线程安全
  - 查找工具 - 线程安全
  - 所有列表操作 - 线程安全

- **属性列表操作**：所有属性列表操作都受 mutex 保护
  - `esp_mcp_property_list_add_property()` - 线程安全
  - 所有 getter 函数 - 线程安全
  - 所有列表操作 - 线程安全

- **线程安全**：所有列表操作自动使用 mutex 保护。不建议直接访问内部链表结构。

## ❓ 常见问题

**Q1：使用包管理器时遇到以下问题**

```
Executing action: create-project-from-example
CMakeLists.txt not found in project directory /home/username
```

**A1：** 这是因为使用了旧版本的包管理器。请在 ESP-IDF 环境中运行 `pip install -U idf-component-manager` 来更新。

**Q2：如何禁用内置 HTTP 传输？**

**A2：** 可在 menuconfig 中分别关闭：
- `Component config → MCP C SDK → Enable built-in HTTP server transport`
- `Component config → MCP C SDK → Enable built-in HTTP client transport`

**Q3：我可以同时使用多个传输协议吗？**

**A3：** 目前一次只能激活一个传输。您需要选择内置的 HTTP 传输或实现自定义传输。

**Q4：SDK 是线程安全的吗？**

**A4：** 是的！所有链表操作（工具和属性）都受 mutex 保护。SDK 设计为可在多线程环境中安全使用。请始终使用提供的 API 函数，而不是直接访问内部链表结构。

**Q5：如何安全地遍历工具或属性？**

**A5：** 所有列表操作都是自动线程安全的。SDK 内部对所有列表访问都使用 mutex 保护。对于高级用例，请参考内部 API 文档。

**Q6：支持哪些类型的请求 ID？**

**A6：** 支持数字（number）和字符串（string）两种请求 ID。请求中的 `null` ID 非法，会返回 `INVALID_REQUEST`。

---

**为 ESP32 和 AI 社区用 ❤️ 制作**
