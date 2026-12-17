idf_component_register(SRCS "test_mcp_http_auth.c"
                       PRIV_REQUIRES mcp-c-sdk esp_http_server esp_event unity)

set(WRAPPED_SYMS
    malloc
    calloc
    realloc
    strdup
    strndup
    esp_mcp_mgr_emit_message
    httpd_start
    httpd_stop
    httpd_register_uri_handler
    httpd_unregister_uri_handler
    httpd_unregister_uri
    httpd_req_get_hdr_value_len
    httpd_req_get_hdr_value_str
    httpd_req_get_url_query_len
    httpd_req_get_url_query_str
    httpd_query_key_value
    httpd_resp_set_status
    httpd_resp_set_type
    httpd_resp_set_hdr
    httpd_resp_send
    httpd_resp_send_err
    httpd_resp_send_chunk
    httpd_req_recv
    httpd_req_async_handler_begin
    httpd_req_async_handler_complete
    httpd_req_to_sockfd
    httpd_sess_trigger_close
    xTaskCreatePinnedToCore
    esp_fill_random
    esp_mcp_mgr_req_handle
    esp_mcp_mgr_set_request_context
    esp_mcp_mgr_clear_session_state
)

foreach(sym ${WRAPPED_SYMS})
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=${sym}")
endforeach()
