# Unit tests: one executable per tests/unit/*.cpp, all linked against ovl and
# GoogleTest, all registered with ctest.
#
# One binary per test file, and not one binary for all of them, because the
# overlay translators land their .cpp in sequence: a single tests/unit/overlay_*.cpp
# that calls an OverlayInner method whose owner has not landed yet makes the
# whole test binary refuse to link, which would take every other agent's tests
# down with it. With a binary per file, only that file's tests are missing and
# everything else keeps running. `ctest --preset default` is unchanged.
#
# The owner of a translated module adds tests/unit/<module>_test.cpp and its
# TEST() cases are picked up here without editing this file: the glob below is
# CONFIGURE_DEPENDS, so CMake re-runs and re-globs when a file is added.
# Do not define main() in a _test.cpp file; GTest::gtest_main provides it.
#
# `cmake --build build --target unit_tests` still builds all of them: unit_tests
# is a custom target that depends on every per-file executable.

file(GLOB OVL_UNIT_TESTS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp")
list(FILTER OVL_UNIT_TESTS EXCLUDE REGEX "/all_headers\\.cpp$")
list(SORT OVL_UNIT_TESTS)

add_custom_target(unit_tests)

if(NOT TARGET GTest::gtest_main)
    message(STATUS "unit_tests: GoogleTest target absent, skipped")
    return()
endif()

if(NOT OVL_UNIT_TESTS)
    message(STATUS "unit_tests: no tests/unit/*.cpp yet, skipped")
    return()
endif()

include(GoogleTest)

foreach(test_source IN LISTS OVL_UNIT_TESTS)
    get_filename_component(test_stem "${test_source}" NAME_WE)
    set(test_target "unit_${test_stem}")

    add_executable(${test_target} "${test_source}")
    target_include_directories(${test_target} PRIVATE "${CMAKE_SOURCE_DIR}")
    # fuseproto: the fuser-protocol stack, so a tests/unit/fuse_*_test.cpp can
    # call it. A static library pulls only the objects a test references, so a
    # test that never touches the stack is unaffected by what is in it.
    # jemalloc: the tests must allocate the way the shipped daemon does, so the
    # same allocator is linked here (empty under the asan preset -- ASan is the
    # allocator there; see the top-level CMakeLists.txt).
    target_link_libraries(${test_target} PRIVATE "$<LINK_GROUP:RESCAN,ovl,fuseproto>"
                          GTest::gtest GTest::gtest_main ${OVL_JEMALLOC_TARGET})
    if(test_stem STREQUAL "fuse_session_test")
        # session's worker spawn failure (pthread_create EAGAIN) is deterministic
        # through a wrapper around the symbols it calls; see the test file.
        target_link_options(${test_target} PRIVATE "-Wl,--wrap=pthread_create")
    endif()
    set_target_properties(${test_target} PROPERTIES
                          RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
    add_dependencies(unit_tests ${test_target})

    # The test list is discovered from the built binary, so a TEST() that fails
    # to register is a build-level error and not a silent zero-test pass.
    #
    # Not under a cross build: discovery RUNS the binary, and a cross-built test
    # binary cannot run on the host (measured with the Android NDK: binfmt starts
    # qemu-aarch64, which then cannot find /system/bin/linker64, and the build
    # fails 32 times over binaries that had linked correctly). The test targets
    # are still built there, so every TU is compiled and linked; only the CTest
    # entries are missing.
    if(NOT CMAKE_CROSSCOMPILING)
        gtest_discover_tests(${test_target}
                             DISCOVERY_TIMEOUT 60
                             TEST_LIST "${CMAKE_BINARY_DIR}/${test_target}.list")
    endif()
endforeach()
