cmake_minimum_required(VERSION 3.22)
project(Chora VERSION 2.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()

# Bit-identical results need every multiply and add rounded on its own (CHORA-INV-01).
foreach(_flags "${CMAKE_CXX_FLAGS}" "${CMAKE_CXX_FLAGS_RELEASE}" "${CMAKE_CXX_FLAGS_DEBUG}"
        "${CMAKE_CXX_FLAGS_RELWITHDEBINFO}" "${CMAKE_CXX_FLAGS_MINSIZEREL}")
    if(_flags MATCHES "(-ffast-math|-Ofast|-funsafe-math-optimizations|-fassociative-math|-ffp-contract=(fast|on)|[/-]fp:fast)")
        message(FATAL_ERROR "Chora must not be built with fast-math or FP contraction: ${CMAKE_MATCH_1}")
    endif()
endforeach()

option(CHORA_BUILD_TESTS "Build the tests" ON)
option(CHORA_BUILD_PYTHON "Build the Python module chora._engine (needs nanobind)" OFF)
option(CHORA_BUILD_FUZZERS "Build the libFuzzer targets (needs Clang)" OFF)
option(CHORA_BUILD_GL "Build the EGL renderer" ON)

add_library(chora_flags INTERFACE)
target_include_directories(chora_flags INTERFACE ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src)
target_include_directories(chora_flags SYSTEM INTERFACE ${CMAKE_SOURCE_DIR}/third_party/charta)
if(MSVC)
    target_compile_options(chora_flags INTERFACE /utf-8 /fp:precise /W3)
    target_compile_definitions(chora_flags INTERFACE NOMINMAX)
else()
    target_compile_options(chora_flags INTERFACE -ffp-contract=off -fno-fast-math -fno-associative-math -Wall -Wextra)
endif()

if(EMSCRIPTEN)
    target_compile_options(chora_flags INTERFACE -fwasm-exceptions)
    target_link_options(chora_flags INTERFACE -fwasm-exceptions)
endif()

# ADR-0017 CHORA-230: Pure zero-I/O C++17 math/VM/stepper/sampler/CSR core (libchora_core.a).
# Strictly compiled with -ffp-contract=off -fno-fast-math -fno-associative-math and zero forbidden headers.
set(CHORA_PURE_CORE_SOURCES
    src/core/version.cpp
    src/core/provenance.cpp
    src/core/vm/fixed.cpp
    src/core/vm/vm.cpp
    src/core/steppers/des_calendar.cpp
    src/core/steppers/discrete.cpp
    src/core/steppers/ode_hybrid.cpp
    src/core/sweep/philox.cpp
    src/core/sweep/samplers.cpp
    src/core/sweep/reduce.cpp
    src/core/csr/choravp1.cpp
    src/core/csr/csr_kernel.cpp
)
add_library(chora_core_pure_objects OBJECT ${CHORA_PURE_CORE_SOURCES})
target_link_libraries(chora_core_pure_objects PUBLIC chora_flags)
target_compile_definitions(chora_core_pure_objects PRIVATE CHORA_VERSION="${PROJECT_VERSION}")
set_target_properties(chora_core_pure_objects PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(chora_core_pure STATIC $<TARGET_OBJECTS:chora_core_pure_objects>)
set_target_properties(chora_core_pure PROPERTIES OUTPUT_NAME chora_core)
target_link_libraries(chora_core_pure PUBLIC chora_flags)

# The simulator. It links no windowing or GPU library (CHORA-INV-02), which a test checks.
find_package(Threads REQUIRED)
set(CHORA_ENGINE_SOURCES
    src/dynamics/expr.cpp
    src/dynamics/model.cpp
    src/dynamics/simulator.cpp
    src/dynamics/sweep.cpp
    src/field/heat.cpp
    src/field/voxel.cpp
    src/field/wave.cpp
    src/graph/csr.cpp
    src/graph/edit.cpp
    src/graph/flow.cpp
    src/graph/layout.cpp
    src/graph/structure.cpp
    src/io/arrow.cpp
    src/io/viewport.cpp
    src/sketch/sketch.cpp
)
set(CHORA_CORE_SOURCES ${CHORA_PURE_CORE_SOURCES} ${CHORA_ENGINE_SOURCES})
list(TRANSFORM CHORA_CORE_SOURCES PREPEND "${CMAKE_SOURCE_DIR}/" OUTPUT_VARIABLE CHORA_CORE_SOURCES_ABS)
add_library(chora_core_objects OBJECT ${CHORA_ENGINE_SOURCES})
target_link_libraries(chora_core_objects PUBLIC chora_flags Threads::Threads)
target_compile_definitions(chora_core_objects PRIVATE CHORA_VERSION="${PROJECT_VERSION}")
set_target_properties(chora_core_objects PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(chora_core_static STATIC $<TARGET_OBJECTS:chora_core_pure_objects> $<TARGET_OBJECTS:chora_core_objects>)
target_link_libraries(chora_core_static PUBLIC chora_flags Threads::Threads)
if(NOT WIN32 AND NOT EMSCRIPTEN)
    add_library(chora_core SHARED $<TARGET_OBJECTS:chora_core_pure_objects> $<TARGET_OBJECTS:chora_core_objects>)
    target_link_libraries(chora_core PUBLIC chora_flags Threads::Threads)
endif()

# ADR-0017 outer shell (CLI JSON/I/O adapter) isolated outside src/core/.
add_library(chora_shell STATIC src/shell/kernel_cli.cpp)
target_link_libraries(chora_shell PUBLIC chora_core_static)
set_target_properties(chora_shell PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_executable(chora-cli src/cli/main.cpp)
target_link_libraries(chora-cli PRIVATE chora_shell chora_core_static)

if(CHORA_BUILD_GL AND NOT EMSCRIPTEN)
    add_library(chora_gl STATIC src/render_gl/draw.cpp src/render_gl/egl.cpp src/render_gl/png.cpp)
    target_link_libraries(chora_gl PUBLIC chora_core_static ${CMAKE_DL_LIBS})
    set_target_properties(chora_gl PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()

# The module for browsers: plain WebAssembly, loaded by web/kernel.js without generated JavaScript.
if(EMSCRIPTEN)
    add_executable(chora_web src/wasm/module.cpp)
    target_link_libraries(chora_web PRIVATE chora_core_static)
    set_target_properties(chora_web PROPERTIES OUTPUT_NAME chora SUFFIX .wasm)
    target_link_options(chora_web PRIVATE --no-entry -sSTANDALONE_WASM -sALLOW_MEMORY_GROWTH=1 -sMAXIMUM_MEMORY=2GB -sSTACK_SIZE=1MB -O2)
endif()

if(CHORA_BUILD_PYTHON)
    find_package(Python 3.12 REQUIRED COMPONENTS Interpreter Development.Module)
    execute_process(COMMAND "${Python_EXECUTABLE}" -m nanobind --cmake_dir
        OUTPUT_STRIP_TRAILING_WHITESPACE OUTPUT_VARIABLE nanobind_ROOT COMMAND_ERROR_IS_FATAL ANY)
    find_package(nanobind CONFIG REQUIRED)
    nanobind_add_module(_engine NB_STATIC src/python/module.cpp src/python/graphs.cpp src/python/fields.cpp src/python/tables.cpp src/python/dynamics.cpp src/python/pictures.cpp)
    target_link_libraries(_engine PRIVATE chora_gl)
    install(TARGETS _engine LIBRARY DESTINATION chora COMPONENT python)
    install(DIRECTORY schemas/ DESTINATION chora/schemas COMPONENT python FILES_MATCHING PATTERN "*.json")
endif()

if(CHORA_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
