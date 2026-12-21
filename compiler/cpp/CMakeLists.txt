# kgrust's own backend: upstream Kanagawa's compiler/cpp (MIT, Microsoft;
# imported at 98a2d8c), changed here for speed and graded byte for byte
# against the library built from the untouched submodule
# (scripts/backend-ab.py; docs/backend-journal.md).
#
# A project of its own, so that a change to the backend recompiles the
# backend alone: LLVM, MLIR and CIRCT come prebuilt from the tree
# scripts/build-backend.sh made (KG_LLVM_BUILD, default target/backend),
# their headers from the submodule's sources (KANAGAWA_SOURCE_DIR).
# Driven by scripts/build-backend-fork.sh.

cmake_minimum_required(VERSION 3.30)
project(kgrust_backend_fork LANGUAGES C CXX)

set(KG_LLVM_BUILD "" CACHE PATH "A finished scripts/build-backend.sh build tree (target/backend)")
set(KANAGAWA_SOURCE_DIR "" CACHE PATH "The upstream kanagawa checkout that tree was built from")
if(NOT EXISTS "${KG_LLVM_BUILD}/llvm/lib/libCIRCTHW.a")
  message(FATAL_ERROR "No LLVM/CIRCT build at KG_LLVM_BUILD=${KG_LLVM_BUILD}. Run scripts/build-backend.sh first.")
endif()
if(NOT EXISTS "${KANAGAWA_SOURCE_DIR}/thirdparty/circt/include")
  message(FATAL_ERROR "No CIRCT sources under KANAGAWA_SOURCE_DIR=${KANAGAWA_SOURCE_DIR}.")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED True)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# release: as upstream ships (no consistency checks); local: with them.
set(BUILD_CHANNEL "release" CACHE STRING "release or local")
# Extra flags for an experiment (-O3, -flto=thin, -fprofile-use=…), on top of the build type's.
set(KG_BACKEND_CXX_FLAGS "" CACHE STRING "Extra C++ flags for the backend's own sources")
set(KG_BACKEND_LINK_FLAGS "" CACHE STRING "Extra link flags for the backend library")

cmake_policy(SET CMP0167 NEW)
find_package(Boost 1.88 CONFIG REQUIRED HINTS ${Boost_DIR} ${Boost_DIR}/lib/cmake)
find_package(Threads REQUIRED)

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
    internal_tests.cpp
    ir.cpp
    kanagawa.cpp
    local_data_propagation.cpp
    lower.cpp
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

# Stop CMake from auto-including pch.h, so that source files stay valid C++.
set(CMAKE_CXX_COMPILE_OPTIONS_USE_PCH "")

# Upstream's flags for this compiler (its compiler/cpp/CMakeLists.txt), but
# line tables in place of full debug information: enough for a profiler and
# a stack trace, and the library links in seconds.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  set(CMAKE_CXX_FLAGS "-DNDEBUG -DBOOST_USES_XMM -gline-tables-only ${KG_BACKEND_CXX_FLAGS}")
else()
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -DNDEBUG -g1 ${KG_BACKEND_CXX_FLAGS}")
endif()
set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "-O2")
# Clang's default, said aloud: placement's floats (place.cpp) round as
# upstream's only while `a * b + c` fuses within an expression and never
# across two.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -ffp-contract=on")
endif()

add_library(kanagawa_lib SHARED ${CPP_SOURCES})
set_target_properties(kanagawa_lib PROPERTIES
    OUTPUT_NAME "kanagawa-backend"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/dist/bin"
    CXX_VISIBILITY_PRESET default
    VISIBILITY_INLINES_HIDDEN ON
)
if(BUILD_CHANNEL STREQUAL "release" OR BUILD_CHANNEL STREQUAL "nightly")
  target_compile_definitions(kanagawa_lib PRIVATE KANAGAWA_SKIP_CONSISTENCY_CHECKS=1)
endif()
target_compile_definitions(kanagawa_lib PRIVATE "BOOST_STACKTRACE_USE_ADDR2LINE")
if(APPLE)
  target_compile_definitions(kanagawa_lib PRIVATE "BOOST_STACKTRACE_GNU_SOURCE_NOT_REQUIRED")
endif()

target_precompile_headers(kanagawa_lib PRIVATE [["pch.h"]])
set_source_files_properties(platform.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
set_source_files_properties(stack_trace.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)

# The headers, in the order the unified build gives them.
set(_circt "${KANAGAWA_SOURCE_DIR}/thirdparty/circt")
target_include_directories(kanagawa_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(kanagawa_lib SYSTEM PRIVATE
    "${KG_LLVM_BUILD}/llvm/tools/mlir/include"
    "${_circt}/llvm/mlir/include"
    "${KG_LLVM_BUILD}/llvm/include"
    "${_circt}/llvm/llvm/include"
    "${_circt}/include"
    "${KG_LLVM_BUILD}/llvm/tools/circt/include"
)

target_link_libraries(kanagawa_lib PRIVATE Boost::headers Threads::Threads)

# What the unified build's link line resolves upstream's library list to
# (build.ninja, the kanagawa_lib link), as archives of the prebuilt tree.
set(KG_LLVM_LIBS
    CIRCTCombTransforms CIRCTExportVerilog CIRCTHWToSV CIRCTHWArithToHW 
    CIRCTKanagawaTransforms CIRCTSeqTransforms CIRCTSeqToSV CIRCTPipelineToHW 
    CIRCTPipelineTransforms CIRCTSVTransforms CIRCTHWArith MLIROptLib CIRCTOM CIRCTVerif 
    MLIREmitCDialect CIRCTKanagawa CIRCTCFToHandshake CIRCTTransforms LLVMBitWriter 
    CIRCTPipelineOps CIRCTSSP CIRCTScheduling CIRCTDebug MLIRBytecodeWriter 
    MLIRBytecodeOpInterface MLIRDebug MLIRObservers MLIRPluginsLib CIRCTHWTransforms 
    CIRCTOpCountAnalysis MLIRControlFlowTransforms MLIRBufferizationTransforms 
    MLIRBufferizationDialect MLIRSparseTensorDialect MLIRAffineToStandard 
    MLIRAffineTransforms MLIRMemRefUtils MLIRSCFUtils MLIRVectorUtils MLIRAffineUtils 
    MLIRAffineAnalysis MLIRSCFDialect MLIRMemorySlotUtils MLIRVectorDialect 
    MLIRMaskableOpInterface MLIRMaskingOpInterface MLIRTensorDialect 
    MLIRParallelCombiningOpInterface MLIRAffineDialect MLIRMemRefDialect MLIRArithUtils 
    MLIRDialectUtils MLIRComplexDialect MLIRIndexingMapOpInterface MLIRVectorInterfaces 
    CIRCTHandshakeToDC CIRCTDC CIRCTHandshake CIRCTESI CIRCTMSFTTransforms CIRCTMSFT 
    MLIRControlFlowDialect MLIRTranslateLib MLIRFuncDialect CIRCTSV CIRCTSeq MLIRArithDialect 
    MLIRCastInterfaces CIRCTLTL CIRCTComb CIRCTEmit CIRCTHW MLIRInferIntRangeCommon 
    MLIRShapedOpInterfaces CIRCTSupport MLIRTransforms MLIRUBDialect MLIRMemorySlotInterfaces 
    MLIRRuntimeVerifiableOpInterface MLIRMemOpInterfaces MLIRTransformUtils MLIRRewrite 
    MLIRRewritePDL MLIRPDLToPDLInterp MLIRPDLInterpDialect MLIRPDLDialect 
    MLIRSubsetOpInterface MLIRValueBoundsOpInterface MLIRDestinationStyleOpInterface 
    MLIRParser MLIRBytecodeReader MLIRAsmParser MLIRPass MLIRAnalysis MLIRViewLikeInterface 
    MLIRLoopLikeInterface MLIRControlFlowInterfaces MLIRFunctionInterfaces MLIRCallInterfaces 
    MLIRDataLayoutInterfaces MLIRPresburger MLIRInferStridedMetadataInterface 
    MLIRInferIntRangeInterface MLIRIRDL MLIRInferTypeOpInterface MLIRSideEffectInterfaces 
    MLIRDialect MLIRRemarkStreamer MLIRIR MLIRSupport LLVMAnalysis LLVMProfileData 
    LLVMSymbolize LLVMDebugInfoGSYM LLVMDebugInfoPDB LLVMDebugInfoCodeView LLVMDebugInfoMSF 
    LLVMDebugInfoBTF LLVMDebugInfoDWARF LLVMObject LLVMIRReader LLVMAsmParser LLVMBitReader 
    LLVMTextAPI LLVMMCParser LLVMFrontendHLSL LLVMCore LLVMRemarks LLVMBitstreamReader LLVMMC 
    LLVMDebugInfoDWARFLowLevel LLVMBinaryFormat LLVMTargetParser LLVMSupport LLVMDemangle 
)
set(_archives)
foreach(_lib IN LISTS KG_LLVM_LIBS)
  set(_archive "${KG_LLVM_BUILD}/llvm/lib/lib${_lib}.a")
  if(NOT EXISTS "${_archive}")
    message(FATAL_ERROR "${_archive} is missing from the prebuilt tree")
  endif()
  list(APPEND _archives "${_archive}")
endforeach()
if(APPLE)
  target_link_libraries(kanagawa_lib PRIVATE ${_archives})
else()
  target_link_libraries(kanagawa_lib PRIVATE -Wl,--start-group ${_archives} -Wl,--end-group)
endif()
# kgrust: export only the C API (the `API` functions of parse_tree.h and
# internal_tests.h, which kg-backend-sys binds, and the self-test of
# local_data_propagation.h, which scripts/backend-bnb-selftest.py calls) instead of every LLVM, MLIR
# and CIRCT symbol in the archives. dlopen then binds and coalesces a few
# dozen symbols, not ~28,000: it drops from ~59M to ~14M instructions, about
# 40% of a trivial program's backend run (docs/backend-notes/ir-generation.md).
# Nothing reads the internal symbols from outside; the stack traces in
# internal-error messages symbolise from the debug info, not the exports.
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
  # Declared in parse_tree.h and never defined (kg-backend-sys knows it).
  list(REMOVE_ITEM _export_names _ParseStages)
  list(LENGTH _export_names _export_count)
  if(_export_count LESS 80)
    message(FATAL_ERROR "found only ${_export_count} API functions to export")
  endif()
  list(JOIN _export_names "\n" _export_text)
  file(WRITE "${_exports}" "${_export_text}\n")
  target_link_options(kanagawa_lib PRIVATE "LINKER:-exported_symbols_list,${_exports}")
  set_property(TARGET kanagawa_lib APPEND PROPERTY LINK_DEPENDS "${_exports}")
endif()

if(KG_BACKEND_LINK_FLAGS)
  separate_arguments(_link_flags NATIVE_COMMAND "${KG_BACKEND_LINK_FLAGS}")
  target_link_options(kanagawa_lib PRIVATE ${_link_flags})
endif()
