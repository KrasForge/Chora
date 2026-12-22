cmake_minimum_required(VERSION 3.16)
project(Chora VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()

# Bit-identical results need every multiply and add rounded on its own (CHORA-INV-02).
foreach(_flags "${CMAKE_CXX_FLAGS}" "${CMAKE_CXX_FLAGS_RELEASE}" "${CMAKE_CXX_FLAGS_DEBUG}"
        "${CMAKE_CXX_FLAGS_RELWITHDEBINFO}" "${CMAKE_CXX_FLAGS_MINSIZEREL}")
    if(_flags MATCHES "(-ffast-math|-Ofast|-funsafe-math-optimizations|-ffp-contract=(fast|on)|[/-]fp:fast)")
        message(FATAL_ERROR "Chora must not be built with fast-math or FP contraction: ${CMAKE_MATCH_1}")
    endif()
endforeach()

# Headers from the game engine Charta, see third_party/charta/README.md. They compute too, so the flags
# go to everything that includes them.
add_library(chora_charta INTERFACE)
target_include_directories(chora_charta SYSTEM INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/charta)
if(MSVC)
    target_compile_options(chora_charta INTERFACE /utf-8 /fp:precise)
else()
    target_compile_options(chora_charta INTERFACE -ffp-contract=off -fno-fast-math)
endif()
if(WIN32)
    target_compile_definitions(chora_charta INTERFACE _USE_MATH_DEFINES NOMINMAX)
endif()

option(CHORA_BUILD_TESTS "Build the engine's tests" ON)
if(CHORA_BUILD_TESTS)
    enable_testing()
endif()
add_subdirectory(engine)
