# Optional pieces, off by default because they need more than a C++17 compiler.
option(CHORA_BUILD_PYTHON "Build the chora._engine Python module (needs nanobind)" OFF)
option(CHORA_BUILD_FUZZERS "Build the libFuzzer targets (needs Clang)" OFF)

find_package(Threads REQUIRED)

add_library(chora_engine STATIC
    api/Api.cpp
    scene/Scene.cpp
    importers/Gltf.cpp
    importers/Plan.cpp
    importers/StepWkb.cpp
    navmesh/Cdt.cpp
    navmesh/NavMesh.cpp
    sim/Bvh.cpp
    sim/Colliders.cpp
    sim/Visibility.cpp
    sim/Evacuation.cpp
    render_egl/Draw.cpp
    render_egl/EglRenderer.cpp
    render_egl/Png.cpp
)
target_include_directories(chora_engine PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(chora_engine PRIVATE CHORA_VERSION="${PROJECT_VERSION}")
target_link_libraries(chora_engine PUBLIC chora_charta Threads::Threads ${CMAKE_DL_LIBS})
set_target_properties(chora_engine PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(MSVC)
    target_compile_options(chora_engine PRIVATE /W3)
else()
    target_compile_options(chora_engine PRIVATE -Wall -Wextra)
endif()

if(CHORA_BUILD_PYTHON)
    find_package(Python 3.12 REQUIRED COMPONENTS Interpreter Development.Module)
    execute_process(COMMAND "${Python_EXECUTABLE}" -m nanobind --cmake_dir
        OUTPUT_STRIP_TRAILING_WHITESPACE OUTPUT_VARIABLE nanobind_ROOT COMMAND_ERROR_IS_FATAL ANY)
    find_package(nanobind CONFIG REQUIRED)
    nanobind_add_module(_engine NB_STATIC python/module.cpp)
    target_link_libraries(_engine PRIVATE chora_engine)
    install(TARGETS _engine LIBRARY DESTINATION chora COMPONENT python)
    install(DIRECTORY ${PROJECT_SOURCE_DIR}/schemas/ DESTINATION chora/schemas COMPONENT python FILES_MATCHING PATTERN "*.json")
endif()

if(CHORA_BUILD_TESTS)
    add_custom_target(chora_tests)
    file(GLOB CHORA_TEST_SOURCES CONFIGURE_DEPENDS
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_*.cpp
        ${PROJECT_SOURCE_DIR}/tests/determinism/test_*.cpp
        ${PROJECT_SOURCE_DIR}/tests/sabotage/test_*.cpp)
    foreach(_src ${CHORA_TEST_SOURCES})
        get_filename_component(_name "${_src}" NAME_WE)
        string(REPLACE "test_" "chora_" _name "${_name}")
        add_executable(${_name} "${_src}")
        target_link_libraries(${_name} PRIVATE chora_engine)
        target_include_directories(${_name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
        add_test(NAME ${_name} COMMAND ${_name})
        set_tests_properties(${_name} PROPERTIES LABELS chora)
        add_dependencies(chora_tests ${_name})
    endforeach()
    target_compile_definitions(chora_golden_render PRIVATE CHORA_GOLDEN_DIR="${PROJECT_SOURCE_DIR}/tests/golden")
    set_tests_properties(chora_golden_render PROPERTIES SKIP_RETURN_CODE 77 LABELS "chora;headless")

    # Replays the fuzzing corpus; the same program is the guest for fuzzing inside Laplace.
    add_executable(chora_fuzz_guest fuzz/guest.cpp)
    target_link_libraries(chora_fuzz_guest PRIVATE chora_engine)
    add_dependencies(chora_tests chora_fuzz_guest)
    foreach(_t geojson gltf scene sketch step svg wkb)
        add_test(NAME chora_corpus_${_t} COMMAND chora_fuzz_guest ${_t} ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/${_t})
        set_tests_properties(chora_corpus_${_t} PROPERTIES LABELS chora)
    endforeach()
endif()

# Coverage-guided fuzzing of everything that reads untrusted files.
if(CHORA_BUILD_FUZZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "CHORA_BUILD_FUZZERS needs Clang")
    endif()
    set(_fuzz_flags -fsanitize=address,undefined -fno-sanitize-recover=all -g)
    target_compile_options(chora_engine PRIVATE ${_fuzz_flags} -fsanitize=fuzzer-no-link)
    foreach(_t geojson gltf scene sketch step svg wkb)
        add_executable(fuzz_${_t} fuzz/libfuzzer.cpp)
        target_link_libraries(fuzz_${_t} PRIVATE chora_engine)
        target_compile_definitions(fuzz_${_t} PRIVATE CHORA_FUZZ_TARGET=${_t})
        target_compile_options(fuzz_${_t} PRIVATE ${_fuzz_flags} -fsanitize=fuzzer)
        target_link_options(fuzz_${_t} PRIVATE -fsanitize=address,undefined,fuzzer)
    endforeach()
endif()
