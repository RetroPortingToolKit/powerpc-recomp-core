# SPDX-License-Identifier: GPL-3.0-or-later
# function-native-rpx on the synthetic module: what native_report.txt says, and
# that --accept-unentered compares addresses. RECOMPILER, MODULE, OUTPUT.
# The module has one bctr that goes to an address nothing shows.
set(_unknown 020005C4)
function(generate _passes _says)
    execute_process(COMMAND "${RECOMPILER}" function-native-rpx "${MODULE}" fixture "${OUTPUT}" ${ARGN}
                    RESULT_VARIABLE _result OUTPUT_VARIABLE _out ERROR_VARIABLE _error)
    if((_result EQUAL 0) AND NOT _passes)
        message(FATAL_ERROR "accepted: ${ARGN}\n${_out}")
    elseif(_passes AND NOT _result EQUAL 0)
        message(FATAL_ERROR "refused: ${ARGN}\n${_out}${_error}")
    endif()
    foreach(_line IN LISTS _says)
        string(FIND "${_error}" "${_line}" _at)
        if(_at EQUAL -1)
            message(FATAL_ERROR "\"${_line}\" is missing with ${ARGN}:\n${_error}")
        endif()
    endforeach()
endfunction()

generate(TRUE "")
file(READ "${OUTPUT}/native_report.txt" _report)
foreach(_line
        "1 places without an entry: 0 addresses that the module names, 1 computed branches to unknown places\n  ${_unknown} in 020005B4, a computed branch to unknown places\n"
        "\n10 addresses entered inside a function\n"
        "  020004C8 in 020004C0, from branch 020004E4, call 02000500\n"
        "  0200013C in 0200011C, from table 10000000\n"
        "\n1 functions that run into the next one\n  02000214 into 02000218\n"
        "\n6 computed branches: 4 to the cases of a table, 1 unknown, 1 through a pointer to a function\n  0200058C in 02000570\n")
    string(FIND "${_report}" "${_line}" _at)
    if(_at EQUAL -1)
        message(FATAL_ERROR "native_report.txt lacks:\n${_line}\nin:\n${_report}")
    endif()
endforeach()

generate(TRUE "" --accept-unentered ${_unknown})
generate(TRUE "" --accept-unentered 020005c4,020005C4)
generate(FALSE "${_unknown} has no entry and is not accepted" --accept-unentered none)
# As many as there are, but another one.
generate(FALSE "${_unknown} has no entry and is not accepted;020005C0 is accepted, but it is no place without an entry"
         --accept-unentered 020005C0)
generate(FALSE "02000000 is accepted, but" --accept-unentered 02000000,${_unknown})
foreach(_wrong 1 20005C4 020005C4, 020005C4,none 020005C4x "")
    generate(FALSE "usage" --accept-unentered "${_wrong}")
endforeach()
generate(FALSE "usage" --accept-unentered)
