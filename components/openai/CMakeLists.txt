set(requires tcp_transport esp_http_client)
if(IDF_VERSION_MAJOR LESS 6)
    list(APPEND requires json)
endif()

idf_component_register(SRC_DIRS "."
                       INCLUDE_DIRS "include"
                       REQUIRES ${requires})

include(package_manager)
cu_pkg_define_version(${CMAKE_CURRENT_LIST_DIR})
