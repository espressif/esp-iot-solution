# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0

# Runs the project_elf() and project_so() macros of the component without ESP-IDF.
# Record the macros' build rules and run their link commands with the fake driver.
#
# cmake -DARCH=xtensa|riscv -DCMAKE_C_COMPILER=<fake driver>
#       -DELF_LOADER_DIR=<component> -DRECORD_FILE=<file> -S <this dir> -B <build>

# The oldest CMake that configures the macros, for list(PREPEND). Put another release
# first in PATH to run the tests with it.
cmake_minimum_required(VERSION 3.15)
project(elf_loader_link_script NONE)
file(WRITE "${RECORD_FILE}" "")
add_library(idf::main INTERFACE IMPORTED)

# One block per call: its name, then each argument on a line of its own.
function(record)
    file(APPEND "${RECORD_FILE}" "== ${ARGV0}\n")
    foreach(argument IN LISTS ARGN)
        file(APPEND "${RECORD_FILE}" "  ${argument}\n")
    endforeach()
endfunction()

# Stand-ins for the ESP-IDF build functions the macros use.
function(idf_build_set_property)
    record(idf_build_set_property "${ARGV}")
endfunction()

function(idf_build_get_property variable)
    if(variable STREQUAL "build_dir")
        set(${variable} "${CMAKE_BINARY_DIR}" PARENT_SCOPE)
    elseif("${ARGV1}" STREQUAL "PYTHON")
        set(${variable} "${HOST_PYTHON}" PARENT_SCOPE)
    else()
        set(${variable} "" PARENT_SCOPE)
    endif()
endfunction()

function(idf_component_get_property variable component property)
    set(${variable} "${CMAKE_CURRENT_BINARY_DIR}/no_sources" PARENT_SCOPE)
endfunction()

macro(spaces2list variable)
    string(REPLACE " " ";" ${variable} "${${variable}}")
endmacro()

function(add_custom_command)
    record(add_custom_command "${ARGV}")
    if(ARGV0 STREQUAL "OUTPUT" AND ARGV1 MATCHES "^(elf|so)_main_app$")
        # Stand in for IDF's component libraries without its recursive make rule.
        _add_custom_command(OUTPUT "${ARGV1}" COMMAND "${CMAKE_COMMAND}" -E touch "${ARGV1}")
    else()
        _add_custom_command(${ARGV})
    endif()
endfunction()

function(add_custom_target)
    record(add_custom_target "${ARGV}")
    _add_custom_target(${ARGV})
endfunction()

if(ARCH STREQUAL "xtensa")
    set(CONFIG_IDF_TARGET_ARCH_XTENSA ON)
elseif(ARCH STREQUAL "riscv")
    set(CONFIG_IDF_TARGET_ARCH_RISCV ON)
else()
    message(FATAL_ERROR "ARCH must be xtensa or riscv")
endif()
set(CONFIG_ELF_DYNAMIC_LOAD_SHARED_OBJECT ON)

include("${ELF_LOADER_DIR}/elf_loader.cmake")
project_elf(${CMAKE_PROJECT_NAME})
unset(ELF_COMPONENTS)
project_so(${CMAKE_PROJECT_NAME})
