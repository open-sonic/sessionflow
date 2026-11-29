cmake_minimum_required(VERSION 3.25)

# os_sync_wait_on_address, which plugin hosting needs, starts with this version.
set(CMAKE_OSX_DEPLOYMENT_TARGET "14.4" CACHE STRING "Minimum macOS version")

project(sessionflow VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(SESSIONFLOW_BUILD_TESTS "Build tests" ON)

include(cmake/Dependencies.cmake)
sessionflow_fetch_dependencies()

add_library(sessionflow_warnings INTERFACE)
if(MSVC)
    target_compile_options(sessionflow_warnings INTERFACE /W4 /permissive-)
else()
    target_compile_options(sessionflow_warnings INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wconversion)
endif()

add_subdirectory(src/core)
add_subdirectory(src/model)
add_subdirectory(src/engine)
add_subdirectory(src/media)
add_subdirectory(src/midi)
add_subdirectory(src/plugins)
add_subdirectory(src/devices)
add_subdirectory(src/library)
add_subdirectory(src/app)
add_subdirectory(tools)

if(SESSIONFLOW_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
