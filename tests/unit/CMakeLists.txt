# unit_tests: every tests/unit/*.cpp, linked against ovl and GoogleTest.
#
# The owner of a translated module adds tests/unit/<module>_test.cpp and its
# TEST() cases are picked up here without editing this file: the glob below is
# CONFIGURE_DEPENDS, so CMake re-runs and re-globs when a file is added.
# Do not define main() in a _test.cpp file; GTest::gtest_main provides it.

file(GLOB OVL_UNIT_TESTS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp")
list(FILTER OVL_UNIT_TESTS EXCLUDE REGEX "/all_headers\\.cpp$")
list(SORT OVL_UNIT_TESTS)

if(NOT TARGET GTest::gtest_main)
    message(STATUS "unit_tests: GoogleTest target absent, skipped")
    return()
endif()

if(NOT OVL_UNIT_TESTS)
    message(STATUS "unit_tests: no tests/unit/*.cpp yet, skipped")
    return()
endif()

add_executable(unit_tests ${OVL_UNIT_TESTS})
target_include_directories(unit_tests PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(unit_tests PRIVATE ovl GTest::gtest GTest::gtest_main)
set_target_properties(unit_tests PROPERTIES
                      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

include(GoogleTest)
# The test list is discovered from the built binary, so a TEST() that fails to
# register is a build-level error and not a silent zero-test pass.
gtest_discover_tests(unit_tests
                     DISCOVERY_TIMEOUT 60
                     TEST_LIST "${CMAKE_BINARY_DIR}/unit_tests.list")
