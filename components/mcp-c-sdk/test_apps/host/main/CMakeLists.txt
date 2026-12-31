idf_component_register(SRCS "test_mcp_handles.c" "test_mcp_tool_arguments.c"
                       PRIV_INCLUDE_DIRS "../../../src/priv_include"
                       PRIV_REQUIRES mcp-c-sdk unity cjson esp_timer)
