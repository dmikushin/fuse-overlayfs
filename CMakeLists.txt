# Build for the C++ port of fuse-overlayfs.
#
# Layout produced by this file:
#   ovl                 static library with every src/**/*.cpp except src/main.cpp and
#                       the fuser-protocol stack under src/fuse/
#   fuseproto           static library with the fuser-protocol stack: every
#                       src/fuse/**/*.cpp except the libfuse3 adapter files
#                       (src/fuse/fuse.cpp, src/fuse/fuse_session.cpp), which P3 deletes
#   fuse-overlayfs      the daemon: src/main.cpp + ovl + fuseproto
#   unit_tests          GoogleTest binary from tests/unit/*.cpp (see tests/unit/CMakeLists.txt)
#   all_headers         gate P1: one TU that includes every src/**/*.hpp (not in `all`)
#
# Two libraries and not one, because the fuse stack is replacing libfuse3 in
# place: while the libfuse3 adapter still exists, both it and the new stack
# define ovl::fuse::Session and friends, so they cannot be linked together, and
# a member of the new stack that does not compile yet must not break the daemon.
# fuseproto therefore never links PkgConfig::FUSE3 — that is the mechanical
# guarantee that no file of the new stack reaches for a <fuse3/...> header.
#
# Sources are globbed with CONFIGURE_DEPENDS, so a contributor adds a file by
# creating it and re-running the build; this file never needs to be edited for
# that. The file also configures with zero C++ sources present, which is the
# state of the tree before the translations land.

cmake_minimum_required(VERSION 3.25)

project(fuse-overlayfs
        VERSION 2.0.0
        DESCRIPTION "Overlay Filesystem in Userspace"
        LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23 CACHE STRING "C++ standard")
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

option(OVL_WERROR "Treat compiler warnings as errors (final gate)" OFF)
option(OVL_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer (preset asan)" OFF)

# ccache, when present, is the compiler launcher for every C++ TU.
find_program(OVL_CCACHE ccache)
if(OVL_CCACHE)
    set(CMAKE_CXX_COMPILER_LAUNCHER "${OVL_CCACHE}")
    message(STATUS "fuse-overlayfs: ccache at ${OVL_CCACHE}")
endif()

# Zero warnings with -Wall -Wextra is a project rule (AGENTS.md). -Werror is
# off by default so that an in-progress translation still links while its
# warnings are being fixed; the final gate configures with -DOVL_WERROR=ON.
add_compile_options(-Wall -Wextra)
if(OVL_WERROR)
    add_compile_options(-Werror)
endif()

# Runtime sanitizers, for the gate that runs the unit tests and the shell tests
# against an instrumented daemon (preset `asan`). AddressSanitizer catches the
# use-after-free and leak classes this port is most exposed to (raw fds, spans
# over freed buffers); UBSan catches the signed/unsigned and shift slips that a
# line-by-line translation from Rust invites.
if(OVL_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
    message(STATUS "fuse-overlayfs: sanitizers on (address,undefined)")
endif()

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(FUSE3 REQUIRED IMPORTED_TARGET fuse3)
message(STATUS "fuse-overlayfs: libfuse3 ${FUSE3_VERSION}")

# ---------------------------------------------------------------------------
# ovl: the ported library
# ---------------------------------------------------------------------------

file(GLOB_RECURSE OVL_ALL_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER OVL_ALL_SOURCES EXCLUDE REGEX "/src/main\\.cpp$")
list(SORT OVL_ALL_SOURCES)

# The two libfuse3 adapter TUs. They are the ones P3 removes, together with the
# pkg-config fuse3 lookup above; after that the whole of src/fuse/ is fuseproto.
set(OVL_ADAPTER_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/src/fuse/fuse.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/fuse/fuse_session.cpp")

set(OVL_FUSER_SOURCES ${OVL_ALL_SOURCES})
list(FILTER OVL_FUSER_SOURCES INCLUDE REGEX "/src/fuse/")
list(REMOVE_ITEM OVL_FUSER_SOURCES ${OVL_ADAPTER_SOURCES})

set(OVL_SOURCES ${OVL_ALL_SOURCES})
list(FILTER OVL_SOURCES EXCLUDE REGEX "/src/fuse/")
# ... and back in go the two adapter TUs, which are still what the daemon's
# src/main.cpp talks to. The EXISTS test makes this block a no-op once P3 has
# deleted the files, so nothing has to be remembered then.
foreach(_adapter IN LISTS OVL_ADAPTER_SOURCES)
    if(EXISTS "${_adapter}")
        list(APPEND OVL_SOURCES "${_adapter}")
    endif()
endforeach()

set(OVL_LIB_SOURCES ${OVL_SOURCES})
if(NOT OVL_LIB_SOURCES)
    # A static library needs at least one TU, and before the translations land
    # there is none. cmake/empty.cpp is a placeholder with no symbols; it drops
    # out of the build as soon as the first real source appears.
    set(OVL_LIB_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/cmake/empty.cpp")
    message(STATUS "fuse-overlayfs: no src/**/*.cpp yet, ovl built from cmake/empty.cpp")
endif()

add_library(ovl STATIC ${OVL_LIB_SOURCES})
target_include_directories(ovl PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(ovl PUBLIC PkgConfig::FUSE3 Threads::Threads)

# fuseproto: the fuser-protocol stack. Grows one file at a time from P1; no
# PkgConfig::FUSE3 on purpose (see the header comment). Empty until the first
# ported source lands, and an INTERFACE library then, so that everything that
# links it needs no conditionals.
if(OVL_FUSER_SOURCES)
    add_library(fuseproto STATIC ${OVL_FUSER_SOURCES})
    target_include_directories(fuseproto PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(fuseproto PUBLIC Threads::Threads)
    message(STATUS "fuse-overlayfs: fuseproto from ${OVL_FUSER_SOURCES}")
else()
    add_library(fuseproto INTERFACE)
    target_include_directories(fuseproto INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    message(STATUS "fuse-overlayfs: no src/fuse sources yet, fuseproto is empty")
endif()

# ---------------------------------------------------------------------------
# fuse-overlayfs: the daemon
# ---------------------------------------------------------------------------

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
    add_executable(fuse-overlayfs "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
    # ovl only: the daemon still mounts through the libfuse3 adapter, and a
    # fuseproto TU that does not compile yet must not be able to stop the
    # daemon from linking, because parity and the end-to-end gate run it. P3
    # adds fuseproto here in the same commit that deletes the adapter files —
    # measured: with a deliberately broken src/fuse TU, `--target fuse-overlayfs`
    # stays green and only the unit-test binaries lose their link.
    target_link_libraries(fuse-overlayfs PRIVATE ovl)
    set_target_properties(fuse-overlayfs PROPERTIES
                          RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
    install(TARGETS fuse-overlayfs RUNTIME DESTINATION bin)
else()
    message(STATUS "fuse-overlayfs: src/main.cpp absent, executable target skipped")
endif()

# ---------------------------------------------------------------------------
# all_headers: gate P1
# ---------------------------------------------------------------------------

# Two TUs, because until P3 the tree has two halves that cannot share one
# translation unit: the libfuse3 adapter's src/fuse/fuse.hpp declares
# ovl::fuse::Request, ReplyEntry and the rest, and the fuser-protocol stack
# declares its own ovl::fuse::Request in src/fuse/request_param.hpp. Both are
# correct; they are the same names on purpose (PLAN2 section 3), and they
# cannot be seen together until the adapter is deleted. So:
#
#   all_headers           every header except src/fuse/**, with PkgConfig::FUSE3
#   all_headers_fuseproto src/fuse/** except the adapter trio, without fuse3
#
# Both are built by the custom target `all_headers`, on request only, because
# during P1 the headers appear one by one and an `all` build would fail on the
# first one still missing. After P3 the split is still right: the new fuse.hpp
# belongs to the stack TU, and nothing else in src/ declares ovl::fuse names.
#
# The stack TU is created only when the adapter is gone (fuse.cpp absent),
# because today every src/fuse/mnt header includes the adapter's fuse.hpp for
# Ser/Config/MountOption, so the union of src/fuse headers is not compilable
# yet: measured, all_headers_fuseproto fails with "redefinition of class
# ovl::fuse::Request" (adapter's fuse.hpp:572 against request_param.hpp:41).
# Until P3 each stack header is covered by check_headers_standalone.sh instead.
file(GLOB_RECURSE OVL_HEADERS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.hpp")
list(SORT OVL_HEADERS)

set(OVL_HEADERS_MAIN ${OVL_HEADERS})
list(FILTER OVL_HEADERS_MAIN EXCLUDE REGEX "/src/fuse/")

set(OVL_HEADERS_STACK ${OVL_HEADERS})
list(FILTER OVL_HEADERS_STACK INCLUDE REGEX "/src/fuse/")
list(REMOVE_ITEM OVL_HEADERS_STACK
     "${CMAKE_CURRENT_SOURCE_DIR}/src/fuse/fuse.hpp"
     "${CMAKE_CURRENT_SOURCE_DIR}/src/fuse/fuse.cpp"
     "${CMAKE_CURRENT_SOURCE_DIR}/src/fuse/fuse_session.cpp")

function(ovl_all_headers_tu name headers)
    set(tu "${CMAKE_BINARY_DIR}/${name}.cpp")
    set(text "// Generated by CMakeLists.txt: one TU that includes every ${name} header.\n")
    foreach(_hdr IN LISTS headers)
        file(RELATIVE_PATH _rel "${CMAKE_CURRENT_SOURCE_DIR}/src" "${_hdr}")
        string(APPEND text "#include \"${_rel}\"\n")
    endforeach()
    file(WRITE "${tu}" "${text}")
    add_library(${name} OBJECT "${tu}")
    target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    set_target_properties(${name} PROPERTIES EXCLUDE_FROM_ALL TRUE)
endfunction()

# One TU per half; `all_headers` is the name both the gate and the docs use.
ovl_all_headers_tu(all_headers "${OVL_HEADERS_MAIN}")
target_link_libraries(all_headers PRIVATE PkgConfig::FUSE3)

if(OVL_HEADERS_STACK AND NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/fuse/fuse.cpp")
    ovl_all_headers_tu(all_headers_fuseproto "${OVL_HEADERS_STACK}")
    add_custom_target(fuseproto_headers DEPENDS all_headers_fuseproto)
    add_dependencies(all_headers fuseproto_headers)
endif()

# The TUs above are regenerated when this file or the header glob changes; the
# CONFIGURE_DEPENDS glob in the parent directory covers new headers.

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------

enable_testing()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/googletest/CMakeLists.txt")
    add_subdirectory(third_party/googletest EXCLUDE_FROM_ALL)
else()
    message(STATUS "fuse-overlayfs: google test submodule absent, unit_tests target skipped")
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/CMakeLists.txt")
    add_subdirectory(tests/unit)
else()
    message(STATUS "fuse-overlayfs: tests/unit absent, unit_tests target skipped")
endif()
