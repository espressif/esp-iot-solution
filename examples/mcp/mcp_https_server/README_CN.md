# MCP HTTPS 服务端

[English](README.md)

本示例在 ESP32-C3 上提供 `https://<设备地址>/mcp`，使用 JSON Streamable HTTP 和预配置 Bearer token。示例关闭 SSE 和 OAuth 自动发现，`ping` 工具返回 `pong`。

## 配置与构建

使用 ESP-IDF v5.4.2、v5.5.6、v6.0.1 或 v6.1，以及至少 4 MB flash 的开发板。示例使用当前仓库中的 SDK。

1. 按[证书生成命令](README.md#build-and-run)创建开发 CA 和设备证书。证书 SAN 使用实际访问的 DNS 名称。通过 IP 访问时使用对应的 `IP:` SAN。将证书链和匹配私钥分别保存为 `servercert.pem` 和 `prvtkey.pem`，并设置 `MCP_HTTPS_CERT_DIR` 指向该目录。
2. 运行 `idf.py set-target esp32c3` 和 `idf.py menuconfig`。在 **Example Connection Configuration** 中配置 Wi-Fi，在 **Model Context Protocol** 中配置 `CONFIG_MCP_HTTP_AUTH_BEARER_TOKEN`。请使用独立的 token。token 为空时，示例不会启动监听。
3. 运行 `idf.py build`，再运行 `idf.py -p PORT flash monitor`。日志出现监听就绪后，使用与设备同一 LAN 的客户端连接。固件内嵌设备证书和私钥，保管好私钥、`sdkconfig` 和固件。部署时请使用设备独立凭据与合适的配置方式。

## 客户端连接

客户端配置 CA 文件 `ca.pem`，并验证设备名称和证书有效期。将 Wi-Fi/LAN 上用于访问设备的名称写入 HTTPS URL，Bearer token 使用设备配置值。可直接使用[英文说明中的 curl 命令](README.md#connect-with-a-preconfigured-bearer-token)执行 `initialize`、`notifications/initialized` 和 `tools/call`，在初始化后的请求中携带返回的 `MCP-Session-Id`。

缺失 token 返回 401，错误 token 返回 403。通过 SDK 维护 API 更换或清除 token 后，旧会话失效。更换后用新 token 重新初始化。

## 启停与所有权

应用持有 PEM 和 listener context。每次启动重新使用 `HTTPD_SSL_CONFIG_DEFAULT()` 生成配置，调整 URI 容量后调用 `httpd_ssl_start()`。本示例独占网络接口创建，没有设备内 HTTP 客户端。启动 listener 前和登记完路由后分别检查 ESP-NETIF 接口数为零，随后才启用 Wi-Fi STA，连接成功后报告就绪。路由配置失败时维持 Wi-Fi 关闭。

应用须在启动和路由变更期间隔离全部请求来源，包括其他接口、IPv6、loopback 客户端和应用直接分发。发布后若需改动路由，先成功 stop，再恢复隔离并重启登记。路由配置失败时保持隔离，禁止发布 listener。SDK 排空工作后调用配对的 `httpd_ssl_stop()`。按回调合同，停止失败时保留原 handle 和 context 供重试。

在 stock ESP-IDF v5.4 至 v5.4.3、v5.5 至 v5.5.3 及 v6.0 上，如果 TLS 上下文已创建而底层 HTTP 服务启动失败，`httpd_ssl_start()` 可能保留 TLS 分配，且不会返回可用的 listener 句柄。此时保持 listener 隔离且不发布。若应用需要在进程内重试启动，请使用包含 TLS 启动失败清理的后端。受影响系列中最早包含该修复的正式版本为 v5.4.4、v5.5.4 和 v6.0.1。

在 stock ESP-IDF v5.4 至 v5.4.5、v5.5 至 v5.5.5、v6.0 至 v6.0.2 上，HTTPD 注册路由时分配 URI 副本失败可能留下失效的路由槽位。此时保持 listener 隔离且不发布，正常 stop 或重试可能无法恢复。处理器槽位不足后的回滚覆盖的是另一条路径。

配对 listener 与 Bearer 维护接口见 [SDK 使用说明](../../../components/mcp-c-sdk/README.md)。
