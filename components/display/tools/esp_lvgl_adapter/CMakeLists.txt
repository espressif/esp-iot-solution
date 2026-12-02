include($ENV{IDF_PATH}/tools/cmake/version.cmake)

set(ADAPTER_PRIV_REQ esp_timer esp_mm esp_pm efuse esp_psram)

idf_build_get_property(target IDF_TARGET)
if(${target} STREQUAL "esp32p4" OR ${target} STREQUAL "esp32s31")
    list(APPEND ADAPTER_PRIV_REQ esp_driver_ppa)

    if(EXISTS "${IDF_PATH}/components/esp_driver_dma/include/esp_async_color_convert.h")
        set(_has_async_color_convert ON)
        list(APPEND ADAPTER_PRIV_REQ esp_driver_dma)
    endif()
endif()

set(_efuse_header "${IDF_PATH}/components/efuse/include/esp_efuse.h")
if(EXISTS "${_efuse_header}")
    file(READ "${_efuse_header}" _efuse_content)
    string(FIND "${_efuse_content}" "esp_efuse_is_flash_encryption_enabled" _efuse_api_pos)
    if(_efuse_api_pos EQUAL -1)
        list(APPEND ADAPTER_PRIV_REQ bootloader_support)
    endif()
else()
    list(APPEND ADAPTER_PRIV_REQ bootloader_support)
endif()

idf_build_get_property(build_components BUILD_COMPONENTS)
if(CMAKE_BUILD_EARLY_EXPANSION)
    # The final build list is not populated yet; these directories are already discovered.
    idf_build_get_property(_adapter_component_dirs BUILD_COMPONENT_DIRS)
    foreach(_adapter_component_dir IN LISTS _adapter_component_dirs)
        get_filename_component(_adapter_component_name "${_adapter_component_dir}" NAME)
        list(APPEND build_components "${_adapter_component_name}")
    endforeach()
endif()

set(lvgl_name "")
if("lvgl" IN_LIST build_components)
    set(lvgl_name "lvgl")
elseif("lvgl__lvgl" IN_LIST build_components)
    set(lvgl_name "lvgl__lvgl")
endif()

if(NOT lvgl_name)
    set(lvgl_name "lvgl__lvgl")
endif()

set(lvgl_ver "")
if(DEFINED ENV{LVGL_VERSION} AND NOT "$ENV{LVGL_VERSION}" STREQUAL "")
    set(lvgl_ver "$ENV{LVGL_VERSION}")
elseif("${lvgl_name}" IN_LIST build_components)
    idf_component_get_property(lvgl_ver ${lvgl_name} COMPONENT_VERSION)
endif()

if("${lvgl_ver}" STREQUAL "" AND "${lvgl_name}" IN_LIST build_components AND
   NOT CMAKE_BUILD_EARLY_EXPANSION)
    # Local source components may have no manifest version. Parse the complete
    # source version because rotation-in-draw hooks support specific minors.
    idf_component_get_property(_adapter_lvgl_dir ${lvgl_name} COMPONENT_DIR)
    foreach(_adapter_version_header IN ITEMS "include/lvgl/lv_version.h" "lv_version.h" "lvgl.h")
        set(_adapter_version_header "${_adapter_lvgl_dir}/${_adapter_version_header}")
        if(EXISTS "${_adapter_version_header}")
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_adapter_version_header}")
            foreach(_adapter_version_part IN ITEMS MAJOR MINOR PATCH)
                set(_adapter_version_${_adapter_version_part} "")
                file(STRINGS "${_adapter_version_header}" _adapter_version_line LIMIT_COUNT 1
                     REGEX "^[ \t]*#[ \t]*define[ \t]+LVGL_VERSION_${_adapter_version_part}[ \t]+[0-9]+")
                if(_adapter_version_line MATCHES "LVGL_VERSION_${_adapter_version_part}[ \t]+([0-9]+)")
                    set(_adapter_version_${_adapter_version_part} "${CMAKE_MATCH_1}")
                endif()
            endforeach()
            if(NOT "${_adapter_version_MAJOR}" STREQUAL "" AND
               NOT "${_adapter_version_MINOR}" STREQUAL "" AND
               NOT "${_adapter_version_PATCH}" STREQUAL "")
                set(lvgl_ver "${_adapter_version_MAJOR}.${_adapter_version_MINOR}.${_adapter_version_PATCH}")
                break()
            endif()
        endif()
    endforeach()
    if("${lvgl_ver}" STREQUAL "")
        message(WARNING "Cannot determine LVGL version; assuming LVGL 9. Set LVGL_VERSION for a custom LVGL source layout.")
    endif()
endif()

if("${lvgl_ver}" STREQUAL "")
    # Retain the v9 fallback for discovery and unrecognized custom source layouts.
    set(lvgl_ver "9.0.0")
endif()

if(CONFIG_ESP_LVGL_ADAPTER_ROTATE_IN_DRAW AND NOT CMAKE_BUILD_EARLY_EXPANSION AND
   lvgl_ver VERSION_GREATER_EQUAL "9.0.0" AND
   (lvgl_ver VERSION_LESS "9.5.0" OR NOT lvgl_ver VERSION_LESS "9.7.0"))
    message(FATAL_ERROR "esp_lvgl_adapter: ROTATE_IN_DRAW supports LVGL 9.5.x and 9.6.x; disable this option for other LVGL versions")
endif()

set(ADAPTER_SRCS
    "src/adapter/esp_lv_adapter.c"
    "src/display/display_manager.c"
    "src/display/bridge/common/display_bridge_common.c"
    "src/display/bridge/common/display_pending_regions.c"
    "src/display/display_te_sync.c"
)

set(ADAPTER_PRIV_INCLUDES
    "src/adapter"
    "src/display"
    "src/display/ports"
    "src/display/bridge"
)

list(APPEND ADAPTER_PRIV_INCLUDES "src/input")

list(APPEND ADAPTER_SRCS
    "src/input/esp_lv_adapter_input_touch.c"
)

# Conditionally add button input support
if(CONFIG_ESP_LVGL_ADAPTER_ENABLE_BUTTON)
    list(APPEND ADAPTER_SRCS "src/input/esp_lv_adapter_input_button.c")
endif()

# Conditionally add knob/encoder input support
if(CONFIG_ESP_LVGL_ADAPTER_ENABLE_KNOB)
    list(APPEND ADAPTER_SRCS "src/input/esp_lv_adapter_input_knob.c")
endif()

if(lvgl_ver VERSION_LESS "9.0.0")
    list(APPEND ADAPTER_SRCS "src/display/bridge/v8/lvgl_bridge_v8.c")
    list(APPEND ADAPTER_SRCS "src/display/bridge/v8/lvgl_ppa_accel_v8.c")
    list(APPEND ADAPTER_PRIV_INCLUDES "src/display/bridge/v8")
else()
    list(APPEND ADAPTER_SRCS "src/display/bridge/v9/lvgl_bridge_v9.c")
    list(APPEND ADAPTER_SRCS "src/display/bridge/v9/lvgl_ppa_accel_v9.c")
    list(APPEND ADAPTER_PRIV_INCLUDES "src/display/bridge/v9")
endif()

# Rotation drawn in the panel's orientation (lv_draw_ortho), LVGL v9 only.
if(CONFIG_ESP_LVGL_ADAPTER_ROTATE_IN_DRAW AND NOT lvgl_ver VERSION_LESS "9.0.0")
    list(APPEND ADAPTER_SRCS "src/display/rotate_in_draw/lv_draw_ortho.c")
    list(APPEND ADAPTER_PRIV_INCLUDES "src/display/rotate_in_draw")
    if(${target} STREQUAL "esp32p4" OR ${target} STREQUAL "esp32s31")
        list(APPEND ADAPTER_SRCS "src/display/rotate_in_draw/lv_draw_ortho_ppa.c")
    endif()
endif()

set(ADAPTER_REQ esp_lcd ${lvgl_name} espressif__esp_lcd_touch)

idf_component_register(
    SRCS ${ADAPTER_SRCS}
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS ${ADAPTER_PRIV_INCLUDES}
    REQUIRES ${ADAPTER_REQ}
    PRIV_REQUIRES ${ADAPTER_PRIV_REQ}
)

if(CONFIG_ESP_LVGL_ADAPTER_ENABLE_BUTTON)
    idf_component_optional_requires(PUBLIC espressif__button button)
endif()

if(CONFIG_ESP_LVGL_ADAPTER_ENABLE_KNOB)
    idf_component_optional_requires(PUBLIC espressif__knob knob)
endif()

if(CONFIG_ESP_LVGL_ADAPTER_ENABLE_DECODER)
    idf_component_optional_requires(PUBLIC espressif__esp_lv_decoder esp_lv_decoder)
endif()

if(CONFIG_ESP_LVGL_ADAPTER_ENABLE_FS)
    idf_component_optional_requires(PUBLIC espressif__esp_lv_fs esp_lv_fs)
endif()

function(esp_lv_adapter_ensure_lvgl_freertos_thread_exit_hook)
    if(NOT CONFIG_ESP_LVGL_ADAPTER_ROTATE_IN_DRAW OR NOT lvgl_comp_dir OR lvgl_ver VERSION_LESS "9.0.0")
        return()
    endif()
    idf_build_get_property(_adapter_python PYTHON)
    execute_process(
        COMMAND "${_adapter_python}" "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tools/patch_lvgl_thread_shutdown.py"
                "${lvgl_comp_dir}/src/osal/lv_freertos.c"
        RESULT_VARIABLE _thread_shutdown_result
        OUTPUT_VARIABLE _thread_shutdown_status
        ERROR_VARIABLE _thread_shutdown_error
        OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT _thread_shutdown_result EQUAL 0)
        message(FATAL_ERROR "esp_lvgl_adapter: cannot safely configure LVGL thread ownership: ${_thread_shutdown_error}")
    endif()
    # Managed sources may be reused when the option is disabled. Both the
    # callback-return and delete barriers remain conditional on this flag.
    target_compile_definitions(${lvgl_comp_lib} PRIVATE ESP_LVGL_ADAPTER_THREAD_OWNER_DELETE=1)
    message(STATUS "esp_lvgl_adapter: LVGL thread shutdown ${_thread_shutdown_status}")
endfunction()

if(CONFIG_ESP_LVGL_ADAPTER_ENABLE_FREETYPE)
    idf_component_optional_requires(PUBLIC espressif__freetype freetype)
endif()

idf_component_get_property(ESP_LCD_DIR esp_lcd COMPONENT_DIR)
if(ESP_LCD_DIR)
    target_include_directories(${COMPONENT_LIB} PRIVATE "${ESP_LCD_DIR}/priv_include")

    set(_mipi_dsi_header "${ESP_LCD_DIR}/dsi/include/esp_lcd_mipi_dsi.h")
    if(EXISTS "${_mipi_dsi_header}")
        file(READ "${_mipi_dsi_header}" _mipi_dsi_content)
        string(FIND "${_mipi_dsi_content}"
               "esp_lcd_dpi_panel_frame_buf_complete_cb_t" _frame_buf_complete_pos)
        if(NOT _frame_buf_complete_pos EQUAL -1)
            set(_has_frame_buf_complete_cb ON)
        endif()
    endif()
endif()

if(_has_async_color_convert)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE ESP_ASYNC_COLOR_CONVERT_AVAILABLE=1)
endif()
if(_has_frame_buf_complete_cb)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE ESP_LCD_DPI_HAS_FRAME_BUF_COMPLETE_CB=1)
endif()

if(CONFIG_SOC_PPA_SUPPORTED)
    idf_component_get_property(_ppa_dir esp_driver_ppa COMPONENT_DIR)
    set(_ppa_private_header "${_ppa_dir}/src/ppa_priv.h")
    if(EXISTS "${_ppa_private_header}")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_ppa_private_header}")
        file(STRINGS "${_ppa_private_header}" _ppa_per_buffer_alignment REGEX "int_mem_align")
        if(_ppa_per_buffer_alignment)
            target_compile_definitions(${COMPONENT_LIB} PRIVATE ESP_PPA_HAS_PER_BUFFER_ALIGNMENT=1)
        endif()
    endif()
endif()

target_link_libraries(${COMPONENT_LIB} PUBLIC idf::${lvgl_name})

set(ESP_LV_ADAPTER_PPA_ALIGNMENT 128)

target_compile_definitions(${COMPONENT_LIB} PUBLIC LVGL_PORT_PPA_ALIGNMENT=${ESP_LV_ADAPTER_PPA_ALIGNMENT})
target_compile_options(${COMPONENT_LIB} PUBLIC -include "${CMAKE_CURRENT_SOURCE_DIR}/src/display/ports/lvgl_port_alignment.h")

if("${lvgl_name}" IN_LIST build_components)
    idf_component_get_property(lvgl_comp_lib ${lvgl_name} COMPONENT_LIB)
    idf_component_get_property(lvgl_comp_dir ${lvgl_name} COMPONENT_DIR)
    if(lvgl_comp_lib AND TARGET ${lvgl_comp_lib})
        target_compile_definitions(${lvgl_comp_lib} PUBLIC LVGL_PORT_PPA_ALIGNMENT=${ESP_LV_ADAPTER_PPA_ALIGNMENT})
        target_compile_options(${lvgl_comp_lib} PUBLIC -include "${CMAKE_CURRENT_SOURCE_DIR}/src/display/ports/lvgl_port_alignment.h")
        target_compile_options(${lvgl_comp_lib} PRIVATE -Wno-unused-function)

        if(CONFIG_ESP_LVGL_ADAPTER_PARTIAL_AUX_IMG_CACHE)
            if(lvgl_ver VERSION_LESS "9.0.0")
                target_compile_definitions(${lvgl_comp_lib} PUBLIC LV_IMG_CACHE_DEF_SIZE=32)
            else()
                target_compile_definitions(${lvgl_comp_lib} PUBLIC LV_CACHE_DEF_SIZE=1048576 LV_IMAGE_HEADER_CACHE_DEF_CNT=32)
            endif()
        endif()

    endif()

    # LVGL 9.6 publishes public headers below include/, while older LVGL 9
    # releases and LVGL 8 keep compatibility/private headers at the component
    # root or under src/. The adapter's compatibility header probes the
    # available layout at compile time.
    if(lvgl_comp_dir)
        target_include_directories(${COMPONENT_LIB} PRIVATE
            "${lvgl_comp_dir}"
            "${lvgl_comp_dir}/include"
            "${lvgl_comp_dir}/src")
    endif()
endif()

esp_lv_adapter_ensure_lvgl_freertos_thread_exit_hook()

if(CONFIG_ESP_LVGL_ADAPTER_ROTATE_IN_DRAW AND lvgl_comp_dir AND
   lvgl_comp_lib AND lvgl_ver VERSION_GREATER_EQUAL "9.0.0")
    # Screen matrices are signed permutations; object-style transforms can
    # be general affine matrices which neither ortho nor SW can execute.
    # Install an explicit, default-off per-display policy. The display manager
    # opts only its software DOUBLE_DIRECT RGB/DSI displays into bitmap layers.
    idf_build_get_property(_adapter_python PYTHON)
    execute_process(
        COMMAND "${_adapter_python}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/patch_lvgl_object_transforms.py"
                "${lvgl_comp_dir}"
        RESULT_VARIABLE _object_transform_result
        OUTPUT_VARIABLE _object_transform_status
        ERROR_VARIABLE _object_transform_error
        OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT _object_transform_result EQUAL 0)
        message(FATAL_ERROR "esp_lvgl_adapter: cannot configure object transform layers: ${_object_transform_error}")
    endif()
    message(STATUS "esp_lvgl_adapter: LVGL object-transform policy ${_object_transform_status}")
endif()

if(CONFIG_ESP_LVGL_ADAPTER_ROTATE_IN_DRAW AND lvgl_comp_dir AND
   lvgl_comp_lib AND lvgl_ver VERSION_GREATER_EQUAL "9.0.0")
    # LVGL 9.5/9.6 create a global OS mutex in lv_os_init(), but do not
    # release it in lv_deinit(). FreeRTOS loses one semaphore per restart.
    # Keep the inserted code conditional if a managed copy is later reused
    # with ROTATE_IN_DRAW disabled; recognize an upstream cleanup and skip it.
    idf_build_get_property(_adapter_python PYTHON)
    execute_process(
        COMMAND "${_adapter_python}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/patch_lvgl_os_cleanup.py"
                "${lvgl_comp_dir}/src/lv_init.c"
        RESULT_VARIABLE _os_cleanup_result
        OUTPUT_VARIABLE _os_cleanup_status
        ERROR_VARIABLE _os_cleanup_error
        OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(_os_cleanup_result EQUAL 0)
        target_compile_definitions(${lvgl_comp_lib} PRIVATE ESP_LVGL_ADAPTER_OS_MUTEX_CLEANUP=1)
        message(STATUS "esp_lvgl_adapter: LVGL OS cleanup ${_os_cleanup_status}")
    else()
        message(WARNING "esp_lvgl_adapter: LVGL OS cleanup was not installed: ${_os_cleanup_error}")
    endif()
endif()

function(esp_lv_adapter_target_compile_definitions target_name visibility)
    if("${target_name}" STREQUAL "")
        return()
    endif()

    if(NOT TARGET ${target_name})
        return()
    endif()

    get_target_property(_target_type ${target_name} TYPE)
    if(_target_type STREQUAL "INTERFACE_LIBRARY")
        target_compile_definitions(${target_name} INTERFACE ${ARGN})
    else()
        target_compile_definitions(${target_name} ${visibility} ${ARGN})
    endif()
endfunction()

function(esp_lv_adapter_ensure_lvgl_freetype_stack_check_hook)
    if(NOT lvgl_comp_dir)
        return()
    endif()

    set(_lv_conf_internal "${lvgl_comp_dir}/include/lvgl/config/lv_conf_internal.h")
    if(NOT EXISTS "${_lv_conf_internal}")
        set(_lv_conf_internal "${lvgl_comp_dir}/src/lv_conf_internal.h")
    endif()

    if(NOT EXISTS "${_lv_conf_internal}")
        message(FATAL_ERROR "esp_lvgl_adapter: LVGL configuration file is missing")
    endif()

    file(READ "${_lv_conf_internal}" _lv_conf_internal_content)
    string(FIND "${_lv_conf_internal_content}" "LV_FREETYPE_SKIP_DRAW_STACK_CHECK" _lv_conf_hook_pos)

    if(NOT _lv_conf_hook_pos EQUAL -1)
        return()
    endif()

    set(_lv_stack_check [[    #if (LV_USE_FREETYPE || LV_USE_THORVG) && LV_DRAW_THREAD_STACK_SIZE < (32 * 1024)
        #error "Increase LV_DRAW_THREAD_STACK_SIZE to at least 32KB for FreeType or ThorVG."
    #endif]])
    set(_lv_stack_check_hook [[    #ifndef LV_FREETYPE_SKIP_DRAW_STACK_CHECK
        #define LV_FREETYPE_SKIP_DRAW_STACK_CHECK 0
    #endif
    #if !LV_FREETYPE_SKIP_DRAW_STACK_CHECK && (LV_USE_FREETYPE || LV_USE_THORVG) && LV_DRAW_THREAD_STACK_SIZE < (32 * 1024)
        #error "Increase LV_DRAW_THREAD_STACK_SIZE to at least 32KB for FreeType or ThorVG."
    #endif]])
    string(FIND "${_lv_conf_internal_content}" "${_lv_stack_check}" _lv_stack_check_pos)
    if(_lv_stack_check_pos EQUAL -1)
        message(FATAL_ERROR "esp_lvgl_adapter: unsupported LVGL FreeType stack check layout")
    endif()

    string(REPLACE "${_lv_stack_check}" "${_lv_stack_check_hook}" _lv_conf_internal_content "${_lv_conf_internal_content}")
    file(WRITE "${_lv_conf_internal}" "${_lv_conf_internal_content}")
    message(STATUS "esp_lvgl_adapter: configured LVGL FreeType stack check hook")
endfunction()

function(esp_lv_adapter_ensure_lvgl_freertos_stack_caps_hook)
    if(NOT lvgl_comp_dir)
        return()
    endif()

    set(_lv_freertos "${lvgl_comp_dir}/src/osal/lv_freertos.c")

    if(NOT EXISTS "${_lv_freertos}")
        message(FATAL_ERROR "esp_lvgl_adapter: LVGL FreeRTOS backend file is missing")
    endif()

    file(READ "${_lv_freertos}" _lv_freertos_content)
    string(FIND "${_lv_freertos_content}" "#include \"freertos/idf_additions.h\"" _lv_freertos_include_hook_pos)
    string(FIND "${_lv_freertos_content}" "xTaskCreateWithCaps(" _lv_thread_create_hook_pos)
    string(FIND "${_lv_freertos_content}" "vTaskDeleteWithCaps(pxThread->xTaskHandle)" _lv_thread_delete_hook_pos)

    set(_lv_freertos_hook_ready OFF)
    if(NOT _lv_freertos_include_hook_pos EQUAL -1 AND
       NOT _lv_thread_create_hook_pos EQUAL -1 AND
       NOT _lv_thread_delete_hook_pos EQUAL -1)
        set(_lv_freertos_hook_ready ON)
    endif()

    set(_lv_freertos_hook_partial OFF)
    if(NOT _lv_freertos_include_hook_pos EQUAL -1 OR
       NOT _lv_thread_create_hook_pos EQUAL -1 OR
       NOT _lv_thread_delete_hook_pos EQUAL -1)
        set(_lv_freertos_hook_partial ON)
    endif()

    if(_lv_freertos_hook_ready)
        return()
    elseif(_lv_freertos_hook_partial)
        message(FATAL_ERROR "esp_lvgl_adapter: partially configured LVGL FreeRTOS stack caps hook")
    endif()

    # LVGL 9.6 uses the ESP-qualified atomic header, while older LVGL 9
    # releases use the unqualified compatibility header.
    string(FIND "${_lv_freertos_content}" "#include <freertos/atomic.h>" _lv_freertos_atomic_angle_pos)
    string(FIND "${_lv_freertos_content}" "#include \"atomic.h\"" _lv_freertos_atomic_quote_pos)
    if(NOT _lv_freertos_atomic_angle_pos EQUAL -1)
        set(_lv_freertos_include "#include <freertos/atomic.h>")
    elseif(NOT _lv_freertos_atomic_quote_pos EQUAL -1)
        set(_lv_freertos_include "#include \"atomic.h\"")
    else()
        message(FATAL_ERROR "esp_lvgl_adapter: unsupported LVGL FreeRTOS atomic include layout")
    endif()
    set(_lv_freertos_include_hook "${_lv_freertos_include}\n#if defined(ESP_PLATFORM) && defined(LV_FREERTOS_TASK_STACK_ALLOC_CAPS)\n    #include \"freertos/idf_additions.h\"\n#endif")
    set(_lv_thread_create [[    BaseType_t xTaskCreateStatus = xTaskCreate(
                                       prvRunThread,
                                       name,
                                       (configSTACK_DEPTH_TYPE)(usStackSize / sizeof(StackType_t)),
                                       (void *)pxThread,
                                       tskIDLE_PRIORITY + xSchedPriority,
                                       &pxThread->xTaskHandle);]])
    set(_lv_thread_create_hook [[#if defined(ESP_PLATFORM) && defined(LV_FREERTOS_TASK_STACK_ALLOC_CAPS)
    BaseType_t xTaskCreateStatus = xTaskCreateWithCaps(
                                       prvRunThread,
                                       name,
                                       (configSTACK_DEPTH_TYPE)usStackSize,
                                       (void *)pxThread,
                                       tskIDLE_PRIORITY + xSchedPriority,
                                       &pxThread->xTaskHandle,
                                       LV_FREERTOS_TASK_STACK_ALLOC_CAPS);
#else
    BaseType_t xTaskCreateStatus = xTaskCreate(
                                       prvRunThread,
                                       name,
                                       (configSTACK_DEPTH_TYPE)(usStackSize / sizeof(StackType_t)),
                                       (void *)pxThread,
                                       tskIDLE_PRIORITY + xSchedPriority,
                                       &pxThread->xTaskHandle);
#endif]])
    set(_lv_thread_delete "    vTaskDelete(pxThread->xTaskHandle);")
    set(_lv_thread_delete_hook [[#if defined(ESP_PLATFORM) && defined(LV_FREERTOS_TASK_STACK_ALLOC_CAPS)
    vTaskDeleteWithCaps(pxThread->xTaskHandle);
#else
    vTaskDelete(pxThread->xTaskHandle);
#endif]])

    foreach(_lv_required_snippet IN ITEMS _lv_freertos_include _lv_thread_create _lv_thread_delete)
        string(FIND "${_lv_freertos_content}" "${${_lv_required_snippet}}" _lv_snippet_pos)
        if(_lv_snippet_pos EQUAL -1)
            message(FATAL_ERROR "esp_lvgl_adapter: unsupported LVGL FreeRTOS stack hook layout")
        endif()
    endforeach()

    string(REPLACE "${_lv_freertos_include}" "${_lv_freertos_include_hook}" _lv_freertos_content "${_lv_freertos_content}")
    string(REPLACE "${_lv_thread_create}" "${_lv_thread_create_hook}" _lv_freertos_content "${_lv_freertos_content}")
    string(REPLACE "${_lv_thread_delete}" "${_lv_thread_delete_hook}" _lv_freertos_content "${_lv_freertos_content}")
    file(WRITE "${_lv_freertos}" "${_lv_freertos_content}")
    message(STATUS "esp_lvgl_adapter: configured LVGL FreeRTOS stack caps hook")
endfunction()

if(CONFIG_ESP_LVGL_ADAPTER_ENABLE_FREETYPE)
    set(_freetype_component "")
    if("espressif__freetype" IN_LIST build_components)
        set(_freetype_component espressif__freetype)
    elseif("freetype" IN_LIST build_components)
        set(_freetype_component freetype)
    endif()

    if(NOT _freetype_component OR NOT lvgl_comp_lib)
        return()
    endif()

    if(NOT TARGET ${lvgl_comp_lib})
        return()
    endif()

    # Link FreeType library to LVGL
    target_link_libraries(${lvgl_comp_lib} PUBLIC idf::${_freetype_component})

    # Configure FreeType build definitions
    idf_build_set_property(COMPILE_DEFINITIONS "FT_ERR_PREFIX=FT_Err_" APPEND)
    idf_build_set_property(COMPILE_DEFINITIONS "FT_CONFIG_OPTION_ERROR_STRINGS" APPEND)
    idf_build_set_property(COMPILE_DEFINITIONS "FT2_BUILD_LIBRARY" APPEND)

    idf_component_get_property(freetype_comp_lib ${_freetype_component} COMPONENT_LIB)
    if(freetype_comp_lib)
        esp_lv_adapter_target_compile_definitions(${freetype_comp_lib} INTERFACE
            FT_CONFIG_OPTION_ERROR_STRINGS
            FT2_BUILD_LIBRARY)
    endif()

    if((CONFIG_ESP_LVGL_ADAPTER_FREETYPE_SMALL_RENDER_POOL OR
        CONFIG_ESP_LVGL_ADAPTER_FREETYPE_MINIMAL_BUILD) AND TARGET freetype)
        target_include_directories(freetype PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/freetype")
        target_compile_definitions(freetype PRIVATE
            "FT_CONFIG_OPTIONS_H=<esp_lv_adapter_freetype_ftoption.h>")
    endif()

    if(CONFIG_ESP_LVGL_ADAPTER_FREETYPE_MINIMAL_BUILD AND TARGET freetype)
        target_compile_definitions(freetype PRIVATE
            "FT_CONFIG_MODULES_H=<esp_lv_adapter_freetype_ftmodule.h>")
    endif()

    if(CONFIG_ESP_LVGL_ADAPTER_FREETYPE_SMALL_RENDER_POOL AND
       lvgl_ver VERSION_GREATER_EQUAL "9.0.0" AND
       lvgl_comp_lib AND TARGET ${lvgl_comp_lib})
        esp_lv_adapter_ensure_lvgl_freetype_stack_check_hook()
        esp_lv_adapter_target_compile_definitions(${COMPONENT_LIB} PUBLIC LV_FREETYPE_SKIP_DRAW_STACK_CHECK=1)
        esp_lv_adapter_target_compile_definitions(${lvgl_comp_lib} PUBLIC LV_FREETYPE_SKIP_DRAW_STACK_CHECK=1)
        esp_lv_adapter_target_compile_definitions(freetype PRIVATE LV_FREETYPE_SKIP_DRAW_STACK_CHECK=1)
        if(freetype_comp_lib)
            esp_lv_adapter_target_compile_definitions(${freetype_comp_lib} PRIVATE LV_FREETYPE_SKIP_DRAW_STACK_CHECK=1)
        endif()
    endif()

    if(CONFIG_LV_FREETYPE_USE_LVGL_PORT AND
       TARGET freetype AND
       lvgl_ver VERSION_GREATER_EQUAL "9.0.0")

        set(_lvgl_dir "")
        if("${lvgl_name}" IN_LIST build_components)
            idf_component_get_property(_lvgl_dir ${lvgl_name} COMPONENT_DIR)
        endif()

        set(_lv_ftsystem "")
        set(_lvgl_freetype_port_is_new OFF)
        if(_lvgl_dir)
            if(EXISTS "${_lvgl_dir}/src/font/freetype/lv_ftsystem.c")
                set(_lv_ftsystem "${_lvgl_dir}/src/font/freetype/lv_ftsystem.c")
                set(_lvgl_freetype_port_is_new ON)
            elseif(EXISTS "${_lvgl_dir}/src/libs/freetype/lv_ftsystem.c")
                set(_lv_ftsystem "${_lvgl_dir}/src/libs/freetype/lv_ftsystem.c")
            endif()
        endif()

        if(_lv_ftsystem AND EXISTS ${_lv_ftsystem})
            get_target_property(_ft_sources freetype SOURCES)
            list(FILTER _ft_sources EXCLUDE REGEX ".*/ftsystem\\.c$")
            set_target_properties(freetype PROPERTIES SOURCES "${_ft_sources}")

            target_sources(freetype PRIVATE ${_lv_ftsystem})
            target_include_directories(freetype PRIVATE ${_lvgl_dir})

            if(_lvgl_freetype_port_is_new)
                # FreeType 2.14 no longer exports these internal-header
                # aliases from ftheader.h, while LVGL 9.6's port still uses
                # them.
                target_compile_definitions(freetype PRIVATE
                    "FT_INTERNAL_DEBUG_H=<freetype/internal/ftdebug.h>"
                    "FT_INTERNAL_STREAM_H=<freetype/internal/ftstream.h>")
            endif()

            # LVGL 9.6 also contains the port source in the LVGL target. Keep
            # one implementation when that source is present.
            if(_lvgl_freetype_port_is_new AND lvgl_comp_lib AND TARGET ${lvgl_comp_lib})
                get_target_property(_lvgl_sources ${lvgl_comp_lib} SOURCES)
                if(_lvgl_sources)
                    list(FILTER _lvgl_sources EXCLUDE REGEX ".*/src/font/freetype/lv_ftsystem\\.c$")
                    set_target_properties(${lvgl_comp_lib} PROPERTIES SOURCES "${_lvgl_sources}")
                endif()
            endif()
        endif()
    endif()
endif()

if(CONFIG_ESP_LVGL_ADAPTER_LVGL_THREAD_STACK_IN_PSRAM AND
   lvgl_ver VERSION_GREATER_EQUAL "9.0.0" AND
   lvgl_comp_lib AND TARGET ${lvgl_comp_lib})
    esp_lv_adapter_ensure_lvgl_freertos_stack_caps_hook()
    esp_lv_adapter_target_compile_definitions(${lvgl_comp_lib} PRIVATE
        "LV_FREERTOS_TASK_STACK_ALLOC_CAPS=(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)")
endif()
