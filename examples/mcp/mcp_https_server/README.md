# MCP server over HTTPS

[中文](README_CN.md)

This ESP32-C3 example exposes a JSON Streamable HTTP endpoint at `https://<device>/mcp`. Configure the client with a Bearer token and the server CA. SSE and OAuth discovery are disabled. The `ping` tool returns `pong`.

## Build and run

Use ESP-IDF v5.4.2, v5.5.6, v6.0.1 or v6.1 and a board with at least 4 MB flash. The example uses the SDK from this checkout. Create a development CA and a matching server certificate. Replace `mcp-device.local` in both the SAN and the client URL with a DNS name that resolves to the board. For a literal LAN address, use an `IP:` SAN instead of `DNS:`.

```sh
cert_dir="$(mktemp -d)"
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -days 7 \
  -subj /CN=MCP-Dev-CA -addext 'basicConstraints=critical,CA:TRUE' \
  -keyout "$cert_dir/ca.key" -out "$cert_dir/ca.pem"
openssl req -new -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
  -subj /CN=mcp-device.local -keyout "$cert_dir/prvtkey.pem" -out "$cert_dir/server.csr"
printf '%s\n' 'subjectAltName=DNS:mcp-device.local' 'extendedKeyUsage=serverAuth' > "$cert_dir/server.ext"
openssl x509 -req -in "$cert_dir/server.csr" -CA "$cert_dir/ca.pem" -CAkey "$cert_dir/ca.key" \
  -CAcreateserial -days 7 -extfile "$cert_dir/server.ext" -out "$cert_dir/servercert.pem"

export MCP_HTTPS_CERT_DIR="$cert_dir"
idf.py set-target esp32c3
idf.py menuconfig
idf.py build
idf.py -p PORT flash monitor
```

In menuconfig, set the Wi-Fi SSID and password under **Example Connection Configuration** and set **MCP HTTP Bearer token** under **Model Context Protocol** (`CONFIG_MCP_HTTP_AUTH_BEARER_TOKEN`). Use a unique token. The example leaves the listener closed when the token is empty. Only `servercert.pem` and `prvtkey.pem` are embedded. Supply the PEM leaf certificate followed by any intermediate chain. Keep the CA key, server key, sdkconfig and built firmware private. Use device-specific credentials and suitable provisioning for deployment.

## Connect with a preconfigured Bearer token

Configure the client to trust `ca.pem` and verify the device name and certificate validity. Use the same name in the URL and the certificate SAN. Set `MCP_TOKEN` in your shell to the value configured on the device. Capture the session ID from initialize and send it on subsequent requests.

```sh
url=https://mcp-device.local/mcp
headers="$(mktemp)"
mcp_post() {
  curl --fail-with-body --cacert "$cert_dir/ca.pem" \
    -H "Authorization: Bearer $MCP_TOKEN" -H 'Content-Type: application/json' \
    -H 'Accept: application/json, text/event-stream' "$@" "$url"
}

mcp_post -D "$headers" --data '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-03-26","capabilities":{},"clientInfo":{"name":"curl","version":"1"}}}'
session="$(awk 'tolower($1) == "mcp-session-id:" {gsub(/\r/, "", $2); print $2}' "$headers")"
rm -f "$headers"
test -n "$session"
mcp_post -H "MCP-Session-Id: $session" -H 'MCP-Protocol-Version: 2025-03-26' \
  --data '{"jsonrpc":"2.0","method":"notifications/initialized"}'
mcp_post -H "MCP-Session-Id: $session" -H 'MCP-Protocol-Version: 2025-03-26' \
  --data '{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"ping","arguments":{}}}'
```

A missing token returns 401, and an incorrect token returns 403. Changing or clearing the token through the SDK maintenance APIs invalidates sessions. Initialize a new session with the new credential after a change.

## Listener lifecycle

The application owns the PEM material and listener context. Each start builds a fresh `HTTPD_SSL_CONFIG_DEFAULT()`, adjusts URI capacity and calls `httpd_ssl_start()`. This example starts the listener and registers all routes before starting its only network connection, Wi-Fi STA. It checks for zero ESP-NETIF interfaces before start and again before enabling Wi-Fi. The example owns interface creation and has no local HTTP clients. It reports readiness after Wi-Fi connects.

Keep every request source isolated during listener startup and all route changes, including other interfaces, IPv6, loopback clients and direct application dispatch. After publication, change routes by stopping successfully, restoring isolation, starting and registering again. If route setup fails, the example keeps Wi-Fi off and the listener remains unpublished. The SDK drains work and invokes the paired `httpd_ssl_stop()`. A failed backend stop retains the handle and context for retry under the callback contract.

On stock ESP-IDF v5.4 through v5.4.3, v5.5 through v5.5.3, and v6.0, `httpd_ssl_start()` may leave TLS allocations behind if the underlying HTTP server fails to start after the TLS context is created. No usable listener handle is returned. Keep the listener isolated and unpublished. For in-process startup retries, use a backend with TLS start-failure cleanup. The first fixed releases in the affected series are v5.4.4, v5.5.4, and v6.0.1.

On stock ESP-IDF v5.4 through v5.4.5, v5.5 through v5.5.5, and v6.0 through v6.0.2, failing to allocate the URI copy during route registration can leave a stale route slot. Keep the listener isolated and unpublished. Ordinary stop or retry may fail to recover it. Rollback after exhausting handler slots covers a separate path.

See the [SDK HTTP server integration guide](../../../components/mcp-c-sdk/README.md) for the opt-in listener and Bearer maintenance contracts.
