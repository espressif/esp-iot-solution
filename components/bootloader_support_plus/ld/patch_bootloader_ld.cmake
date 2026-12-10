# Patch the bootloader linker script(s) for bootloader_support_plus:
#
#   1. Non-ESP32 targets: expand bootloader_iram_seg_len by IRAM_SEG_EXTRA
#      (default 0x4000 / 16 KB) downward into free SRAM below iram_seg.
#      bootloader_iram_loader_seg_start and dram_seg stay untouched, so the
#      app SRAM_DRAM_END ASSERT remains intact and bootloader.bin keeps its
#      standard 3-segment structure. O-group code (bootloader_custom_ota,
#      utility, storage_flash, decompressor, ddelta, malloc, libxz) falls
#      naturally into .iram.text (> iram_seg).
#      ESP32 already has a 63 KB iram_seg (0x40080400, len 0xFC00), so its
#      MEMORY definition is not modified.
#
#   2. All targets (including ESP32): inject L-group rules for
#      bootloader_custom_loader.* into .iram_loader.text before
#      _loader_text_end so code reachable after app RAM loading (such as
#      __wrap_esp_image_verify during Secure Boot V2 enable or Flash
#      Encryption first boot) stays inside the protected loader region.
#      Also pull IDF's ECDSA verification patches (esp_rom_ecdsa.* on
#      C5/C61/H2/P4 and bootloader_ecdsa.* on C6) into .iram_loader.text
#      so post-load signature verification never resides in app-overwritable
#      iram_seg. When LOADER_DRAM_SHIFT is non-zero (selected IDF >= 5.4 targets
#      with ECDSA V2 + ESP_ROM_ECDSA_VERIFY_PATCH: 0x800 on ESP32-P4, 0x400 on
#      ESP32-C5/C61) and the script has a <=28 KB iram_loader_seg alongside a
#      >=20 KB dram_seg, shift LOADER_DRAM_SHIFT zero-sum from dram_seg to
#      iram_loader_seg so bootloader_iram_loader_seg_start and the app
#      SRAM_DRAM_END ASSERT stay bit-for-bit identical.
#
# Script layouts covered:
#   - IDF < 6.0 (all targets): read static STATIC_LD_SOURCE and write the
#     patched copy to STATIC_LD_COPY (never modifies the SDK tree).
#   - IDF 6.0.2+ (CMake v1 & v2): read generated bootloader.memory.ld and
#     bootloader.sections.ld, and write patched copies to OUT_DIR without
#     touching IDF's preprocessed scripts or Ninja depfiles.
#   - IDF 6.0 / 6.0.1: read generated bootloader.rev3.ld (ESP32-P4) or
#     bootloader.ld (other targets), and write the patched copy to OUT_DIR.
#
# All patches always re-apply cleanly from the untouched SDK/preprocessed
# source scripts and only rewrite OUT_DIR outputs when content changes.

if(NOT DEFINED BUILD_DIR OR "${BUILD_DIR}" STREQUAL "")
    message(FATAL_ERROR "patch_bootloader_ld: BUILD_DIR is not set")
endif()

if(NOT DEFINED IDF_TARGET OR "${IDF_TARGET}" STREQUAL "")
    message(FATAL_ERROR "patch_bootloader_ld: IDF_TARGET is not set")
endif()

if(NOT DEFINED IRAM_SEG_EXTRA OR "${IRAM_SEG_EXTRA}" STREQUAL "")
    set(IRAM_SEG_EXTRA "0x4000")
endif()

if(NOT DEFINED LOADER_DRAM_SHIFT OR "${LOADER_DRAM_SHIFT}" STREQUAL "")
    set(LOADER_DRAM_SHIFT "0")
endif()

function(_bsp_patch_memory_content in_var out_var changed_var script_desc)
    set(content "${${in_var}}")
    set(changed FALSE)

    if(IDF_TARGET STREQUAL "esp32")
        set(${out_var} "${content}" PARENT_SCOPE)
        set(${changed_var} FALSE PARENT_SCOPE)
        return()
    endif()

    string(FIND "${content}" "_bsp_iram_seg_expanded" already_expanded)
    if(already_expanded EQUAL -1)
        string(REGEX MATCH "(^|\n)([ \t]*bootloader_iram_seg_len[ \t]*=[ \t]*[^;\r\n]+);" has_anchor "${content}")
        if(NOT has_anchor)
            message(FATAL_ERROR
                "patch_bootloader_ld: bootloader_iram_seg_len anchor not found in ${script_desc}")
        endif()

        string(REGEX REPLACE
            "(^|\n)([ \t]*bootloader_iram_seg_len[ \t]*=[ \t]*[^;\r\n]+);"
            "\\1\\2 + ${IRAM_SEG_EXTRA}; /* _bsp_iram_seg_expanded */"
            content "${content}")

        string(FIND "${content}" "_bsp_iram_seg_expanded" verified)
        if(verified EQUAL -1)
            message(FATAL_ERROR
                "patch_bootloader_ld: failed to expand bootloader_iram_seg_len in ${script_desc}")
        endif()
        set(changed TRUE)
    endif()

    # Optional zero-sum internal rebalance between dram_seg and iram_loader_seg
    # (preserves bootloader_dram_seg_end and bootloader_iram_loader_seg_start).
    math(EXPR _shift_val "${LOADER_DRAM_SHIFT}")
    if(_shift_val GREATER 0)
        string(FIND "${content}" "_bsp_loader_dram_rebalanced" already_rebalanced)
        if(already_rebalanced EQUAL -1)
            if(content MATCHES "(^|\n)[ \t]*bootloader_dram_seg_len[ \t]*=[ \t]*(0[xX][0-9a-fA-F]+|[0-9]+)[ \t]*;")
                set(_dram_expr "${CMAKE_MATCH_2}")
            else()
                set(_dram_expr "")
            endif()
            if(content MATCHES "(^|\n)[ \t]*bootloader_iram_loader_seg_len[ \t]*=[ \t]*(0[xX][0-9a-fA-F]+|[0-9]+)[ \t]*;")
                set(_loader_expr "${CMAKE_MATCH_2}")
            else()
                set(_loader_expr "")
            endif()

            if(_dram_expr AND _loader_expr)
                math(EXPR _dram_val "${_dram_expr}")
                math(EXPR _loader_val "${_loader_expr}")
                # Only rebalance when iram_loader_seg is <= 28 KB (0x7000) and
                # dram_seg is >= 20 KB (0x5000); skip targets that already have
                # a larger loader region (e.g. ESP32-P4 32 KB on IDF >= 6.1).
                if(_loader_val LESS_EQUAL 28672 AND _dram_val GREATER_EQUAL 20480)
                    string(REGEX REPLACE
                        "(^|\n)([ \t]*bootloader_dram_seg_len[ \t]*=[ \t]*(0[xX][0-9a-fA-F]+|[0-9]+))[ \t]*;"
                        "\\1\\2 - ${LOADER_DRAM_SHIFT}; /* _bsp_loader_dram_rebalanced */"
                        content "${content}")
                    string(REGEX REPLACE
                        "(^|\n)([ \t]*bootloader_iram_loader_seg_len[ \t]*=[ \t]*(0[xX][0-9a-fA-F]+|[0-9]+))[ \t]*;"
                        "\\1\\2 + ${LOADER_DRAM_SHIFT}; /* _bsp_loader_dram_rebalanced */"
                        content "${content}")

                    string(REGEX MATCHALL "_bsp_loader_dram_rebalanced" _rebal_marks "${content}")
                    list(LENGTH _rebal_marks _rebal_count)
                    if(NOT _rebal_count EQUAL 2)
                        message(FATAL_ERROR
                            "patch_bootloader_ld: failed to apply zero-sum loader/dram rebalance in ${script_desc}")
                    endif()
                    set(changed TRUE)
                endif()
            endif()
        endif()
    endif()

    set(${out_var} "${content}" PARENT_SCOPE)
    set(${changed_var} "${changed}" PARENT_SCOPE)
endfunction()

function(_bsp_patch_sections_content in_var out_var changed_var script_desc)
    set(content "${${in_var}}")
    set(changed FALSE)

    string(FIND "${content}" "_bsp_loader_start" already_injected)
    if(NOT already_injected EQUAL -1)
        set(${out_var} "${content}" PARENT_SCOPE)
        set(${changed_var} FALSE PARENT_SCOPE)
        return()
    endif()

    string(REGEX MATCH "_loader_text_end[ \t]*=[ \t]*ABSOLUTE\\([.]\\)[ \t]*;" has_anchor "${content}")
    if(NOT has_anchor)
        message(FATAL_ERROR
            "patch_bootloader_ld: _loader_text_end anchor not found in ${script_desc}")
    endif()

    # Bracket argument keeps ';' characters literal.
    # Place L-group between [_bsp_loader_start, _bsp_loader_end), followed by
    # IDF's ECDSA ROM/bootloader verification patches so every symbol reachable
    # during post-load Secure Boot V2 verification stays in iram_loader_seg.
    set(loader_rules [=[    _bsp_loader_start = ABSOLUTE(.);
    *libbootloader_support_plus.a:bootloader_custom_loader.*(.literal .text .literal.* .text.*)
    *libespressif__bootloader_support_plus.a:bootloader_custom_loader.*(.literal .text .literal.* .text.*)
    _bsp_loader_end = ABSOLUTE(.);
    *libesp_rom.a:esp_rom_ecdsa.*(.literal .text .literal.* .text.*)
    *libbootloader_support.a:bootloader_ecdsa.*(.literal .text .literal.* .text.*)
]=])

    string(REGEX REPLACE
        "([ \t]*)_loader_text_end[ \t]*=[ \t]*ABSOLUTE\\([.]\\)[ \t]*;"
        "${loader_rules}\\1_loader_text_end = ABSOLUTE(.);"
        content "${content}")

    string(FIND "${content}" "_bsp_loader_start" verified)
    if(verified EQUAL -1)
        message(FATAL_ERROR
            "patch_bootloader_ld: failed to inject L-group loader rules into ${script_desc}")
    endif()

    set(changed TRUE)
    set(${out_var} "${content}" PARENT_SCOPE)
    set(${changed_var} "${changed}" PARENT_SCOPE)
endfunction()

function(_bsp_write_if_different dst_path new_content label)
    if(EXISTS "${dst_path}")
        file(READ "${dst_path}" old_content)
        if("${old_content}" STREQUAL "${new_content}")
            message(STATUS "patch_bootloader_ld: up-to-date ${dst_path}")
            return()
        endif()
    endif()
    get_filename_component(dst_dir "${dst_path}" DIRECTORY)
    file(MAKE_DIRECTORY "${dst_dir}")
    file(WRITE "${dst_path}" "${new_content}")
    message(STATUS "patch_bootloader_ld: ${label} ${dst_path}")
endfunction()

# Mode 1: IDF < 6.0 static script copy into build directory.
if(DEFINED STATIC_LD_SOURCE AND NOT "${STATIC_LD_SOURCE}" STREQUAL "")
    if(NOT EXISTS "${STATIC_LD_SOURCE}")
        message(FATAL_ERROR
            "patch_bootloader_ld: static linker script not found: ${STATIC_LD_SOURCE}")
    endif()
    if(NOT DEFINED STATIC_LD_COPY OR "${STATIC_LD_COPY}" STREQUAL "")
        message(FATAL_ERROR
            "patch_bootloader_ld: STATIC_LD_COPY is not set")
    endif()

    file(READ "${STATIC_LD_SOURCE}" content)
    _bsp_patch_memory_content(content content mem_changed "${STATIC_LD_SOURCE}")
    _bsp_patch_sections_content(content content sec_changed "${STATIC_LD_SOURCE}")
    _bsp_write_if_different("${STATIC_LD_COPY}" "${content}" "wrote patched copy")
    return()
endif()

# Mode 2: IDF >= 6.0 generated linker scripts under BUILD_DIR -> patched copies in OUT_DIR.
if(NOT DEFINED OUT_DIR OR "${OUT_DIR}" STREQUAL "")
    set(OUT_DIR "${BUILD_DIR}/bsp_ld")
endif()
get_filename_component(_bsp_out_dir_abs "${OUT_DIR}" ABSOLUTE)

file(GLOB_RECURSE ld_files LIST_DIRECTORIES false "${BUILD_DIR}/*.ld")
set(memory_scripts "")
set(section_scripts "")
set(rev3_scripts "")
set(legacy_scripts "")

foreach(ld_file IN LISTS ld_files)
    get_filename_component(ld_file_abs "${ld_file}" ABSOLUTE)
    string(FIND "${ld_file_abs}" "${_bsp_out_dir_abs}/" in_out_dir)
    if(in_out_dir EQUAL 0)
        continue()
    endif()
    get_filename_component(ld_name "${ld_file}" NAME)
    if(ld_name STREQUAL "bootloader.memory.ld")
        list(APPEND memory_scripts "${ld_file}")
    elseif(ld_name STREQUAL "bootloader.sections.ld")
        list(APPEND section_scripts "${ld_file}")
    elseif(ld_name STREQUAL "bootloader.rev3.ld")
        list(APPEND rev3_scripts "${ld_file}")
    elseif(ld_name STREQUAL "bootloader.ld")
        list(APPEND legacy_scripts "${ld_file}")
    endif()
endforeach()

if(section_scripts)
    # IDF 6.0.2+ split memory and sections scripts.
    if(NOT memory_scripts AND NOT IDF_TARGET STREQUAL "esp32")
        message(FATAL_ERROR
            "patch_bootloader_ld: bootloader.sections.ld found without bootloader.memory.ld under ${BUILD_DIR}")
    endif()
    foreach(mem_script IN LISTS memory_scripts)
        file(READ "${mem_script}" content)
        _bsp_patch_memory_content(content content mem_changed "${mem_script}")
        _bsp_write_if_different("${OUT_DIR}/bootloader.memory.ld" "${content}" "wrote patched memory script")
    endforeach()

    foreach(sec_script IN LISTS section_scripts)
        file(READ "${sec_script}" content)
        _bsp_patch_sections_content(content content sec_changed "${sec_script}")
        _bsp_write_if_different("${OUT_DIR}/bootloader.sections.ld" "${content}" "wrote patched sections script")
    endforeach()
    return()
endif()

# IDF 6.0 / 6.0.1 single-file generated script.
if(rev3_scripts AND IDF_TARGET STREQUAL "esp32p4")
    set(target_scripts "${rev3_scripts}")
elseif(legacy_scripts)
    set(target_scripts "${legacy_scripts}")
elseif(rev3_scripts)
    set(target_scripts "${rev3_scripts}")
else()
    message(FATAL_ERROR
        "patch_bootloader_ld: neither bootloader.sections.ld, "
        "bootloader.rev3.ld, nor bootloader.ld found under ${BUILD_DIR}")
endif()

foreach(ld_script IN LISTS target_scripts)
    get_filename_component(ld_name "${ld_script}" NAME)
    file(READ "${ld_script}" content)
    _bsp_patch_memory_content(content content mem_changed "${ld_script}")
    _bsp_patch_sections_content(content content sec_changed "${ld_script}")
    _bsp_write_if_different("${OUT_DIR}/${ld_name}" "${content}" "wrote patched script")
endforeach()
