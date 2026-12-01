# Xbox Series compatibility layer, C++20 rewrite.
#
# Targets (all land in <build>/bin/<config>):
#   xbox_compat_layer.dll      the layer: loader, TLS, host imports
#   xbox-compat.exe            command-line tools (inspect, dry run, game run)
#   xbox_compat_launcher.exe   game-run host: no CRT, owns TLS index 0
#   xbox_compat_tls_carrier.dll   TLS carrier copied and patched per image
#   fixtures + xbox_compat_tests.exe
#
# Phase 1 ports the loader foundation from the Rust crate (../src). Imports
# the C++ layer does not host yet hit the same named traps the Rust layer
# uses, so a game run stops at the first unported module and names it.

cmake_minimum_required(VERSION 3.24)
project(xbox_compat LANGUAGES CXX C)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR NOT WIN32)
  message(FATAL_ERROR "The layer targets x86-64 Windows only.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

foreach(config IN ITEMS "" _DEBUG _RELEASE _RELWITHDEBINFO _MINSIZEREL)
  set(CMAKE_RUNTIME_OUTPUT_DIRECTORY${config} ${CMAKE_BINARY_DIR}/bin/$<CONFIG>)
  set(CMAKE_LIBRARY_OUTPUT_DIRECTORY${config} ${CMAKE_BINARY_DIR}/bin/$<CONFIG>)
  set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY${config} ${CMAKE_BINARY_DIR}/lib/$<CONFIG>)
endforeach()

set(XBOX_COMPAT_WARNINGS /W4 /WX /permissive- /Zc:__cplusplus /utf-8 /EHsc)
add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)

# ---- Layer core (static so tests link the same code as the DLL) -----------
add_library(xbox_compat_core STATIC
  src/core/pe.cpp
  src/core/traps.cpp
  src/core/crash.cpp
  src/core/tls.cpp
  src/core/loader.cpp
  src/core/process.cpp
  src/core/paths.cpp
  src/core/guard.cpp
  src/core/xrefs.cpp
  src/core/probes.cpp
  src/core/xmem.cpp
  src/core/d3d12x.cpp
  src/core/d3d12_dxgi.cpp
  src/core/d3d12_resource.cpp
  src/core/d3d12_queue.cpp
  src/core/present.cpp
  src/core/d3d12_list.cpp
  src/core/d3d12_views.cpp
  src/core/d3d12_pipeline.cpp
  src/core/d3d12_translate.cpp
  src/core/shader.cpp
  src/shader/rdna2.cpp
  src/shader/operands.cpp
  src/shader/ir.cpp
  src/shader/bindings.cpp
  src/shader/hlsl.cpp
  src/shader/dxc.cpp
  src/core/d3d12_xbox_libs.cpp
  src/core/com.cpp
  src/core/xgameruntime.cpp
  src/core/dstorage.cpp
  src/core/text.cpp
  src/core/config.cpp
  src/core/bink.cpp
  src/core/apu.cpp
  src/core/dsp.cpp
)
target_include_directories(xbox_compat_core PUBLIC src)
target_compile_options(xbox_compat_core PRIVATE ${XBOX_COMPAT_WARNINGS})
target_link_libraries(xbox_compat_core PUBLIC kernel32 psapi d3d12 dxgi d3dcompiler)

add_library(xbox_compat_layer SHARED src/layer/exports.cpp src/layer/xbox_compat_layer.def)
target_compile_options(xbox_compat_layer PRIVATE ${XBOX_COMPAT_WARNINGS})
target_link_libraries(xbox_compat_layer PRIVATE xbox_compat_core)

add_executable(xbox-compat src/cli/main.cpp)
target_compile_options(xbox-compat PRIVATE ${XBOX_COMPAT_WARNINGS})
target_link_libraries(xbox-compat PRIVATE xbox_compat_core)
add_dependencies(xbox-compat xbox_compat_layer xbox_compat_launcher xbox_compat_tls_carrier)
# Default toggles next to the binaries; an existing edited copy is kept.
add_custom_command(TARGET xbox-compat POST_BUILD
  COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/xbox_compat.ini -DDST=$<TARGET_FILE_DIR:xbox-compat>/xbox_compat.ini
          -P ${CMAKE_SOURCE_DIR}/cmake/copy_if_missing.cmake)

# ---- Runtime-free fixtures --------------------------------------------------
# No CRT: no security cookie, no stack probes, no RTC, no exceptions.
set(XBOX_COMPAT_BARE_COMPILE /GS- /Gs1048576 /O1 /Oi- /GR- /W4 /WX /Zl)
function(xbox_compat_bare target kind entry)
  set_target_properties(${target} PROPERTIES MSVC_RUNTIME_LIBRARY MultiThreaded)
  target_compile_options(${target} PRIVATE ${XBOX_COMPAT_BARE_COMPILE})
  target_link_options(${target} PRIVATE /NODEFAULTLIB /ENTRY:${entry} /INCREMENTAL:NO /DYNAMICBASE)
  if(kind STREQUAL "exe")
    target_link_options(${target} PRIVATE /SUBSYSTEM:CONSOLE)
  endif()
endfunction()

# Game-run host. GTA VI's main thread asks for 1 MiB; reserve room for more.
add_executable(xbox_compat_launcher fixtures/launcher.cpp fixtures/bare.c)
xbox_compat_bare(xbox_compat_launcher exe xbox_compat_launcher_main)
target_link_options(xbox_compat_launcher PRIVATE /STACK:0x1000000)
target_link_libraries(xbox_compat_launcher PRIVATE kernel32)

add_library(xbox_compat_tls_carrier SHARED fixtures/tls_carrier.cpp fixtures/bare.c)
xbox_compat_bare(xbox_compat_tls_carrier dll xbox_compat_carrier_main)
target_link_libraries(xbox_compat_tls_carrier PRIVATE kernel32)

# Import-library donors: these DLLs exist only so the probes get named
# imports. The loader never loads them.
add_library(xbox_compat_probe_host SHARED fixtures/probe_host.cpp)
add_library(xbox_compat_graphics_imports SHARED fixtures/graphics_imports.cpp)

add_executable(xbox_compat_entry_probe fixtures/entry_probe.cpp fixtures/bare.c)
xbox_compat_bare(xbox_compat_entry_probe exe xbox_compat_probe_entry)
target_link_libraries(xbox_compat_entry_probe PRIVATE xbox_compat_probe_host)

add_executable(xbox_compat_tls_probe fixtures/tls_probe.cpp fixtures/bare.c)
xbox_compat_bare(xbox_compat_tls_probe exe xbox_compat_tls_probe_entry)

# Static CRT, so every import but the graphics one is a System32 DLL.
add_executable(xbox_compat_relocation_probe fixtures/relocation_probe.cpp)
set_target_properties(xbox_compat_relocation_probe PROPERTIES MSVC_RUNTIME_LIBRARY MultiThreaded)
target_link_options(xbox_compat_relocation_probe PRIVATE /DYNAMICBASE)
target_link_libraries(xbox_compat_relocation_probe PRIVATE xbox_compat_graphics_imports)

add_dependencies(xbox_compat_core
  xbox_compat_tls_carrier xbox_compat_entry_probe xbox_compat_tls_probe xbox_compat_relocation_probe)

# ---- Tests ------------------------------------------------------------------
enable_testing()
add_executable(xbox_compat_tests
  tests/test_main.cpp
  tests/pe_tests.cpp
  tests/traps_tests.cpp
  tests/loader_tests.cpp
  tests/tls_tests.cpp
  tests/process_tests.cpp
  tests/xrefs_tests.cpp
  tests/xmem_tests.cpp
  tests/d3d12x_tests.cpp
  tests/runtime_tests.cpp
  tests/d3d12_draw_tests.cpp
  tests/rdna2_tests.cpp
  tests/shader_ir_tests.cpp
  tests/shader_gpu_tests.cpp
)
target_compile_options(xbox_compat_tests PRIVATE ${XBOX_COMPAT_WARNINGS})
target_link_libraries(xbox_compat_tests PRIVATE xbox_compat_core)
add_test(NAME xbox_compat_tests COMMAND xbox_compat_tests)
