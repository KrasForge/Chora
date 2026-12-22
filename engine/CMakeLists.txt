# Optional pieces, off by default because they need more than a C++17 compiler.
option(CHORA_BUILD_PYTHON "Build the chora._engine Python module (needs nanobind)" OFF)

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
    install(DIRECTORY ${PROJECT_SOURCE_DIR}/schemas/ DESTINATION chora/schemas COMPONENT python FILES_MATCHING PATTERN "chora.*.json")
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
    set_tests_properties(chora_golden_render PROPERTIES SKIP_RETURN_CODE 77)
endif()
