cmake_minimum_required(VERSION 3.23)
project(metrics LANGUAGES C)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# --------------------
# Configuration options
# --------------------
option(ENABLE_EXTRA_WARNINGS "Enable extra warnings and treat warnings as errors" OFF)
option(BUILD_STATIC "Link statically" OFF)

set(CMAKE_C_STANDARD 23)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

# --------------------
# Target
# --------------------
add_executable(main main.c)
target_link_libraries(main PRIVATE m)

# --------------------
# Compiler checks
# --------------------
include(CheckCCompilerFlag)

if(ENABLE_EXTRA_WARNINGS)
  target_compile_options(main PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

if(BUILD_STATIC)
  target_link_options(main PRIVATE -static)
endif()

if(CMAKE_BUILD_TYPE MATCHES "Release")
  include(CheckIPOSupported)
  check_ipo_supported(RESULT ipo_supported)

  if(ipo_supported)
    set_property(TARGET main PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
  endif()
  target_link_options(main PRIVATE -s)
endif()

# --------------------
# Thread count detection (only for release-native preset)
# --------------------
set(TOTAL_THREADS 8)

if(CMAKE_BUILD_TYPE STREQUAL "Release")
  string(FIND "${CMAKE_C_FLAGS_RELEASE}" "-DBUILD_NATIVE" _build_native_pos)
  if(_build_native_pos GREATER -1)
    execute_process(
        COMMAND getconf _NPROCESSORS_CONF
        OUTPUT_VARIABLE _queried_threads
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )

    if(_queried_threads MATCHES "^[1-9][0-9]*$")
      set(TOTAL_THREADS ${_queried_threads})
      message(STATUS "Total configured logical threads: ${TOTAL_THREADS}")
    else()
      message(WARNING "getconf _NPROCESSORS_CONF failed or invalid → using fallback ${TOTAL_THREADS}")
    endif()
  endif()
endif()

add_compile_definitions(TOTAL_NPROC=${TOTAL_THREADS})

message(STATUS "Project: ${PROJECT_NAME}")
message(STATUS "C standard: ${CMAKE_C_STANDARD} (extensions: ${CMAKE_C_EXTENSIONS})")
message(STATUS "ENABLE_EXTRA_WARNINGS=${ENABLE_EXTRA_WARNINGS}")
message(STATUS "BUILD_STATIC=${BUILD_STATIC}")
message(STATUS "CMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}")