cmake_minimum_required(VERSION 3.17)
project(esp_display_present_host LANGUAGES C CXX)
include(${CMAKE_CURRENT_LIST_DIR}/../../src/sources.cmake)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
option(PRESENT_SANITIZE "Enable address and undefined-behavior sanitizers" OFF)
find_package(Threads REQUIRED)
add_library(present_engine STATIC ${PRESENT_ENGINE_SOURCES})
target_include_directories(present_engine PUBLIC ../../src ../../private_include ../../include support)
target_compile_definitions(present_engine PRIVATE PRESENT_HOST=1)
target_compile_options(present_engine PRIVATE -Wall -Wextra -Werror)
target_link_libraries(present_engine PUBLIC Threads::Threads)
if(PRESENT_SANITIZE)
    target_compile_options(present_engine PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
    target_link_options(present_engine PUBLIC -fsanitize=address,undefined -no-pie)
endif()
enable_testing()

function(add_engine_test name)
    add_executable(test_${name} ${ARGN})
    target_link_libraries(test_${name} PRIVATE present_engine)
    target_compile_definitions(test_${name} PRIVATE PRESENT_HOST=1)
    target_compile_options(test_${name} PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    add_test(NAME ${name} COMMAND test_${name})
endfunction()

foreach(kind FB REGION TE IO)
    add_engine_test(linked_${kind} test_linked_backend.c ../../src/config/present_mode.c
        ../../src/config/present_plan.c ../../src/core/present_engine.c ${PRESENT_RESOURCE_SOURCES})
    # No wrappers are provided. Any reachable reference to an excluded
    # driver, including AUTO probing and cleanup, must fail the link.
    target_compile_options(test_linked_${kind} PRIVATE -ffunction-sections -Wno-unused-function)
    target_link_options(test_linked_${kind} PRIVATE -Wl,--gc-sections
        -Wl,-u,present_resources_create -Wl,-u,present_resources_prepare -Wl,-u,present_resources_destroy)
    # The unfiltered engine archive is still available for shared helpers.
    # Catch any accidental references to excluded ops tables or budget queries.
    foreach(other FB REGION TE)
        if(NOT other STREQUAL kind AND (NOT kind STREQUAL "IO" OR other STREQUAL "FB"))
            string(TOLOWER "${other}" backend)
            target_link_options(test_linked_${kind} PRIVATE
                -Wl,--wrap=present_${backend}_backend -Wl,--wrap=present_${backend}_memory)
        endif()
    endforeach()
    if(kind STREQUAL "FB")
        target_link_options(test_linked_${kind} PRIVATE
            -Wl,--wrap=esp_display_present_lcd_io_create -Wl,--wrap=esp_display_present_lcd_io_destroy)
    else()
        target_link_options(test_linked_${kind} PRIVATE
            -Wl,--wrap=present_lcd_fb_scanout_probe_buffers -Wl,--wrap=esp_display_present_lcd_fb_scanout_create
            -Wl,--wrap=present_lcd_fb_scanout_initialize -Wl,--wrap=esp_display_present_lcd_fb_scanout_destroy)
    endif()
    if(kind STREQUAL "IO")
        target_compile_definitions(test_linked_IO PRIVATE PRESENT_HOST_IO_ONLY=1)
    else()
        target_compile_definitions(test_linked_${kind} PRIVATE
            CONFIG_ESP_DISPLAY_PRESENT_BACKENDS_${kind}=1 EXPECTED_BACKEND=ESP_DISPLAY_PRESENT_ENGINE_${kind})
    endif()
endforeach()
foreach(name lease_identity mode transfer_tracker completion_tracker te_timing image frame_core plan records coverage repair scanout rotation pixel region lcd_io io_callback_race presenter te_composer te presenter_te fb direct_resolved event scheduler buffer_ownership dependency)
    add_engine_test(${name} test_${name}.c)
    set_tests_properties(${name} PROPERTIES TIMEOUT 15)
endforeach()
target_link_options(test_io_callback_race PRIVATE -Wl,--wrap=present_lock_enter
    -Wl,--wrap=present_event_wait -Wl,--wrap=present_event_signal)
target_link_options(test_lcd_io PRIVATE -Wl,--wrap=present_yield_from_isr)
target_link_options(test_transfer_tracker PRIVATE -Wl,--wrap=present_now_us)
target_link_options(test_scheduler PRIVATE -Wl,--wrap=present_event_wait)
target_link_options(test_dependency PRIVATE -Wl,--wrap=present_mutex_take -Wl,--wrap=present_mutex_give -Wl,--wrap=present_worker_set_priority -Wl,--wrap=present_worker_create -Wl,--wrap=present_task_priority -Wl,--wrap=present_event_wait -Wl,--wrap=present_event_signal)
target_link_options(test_image PRIVATE -Wl,--wrap=present_alloc -Wl,--wrap=present_alloc_large)
target_link_options(test_pixel PRIVATE -Wl,--wrap=present_task_priority -Wl,--wrap=present_task_set_priority -Wl,--wrap=present_event_signal)
target_link_options(test_te PRIVATE -Wl,--wrap=present_te_composer_pin)
target_link_options(test_presenter_te PRIVATE -Wl,--wrap=present_te_timer_create)
target_link_options(test_scanout PRIVATE -Wl,--wrap=present_isr_barrier)
# Exercise RGB BSP facts without the driver frame-buffer-info query.
# Its direct object definitions satisfy symbols before present_engine's archive.
add_engine_test(scanout_no_query test_scanout.c ../../src/platform/lcd/present_lcd_fb_scanout.c ../../src/platform/lcd/present_lcd_rgb_info.c)
target_compile_definitions(test_scanout_no_query PRIVATE PRESENT_HOST_RGB_NO_FRAME_BUFFER_INFO=1)
target_link_options(test_scanout_no_query PRIVATE -Wl,--wrap=present_isr_barrier)
set_tests_properties(scanout_no_query PROPERTIES TIMEOUT 15)
foreach(dsi_rev 100 300)
    add_engine_test(scanout_dsi_legacy_rev${dsi_rev} test_scanout.c ../../src/platform/lcd/present_lcd_fb_scanout.c)
    target_compile_definitions(test_scanout_dsi_legacy_rev${dsi_rev} PRIVATE
        PRESENT_HOST_DSI_LEGACY_REFRESH_ONLY=1 PRESENT_HOST_P4_REV_MIN_FULL=${dsi_rev})
    target_link_options(test_scanout_dsi_legacy_rev${dsi_rev} PRIVATE -Wl,--wrap=present_isr_barrier)
    set_tests_properties(scanout_dsi_legacy_rev${dsi_rev} PROPERTIES TIMEOUT 15)
endforeach()
target_link_options(test_rotation PRIVATE -Wl,--wrap=present_alloc -Wl,--wrap=present_alloc_pixels -Wl,--wrap=present_alloc_pixels_in -Wl,--wrap=present_free)
add_executable(header_smoke header_smoke.cpp)
target_link_libraries(header_smoke PRIVATE present_engine)
target_compile_definitions(header_smoke PRIVATE PRESENT_HOST=1)
target_compile_options(header_smoke PRIVATE -Wall -Wextra -Werror)
add_test(NAME headers_cpp COMMAND header_smoke)

add_engine_test(session_priority test_session_priority.c)
target_link_options(test_session_priority PRIVATE
    -Wl,--wrap=present_task_priority -Wl,--wrap=present_task_set_priority
    -Wl,--wrap=present_worker_create -Wl,--wrap=present_worker_set_priority)
set_tests_properties(session_priority PROPERTIES TIMEOUT 20)

set(PRESENT_LVGL_DIR "" CACHE PATH "Optional existing LVGL 9 source directory")
if(PRESENT_LVGL_DIR)
    set(LV_BUILD_CONF_PATH "${CMAKE_CURRENT_SOURCE_DIR}/lv_conf.h" CACHE PATH "" FORCE)
    # LVGL 9.0 uses LV_CONF_PATH; newer versions use LV_BUILD_CONF_PATH.
    set(LV_CONF_PATH "${CMAKE_CURRENT_SOURCE_DIR}/lv_conf.h" CACHE PATH "" FORCE)
    set(LV_CONF_BUILD_DISABLE_EXAMPLES ON CACHE BOOL "" FORCE)
    set(LV_CONF_BUILD_DISABLE_DEMOS ON CACHE BOOL "" FORCE)
    set(CONFIG_LV_BUILD_DEMOS OFF CACHE BOOL "" FORCE)
    set(CONFIG_LV_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(CONFIG_LV_USE_THORVG_INTERNAL OFF CACHE BOOL "" FORCE)
    add_subdirectory("${PRESENT_LVGL_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/lvgl")
    option(PRESENT_LVGL_PERF_MONITOR "Test refresh lifecycle with LVGL perf monitoring" OFF)
    if(PRESENT_LVGL_PERF_MONITOR)
        target_compile_definitions(lvgl PUBLIC LV_USE_SYSMON=1 LV_USE_PERF_MONITOR=1
            LV_USE_PERF_MONITOR_LOG_MODE=1 LV_USE_OBSERVER=1)
    endif()
    include("${CMAKE_CURRENT_SOURCE_DIR}/../../../esp_lv_present/cmake/refresh.cmake")
    esp_lv_present_refresh_hook(lvgl "${PRESENT_LVGL_DIR}")
    if(PRESENT_SANITIZE)
        target_compile_options(lvgl PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
    endif()
    add_library(present_lvgl_binding STATIC ../../../esp_lv_present/src/present_lvgl.c)
    target_include_directories(present_lvgl_binding PUBLIC
        ../../../esp_lv_present/src ../../private_include ../../include support)
    target_link_libraries(present_lvgl_binding PUBLIC lvgl
        INTERFACE "$<LINK_ONLY:present_engine>")
    if(PRESENT_SANITIZE)
        target_compile_options(present_lvgl_binding PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
    endif()
    target_compile_options(present_lvgl_binding PRIVATE -Wall -Wextra -Werror)
    foreach(name lvgl_zero lvgl lvgl_te lvgl_fb)
        add_executable(test_${name} test_${name}.c)
        target_link_libraries(test_${name} PRIVATE present_lvgl_binding present_engine m)
        target_compile_options(test_${name} PRIVATE -Wall -Wextra -Werror -UNDEBUG)
        add_test(NAME ${name} COMMAND test_${name})
        set_tests_properties(${name} PROPERTIES TIMEOUT 20)
    endforeach()
    target_link_options(test_lvgl_zero PRIVATE -Wl,--wrap=esp_display_present_engine_try_begin_next_frame -Wl,--wrap=esp_display_present_engine_try_acquire_buffer -Wl,--wrap=present_event_wait)
endif()

# Compile independent plugin sets and both P4 SRM macro-block sizes.
# Disabled plugins have no mock
# driver symbols, so accidental dependencies fail the link (including CPU-only).
foreach(variant cpu ppa dma2d both ppa_mb16 both_color both_color_burst32 both_legacy both_legacy_ecc both_legacy_flash)
    set(has_ppa 0)
    set(has_dma2d 0)
    if(variant STREQUAL "ppa" OR variant MATCHES "^both" OR variant STREQUAL "ppa_mb16")
        set(has_ppa 1)
    endif()
    if(variant STREQUAL "dma2d" OR variant MATCHES "^both")
        set(has_dma2d 1)
    endif()
    set(ppa_mb_height 32)
    if(variant STREQUAL "ppa_mb16")
        set(ppa_mb_height 16)
    endif()
    add_executable(test_executor_${variant} test_executor.c
        ${PRESENT_OS_SOURCES} ${PRESENT_PIXEL_SOURCES})
    target_include_directories(test_executor_${variant} PRIVATE ../../src ../../private_include ../../include support)
    target_compile_definitions(test_executor_${variant} PRIVATE PRESENT_HOST=1
        PRESENT_HOST_PPA=${has_ppa} PRESENT_HOST_DMA2D=${has_dma2d}
        PRESENT_HOST_PPA_MB_HEIGHT=${ppa_mb_height})
    if(variant MATCHES "^both_(color|legacy)")
        target_compile_definitions(test_executor_${variant} PRIVATE PRESENT_IDF_COLOR_CONVERT_DMA2D_API=1)
    endif()
    if(variant STREQUAL "both_color_burst32")
        target_compile_definitions(test_executor_${variant} PRIVATE CONFIG_ESP_DISPLAY_PRESENT_DMA2D_BURST_32=1)
    endif()
    if(variant MATCHES "^both_legacy")
        target_compile_definitions(test_executor_${variant} PRIVATE PRESENT_IDF_DMA2D_ALIGNMENT_API=0)
    else()
        target_compile_definitions(test_executor_${variant} PRIVATE PRESENT_IDF_DMA2D_ALIGNMENT_API=1)
    endif()
    if(variant STREQUAL "both_legacy_ecc")
        target_compile_definitions(test_executor_${variant} PRIVATE CONFIG_SPIRAM_ECC_ENABLE=1)
    endif()
    if(variant STREQUAL "both_legacy_flash")
        target_compile_definitions(test_executor_${variant} PRIVATE PRESENT_IDF_EFUSE_ENCRYPTION_API=0)
    endif()
    target_compile_options(test_executor_${variant} PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    target_link_libraries(test_executor_${variant} PRIVATE Threads::Threads)
    if(PRESENT_SANITIZE)
        target_compile_options(test_executor_${variant} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
        target_link_options(test_executor_${variant} PRIVATE -fsanitize=address,undefined -no-pie)
    endif()
    add_test(NAME executor_${variant} COMMAND test_executor_${variant})
    set_tests_properties(executor_${variant} PROPERTIES TIMEOUT 15)
endforeach()

# Public-facade/resource regressions linked against the same engine.
foreach(variant IN ITEMS legacy_resources legacy_resources_s3 fb_tile_growth)
    add_executable(test_${variant} test_legacy_resources.c)
    target_compile_definitions(test_${variant} PRIVATE PRESENT_HOST=1)
    target_compile_options(test_${variant} PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    target_include_directories(test_${variant} PRIVATE ../../include)
    target_link_libraries(test_${variant} PRIVATE present_legacy_resources)
    target_link_options(test_${variant} PRIVATE
        -Wl,--wrap=present_alloc_pixels_in -Wl,--wrap=present_internal_dma_pool_available)
    add_test(NAME ${variant} COMMAND test_${variant})
    set_tests_properties(${variant} PROPERTIES TIMEOUT 15)
endforeach()
target_sources(test_legacy_resources_s3 PRIVATE ../../src/resources/present_resources.c)
target_compile_definitions(test_legacy_resources_s3 PRIVATE CONFIG_IDF_TARGET_ESP32S3=1)

target_sources(test_fb_tile_growth PRIVATE ${PRESENT_RESOURCE_SOURCES})
target_compile_definitions(test_fb_tile_growth PRIVATE
    CONFIG_ESP_DISPLAY_PRESENT_DEFAULT_TILE_BYTES=64 CONFIG_ESP_DISPLAY_PRESENT_FB_TILE_PREFERRED_BYTES=128)

# Keep facade/resource test link units separate from the internal engine.
add_library(present_legacy_resources STATIC ${PRESENT_RESOURCE_SOURCES})
target_include_directories(present_legacy_resources PUBLIC ../../include
    PRIVATE ../../src)
target_compile_definitions(present_legacy_resources PRIVATE PRESENT_HOST=1)
target_compile_options(present_legacy_resources PRIVATE -Wall -Wextra -Werror)
target_link_libraries(present_legacy_resources PUBLIC present_engine)
add_library(present_legacy STATIC ${PRESENT_FACADE_SOURCES})
target_include_directories(present_legacy PUBLIC ../../include
    PRIVATE ../../src)
target_link_libraries(present_legacy PUBLIC present_legacy_resources)
target_compile_definitions(present_legacy PRIVATE PRESENT_HOST=1)
target_compile_options(present_legacy PRIVATE -Wall -Wextra -Werror)
if(PRESENT_LVGL_DIR)
    add_library(present_legacy_lvgl STATIC ../../../esp_lv_present/src/esp_lv_present.c)
    target_include_directories(present_legacy_lvgl PUBLIC ../../../esp_lv_present/include)
    target_compile_definitions(present_legacy_lvgl PRIVATE PRESENT_HOST=1)
    target_compile_options(present_legacy_lvgl PRIVATE -Wall -Wextra -Werror)
    target_link_libraries(present_legacy_lvgl PUBLIC present_lvgl_binding
        INTERFACE "$<LINK_ONLY:present_legacy>")
    if(PRESENT_SANITIZE)
        target_compile_options(present_legacy_lvgl PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
    endif()
endif()

add_executable(test_legacy_facade test_legacy_facade.c)
target_include_directories(test_legacy_facade PRIVATE ../../src)
target_compile_definitions(test_legacy_facade PRIVATE PRESENT_HOST=1)
target_compile_options(test_legacy_facade PRIVATE -Wall -Wextra -Werror -UNDEBUG)
target_link_libraries(test_legacy_facade PRIVATE present_legacy)
target_link_options(test_legacy_facade PRIVATE -Wl,--wrap=present_psram_can_fit -Wl,--wrap=present_mutex_create -Wl,--wrap=present_event_create -Wl,--wrap=present_worker_create -Wl,--wrap=present_alloc -Wl,--wrap=present_alloc_pixels_in -Wl,--wrap=present_presenter_control_release -Wl,--wrap=present_presenter_control_query_frame -Wl,--wrap=present_presenter_control_get_status_snapshot -Wl,--wrap=present_event_wait -Wl,--wrap=present_mutex_take)
if(PRESENT_LVGL_DIR)
    target_compile_definitions(test_legacy_facade PRIVATE LEGACY_WITH_LVGL=1)
    target_link_libraries(test_legacy_facade PRIVATE present_legacy_lvgl m)
    add_executable(test_lvgl_rotation_public test_lvgl_rotation_public.c)
    target_link_libraries(test_lvgl_rotation_public PRIVATE present_legacy_lvgl m)
    target_include_directories(test_lvgl_rotation_public PRIVATE ../../src ../../private_include support)
    target_compile_definitions(test_lvgl_rotation_public PRIVATE PRESENT_HOST=1)
    target_compile_options(test_lvgl_rotation_public PRIVATE -Wall -Wextra -Werror -Wno-unused-function -UNDEBUG)
    target_link_options(test_lvgl_rotation_public PRIVATE -Wl,--wrap=lv_draw_buf_create -Wl,--wrap=lv_display_create -Wl,--wrap=lv_timer_create -Wl,--wrap=esp_display_present_engine_acquire_buffer)
    add_test(NAME lvgl_rotation_public COMMAND test_lvgl_rotation_public)
    set_tests_properties(lvgl_rotation_public PROPERTIES TIMEOUT 30)
endif()
add_test(NAME legacy_facade COMMAND test_legacy_facade)
set_tests_properties(legacy_facade PROPERTIES TIMEOUT 20)

add_engine_test(transfer_timeout test_transfer_timeout.c)
target_link_options(test_transfer_timeout PRIVATE -Wl,--wrap=present_now_us -Wl,--wrap=present_alloc)
set_tests_properties(transfer_timeout PROPERTIES TIMEOUT 10)

# Geometry is exported by the compatibility component itself.

# Actual platform TE gate with deterministic GPIO/timer shims.
add_engine_test(legacy_te_gate test_legacy_te_gate.c)
target_include_directories(test_legacy_te_gate BEFORE PRIVATE support/te_platform
    ../../include ../../src)
set_tests_properties(legacy_te_gate PROPERTIES TIMEOUT 5)
add_engine_test(legacy_te_gate_old test_legacy_te_gate_old.c)
target_include_directories(test_legacy_te_gate_old BEFORE PRIVATE support/te_platform
    ../../include ../../src)
target_compile_definitions(test_legacy_te_gate_old PRIVATE ESP_IDF_VERSION=60100)
set_tests_properties(legacy_te_gate_old PROPERTIES TIMEOUT 5)

# Exercise both clean IDF without memory query and query-authoritative drivers.
foreach(variant IN ITEMS query no_query)
    add_engine_test(spi_facts_${variant} test_spi_facts.c ${PRESENT_RESOURCE_SOURCES})
    target_compile_options(test_spi_facts_${variant} PRIVATE -Wno-unused-function)
    if(variant STREQUAL "no_query")
        target_compile_definitions(test_spi_facts_${variant} PRIVATE PRESENT_HOST_SPI_NO_MEMORY_INFO=1)
    endif()
endforeach()

add_engine_test(resource_policy test_resource_policy.c ${PRESENT_RESOURCE_SOURCES})
target_compile_options(test_resource_policy PRIVATE -Wno-unused-function)
target_link_options(test_resource_policy PRIVATE -Wl,--wrap=present_psram_can_fit)

# Exercise priority overrides and the S3 single-tile path independently.
foreach(variant IN ITEMS resource_priority_override resource_s3)
    add_engine_test(${variant} test_resource_policy.c ../../src/resources/present_resources.c)
    target_compile_options(test_${variant} PRIVATE -Wno-unused-function)
    target_link_options(test_${variant} PRIVATE -Wl,--wrap=present_psram_can_fit)
endforeach()
target_compile_definitions(test_resource_priority_override PRIVATE CONFIG_ESP_DISPLAY_PRESENT_BACKEND_TASK_PRIORITY=9)
target_compile_definitions(test_resource_s3 PRIVATE CONFIG_IDF_TARGET_ESP32S3=1)

find_package(Python3 COMPONENTS Interpreter REQUIRED)

# Compile each split contract first, independently in C and C++, and reject
# accidental engine API dependencies in planning/accounting/type headers.
add_test(NAME header_contracts COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_LIST_DIR}/test_header_contracts.py
    --cc ${CMAKE_C_COMPILER} --cxx ${CMAKE_CXX_COMPILER})
set_tests_properties(header_contracts PROPERTIES TIMEOUT 30)

# Link the stateless pixel operations without the engine or OS implementation.
add_executable(test_pixel_ops test_pixel_ops.c ${PRESENT_PIXEL_OPS_SOURCES})
target_include_directories(test_pixel_ops PRIVATE ../../src ../../private_include ../../include support)
target_compile_definitions(test_pixel_ops PRIVATE PRESENT_HOST=1)
target_compile_options(test_pixel_ops PRIVATE -Wall -Wextra -Werror -UNDEBUG)
if(PRESENT_SANITIZE)
    target_compile_options(test_pixel_ops PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
    target_link_options(test_pixel_ops PRIVATE -fsanitize=address,undefined -no-pie)
endif()
add_test(NAME pixel_ops_standalone COMMAND test_pixel_ops)
set_tests_properties(pixel_ops_standalone PROPERTIES TIMEOUT 5)

if(TARGET test_lvgl_zero)
    target_link_options(test_lvgl_zero PRIVATE -Wl,--wrap=lv_draw_buf_create
        -Wl,--wrap=lv_draw_buf_destroy -Wl,--wrap=esp_display_present_engine_acquire_buffer)
endif()

foreach(budget_variant IN ITEMS standard small io_small)
    add_engine_test(defaults_${budget_variant} test_defaults.c ../../src/resources/present_resources.c ../../src/config/present_plan.c)
    if(budget_variant STREQUAL "small")
        target_compile_definitions(test_defaults_${budget_variant} PRIVATE TEST_SMALL_BUDGETS=1 CONFIG_ESP_DISPLAY_PRESENT_DEFAULT_TILE_BYTES=8192 CONFIG_ESP_DISPLAY_PRESENT_TE_STAGING_SLOT_BYTES=4096)
    endif()
    if(budget_variant STREQUAL "io_small")
        target_compile_definitions(test_defaults_${budget_variant} PRIVATE TEST_SMALL_BUDGETS=1 CONFIG_ESP_DISPLAY_PRESENT_DEFAULT_TILE_BYTES=8192 CONFIG_ESP_DISPLAY_PRESENT_IO_STAGING_SLOT_BYTES=4096)
    endif()
    set_tests_properties(defaults_${budget_variant} PROPERTIES TIMEOUT 5)
endforeach()

add_engine_test(panel_io_emit test_panel_io_emit.c)
target_link_options(test_panel_io_emit PRIVATE -Wl,--wrap=present_alloc_pixels -Wl,--wrap=present_free)
set_tests_properties(panel_io_emit PROPERTIES TIMEOUT 45)
