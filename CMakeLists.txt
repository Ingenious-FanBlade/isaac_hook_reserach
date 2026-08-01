cmake_minimum_required(VERSION 3.20)

project(isaac_sync_probe LANGUAGES CXX)

if(NOT WIN32 OR NOT MSVC)
    message(FATAL_ERROR "isaac-sync-probe requires the 32-bit MSVC toolchain")
endif()

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
    message(FATAL_ERROR "Configure with -A Win32; the target process is x86")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(isaac-sync-probe SHARED
    src/probe/probe_dll.cpp
    src/shared/active_protocol.hpp
    src/shared/probe_shared.hpp
)
target_include_directories(isaac-sync-probe PRIVATE src/shared)
target_compile_definitions(isaac-sync-probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(isaac-sync-probe PRIVATE /W4 /permissive- /EHsc)
set_target_properties(isaac-sync-probe PROPERTIES PREFIX "" OUTPUT_NAME "isaac-sync-probe")

add_executable(isaac-sync-probe-injector
    src/injector/injector.cpp
    src/shared/active_protocol.hpp
    src/shared/probe_shared.hpp
)
target_include_directories(isaac-sync-probe-injector PRIVATE src/shared)
target_compile_definitions(isaac-sync-probe-injector PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(isaac-sync-probe-injector PRIVATE /W4 /permissive- /EHsc)

enable_testing()
add_test(NAME injector-self-test COMMAND isaac-sync-probe-injector --self-test)
