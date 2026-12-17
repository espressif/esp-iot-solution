idf_component_register(SRC_DIRS "."
                       PRIV_INCLUDE_DIRS "."
                       PRIV_REQUIRES unity mcp-c-sdk test_utils cjson esp_http_client esp_http_server
                       WHOLE_ARCHIVE)
