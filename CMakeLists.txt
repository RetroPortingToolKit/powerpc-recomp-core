cmake_minimum_required(VERSION 3.16)
project(DolRecomp C)

option(DOLRECOMP_USE_CCACHE "Use ccache when it is available" ON)
if(DOLRECOMP_USE_CCACHE AND NOT CMAKE_C_COMPILER_LAUNCHER)
    find_program(DOLRECOMP_CCACHE_PROGRAM ccache)
    if(DOLRECOMP_CCACHE_PROGRAM)
        set(CMAKE_C_COMPILER_LAUNCHER "${DOLRECOMP_CCACHE_PROGRAM}")
        message(STATUS "DolRecomp compiler cache: ${DOLRECOMP_CCACHE_PROGRAM}")
    endif()
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Portable warnings for local development and CI.
if(MSVC)
    add_compile_options(/W3)
else()
    add_compile_options(-Wall -Wextra -Wno-unused-parameter)
endif()

if(NOT DEFINED ZLIB_ROOT)
    if(DEFINED ENV{DEVKITPRO})
        set(_devkitpro "$ENV{DEVKITPRO}")
        if(MSYS AND _devkitpro MATCHES "^[A-Za-z]:")
            execute_process(
                COMMAND cygpath -u "${_devkitpro}"
                OUTPUT_VARIABLE _devkitpro
                OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET
            )
        endif()
    elseif(EXISTS "/opt/devkitpro")
        set(_devkitpro "/opt/devkitpro")
    endif()

    if(DEFINED _devkitpro)
        set(_devkitpro_zlib "${_devkitpro}/msys2/ucrt64")
        if(EXISTS "${_devkitpro_zlib}/include/zlib.h")
            set(ZLIB_ROOT "${_devkitpro_zlib}")
        endif()
    endif()
endif()

find_package(ZLIB QUIET)
if(NOT WIN32)
    find_package(Threads REQUIRED)
endif()

set(DOLRECOMP_SRC "${CMAKE_CURRENT_SOURCE_DIR}/src")
add_library(dr_interpreter INTERFACE)
target_include_directories(dr_interpreter INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/include" "${DOLRECOMP_SRC}")

# Optional generated-to-generated chaining. This library contains no CPUState
# layout or feature define; an unbound/off consumer retains normal dispatch.
add_library(dr_native_chain STATIC src/cpu/native_chain.c)
target_include_directories(dr_native_chain SYSTEM PUBLIC ${DOLRECOMP_SRC})

# Preserve the host's CPUState header before providing the optional semantics.
# Unknown compiler profiles keep the functioning out-of-line implementation.
add_library(dr_fp_inline INTERFACE)
target_include_directories(dr_fp_inline SYSTEM INTERFACE ${DOLRECOMP_SRC})
if(MSVC)
    target_compile_definitions(dr_fp_inline INTERFACE DOLRECOMP_INLINE_FP=1)
    target_compile_options(dr_fp_inline INTERFACE /fp:strict)
elseif(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_definitions(dr_fp_inline INTERFACE DOLRECOMP_INLINE_FP=1)
    target_compile_options(dr_fp_inline INTERFACE -ffp-contract=off)
else()
    target_compile_definitions(dr_fp_inline INTERFACE DOLRECOMP_INLINE_FP=0)
endif()

# Whether ppc_fma, and with it the interpreter, rounds fused operations exactly
# instead of trusting the library's fma, and to zero in the non-IEEE mode, and
# whether ppc_fmuls and ppc_fma keep a NaN in frC, and whether infinity over zero
# is no division by zero. Code of function-native-rpx always does; a host of it
# turns this on. OFF leaves every result of the shared helpers as it was, for
# GameCube and Wii.
option(DOLRECOMP_EXACT_FUSED "Round the fused operations of the shared CPU helpers exactly, and keep a NaN in frC" OFF)
if(DOLRECOMP_EXACT_FUSED)
    # cpu/fp_binary.h is also compiled into code that does not link dr_cpu.
    target_compile_definitions(dr_fp_inline INTERFACE DR_CPU_EXACT_FUSED=1)
endif()
# dr_cpu_exact has the option on in every build, for the tests of both states.
foreach(_cpu dr_cpu dr_cpu_exact)
    add_library(${_cpu} STATIC src/cpu/cpu.c src/cpu/fp_fused.c)
    if(DOLRECOMP_EXACT_FUSED OR _cpu STREQUAL "dr_cpu_exact")
        target_compile_definitions(${_cpu} PUBLIC DR_CPU_EXACT_FUSED=1)
    endif()
    target_include_directories(${_cpu} PUBLIC ${DOLRECOMP_SRC})
    if(NOT WIN32)
        target_link_libraries(${_cpu} PUBLIC m)
    endif()
endforeach()

add_library(dr_platform STATIC
    src/platform/fs.c
    src/platform/strutil.c
    src/platform/pathlist.c
    src/platform/process.c
)
target_include_directories(dr_platform PUBLIC ${DOLRECOMP_SRC})

add_library(dr_frontend STATIC
    src/frontend/decoder.c
    src/frontend/container/dol.c
    src/frontend/container/rel.c
    src/frontend/container/rpx.c
    src/frontend/container/rpx_module.c
    src/frontend/container/ipl.c
    src/frontend/container/disc_extract.c
)
target_include_directories(dr_frontend PUBLIC ${DOLRECOMP_SRC})
if(ZLIB_FOUND)
    target_compile_definitions(dr_frontend PUBLIC DOLRECOMP_HAVE_ZLIB)
    target_link_libraries(dr_frontend PUBLIC ZLIB::ZLIB)
endif()

add_library(dr_analysis STATIC
    src/analysis/embedded_data.c
    src/analysis/smc.c
    src/analysis/native_functions.c
    src/analysis/function_discovery.c
)
target_include_directories(dr_analysis PUBLIC ${DOLRECOMP_SRC})
target_link_libraries(dr_analysis PUBLIC dr_frontend)

add_library(dr_backend STATIC
    src/backend/emitter.c
    src/backend/native_function_emit.c
    src/backend/ppc_cycles.c
    src/backend/dispatch.c
    src/backend/codegen.c
)
target_include_directories(dr_backend PUBLIC ${DOLRECOMP_SRC})
target_link_libraries(dr_backend PUBLIC dr_frontend dr_analysis)
if(NOT WIN32)
    target_link_libraries(dr_backend PUBLIC Threads::Threads)
endif()

add_library(dr_app STATIC
    src/app/cli.c
    src/app/database.c
    src/app/native_function.c
    src/app/native_function_rel.c
    src/app/native_function_rpx.c
    src/app/setup.c
    src/app/paths.c
    src/app/pipeline.c
)
target_include_directories(dr_app PUBLIC ${DOLRECOMP_SRC})
target_link_libraries(dr_app PUBLIC dr_backend dr_analysis dr_frontend dr_platform)

add_executable(dolrecomp src/app/main.c)
target_link_libraries(dolrecomp PRIVATE dr_app)

enable_testing()

# Espresso memory routing is a compiler contract, independent of Wii U retail
# inputs. GNU generated-C execution needs the same supported compiler family
# as the existing emitted-code tests; the compiler itself remains portable.
find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND AND NOT MSVC)
    add_executable(test_espresso_emit tests/test_espresso_emit.c)
    target_link_libraries(test_espresso_emit PRIVATE dr_backend)
    add_test(NAME espresso_native_address_space COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_espresso.py" "$<TARGET_FILE:test_espresso_emit>"
        "${CMAKE_C_COMPILER}" "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_CURRENT_BINARY_DIR}/espresso-test")
endif()

add_executable(test_broadway_compiler tests/test_broadway.c)
target_link_libraries(test_broadway_compiler PRIVATE dr_cpu)
add_test(NAME broadway_spr_compiler COMMAND test_broadway_compiler)

add_executable(test_opcodes tests/test_opcodes.c)
target_link_libraries(test_opcodes PRIVATE dr_frontend)
add_test(NAME opcodes COMMAND test_opcodes)

add_executable(test_cross_check tests/test_cross_check.c)
target_link_libraries(test_cross_check PRIVATE dr_frontend)
add_test(NAME cross_check COMMAND test_cross_check)

add_executable(test_dol tests/test_dol.c)
target_link_libraries(test_dol PRIVATE dr_frontend)
add_test(NAME dol COMMAND test_dol)

add_executable(test_function_discovery tests/test_function_discovery.c)
target_link_libraries(test_function_discovery PRIVATE dr_analysis)
add_test(NAME function_discovery COMMAND test_function_discovery)

add_executable(test_ipl tests/test_ipl.c)
target_link_libraries(test_ipl PRIVATE dr_frontend)
add_test(NAME ipl COMMAND test_ipl)

add_executable(test_rel tests/test_rel.c)
target_link_libraries(test_rel PRIVATE dr_frontend)
add_test(NAME rel COMMAND test_rel)

add_executable(test_rpx tests/test_rpx.c)
target_link_libraries(test_rpx PRIVATE dr_frontend)
add_test(NAME rpx COMMAND test_rpx)

add_executable(test_disc_extract tests/test_disc_extract.c)
target_include_directories(test_disc_extract PRIVATE ${DOLRECOMP_SRC})
add_test(NAME disc_extract
    COMMAND test_disc_extract
        $<SHELL_PATH:$<TARGET_FILE:dolrecomp>>
        $<SHELL_PATH:${CMAKE_CURRENT_BINARY_DIR}/disc_extract_test>
)

add_executable(test_pc_reference tests/test_pc_reference.c)
target_link_libraries(test_pc_reference PRIVATE dr_frontend dr_cpu)
add_test(NAME pc_reference COMMAND test_pc_reference)

add_executable(test_jumptables tests/test_jumptables.c)
target_link_libraries(test_jumptables PRIVATE dr_backend dr_cpu)
add_test(NAME jumptables COMMAND test_jumptables)

add_executable(test_dispatch tests/test_dispatch.c)
target_link_libraries(test_dispatch PRIVATE dr_backend)
add_test(NAME dispatch COMMAND test_dispatch)

add_executable(test_codegen_emit tests/test_codegen_emit.c)
target_link_libraries(test_codegen_emit PRIVATE dr_backend)
add_test(NAME codegen_compile
    COMMAND ${CMAKE_COMMAND}
        -DGENERATOR_EXE=$<TARGET_FILE:test_codegen_emit>
        -DOUTPUT_C=${CMAKE_CURRENT_BINARY_DIR}/codegen_check.c
        -DREPO_SRC=${CMAKE_CURRENT_SOURCE_DIR}/src
        -DHOST_GENERATOR=${CMAKE_GENERATOR}
        -DHOST_GENERATOR_PLATFORM=${CMAKE_GENERATOR_PLATFORM}
        -DHOST_GENERATOR_TOOLSET=${CMAKE_GENERATOR_TOOLSET}
        -DHOST_C_COMPILER=${CMAKE_C_COMPILER}
        -DHOST_BUILD_CONFIG=$<CONFIG>
        -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/codegen_compile.cmake
)

# Ported from upstream DolRecomp tests/test_fpscr.c, tests/test_float_semantics.c
# and tests/test_c_execute.c (beads-u2x.6): backend-agnostic (dr_cpu-only)
# regression gate for the Gekko non-FMA scalar float helpers (ppc_fcmp,
# ppc_fadds/fsubs/fmuls/fdivs/fadd/fsub/fmul/fdiv, ppc_frsp), plus an
# end-to-end emit -> compile -> execute proof via the additive
# test_codegen_emit.c fixtures above. These build and (for fpscr/
# float_semantics) may still fail to LINK until the concurrent helper port
# lands in recompiler/src/cpu/cpu.c -- see that bead for status.
add_executable(test_fpscr tests/test_fpscr.c)
target_link_libraries(test_fpscr PRIVATE dr_cpu)
add_test(NAME fpscr COMMAND test_fpscr)

add_executable(test_float_semantics tests/test_float_semantics.c)
target_link_libraries(test_float_semantics PRIVATE dr_cpu)
add_test(NAME float_semantics COMMAND test_float_semantics)

set(DOLRECOMP_C_TEST_SOURCE ${CMAKE_CURRENT_BINARY_DIR}/c_execute_generated.c)
add_custom_command(
    OUTPUT ${DOLRECOMP_C_TEST_SOURCE}
    COMMAND test_codegen_emit ${DOLRECOMP_C_TEST_SOURCE}
    DEPENDS test_codegen_emit
    VERBATIM
)
add_executable(test_c_execute
    tests/test_c_execute.c
    ${DOLRECOMP_C_TEST_SOURCE}
)
target_include_directories(test_c_execute PRIVATE ${DOLRECOMP_SRC})
target_link_libraries(test_c_execute PRIVATE dr_cpu)
add_test(NAME c_execute COMMAND test_c_execute)

# Exercise the standard-C shadow-return path even on GNU/Clang hosts.
add_executable(test_c_execute_portable tests/test_c_execute.c ${DOLRECOMP_C_TEST_SOURCE})
target_include_directories(test_c_execute_portable PRIVATE ${DOLRECOMP_SRC})
target_compile_definitions(test_c_execute_portable PRIVATE DOLRECOMP_LABEL_VALUES=0)
target_link_libraries(test_c_execute_portable PRIVATE dr_cpu)
add_test(NAME c_execute_portable COMMAND test_c_execute_portable)

add_executable(test_native_function_emit tests/test_native_function_emit.c)
target_link_libraries(test_native_function_emit PRIVATE dr_backend)
set(DR_NATIVE_TEST_SOURCE ${CMAKE_CURRENT_BINARY_DIR}/native_function_generated.c)
add_custom_command(
    OUTPUT ${DR_NATIVE_TEST_SOURCE}
    COMMAND test_native_function_emit ${DR_NATIVE_TEST_SOURCE}
    DEPENDS test_native_function_emit
    VERBATIM
)
add_executable(test_native_function_execute tests/test_native_function_execute.c
    ${DR_NATIVE_TEST_SOURCE} src/backend/native_function_memory.c)
target_include_directories(test_native_function_execute PRIVATE ${DOLRECOMP_SRC})
if(NOT WIN32)
    target_link_libraries(test_native_function_execute PRIVATE m)
endif()
add_test(NAME native_function_execute COMMAND test_native_function_execute)
# The same bodies with their mapped stack-span copies compiled in.
add_executable(test_native_function_execute_spans tests/test_native_function_execute.c
    ${DR_NATIVE_TEST_SOURCE} src/backend/native_function_memory.c)
target_include_directories(test_native_function_execute_spans PRIVATE ${DOLRECOMP_SRC})
target_compile_definitions(test_native_function_execute_spans PRIVATE DR_NATIVE_STACK_SPANS=1)
if(NOT WIN32)
    target_link_libraries(test_native_function_execute_spans PRIVATE m)
endif()
add_test(NAME native_function_execute_spans COMMAND test_native_function_execute_spans)

# The same ABI over a caller's link window, without the GameCube mirror bit.
add_executable(test_native_window tests/test_native_window.c src/backend/native_function_memory.c)
target_include_directories(test_native_window PRIVATE ${DOLRECOMP_SRC})
target_compile_definitions(test_native_window PRIVATE DR_NATIVE_ADDRESS_ALIAS=0u
    DR_NATIVE_LINK_BASE=0x02000000u DR_NATIVE_LINK_SIZE=0x00100000u DR_NATIVE_MEMORY_BASE=0x10000000u)
if(NOT WIN32)
    target_link_libraries(test_native_window PRIVATE m)
endif()
add_test(NAME native_window COMMAND test_native_window)

add_executable(test_rpx_module tests/test_rpx_module.c)
target_link_libraries(test_rpx_module PRIVATE dr_analysis)
add_test(NAME rpx_module COMMAND test_rpx_module)

add_executable(test_espresso_spr_gen tests/test_espresso_spr_gen.c)
target_link_libraries(test_espresso_spr_gen PRIVATE dr_backend)
set(DR_ESPRESSO_SPR_SOURCE ${CMAKE_CURRENT_BINARY_DIR}/espresso_spr_generated.c)
add_custom_command(OUTPUT ${DR_ESPRESSO_SPR_SOURCE}
    COMMAND test_espresso_spr_gen ${DR_ESPRESSO_SPR_SOURCE} DEPENDS test_espresso_spr_gen VERBATIM)
add_executable(test_espresso_spr tests/test_espresso_spr.c ${DR_ESPRESSO_SPR_SOURCE})
target_link_libraries(test_espresso_spr PRIVATE dr_interpreter dr_cpu dr_backend)
add_test(NAME espresso_spr COMMAND test_espresso_spr)

# Carry, overflow and record results in every aliasing form, for the shared
# interpreter and chunk code, against recorded hardware results.
add_executable(test_integer_gen tests/test_integer_gen.c)
target_link_libraries(test_integer_gen PRIVATE dr_backend)
set(DR_INTEGER_SOURCE ${CMAKE_CURRENT_BINARY_DIR}/integer_generated.c)
add_custom_command(OUTPUT ${DR_INTEGER_SOURCE}
    COMMAND test_integer_gen ${DR_INTEGER_SOURCE} DEPENDS test_integer_gen VERBATIM)
add_executable(test_integer_semantics tests/test_integer_semantics.c ${DR_INTEGER_SOURCE})
target_link_libraries(test_integer_semantics PRIVATE dr_interpreter dr_cpu dr_backend)
add_test(NAME integer_semantics COMMAND test_integer_semantics)

# A synthetic RPL through function-native-rpx, its output compiled and run.
# The host part is GNU C like the other emitted-code tests of this directory.
if(CMAKE_SIZEOF_VOID_P EQUAL 8 AND NOT MSVC)
    find_package(Threads REQUIRED)
    set(_flat "${CMAKE_CURRENT_BINARY_DIR}/native_flat")
    add_custom_command(OUTPUT "${_flat}/fixture.rpl"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_flat}"
        COMMAND test_rpx_module "${_flat}/fixture.rpl" DEPENDS test_rpx_module VERBATIM)
    add_custom_target(native_flat_fixture ALL DEPENDS "${_flat}/fixture.rpl")
    add_test(NAME native_report COMMAND ${CMAKE_COMMAND} -DRECOMPILER=$<TARGET_FILE:dolrecomp>
        "-DMODULE=${_flat}/fixture.rpl" "-DOUTPUT=${_flat}/report"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_native_report.cmake")
    foreach(_link fixed relocatable atomics)
        set(_option)
        if(_link STREQUAL "atomics")
            set(_option --host-atomics)
        endif()
        if(_link STREQUAL "relocatable")
            set(_option --relocatable)
        endif()
        set(_sources "${_flat}/${_link}/native_catalog.c" "${_flat}/${_link}/native_0000.c" "${_flat}/${_link}/native_0001.c" "${_flat}/${_link}/native_module.h")
        add_custom_command(OUTPUT ${_sources}
            COMMAND dolrecomp function-native-rpx "${_flat}/fixture.rpl" fixture "${_flat}/${_link}" ${_option}
            DEPENDS dolrecomp "${_flat}/fixture.rpl" VERBATIM)
        add_custom_target(native_flat_${_link} DEPENDS ${_sources})
        add_dependencies(native_flat_${_link} native_flat_fixture)
        foreach(_access window checked)
            set(_test test_native_flat_${_link}_${_access})
            add_executable(${_test} tests/test_native_flat_execute.c ${_sources} src/backend/native_function_flat.c)
            add_dependencies(${_test} native_flat_${_link})
            target_include_directories(${_test} PRIVATE "${_flat}/${_link}")
            target_compile_options(${_test} PRIVATE -ffp-contract=off -fwrapv -fno-strict-aliasing)
            target_link_libraries(${_test} PRIVATE dr_interpreter dr_cpu_exact dr_backend Threads::Threads)
            if(_access STREQUAL "checked")
                target_compile_definitions(${_test} PRIVATE DR_NATIVE_CHECKED=1)
            endif()
            if(_link STREQUAL "relocatable")
                target_compile_definitions(${_test} PRIVATE FLAT_BIAS=0x04010000u)
            elseif(_link STREQUAL "atomics")
                target_compile_definitions(${_test} PRIVATE FLAT_HOST_ATOMICS=1)
            endif()
            add_test(NAME native_flat_${_link}_${_access} COMMAND ${_test} "${_flat}/fixture.rpl")
        endforeach()
    endforeach()
endif()

# The floating-point helpers of that code, against exact arithmetic.
add_executable(test_native_flat_fp tests/test_native_flat_fp.c src/backend/native_function_flat.c)
if(MSVC)
    target_compile_options(test_native_flat_fp PRIVATE /fp:strict)
else()
    target_compile_options(test_native_flat_fp PRIVATE -ffp-contract=off -fwrapv -fno-strict-aliasing)
endif()
target_link_libraries(test_native_flat_fp PRIVATE dr_cpu)
add_test(NAME native_flat_fp COMMAND test_native_flat_fp)

# Compile the consumer-supplied interpreter interface with the existing CPU
# helpers, and exercise normal retirement, observed memory and guest traps.
add_executable(test_interpreter_include tests/test_interpreter_include.c)
target_link_libraries(test_interpreter_include PRIVATE dr_interpreter dr_cpu dr_backend)
add_test(NAME interpreter_include COMMAND test_interpreter_include)
# Same generated instructions and expected architectural results, with the
# optional FP guard scope and cycle-observation boundary both enabled.
add_executable(test_c_execute_fp_scope tests/test_c_execute.c ${DOLRECOMP_C_TEST_SOURCE})
target_include_directories(test_c_execute_fp_scope PRIVATE ${DOLRECOMP_SRC})
target_compile_definitions(test_c_execute_fp_scope PRIVATE DOLRECOMP_FP_GUARD_SCOPE=1 DOLRECOMP_OBSERVE_CYCLES=1)
target_link_libraries(test_c_execute_fp_scope PRIVATE dr_cpu)
add_test(NAME c_execute_fp_scope COMMAND test_c_execute_fp_scope)

add_executable(test_c_execute_fp_inline tests/test_c_execute.c ${DOLRECOMP_C_TEST_SOURCE})
target_link_libraries(test_c_execute_fp_inline PRIVATE dr_cpu dr_fp_inline)
target_compile_definitions(test_c_execute_fp_inline PRIVATE DOLRECOMP_OBSERVE_CYCLES=1 DOLRECOMP_FP_GUARD_SCOPE=1)
add_test(NAME c_execute_fp_inline COMMAND test_c_execute_fp_inline)

add_executable(test_native_chain tests/test_native_chain.c ${DOLRECOMP_C_TEST_SOURCE})
target_compile_definitions(test_native_chain PRIVATE DOLRECOMP_NATIVE_CHAIN=1 DOLRECOMP_OBSERVE_CYCLES=1)
target_link_libraries(test_native_chain PRIVATE dr_cpu dr_native_chain)
add_test(NAME native_chain_exact COMMAND test_native_chain)
# An enabled emitter without an admitted host remains the existing native path.
add_executable(test_c_execute_native_chain tests/test_c_execute.c ${DOLRECOMP_C_TEST_SOURCE})
target_compile_definitions(test_c_execute_native_chain PRIVATE DOLRECOMP_NATIVE_CHAIN=1 DOLRECOMP_FP_GUARD_SCOPE=1 DOLRECOMP_OBSERVE_CYCLES=1)
target_link_libraries(test_c_execute_native_chain PRIVATE dr_cpu dr_native_chain dr_fp_inline)
add_test(NAME c_execute_native_chain_unbound COMMAND test_c_execute_native_chain)

add_executable(test_fp_inline tests/test_fp_inline.c)
target_link_libraries(test_fp_inline PRIVATE dr_cpu dr_fp_inline)
add_test(NAME fp_inline_exact COMMAND test_fp_inline)

add_executable(test_fp_inline_fallback tests/test_fp_inline.c)
target_compile_definitions(test_fp_inline_fallback PRIVATE DOLRECOMP_INLINE_FP=0)
target_link_libraries(test_fp_inline_fallback PRIVATE dr_cpu)
add_test(NAME fp_inline_fallback COMMAND test_fp_inline_fallback)

foreach(_fp_test fpscr float_semantics)
    add_executable(test_${_fp_test}_inline tests/test_${_fp_test}.c)
    target_link_libraries(test_${_fp_test}_inline PRIVATE dr_cpu dr_fp_inline)
    add_test(NAME ${_fp_test}_inline COMMAND test_${_fp_test}_inline)
endforeach()

# The same with DOLRECOMP_EXACT_FUSED, out of line and inline.
foreach(_fp_test fpscr float_semantics)
    add_executable(test_${_fp_test}_exact tests/test_${_fp_test}.c)
    target_link_libraries(test_${_fp_test}_exact PRIVATE dr_cpu_exact)
    add_test(NAME ${_fp_test}_exact COMMAND test_${_fp_test}_exact)
endforeach()
foreach(_fp_test fpscr float_semantics fp_inline)
    add_executable(test_${_fp_test}_inline_exact tests/test_${_fp_test}.c)
    target_link_libraries(test_${_fp_test}_inline_exact PRIVATE dr_cpu_exact dr_fp_inline)
    add_test(NAME ${_fp_test}_inline_exact COMMAND test_${_fp_test}_inline_exact)
endforeach()

# Both variants use the same emitted memory fixtures and cycle observation.
foreach(_mem2_mode reference inline)
  add_executable(test_c_execute_mem2_${_mem2_mode}
    tests/test_mem2_inline.c ${DOLRECOMP_C_TEST_SOURCE})
  target_include_directories(test_c_execute_mem2_${_mem2_mode} PRIVATE ${DOLRECOMP_SRC})
  target_compile_definitions(test_c_execute_mem2_${_mem2_mode} PRIVATE DOLRECOMP_OBSERVE_CYCLES=1)
  if(_mem2_mode STREQUAL "inline")
    target_compile_definitions(test_c_execute_mem2_${_mem2_mode} PRIVATE DOLRECOMP_INLINE_MEM2=1)
  endif()
  target_link_libraries(test_c_execute_mem2_${_mem2_mode} PRIVATE dr_cpu)
  add_test(NAME c_execute_mem2_${_mem2_mode} COMMAND test_c_execute_mem2_${_mem2_mode})
endforeach()

add_executable(test_cycle_observation tests/test_cycle_observation.c ${DOLRECOMP_C_TEST_SOURCE})
target_compile_definitions(test_cycle_observation PRIVATE DOLRECOMP_OBSERVE_CYCLES=1)
target_include_directories(test_cycle_observation PRIVATE ${DOLRECOMP_SRC})
target_link_libraries(test_cycle_observation PRIVATE dr_cpu)
add_test(NAME cycle_observation COMMAND test_cycle_observation)

# Phase D2 (codegen speed campaign): real link+execute exactness proof for
# the in-chunk bl/blr shadow-call-stack fast path (emitter.c's
# emit_direct_branch lk-branch push / emit_dynamic_branch is_blr_class pop).
# Generates a synthetic chunk (test_bl_shadow_gen.c), links it with the fixed
# harness (test_bl_shadow_harness.c), and RUNS it -- see bl_shadow_run.cmake
# and the harness's own header comment for what it asserts.
add_executable(test_bl_shadow_gen tests/test_bl_shadow_gen.c)
target_link_libraries(test_bl_shadow_gen PRIVATE dr_backend)
add_test(NAME bl_shadow_exactness
    COMMAND ${CMAKE_COMMAND}
        -DGENERATOR_EXE=$<TARGET_FILE:test_bl_shadow_gen>
        -DOUTPUT_C=${CMAKE_CURRENT_BINARY_DIR}/bl_shadow_check.c
        -DHARNESS_SRC=${CMAKE_CURRENT_SOURCE_DIR}/tests/test_bl_shadow_harness.c
        -DREPO_SRC=${CMAKE_CURRENT_SOURCE_DIR}/src
        -DHOST_GENERATOR=${CMAKE_GENERATOR}
        -DHOST_GENERATOR_PLATFORM=${CMAKE_GENERATOR_PLATFORM}
        -DHOST_GENERATOR_TOOLSET=${CMAKE_GENERATOR_TOOLSET}
        -DHOST_C_COMPILER=${CMAKE_C_COMPILER}
        -DHOST_BUILD_CONFIG=$<CONFIG>
        -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/bl_shadow_run.cmake
)

# Campaign 3: execute the general lwz/cmplwi/backward-beq poll-loop peephole
# through both its compact derived path and its untouched uniform fallback.
add_executable(test_poll_loop_gen tests/test_poll_loop_gen.c)
target_link_libraries(test_poll_loop_gen PRIVATE dr_backend)
add_test(NAME poll_loop_exactness
    COMMAND ${CMAKE_COMMAND}
        -DGENERATOR_EXE=$<TARGET_FILE:test_poll_loop_gen>
        -DOUTPUT_C=${CMAKE_CURRENT_BINARY_DIR}/poll_loop_check.c
        -DHARNESS_SRC=${CMAKE_CURRENT_SOURCE_DIR}/tests/test_poll_loop_harness.c
        -DREPO_SRC=${CMAKE_CURRENT_SOURCE_DIR}/src
        -DHOST_GENERATOR=${CMAKE_GENERATOR}
        -DHOST_GENERATOR_PLATFORM=${CMAKE_GENERATOR_PLATFORM}
        -DHOST_GENERATOR_TOOLSET=${CMAKE_GENERATOR_TOOLSET}
        -DHOST_C_COMPILER=${CMAKE_C_COMPILER}
        -DHOST_BUILD_CONFIG=$<CONFIG>
        -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/poll_loop_run.cmake
)
add_test(NAME idle_skip_exactness
    COMMAND ${CMAKE_COMMAND}
        -DGENERATOR_EXE=$<TARGET_FILE:test_poll_loop_gen>
        -DOUTPUT_C=${CMAKE_CURRENT_BINARY_DIR}/idle_skip_check.c
        -DHARNESS_SRC=${CMAKE_CURRENT_SOURCE_DIR}/tests/test_poll_loop_harness.c
        -DREPO_SRC=${CMAKE_CURRENT_SOURCE_DIR}/src
        -DENABLE_IDLE_SKIP=ON
        -DHOST_GENERATOR=${CMAKE_GENERATOR}
        -DHOST_C_COMPILER=${CMAKE_C_COMPILER}
        -DHOST_BUILD_CONFIG=$<CONFIG>
        -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/poll_loop_run.cmake
)
