# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.

# kanagawa_lib - The Kanagawa compiler back-end as a shared library.
# This library is linked with the front-end code to produce the final
# kanagawa executable.

set(CPP_SOURCES
    backend_common.cpp
    branch_and_bound.cpp
    circt_util.cpp
    compiler.cpp
    conditional_local_updates.cpp
    config.cpp
    control_flow_graph.cpp
    data_flow_work_list.cpp
    debug_symbols.cpp
    device_config_visitor.cpp
    dgml.cpp
    enumerate_function_instances.cpp
    export_modules.cpp
    internal_tests.cpp
    ir.cpp
    kanagawa.cpp
    local_data_propagation.cpp
    lower.cpp
    merge_blocks.cpp
    mlir_thread_pool.cpp
    object_path.cpp
    optimize.cpp
    optimize_lut.cpp
    parse_tree.cpp
    path_report.cpp
    place.cpp
    platform.cpp
    power_report.cpp
    resource_usage.cpp
    schedule.cpp
    serialize_ir.cpp
    stack_trace.cpp
    symbols.cpp
    thread_pool.cpp
    verilog.cpp
)

# Compiler settings for building Kanagawa C++

# Stop CMake from auto-including pch.h
# to ensure that source files are always valid C++
set(CMAKE_CXX_COMPILE_OPTIONS_USE_PCH "")

# Required to link a dynamic library with a static library
if(UNIX)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

# Default / common MSVC settings
include(${CMAKE_SOURCE_DIR}/build/cmake/msvc.cmake)

if("${CMAKE_CXX_COMPILER_ID}" STREQUAL "MSVC")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} /DNOMINMAX /DWIN32_LEAN_AND_MEAN /W3 /WX /wd4244 /wd4624 /wd4146 /w15032 /wd4319 /wd4297 /wd4091 /wd4834 /wd4018 /wd4996 /wd4267 /wd4244 /DBOOST_INTERPROCESS_DETAIL_STD_FWD_HPP /DBOOST_ALL_NO_LIB /fp:strict" )
    set(CMAKE_CXX_FLAGS "${CMAKE_C_FLAGS} /DNOMINMAX /DWIN32_LEAN_AND_MEAN /W3 /WX /wd4244 /wd4624 /wd4146 /w15032 /wd4319 /wd4297 /wd4091 /wd4834 /wd4018 /wd4996 /wd4267 /wd4244 /DBOOST_INTERPROCESS_DETAIL_STD_FWD_HPP /DBOOST_ALL_NO_LIB /fp:strict" )
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /GR /EHsc /bigobj /MP4")
endif()

# clang-cl: MSVC's settings above, less its warning numbers. LLVM's headers and
# upstream's sources are written against MSVC's warnings, not clang-cl's /W3.
if(MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /DNOMINMAX /DWIN32_LEAN_AND_MEAN /DBOOST_INTERPROCESS_DETAIL_STD_FWD_HPP /DBOOST_ALL_NO_LIB /GR /EHsc /W0")
endif()

if(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
    set(CMAKE_CXX_FLAGS "-fstandalone-debug -DNDEBUG -DBOOST_USES_XMM")
endif()

# Clang's default, stated explicitly: place.cpp's floating-point results match
# the original code only while `a * b + c` fuses within one expression and
# never across two.
if(MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /clang:-ffp-contract=on")
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -ffp-contract=on")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    # GCC fuses across statements by default, SSE intrinsics included, as soon as
    # a -march option allows it. Without such an option this changes nothing.
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -ffp-contract=off")
endif()

add_library(kanagawa_lib SHARED ${CPP_SOURCES})

# Change the actual library filename to "kanagawa.dll" on Windows, "libkanagawa.so" (on Linux), etc.
set_target_properties(kanagawa_lib PROPERTIES
    OUTPUT_NAME ${KANAGAWA_SHARED_LIBRARY_NAME}
)

if(BUILD_CHANNEL STREQUAL "release" OR BUILD_CHANNEL STREQUAL "nightly")
    target_compile_definitions(kanagawa_lib PRIVATE KANAGAWA_SKIP_CONSISTENCY_CHECKS=1)
endif()

target_include_directories(kanagawa_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# Enable pre-compiled headers for faster builds
target_precompile_headers(kanagawa_lib PRIVATE [["pch.h"]])
set_source_files_properties(platform.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
set_source_files_properties(stack_trace.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
set_source_files_properties(export_modules.cpp merge_blocks.cpp mlir_thread_pool.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
if(NOT MSVC)
    set_source_files_properties(export_modules.cpp merge_blocks.cpp mlir_thread_pool.cpp PROPERTIES COMPILE_OPTIONS "-fno-rtti")
endif()

# export_modules.cpp includes the exporter's own header. Found from LLVM's sources if those are given elsewhere
if(KANAGAWA_LLVM_SUPPORT_DIR)
    set(_circt_lib "${KANAGAWA_LLVM_SUPPORT_DIR}/../../../../lib")
else()
    set(_circt_lib "${CMAKE_CURRENT_SOURCE_DIR}/../../thirdparty/circt/lib")
endif()
set_source_files_properties(export_modules.cpp PROPERTIES INCLUDE_DIRECTORIES "${_circt_lib}")

# Adds Boost to the include path
target_link_libraries(kanagawa_lib PRIVATE Boost::headers)

if(MSVC)
    # Ensure that interface functions are exported
    target_compile_definitions(kanagawa_lib PRIVATE "EXPORT_API")
endif()

if(WIN32)
    target_link_libraries(kanagawa_lib PUBLIC ntdll.lib)
endif()

# Make boost stack trace print function names in addition to addresses
if(MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    # What Boost chooses by itself for MSVC alone
    target_compile_definitions(kanagawa_lib PRIVATE "BOOST_STACKTRACE_USE_WINDBG")
else()
    target_compile_definitions(kanagawa_lib PRIVATE "BOOST_STACKTRACE_USE_ADDR2LINE")
endif()

if(APPLE)
    target_compile_definitions(kanagawa_lib PRIVATE "BOOST_STACKTRACE_GNU_SOURCE_NOT_REQUIRED")
endif()

# Export only the C API (the `API` functions in these headers) instead of every
# LLVM, MLIR and CIRCT symbol in the archives: loading the library then binds a
# few dozen symbols, not ~28,000 (doc/backend-perf/notes/ir-generation.md).
if(APPLE)
    set(_exports "${CMAKE_CURRENT_BINARY_DIR}/kanagawa_lib.exports")
    set(_export_names)
    foreach(_header parse_tree.h internal_tests.h local_data_propagation.h)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/${_header}")
        file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/${_header}" _decls REGEX "^[ \t]*API [^(]*[A-Za-z_0-9]+\\(")
        foreach(_decl IN LISTS _decls)
            string(REGEX MATCH "([A-Za-z_0-9]+)\\(" _match "${_decl}")
            list(APPEND _export_names "_${CMAKE_MATCH_1}")
        endforeach()
    endforeach()
    list(REMOVE_DUPLICATES _export_names)
    # Declared in parse_tree.h but never defined.
    list(REMOVE_ITEM _export_names _ParseStages)
    list(LENGTH _export_names _export_count)
    if(_export_count LESS 80)
        message(FATAL_ERROR "Found only ${_export_count} API functions to export")
    endif()
    list(JOIN _export_names "\n" _export_text)
    file(WRITE "${_exports}" "${_export_text}\n")
    target_link_options(kanagawa_lib PRIVATE "LINKER:-exported_symbols_list,${_exports}")
    set_property(TARGET kanagawa_lib APPEND PROPERTY LINK_DEPENDS "${_exports}")
endif()

# Link with pthread library for threading support
target_link_libraries(kanagawa_lib PRIVATE Threads::Threads)

# Add CIRCT targets/library dependencies
target_link_libraries(kanagawa_lib PRIVATE
    CIRCTComb
    CIRCTCombTransforms
    CIRCTExportVerilog
    CIRCTHW
    CIRCTHWToSV
    CIRCTHWArith
    CIRCTHWArithToHW
    CIRCTHWTransforms
    CIRCTKanagawa
    CIRCTKanagawaTransforms
    CIRCTMSFT
    CIRCTMSFTTransforms
    CIRCTSeq
    CIRCTSeqTransforms
    CIRCTSeqToSV
    CIRCTPipelineOps
    CIRCTPipelineToHW
    CIRCTPipelineTransforms
    CIRCTSV
    CIRCTSVTransforms
    CIRCTHWArith
    CIRCTTransforms
    MLIRIR
    MLIRMemRefDialect
    MLIROptLib
    MLIRParser
    MLIRFuncDialect
    MLIRSupport
    MLIRTransforms
    CIRCTOM
    CIRCTVerif
    CIRCTLTL
    MLIREmitCDialect
    CIRCTKanagawa
    CIRCTCFToHandshake
    MLIRMaskableOpInterface
    MLIRMaskingOpInterface
    CIRCTDC
    CIRCTTransforms
    MLIRSCFDialect
    MLIRParallelCombiningOpInterface
    MLIRMemRefDialect
    MLIRDialectUtils
    MLIRArithUtils
    LLVMBitWriter
    LLVMProfileData
    LLVMSymbolize
    LLVMObject
    LLVMIRReader
    LLVMAsmParser
    LLVMBitReader
    LLVMTextAPI
    MLIRShapedOpInterfaces
    MLIRValueBoundsOpInterface
    MLIRDestinationStyleOpInterface
    CIRCTPipelineOps
    CIRCTESI
    MLIRControlFlowDialect
    MLIRTranslateLib
    MLIRArithDialect
    MLIRCastInterfaces
    MLIRInferIntRangeCommon
    MLIRUBDialect
    CIRCTSSP
    LLVMCore
    LLVMBinaryFormat
    LLVMRemarks
    LLVMBitstreamReader
    LLVMTargetParser
    CIRCTScheduling
    MLIRFuncDialect
    CIRCTSeq
    CIRCTSV
    CIRCTComb
    CIRCTHW
    CIRCTSupport
    CIRCTDebug
    CIRCTEmit
    MLIRTransforms
    MLIRMemorySlotInterfaces
    MLIRRuntimeVerifiableOpInterface
    MLIRTransformUtils
    MLIRRewrite
    MLIRPDLToPDLInterp
    MLIRPDLInterpDialect
    MLIRPDLDialect
    MLIRRewritePDL
    MLIRParser
    MLIRBytecodeReader
    MLIRAsmParser
    MLIRBytecodeWriter
    MLIRBytecodeOpInterface
    MLIRDebug
    MLIRObservers
    MLIRPluginsLib
    MLIRPass
    MLIRAnalysis
    MLIRControlFlowInterfaces
    MLIRViewLikeInterface
    MLIRCallInterfaces
    MLIRLoopLikeInterface
    MLIRFunctionInterfaces
    MLIRInferIntRangeInterface
    MLIRDataLayoutInterfaces
    MLIRPresburger
    MLIRInferTypeOpInterface
    MLIRSideEffectInterfaces
    MLIRDialect
    MLIRIR
    MLIRSupport
    LLVMSupport
    LLVMDemangle
)

# Add CIRCT include directories
get_target_property(CIRCT_INCLUDES CIRCTHW INCLUDE_DIRECTORIES)
target_include_directories(kanagawa_lib PUBLIC "${CIRCT_INCLUDES}")

# This is needed to avoid generator expressions in OUTPUT
set(KANAGAWA_LIB_NAME "${CMAKE_SHARED_LIBRARY_PREFIX}${KANAGAWA_SHARED_LIBRARY_NAME}${CMAKE_SHARED_LIBRARY_SUFFIX}")
set(KANAGAWA_LIB_DEST "${BUILD_OUTPUT_BIN_DIR}/${KANAGAWA_LIB_NAME}")

# Copy the shared library into the dest/bin directory
add_custom_command(TARGET kanagawa_lib POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<SHELL_PATH:${BUILD_OUTPUT_BIN_DIR}>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:kanagawa_lib>"
        "${BUILD_OUTPUT_BIN_DIR}/$<TARGET_FILE_NAME:kanagawa_lib>"
  # Re-run when the actual built lib changes, and only after the exe exists (dir ready)
    VERBATIM
)

if (MSVC AND CMAKE_BUILD_TYPE MATCHES "Debug|RelWithDebInfo")
    add_custom_command(TARGET kanagawa_lib POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<SHELL_PATH:${BUILD_OUTPUT_BIN_DIR}>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_PDB_FILE:kanagawa_lib>"
            "${BUILD_OUTPUT_BIN_DIR}/$<TARGET_FILE_BASE_NAME:kanagawa_lib>.pdb"
        VERBATIM
    )
endif()

# The Windows heap was 27-36% of the backend's time on the programs of
# doc/backend-perf. LLVM carries rpmalloc for the same reason: its sources, in
# this library alone, replace malloc and operator new, which the static C
# runtime allows. Memory never crosses the C API, so the process that loads the
# library keeps its own heap. Costs 100-150 MB of peak memory on most programs.
if(WIN32)
    option(KANAGAWA_RPMALLOC "Allocate with LLVM's rpmalloc instead of the Windows heap" ON)
    set(KANAGAWA_LLVM_SUPPORT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../thirdparty/circt/llvm/llvm/lib/Support"
        CACHE PATH "LLVM's lib/Support, which holds rpmalloc")
endif()

if(WIN32 AND KANAGAWA_RPMALLOC)
    enable_language(C)
    set(_rpmalloc "${KANAGAWA_LLVM_SUPPORT_DIR}/rpmalloc")
    add_library(kanagawa_rpmalloc OBJECT "${_rpmalloc}/rpmalloc.c")
    set_target_properties(kanagawa_rpmalloc PROPERTIES C_STANDARD 11)
    target_compile_definitions(kanagawa_rpmalloc PRIVATE ENABLE_OVERRIDE=1 ENABLE_PRELOAD=1)
    target_compile_options(kanagawa_rpmalloc PRIVATE /WX- /W0
        $<$<C_COMPILER_ID:MSVC>:/std:c11 /experimental:c11atomics>)
    target_sources(kanagawa_lib PRIVATE allocator.cpp $<TARGET_OBJECTS:kanagawa_rpmalloc>)
    set_source_files_properties(allocator.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON INCLUDE_DIRECTORIES "${_rpmalloc}")
endif()
