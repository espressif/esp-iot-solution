cmake_minimum_required(VERSION 3.16)

set(srcs "src/bootloader_custom_loader.c")

set(requires "bootloader" "bootloader_support" "spi_flash")

# Since IDF v6.0 the watchdog HAL has graduated into its own component
# (esp_hal_wdt). In earlier IDF versions hal/wdt_hal.h is provided by the
# hal component, which is reachable through the existing requirements.
# Flash encryption status also moved to the efuse component in IDF v6.0.
if("${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}" VERSION_GREATER_EQUAL "6.0")
    list(APPEND requires "esp_hal_wdt" "efuse")
endif()

if(BOOTLOADER_BUILD)
    list(APPEND srcs "src/bootloader_custom_ota.c"
                     "src/bootloader_custom_utility.c"
                     "src/bootloader_custom_malloc.c"
                     "src/bootloader_decompressor_common.c"
                     "src/bootloader_storage_flash.c"
                     "src/bootloader_diff_none.c")
    if(CONFIG_BOOTLOADER_DIFF_DDELTA)
        list(APPEND srcs "src/bootloader_diff_ddelta.c")
    endif()
    if(CONFIG_BOOTLOADER_DECOMPRESSOR_XZ)
        list(APPEND srcs "src/bootloader_decompressor_xz.c")
        list(APPEND requires "xz")
    endif()
else()
    list(APPEND srcs "src/bootloader_custom_image_format.c")
    list(APPEND requires "app_update" "esp_partition")
endif()

# ESP32-P4 is supported from IDF v5.5.5 and only for chip revision >= 3.
# CONFIG_ESP32P4_SELECTS_REV_LESS_V3 selects the rev < 3 memory map.
if(CONFIG_IDF_TARGET_ESP32P4)
    if(DEFINED IDF_VERSION_PATCH)
        set(_bsp_idf_ver "${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}.${IDF_VERSION_PATCH}")
    else()
        set(_bsp_idf_ver "${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}.0")
    endif()
    if("${_bsp_idf_ver}" VERSION_LESS "5.5.5")
        message(FATAL_ERROR
            "bootloader_support_plus: ESP32-P4 requires ESP-IDF >= 5.5.5 "
            "(this build is ${_bsp_idf_ver}).")
    endif()
    if(CONFIG_ESP32P4_SELECTS_REV_LESS_V3)
        message(FATAL_ERROR
            "bootloader_support_plus: ESP32-P4 rev < 3 is not supported. "
            "Disable CONFIG_ESP32P4_SELECTS_REV_LESS_V3 and set the chip revision to 3 or newer.")
    endif()
endif()

# ESP32-S31 bootloader scripts start at IDF v6.1 (generated .ld.in, no static .ld).
if(CONFIG_IDF_TARGET_ESP32S31)
    if("${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}" VERSION_LESS "6.1")
        message(FATAL_ERROR
            "bootloader_support_plus: ESP32-S31 requires ESP-IDF >= 6.1 "
            "(this build is ${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}).")
    endif()
endif()

set(priv_include "private_include")

idf_component_get_property(bootloader_support_dir bootloader_support COMPONENT_DIR)

if(EXISTS "${bootloader_support_dir}/private_include")
    list(APPEND priv_include "${bootloader_support_dir}/private_include")
else()
    list(APPEND priv_include "${bootloader_support_dir}/include_bootloader")
endif()

idf_component_register(SRCS ${srcs}
                    INCLUDE_DIRS "include"
                    PRIV_INCLUDE_DIRS ${priv_include}
                    PRIV_REQUIRES ${requires})

# Locate the static bootloader linker script on IDF < 6.0 and retarget -T on
# __idf_main (and deduplicate multiple -T bootloader[.rev3].ld entries) onto
# a build-directory copy that PRE_LINK patches.
function(_bootloader_support_plus_retarget_static_ld target_name build_dir out_source out_copy)
    if(NOT TARGET __idf_main)
        message(FATAL_ERROR
            "bootloader_support_plus: __idf_main not found; "
            "cannot retarget static bootloader linker script")
    endif()

    if(target_name STREQUAL "esp32p4")
        set(ld_name "bootloader.rev3.ld")
    else()
        set(ld_name "bootloader.ld")
    endif()
    set(ld_copy "${build_dir}/ld/${ld_name}")

    get_target_property(opts __idf_main INTERFACE_LINK_OPTIONS)
    if(NOT opts OR opts STREQUAL "opts-NOTFOUND")
        set(opts "")
    endif()
    get_target_property(link_dirs __idf_main INTERFACE_LINK_DIRECTORIES)
    if(NOT link_dirs OR link_dirs STREQUAL "link_dirs-NOTFOUND")
        set(link_dirs "")
    endif()

    set(ld_source "")
    set(new_opts "")
    set(replaced FALSE)
    set(skip_next FALSE)
    list(LENGTH opts opts_len)

    math(EXPR last_idx "${opts_len} - 1")
    if(opts_len GREATER 0)
        foreach(idx RANGE 0 ${last_idx})
            if(skip_next)
                set(skip_next FALSE)
                continue()
            endif()
            list(GET opts ${idx} opt)
            set(matched_script "")
            set(consumed_pair FALSE)

            if(opt MATCHES "^SHELL:-T[ \t]+(.+)$")
                set(cand "${CMAKE_MATCH_1}")
                if(cand MATCHES "^(.*/)?bootloader(\\.rev3)?\\.ld$")
                    set(matched_script "${cand}")
                endif()
            elseif(opt STREQUAL "-T" AND idx LESS last_idx)
                math(EXPR next_idx "${idx} + 1")
                list(GET opts ${next_idx} next_opt)
                if(next_opt MATCHES "^(.*/)?bootloader(\\.rev3)?\\.ld$")
                    set(matched_script "${next_opt}")
                    set(consumed_pair TRUE)
                endif()
            endif()

            if(matched_script)
                if(consumed_pair)
                    set(skip_next TRUE)
                endif()
                # Record an explicit absolute source path if it matches the target script.
                if(IS_ABSOLUTE "${matched_script}" AND EXISTS "${matched_script}")
                    get_filename_component(matched_name "${matched_script}" NAME)
                    if(matched_name STREQUAL "${ld_name}" AND NOT ld_source)
                        set(ld_source "${matched_script}")
                    endif()
                endif()
                # Drop rev < 3 bootloader.ld on ESP32-P4; retarget the active script once.
                if(target_name STREQUAL "esp32p4" AND matched_script MATCHES "^(.*/)?bootloader\\.ld$")
                    continue()
                endif()
                if(NOT replaced)
                    list(APPEND new_opts "SHELL:-T ${ld_copy}")
                    set(replaced TRUE)
                endif()
            else()
                list(APPEND new_opts "${opt}")
            endif()
        endforeach()
    endif()

    # Resolve the source script from INTERFACE_LINK_DIRECTORIES first (handles
    # chip variants such as esp32c5/mp on IDF 5.3 and user custom scripts),
    # falling back to the standard IDF bootloader ld directory.
    if(NOT ld_source)
        foreach(dir IN LISTS link_dirs)
            if(EXISTS "${dir}/${ld_name}")
                set(ld_source "${dir}/${ld_name}")
                break()
            endif()
        endforeach()
    endif()
    if(NOT ld_source)
        set(fallback_ld "${IDF_PATH}/components/bootloader/subproject/main/ld/${target_name}/${ld_name}")
        if(EXISTS "${fallback_ld}")
            set(ld_source "${fallback_ld}")
        endif()
    endif()
    if(NOT ld_source OR NOT EXISTS "${ld_source}")
        message(FATAL_ERROR
            "bootloader_support_plus: static linker script '${ld_name}' not found "
            "for target '${target_name}'")
    endif()

    if(NOT replaced)
        list(APPEND new_opts "SHELL:-T ${ld_copy}")
    endif()
    set_property(TARGET __idf_main PROPERTY INTERFACE_LINK_OPTIONS ${new_opts})
    message(STATUS "bootloader_support_plus: retargeted ${ld_source} -> ${ld_copy}")

    set(${out_source} "${ld_source}" PARENT_SCOPE)
    set(${out_copy} "${ld_copy}" PARENT_SCOPE)
endfunction()

# Attach the unified bootloader linker-script patch step once the bootloader
# ELF target exists. CMake v2 creates that target only after components are
# included, and IDF 5.5 attaches bootloader.ld to __idf_main after project().
# Paths are stored in GLOBAL properties because cmake_language(DEFER CALL)
# argument forwarding is unreliable across directory scopes.
function(_bootloader_support_plus_attach_loader_rules)
    get_property(patch_script GLOBAL PROPERTY _BSP_LD_PATCH_SCRIPT)
    get_property(build_dir GLOBAL PROPERTY _BSP_LD_PATCH_BUILD_DIR)
    get_property(idf_target GLOBAL PROPERTY _BSP_LD_PATCH_IDF_TARGET)
    get_property(is_idf6 GLOBAL PROPERTY _BSP_LD_PATCH_IS_IDF6)

    if(NOT patch_script OR NOT EXISTS "${patch_script}")
        message(FATAL_ERROR
            "bootloader_support_plus: patch script not found: '${patch_script}'")
    endif()
    if(NOT build_dir)
        message(FATAL_ERROR
            "bootloader_support_plus: patch BUILD_DIR not set")
    endif()
    if(NOT idf_target OR idf_target STREQUAL "NOTFOUND")
        message(FATAL_ERROR
            "bootloader_support_plus: patch IDF_TARGET not set")
    endif()

    if(TARGET bootloader_elf)
        set(bootloader_elf bootloader_elf)
    elseif(TARGET bootloader.elf)
        set(bootloader_elf bootloader.elf)
    else()
        message(FATAL_ERROR
            "bootloader_support_plus: bootloader ELF target not found; "
            "cannot patch bootloader linker script")
    endif()

    set(static_ld_source "")
    set(static_ld_copy "")
    if(NOT is_idf6)
        _bootloader_support_plus_retarget_static_ld(
            "${idf_target}" "${build_dir}" static_ld_source static_ld_copy)
    endif()

    add_custom_command(TARGET ${bootloader_elf} PRE_LINK
        COMMAND ${CMAKE_COMMAND}
            "-DBUILD_DIR=${build_dir}"
            "-DIDF_TARGET=${idf_target}"
            "-DSTATIC_LD_SOURCE=${static_ld_source}"
            "-DSTATIC_LD_COPY=${static_ld_copy}"
            "-DIRAM_SEG_EXTRA=0x4000"
            -P "${patch_script}"
        VERBATIM
        COMMENT "Patch bootloader linker script (expand iram_seg, place L-group in iram_loader_seg)")
endfunction()

if(BOOTLOADER_BUILD)
    # ---------------------------------------------------------------
    # Unified bootloader linker placement (IDF v5.x and v6.x, all targets)
    # ---------------------------------------------------------------
    # Only L-group code (bootloader_custom_loader.c, reachable after app
    # segments are loaded into RAM) is placed inside .iram_loader.text.
    # O-group OTA/XZ/ddelta/malloc code runs strictly before app load and
    # falls into .iram.text (> iram_seg), which is expanded downward by
    # 16 KB on non-ESP32 targets (ESP32 already has a 63 KB iram_seg).
    #
    # On IDF < 6.0, the static SDK bootloader[.rev3].ld is copied to the
    # build directory and patched via PRE_LINK without touching the SDK.
    # On IDF >= 6.0 (CMake v1 and v2), the generated bootloader.memory.ld /
    # bootloader.sections.ld (or single-file bootloader[.rev3].ld on 6.0.0/1)
    # are patched idempotently via PRE_LINK.
    # ---------------------------------------------------------------
    if(CONFIG_BOOTLOADER_COMPRESSED_ENABLED)
        if(CMAKE_VERSION VERSION_LESS "3.19")
            message(FATAL_ERROR
                "bootloader_support_plus: requires CMake >= 3.19 for deferred "
                "bootloader linker patching (found ${CMAKE_VERSION}).")
        endif()

        get_property(_bsp_patch_scheduled GLOBAL PROPERTY _BSP_LD_PATCH_SCHEDULED)
        if(NOT _bsp_patch_scheduled)
            set(_bsp_patch_script "${CMAKE_CURRENT_LIST_DIR}/ld/patch_bootloader_ld.cmake")
            if(NOT EXISTS "${_bsp_patch_script}")
                message(FATAL_ERROR
                    "bootloader_support_plus: missing ${_bsp_patch_script}")
            endif()
            if("${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}" VERSION_GREATER_EQUAL "6.0")
                set(_bsp_is_idf6 TRUE)
            else()
                set(_bsp_is_idf6 FALSE)
            endif()
            set_property(GLOBAL PROPERTY _BSP_LD_PATCH_SCHEDULED YES)
            set_property(GLOBAL PROPERTY _BSP_LD_PATCH_SCRIPT "${_bsp_patch_script}")
            set_property(GLOBAL PROPERTY _BSP_LD_PATCH_BUILD_DIR "${CMAKE_BINARY_DIR}")
            set_property(GLOBAL PROPERTY _BSP_LD_PATCH_IDF_TARGET "${CONFIG_IDF_TARGET}")
            set_property(GLOBAL PROPERTY _BSP_LD_PATCH_IS_IDF6 "${_bsp_is_idf6}")
            cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}"
                CALL _bootloader_support_plus_attach_loader_rules)
        endif()
    endif()
else()
    if(CONFIG_BOOTLOADER_COMPRESSED_ENABLED)
        target_link_libraries(${COMPONENT_LIB} INTERFACE
            "-Wl,--wrap=esp_ota_get_next_update_partition"
            "-Wl,-u,__wrap_esp_ota_get_next_update_partition")
    endif()

    # Force app_update to also appear later than bootloader_support_plus in link line
    idf_component_get_property(app_update app_update COMPONENT_LIB)
    target_link_libraries(${COMPONENT_LIB} INTERFACE $<TARGET_FILE:${app_update}> $<TARGET_FILE:${COMPONENT_LIB}>)
endif()

if(CONFIG_BOOTLOADER_COMPRESSED_ENABLED)
    target_link_libraries(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=esp_image_verify"
        "-Wl,-u,__wrap_esp_image_verify")
endif()

include(package_manager)
cu_pkg_define_version(${CMAKE_CURRENT_LIST_DIR})
