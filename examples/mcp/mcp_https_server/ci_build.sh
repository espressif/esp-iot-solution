#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

cd "$(dirname "$0")/../../.."
app=examples/mcp/mcp_https_server
build="$(realpath -m "${1:-$app/build_esp32c3_defaults}")"
mkdir -p "$build"
python tools/build_apps.py "$app" --target esp32c3 --find --output "$build/discovery.jsonl"

python - "$app" "$build/discovery.jsonl" <<'PY'
import json
import sys
from pathlib import Path

app, discovery = map(Path, sys.argv[1:])
records = [json.loads(line) for line in discovery.read_text().splitlines()]
found = [(Path(r["app_dir"]).resolve(), r["target"], r["config_name"], r["build_status"]) for r in records]
expected = [(app.resolve(), "esp32c3", "defaults", "should be built")]
if found != expected:
    raise SystemExit(f"Expected one ESP32-C3 HTTPS app with sdkconfig.defaults, found {found}")
print(found)
PY

# Disposable compile-only fixture. Keep the PEM inputs outside CI artifacts.
cert_dir="$(mktemp -d)"
trap 'rm -rf "$cert_dir"' EXIT
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -days 1 \
    -subj /CN=mcp-ci.invalid -addext subjectAltName=DNS:mcp-ci.invalid \
    -keyout "$cert_dir/prvtkey.pem" -out "$cert_dir/servercert.pem"
# The empty example default deliberately exits before starting the listener.
# Use a compile-only token to keep the complete Wi-Fi and TLS path in the image.
printf '%s\n' 'CONFIG_MCP_HTTP_AUTH_BEARER_TOKEN="mcp-ci-compile-only"' > "$cert_dir/sdkconfig.ci"

idf.py --version
idf.py -C "$app" -B "$build" -DIDF_TARGET=esp32c3 -DSDKCONFIG="$build/sdkconfig" \
    -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;$cert_dir/sdkconfig.ci" \
    -DMCP_HTTPS_CERT_DIR="$cert_dir" build 2>&1 | tee "$build/build_log.txt"

python - "$build" <<'PY'
import json
import sys
from pathlib import Path

build = Path(sys.argv[1])
project = json.loads((build / "project_description.json").read_text())
sdk = Path("components/mcp-c-sdk").resolve()
if project["target"] != "esp32c3" or sdk not in map(Path, project["build_component_paths"]):
    raise SystemExit(f"Unexpected target or SDK binding: {project['target']}, expected {sdk}")
config = set((build / "sdkconfig").read_text().splitlines())
required = {
    "CONFIG_ESP_HTTPS_SERVER_ENABLE=y",
    "CONFIG_MBEDTLS_TLS_SERVER=y",
    "CONFIG_MCP_TRANSPORT_HTTP_SERVER=y",
    "CONFIG_MCP_HTTP_AUTH_ENABLE=y",
    'CONFIG_MCP_HTTP_AUTH_BEARER_TOKEN="mcp-ci-compile-only"',
    "# CONFIG_MCP_HTTP_SSE_ENABLE is not set",
    "# CONFIG_MCP_HTTP_OAUTH_METADATA_ENABLE is not set",
    "# CONFIG_MCP_HTTP_AUTH_JWT_VERIFY_ENABLE is not set",
}
if required - config:
    raise SystemExit(f"Unexpected HTTPS profile: missing {sorted(required - config)}")
for suffix in ("elf", "bin"):
    artifact = build / f"mcp_https_server.{suffix}"
    if not artifact.is_file() or not artifact.stat().st_size:
        raise SystemExit(f"Missing build artifact: {artifact}")
link_map = (build / "mcp_https_server.map").read_text()
for symbol in ("httpd_ssl_start", "httpd_ssl_stop", "esp_mcp_mgr_set_http_listener"):
    if f".text.{symbol}" not in link_map:
        raise SystemExit(f"Missing HTTPS listener code in link map: {symbol}")
print(f"ESP32-C3 SDK binding: {sdk}")
PY
sha256sum "$build/mcp_https_server.elf" "$build/mcp_https_server.bin"
