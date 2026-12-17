idf_component_register(SRCS "mcp_https_server.c"
                       PRIV_REQUIRES esp_event esp_http_server esp_https_server esp_netif nvs_flash)

set(MCP_HTTPS_CERT_DIR "$ENV{MCP_HTTPS_CERT_DIR}" CACHE PATH "Directory with servercert.pem and prvtkey.pem")
if(NOT MCP_HTTPS_CERT_DIR OR NOT EXISTS "${MCP_HTTPS_CERT_DIR}/servercert.pem"
                         OR NOT EXISTS "${MCP_HTTPS_CERT_DIR}/prvtkey.pem")
    message(FATAL_ERROR "Set MCP_HTTPS_CERT_DIR to a directory containing servercert.pem and prvtkey.pem")
endif()
target_add_binary_data(${COMPONENT_LIB} "${MCP_HTTPS_CERT_DIR}/servercert.pem" TEXT RENAME_TO mcp_server_cert)
target_add_binary_data(${COMPONENT_LIB} "${MCP_HTTPS_CERT_DIR}/prvtkey.pem" TEXT RENAME_TO mcp_server_key)
