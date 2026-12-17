# ChangeLog

## Unreleased

### Added

- Add opt-in paired listener callbacks for the built-in MCP HTTP transport and an ESP32-C3 example using the ESP-IDF HTTPS server with JSON and preconfigured Bearer authentication.
- Add per-instance runtime maintenance rotation for the built-in HTTP server's non-JWT Bearer token. Set and clear can change the credential only when no SDK SSE request is reserved, active, or still being handed back to HTTPD. While SSE is busy, a change returns `ESP_ERR_INVALID_STATE`, leaves the current credential, sessions, replay history and stream state intact, and must be retried by the application. Setting the same valid value or repeating a clear has no effect when the instance's lifecycle state permits the call. A successful change invalidates prior sessions and replay history. Clients using those sessions must initialize again. Already authorized ordinary requests may finish.

### Fixed

- Allow retrying the built-in HTTP server stop after a teardown failure. Keep the manager and engine binding intact if deinitialization fails.
- Reject malformed runtime Bearer tokens for the built-in HTTP server before changing the credential or invalidating sessions and SSE replay history.

## [v2.2.1]

### Fixed

- Synchronous and task-based `tools/call` requests now apply declared defaults to omitted optional parameters and validate required parameters even when the entire `arguments` object is omitted.
- Prevent pointer truncation in MCP manager and transport handles on 64-bit Linux. Keep the `uint32_t` handle types on 32-bit targets for source and ABI compatibility.
- Stop protected HTTP requests at authorization failure, before protocol negotiation, session changes or tool dispatch. Rejected HEAD requests send only headers with the same Content-Length as GET. The server closes rejected connections with unread request bodies after attempting to discard available data.

## [v2.2.0]

### Added

- Xiaozhi 2026-07-28 request metadata for server/discover, tools/list and tools/call, independent of the legacy initialize lifecycle.
- Tool request context callbacks and validators, required client capabilities, user-only list filtering, and string maxLength constraints.
- Xiaozhi legacy JSON-RPC tool error compatibility within the explicit Xiaozhi mode.
- Explicit per-engine Xiaozhi compatibility mode, disabled by default, with stateless legacy requests, upstream version advertisements, registration-order listing and legacy image wrapping.

### Fixed

- Xiaozhi argument defaults, modern strict integer validation, complete-response pagination budgets and long cursors are isolated from the generic SDK argument and pagination paths.
- Exact safe-integer response IDs and bounded, strict JSON input parsing in Xiaozhi mode; generic response metadata, parsing and reinitialization behavior remain unchanged.


## [v2.1.0]

### Added

- **Request ID cache size**: Add `CONFIG_MCP_RECENT_REQUEST_IDS_MAX` with a range of 1–64 and a default of 64. Smaller values reduce RAM use and the duplicate-detection window.

### Changed

- **Session and subscription memory**: Allocate named sessions and resource subscriptions on demand, and release their storage during cleanup. Existing capacity limits remain in effect.
- **Response memory**: Transfer the JSON-RPC response buffer to the caller without making an additional copy. Release it with `esp_mcp_free_response()`, including error responses returned with a non-`ESP_OK` status.

### Fixed

- **Session cleanup synchronization**: Serialize cleanup with message handling and protect session state snapshots. Cleanup from a synchronous engine callback returns `ESP_ERR_INVALID_STATE`; defer it until message handling returns.
- **HTTP session lock order**: Clear expired and deleted engine sessions after releasing the SSE mutex, avoiding a lock inversion with notification callbacks.
- **Response allocator**: Free response buffers through `cJSON_free()` to respect custom cJSON allocation hooks.

## [v2.0.2]

### Fixed

- **Request id reuse**: `initialize` is no longer rejected as a duplicate request id, so a repeated initialize can clear the remembered ids. Added `esp_mcp_clear_recent_request_ids()` / `esp_mcp_mgr_clear_recent_request_ids()` to drop only that cache. A NULL session id clears ids recorded when no session id was set, and leaves initialize state in place. Re-initialize clears only that session's request ids, resource subscriptions, and tasks.

## [v2.0.1~1] - 2026-10-22

### Bundled example updates

- Enlarge the ESP32-C6 MCP Client example's factory partition to `0x140000`, so the built example fits the partition.
- No changes to the MCP SDK component implementation or public API.

## [v2.0.1] - 2026-05-18

This release keeps `mcp-c-sdk` build-compatible with **ESP-IDF 5.5** and **ESP-IDF 6.0.1+** while preserving the v2.0.0 Streamable HTTP, SSE, OAuth/JWT, and task-capable MCP behavior.

### Changed

- **Component version**: Bumped the manifest version from **`2.0.0~1`** to **`2.0.1`**.
- **JSON stack**: Standardized on managed **`espressif/cjson`** for all supported IDF versions:
  - `CMakeLists.txt` now uses `cjson` in `PRIV_REQUIRES` instead of the legacy built-in `json` component.
  - `idf_component.yml` declares `espressif/cjson: "1.*"`.
- **Test apps**: `test_apps/main/CMakeLists.txt` now depends on `cjson` directly (aligned with the component itself).

### Fixed

- **IDF 6 / Mbed TLS 4.x (HTTP server transport)**: Removed direct includes of private Mbed TLS headers (`mbedtls/rsa.h`, `mbedtls/ecp.h`, `mbedtls/ecdsa.h`). JWT verification now uses public `mbedtls_pk`, `mbedtls/bignum.h`, and `mbedtls/asn1*.h` only.
- **JWT RS256 verification**: Build DER `SubjectPublicKeyInfo` from JWK `n` / `e`, import the key with `mbedtls_pk_parse_public_key()`, and verify with `mbedtls_pk_verify()`.
- **JWT ES256 verification**: Build DER `SubjectPublicKeyInfo` from JWK `x` / `y`, convert JWT raw `R || S` signatures to ASN.1 DER, and verify through `mbedtls_pk_verify()`.
- **HTTP client build on IDF 6+**: Added a `default` branch in `esp_mcp_http_client_event_handler()` so newly introduced `esp_http_client` event IDs (for example `HTTP_EVENT_ON_HEADERS_COMPLETE` and `HTTP_EVENT_ON_STATUS_CODE`) do not trigger `-Werror=switch` when building with newer ESP-IDF.

## [v2.0.0] - 2026-04-13

Targets **MCP protocol `2025-11-25`** as the default negotiated surface (with **legacy `2024-11-05`** transport still selectable via Kconfig where applicable). This release aligns the SDK with **Streamable HTTP** (JSON-RPC over HTTP + SSE), optional **OAuth** discovery metadata, richer **auth** options, and the **Prompts / Resources / Completions / Tasks** capability set.

### Added

#### Engine, tools, and capability modules

- **Prompts**: Register static or dynamic prompts; engine handles `prompts/list` and `prompts/get` with render callbacks (`esp_mcp_prompt.h`, `esp_mcp_prompt.c`).
- **Resources**: Register resources with optional dynamic `read` callbacks; engine handles `resources/list`, `resources/templates/list`, and `resources/read` (`esp_mcp_resource.h`, `esp_mcp_resource.c`).
- **Completions**: Optional completion provider wired to `completion/complete` (`esp_mcp_completion.h`, `esp_mcp_completion.c`).
- **Tasks (experimental)**: Internal task store and lifecycle helpers (`esp_mcp_task.c` / `esp_mcp_task_priv.h`, not public API) supporting async `tools/call` flows and JSON-RPC **`tasks/list`**, **`tasks/get`**, **`tasks/result`**, **`tasks/cancel`** in the engine.
- **Tools**: Expanded tool registration and execution paths to match updated MCP method behavior (including task-augmented `tools/call` where enabled).

#### HTTP server transport (`esp_mcp_http_server.c`)

- **Streamable HTTP**: MCP primary JSON-RPC on **`POST`**; **SSE** stream on **`GET`** with `Accept: text/event-stream` for server-initiated JSON-RPC notifications and downstream traffic.
- **Sessions**: **`MCP-Session-Id`** header support, session registry, TTL / idle behavior (Kconfig), and session termination (**`DELETE`**) where configured.
- **Protocol negotiation**: **`MCP-Protocol-Version`** response header and compatibility checks against client `Protocol-Version` / request headers.
- **Authentication**: Transport-level **Bearer** token checks; optional **JWT** verification skeleton (claims, audience, issuer, time skew, optional **JWKS** / inline key material, optional **signature** path); **`WWW-Authenticate`** and scope-insufficient paths for OAuth-style clients.
- **OAuth metadata**: HTTP handlers for **`.well-known/oauth-protected-resource`** and **`.well-known/oauth-authorization-server`** when enabled.
- **CORS**: Optional staging of **`Access-Control-Allow-Origin`** and related headers for browser clients (with safe pointer lifetime handling vs `esp_http_server` header storage).
- **Operational responses**: Structured HTTP status usage (e.g. **201/202** session creation, **406** unacceptable SSE, **503** overload), **`ping`** health, and clearer error bodies for JSON-RPC errors where applicable.
- **SSE implementation**: Async client tasks, event IDs / sequencing, optional resume hints, queueing, and backpressure-related safeguards (see Kconfig for buffer sizes and task stack).

#### HTTP client transport (`esp_mcp_http_client.c`)

- **Streamable client**: Outbound **`POST`** for JSON-RPC; inbound **SSE** parsing for default `message` events and dispatch into the manager.
- **Session & auth**: Track **`MCP-Session-Id`** from responses; apply **Authorization** headers; retry paths for **401/403** where implemented; align **`HTTP_EVENT_ON_FINISH`** handling so pending manager callbacks are not left unresolved on error statuses.

#### Manager (`esp_mcp_mgr.c`)

- **Request context**: Per-request session / routing context for tools, tasks, and notifications.
- **Pending JSON-RPC**: Queue and completion of outbound/inbound requests so `tools/call`, `tasks/*`, and SSE-delivered messages resolve correctly.
- **Integration**: Coordinates engine, transports, and task objects for **initialize**, **notifications**, **tools/***, **resources/***, **prompts/***, **completion/***, **tasks/***, and **logging** where exposed.

#### Tests (`components/mcp-c-sdk/test_apps`)

- **On-target**: Large expansion of `test_mcp_c_sdk.c` covering initialization, tools (list/call/pagination), resources, prompts, completions, tasks, auth gates, SSE behavior, and error codes.
- **Host pytest**: `pytest_mcp.py` updates; new **`pytest_mcp_http_integration.py`** for HTTP-level checks against a running server.
- **Runner**: **`run_test_apps.sh`** to drive builds and tests with multiple **`sdkconfig.ci.*`** profiles.
- **CI profiles**: Dedicated **`sdkconfig.ci.*`** fragments for combinations such as **SSE on/off**, **auth on/off**, **JWT claims / signature**, **OAuth metadata on/off**, **protocol default 2024**, **session TTL**, **tool list/call limits**, missing HTTP client/server components, etc.
- **Repository wiring**: Root **`pytest.ini`** and **`tools/ci/executable-list.txt`** updates so CI can discover and run the new scripts.

#### Documentation (`docs/`)

- **User guides (EN & ZH)**: New topic pages under `docs/en/mcp/` and `docs/zh_CN/mcp/`:
  - `core_and_manager.rst` — engine vs manager responsibilities
  - `tooling_and_data.rst` — tools and structured data
  - `prompt_resource_completion.rst` — prompts, resources, completions
- **Overview**: `docs/en/ai/mcp.rst` and `docs/zh_CN/ai/mcp.rst` updated to link into the split structure.
- **API reference**: `docs/Doxyfile` **INPUT** extended with **`esp_mcp_prompt.h`**, **`esp_mcp_resource.h`**, **`esp_mcp_completion.h`** (in addition to existing engine/mgr/tool/data/property headers).

#### Examples (`examples/mcp/`)

- **`mcp_client`**: Updated **`main/Kconfig`**, **`sdkconfig.defaults`**, **`partitions.csv`**, **`README.md`**, and **`mcp_client.c`** (initialize ordering, tools/list/call, optional resources/prompts demos, pagination); added **`README_CN.md`**.
- **`mcp_server`**: Extended **`mcp_server.c`** and server **`Kconfig`**; **`sdkconfig.defaults`** and **`partitions.csv`**; expanded **`README.md`** and added **`README_CN.md`**.
- **CI matrix**: **`examples/mcp/mcp_server/ci/sdkconfig.matrix/*.defaults`** — many named presets (baseline SSE/auth, JWT variants, JWKS valid/invalid, metadata off, TTL short, health endpoint unavailable, GET **405**, server-only mode, etc.).
- **Scripts**: **`test_kconfig_matrix.sh`** (matrix validation), **`test_sse_e2e.sh`** (SSE end-to-end), **`gen_es256_test_materials.sh`** (JWT test key material for CI).

### Changed

- **HTTP server & client**: Major internal redesign of **`esp_mcp_http_server.c`** and **`esp_mcp_http_client.c`** for Streamable HTTP, session lifecycle, SSE, and auth—file size and behavior differ substantially from v1.0.x line-oriented server-only usage.
- **Engine**: **`esp_mcp_engine.c`** grown to implement the full method surface (including tasks and streaming-related notifications) and stricter protocol checks.
- **Manager**: **`esp_mcp_mgr.c`** expanded for session-aware routing, pending RPC bookkeeping, and transport callbacks; callers should re-validate threading and callback assumptions.

### Upgrade / migration

- Re-test any custom **HTTP** integration: **SSE**, **`MCP-Session-Id`**, and **auth** headers change observable wire behavior.
- If you relied only on **simple POST JSON-RPC** without sessions or SSE, enable or mock the corresponding Kconfig options and verify server logs and client sequencing (**`initialize`** must complete before **`tools/list`** / **`tools/call`** in strict clients).
- Run the updated **`test_apps`** and, where possible, **`pytest_mcp_http_integration`** against your deployment before production rollout.

## [v1.0.0]

### Added
- **MCP Client Support**: Added complete HTTP client transport implementation for outbound MCP requests
  - New transport: `esp_mcp_transport_http_client` for client-side MCP communication:
    - Automatic URL construction from base URL and endpoint name
    - Support for chunked and non-chunked HTTP responses
    - Automatic response buffer management and cleanup
    - Error handling for network failures and timeouts
  - New API functions for building and sending MCP requests:
    - `esp_mcp_mgr_post_info_init()`: Send initialize request to remote MCP server
    - `esp_mcp_mgr_post_tools_list()`: Send tools/list request with optional cursor-based pagination
    - `esp_mcp_mgr_post_tools_call()`: Send tools/call request to execute remote tools
  - New low-level API: `esp_mcp_mgr_perform_handle()` for sending custom JSON-RPC requests
  - Asynchronous response handling with callback mechanism via `esp_mcp_mgr_resp_cb_t`
  - Example client application (`examples/mcp/mcp_client`) demonstrating complete client usage
- Added `esp_mcp_mgr_req_t` structure for building MCP requests with union-based parameters for different request types
- Added `esp_mcp_mgr_resp_cb_t` callback type for handling asynchronous responses from outbound requests
- Added deprecated alias `esp_mcp_transport_http` for backward compatibility (maps to `esp_mcp_transport_http_server`)
- Added transport layer separation: `esp_mcp_transport_http_server` and `esp_mcp_transport_http_client` as distinct transports

### Changed
- Changed transport structure: added optional `request` callback to `esp_mcp_transport_t` for client-side outbound requests
- Separated HTTP transports: split `esp_mcp_transport_http` into `esp_mcp_transport_http_server` and `esp_mcp_transport_http_client`

### Improved
- Improved HTTP server transport layer error handling and resource management
  - Added content length validation (max 1MB) and timeout handling (max 10 consecutive timeouts)
  - Improved error reporting for invalid requests and receive timeouts
  - Changed `sprintf` to `snprintf` for safer string formatting
- Improved architecture clarity: documented 3-layer architecture (Manager/Router, Transport, Engine) in README
- Improved code organization: separated HTTP server and client transports into distinct implementations

### Fixed
- Fixed missing `SLIST_REMOVE` call in `esp_mcp_mgr_delete()` when cleaning up pending callbacks

### Deprecated
- **Transport API**: The `esp_mcp_transport_http` symbol is deprecated and will be removed in a future release
  - Use `esp_mcp_transport_http_server` for server mode
  - Use `esp_mcp_transport_http_client` for client mode
  - The deprecated alias currently maps to `esp_mcp_transport_http_server` for backward compatibility

## v0.1.0

This is the first release version for [Model Context Protocol](https://modelcontextprotocol.io/specification/versioning) component in Espressif Component Registry, more detailed descriptions about the project, please refer to [User_Guide](https://docs.espressif.com/projects/esp-iot-solution/en/latest/ai/mcp.html).

Features:
- JSON-RPC 2.0 Communication: Request/response communication based on JSON-RPC 2.0 standard
- Tool Registration: Register and call tools with structured parameters
- Transport Support: Supports HTTP server communication methods
