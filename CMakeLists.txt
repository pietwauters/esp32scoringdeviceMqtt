cmake_minimum_required(VERSION 3.16.0)

# Set up version header path
set(VERSION_HEADER_PATH "${CMAKE_CURRENT_BINARY_DIR}/version.h")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp32scoringdeviceMqtt)

# Make sure header is in include path
include_directories(${CMAKE_CURRENT_BINARY_DIR})

# Function to generate version header
function(update_version_header)
    execute_process(
        COMMAND git describe --tags --always --dirty
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE GIT_VERSION
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    
    if(NOT GIT_VERSION)
        set(GIT_VERSION "unknown")
    endif()
    
    file(WRITE ${VERSION_HEADER_PATH} "#pragma once\n#define APP_VERSION \"${GIT_VERSION}\"\n")
endfunction()

# Generate initial version header at configuration time
update_version_header()

# Refreshing version.h on every build is done by the PlatformIO pre-build
# script update_version.py (issue #26): PlatformIO only uses CMake to
# configure, so a custom target here never runs. (The old
# update_version_always target also pointed at a non-existent
# update_version.cmake.)
