# Header-only so far.
add_library(chora_engine INTERFACE)
target_include_directories(chora_engine INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chora_engine INTERFACE chora_charta)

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
endif()
