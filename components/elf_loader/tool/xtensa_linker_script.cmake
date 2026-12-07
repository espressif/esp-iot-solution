# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0

# Derive the linker script that project_elf() and project_so() link with on Xtensa.
#
# Xtensa property tables (.xt.insn, .xt.lit, .xt.prop) describe other sections and
# nothing refers to them, so the built-in script keeps them alive with KEEP().
# Linkers that mark the tables of live sections themselves report
# "KEEP should not be used for Xtensa property section" instead; older ones depend
# on KEEP() and stay silent. Link a probe with the image's own flags and only when
# that diagnostic is reported, write the built-in script with KEEP() removed from
# those three sections to OUTPUT. Every other outcome removes OUTPUT and leaves
# the link command untouched.
#
# cmake -DCC=<gcc driver> "-DLINK_FLAGS=<image link flags, space separated>"
#       -DOUTPUT=<script path> -DWORK_DIR=<scratch directory> -DRESULT=<result file>
#       -P xtensa_linker_script.cmake
#
# RESULT receives the outcome followed by an explanation:
#   applied      OUTPUT holds the derived script
#   original     the diagnostic was not reported, the built-in script is kept
#   probe-failed the probe object could not be compiled or linked
#   unparsable   the diagnostic was reported but the script was not derived
# The script exits with 0 for all four and leaves reporting to the caller.

cmake_minimum_required(VERSION 3.12)

foreach(name CC OUTPUT WORK_DIR RESULT)
    if(NOT DEFINED ${name} OR "${${name}}" STREQUAL "")
        message(FATAL_ERROR "elf_loader: xtensa_linker_script.cmake needs -D${name}")
    endif()
endforeach()
if(NOT DEFINED LINK_FLAGS)
    set(LINK_FLAGS "")
endif()
separate_arguments(LINK_FLAGS UNIX_COMMAND "${LINK_FLAGS}")

set(tab "\t")
# Horizontal whitespace; `ws` also spans the lines of a statement.
set(blank "[ ${tab}]")
set(ws "[ ${tab}\r\n]")
set(keep_diagnostic "warning: KEEP should not be used for Xtensa property section \\.xt\\.(insn|lit|prop)${blank}*(\r?\n|$)")
set(input_sections "\\*\\([^()]*\\)")

# Record the outcome and leave derive(). A macro, because return() only leaves
# the function that calls it.
macro(finish outcome)
    set(explanation "${ARGN}")
    # Quoted: unquoted macro arguments are looked up as variables by if().
    if(NOT "${outcome}" STREQUAL "applied")
        file(REMOVE "${OUTPUT}")
    endif()
    file(WRITE "${RESULT}" "${outcome}\n${explanation}\n")
    return()
endmacro()

function(derive)
    set(source "${WORK_DIR}/probe.c")
    set(object "${WORK_DIR}/probe.o")
    set(image "${WORK_DIR}/probe.elf")
    file(MAKE_DIRECTORY "${WORK_DIR}")
    # app_main stays live as the entry symbol and as an exported symbol. The index is
    # unknown to the optimizer, so the literal pool and property table survive.
    file(WRITE "${source}" [=[
int app_main(int argc)
{
    static const char msg[] = "elf_loader";

    return msg[argc & 7];
}
]=])

    # Fixed locale, so the diagnostic can be matched.
    set(ENV{LC_ALL} C)
    execute_process(COMMAND "${CC}" -c -fPIC "${source}" -o "${object}"
                    RESULT_VARIABLE cc_result OUTPUT_VARIABLE cc_output ERROR_VARIABLE cc_error
                    TIMEOUT 120)
    file(WRITE "${WORK_DIR}/probe.log" "CC: ${CC}\nLINK_FLAGS: ${LINK_FLAGS}\n"
         "compile exit: ${cc_result}\n${cc_output}${cc_error}\n")
    if(NOT cc_result STREQUAL "0" OR NOT EXISTS "${object}")
        finish(probe-failed "compiling the probe object failed (exit ${cc_result}): ${cc_error}")
    endif()

    execute_process(COMMAND "${CC}" ${LINK_FLAGS} -Wl,--verbose "${object}" -o "${image}"
                    RESULT_VARIABLE ld_result OUTPUT_VARIABLE listing ERROR_VARIABLE ld_error
                    TIMEOUT 120)
    file(APPEND "${WORK_DIR}/probe.log" "link exit: ${ld_result}\n${ld_error}")
    file(REMOVE "${source}" "${object}" "${image}")
    if(NOT ld_result STREQUAL "0")
        finish(probe-failed "linking the probe failed (exit ${ld_result}): ${ld_error}")
    endif()

    string(REGEX MATCH "${keep_diagnostic}" reported "${ld_error}")
    if(reported STREQUAL "")
        if(ld_error STREQUAL "")
            finish(original "the linker kept silent")
        endif()
        # Other diagnostics stay out of the build log: strict CI checks count them.
        finish(original "the linker kept silent about KEEP; see ${WORK_DIR}/probe.log")
    endif()

    # The listing holds the built-in script between delimiter lines.
    string(REPLACE "\r\n" "\n" listing "${listing}")
    string(REGEX MATCH "\n${blank}*elf32xtensa${blank}*\n" emulation "${listing}")
    if(emulation STREQUAL "")
        finish(unparsable "the linker listing does not name the elf32xtensa emulation")
    endif()
    set(header "using internal linker script:")
    string(FIND "${listing}" "${header}" header_at)
    string(FIND "${listing}" "${header}" header_last REVERSE)
    if(NOT header_at EQUAL -1)
        string(SUBSTRING "${listing}" ${header_at} -1 after_header)
        string(FIND "${after_header}" "\n" header_end)
        math(EXPR header_end "${header_end} + ${header_at}")
    endif()
    if(header_at EQUAL -1)
        finish(unparsable "the linker listing has no built-in script")
    elseif(NOT header_last EQUAL header_at)
        finish(unparsable "the linker listing holds more than one built-in script")
    endif()
    string(REGEX MATCHALL "\n(=+)\n" delimiters "${listing}")
    list(LENGTH delimiters delimiter_count)
    if(delimiter_count LESS 2)
        finish(unparsable "the built-in script is not enclosed by delimiter lines")
    elseif(NOT delimiter_count EQUAL 2)
        finish(unparsable "the built-in script has ambiguous delimiter lines")
    endif()
    list(GET delimiters 0 delimiter)
    list(GET delimiters 1 closing)
    if(NOT delimiter STREQUAL closing)
        finish(unparsable "the built-in script has mismatched delimiter lines")
    endif()
    string(FIND "${listing}" "${delimiter}" opening_at)
    string(LENGTH "${delimiter}" opening_length)
    string(FIND "${listing}" "${delimiter}" closing_at REVERSE)
    if(NOT opening_at EQUAL header_end)
        finish(unparsable "the built-in script does not directly follow its header")
    endif()
    math(EXPR script_at "${opening_at} + ${opening_length}")
    math(EXPR script_size "${closing_at} - ${script_at} + 1")
    string(SUBSTRING "${listing}" ${script_at} ${script_size} script)

    # Unwrap KEEP() around the input-section list of each property section. The
    # statements are matched as a whole, so anything unexpected is reported
    # instead of rewritten.
    set(derived "${script}")
    set(unwrapped "")
    foreach(property insn lit prop)
        set(section "\\.xt\\.${property}")
        string(REGEX MATCHALL "\n${blank}*${section}(${ws}+[^;{}]*|:${ws}*)\\{[^{};]*\\}"
               statements "${script}")
        list(LENGTH statements statement_count)
        if(NOT statement_count EQUAL 1)
            finish(unparsable "the built-in script holds ${statement_count} .xt.${property} output sections, expected one")
        endif()
        list(GET statements 0 statement)
        string(FIND "${statement}" "{" brace_at)
        string(LENGTH "${statement}" statement_length)
        math(EXPR body_at "${brace_at} + 1")
        math(EXPR body_size "${statement_length} - ${body_at} - 1")
        string(SUBSTRING "${statement}" ${body_at} ${body_size} body)
        string(REGEX MATCH "^${ws}*KEEP${ws}*\\(${ws}*${input_sections}${ws}*\\)${ws}*$" wrapped "${body}")
        if(NOT wrapped STREQUAL "")
            string(REGEX REPLACE "^(${ws}*)KEEP${ws}*\\(${ws}*(${input_sections})${ws}*\\)(${ws}*)$"
                   "\\1\\2\\3" body "${body}")
            string(SUBSTRING "${statement}" 0 ${brace_at} statement_head)
            string(REPLACE "${statement}" "${statement_head}{${body}}" derived "${derived}")
            list(APPEND unwrapped ".xt.${property}")
        else()
            string(REGEX MATCH "^${ws}*${input_sections}${ws}*$" bare "${body}")
            if(bare STREQUAL "")
                finish(unparsable "unsupported .xt.${property} output section: ${statement}")
            endif()
        endif()
    endforeach()
    if(unwrapped STREQUAL "")
        finish(unparsable "the KEEP diagnostic was reported but no property section uses KEEP()")
    endif()

    if(EXISTS "${OUTPUT}")
        file(READ "${OUTPUT}" current)
        if(current STREQUAL derived)
            finish(applied "${unwrapped}")
        endif()
    endif()
    string(RANDOM LENGTH 12 suffix)
    set(temporary "${OUTPUT}.${suffix}.tmp")
    file(WRITE "${temporary}" "${derived}")
    file(RENAME "${temporary}" "${OUTPUT}")
    finish(applied "${unwrapped}")
endfunction()

derive()
