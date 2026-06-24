cmake_minimum_required(VERSION 3.20)

project(tinyvmm
    VERSION 0.1.0
    DESCRIPTION "A lightweight, cross-platform hypervisor (KVM / WHPX)"
    LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if (NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

add_executable(tinyvmm)
find_package(Threads REQUIRED)

# Includes are written relative to the repository root, e.g. "core/Machine.h".
target_include_directories(tinyvmm PRIVATE ${PROJECT_SOURCE_DIR})
target_compile_features(tinyvmm PRIVATE cxx_std_20)
target_link_libraries(tinyvmm PRIVATE Threads::Threads)

if (MSVC)
    target_compile_options(tinyvmm PRIVATE /W4 /permissive-)
else()
    target_compile_options(tinyvmm PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_subdirectory(core)
add_subdirectory(devices)
add_subdirectory(platform)
