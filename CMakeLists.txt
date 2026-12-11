# Build for the C++ port of fuse-overlayfs.
#
# Layout produced by this file:
#   ovl                 static library with every src/**/*.cpp except src/main.cpp and
#                       the fuser-protocol stack under src/fuse/
#   fuseproto           static library with the fuse stack: every src/fuse/**/*.cpp
#   fuse-overlayfs      the daemon: src/main.cpp + ovl + fuseproto
#   unit_tests          GoogleTest binary from tests/unit/*.cpp (see tests/unit/CMakeLists.txt)
#   all_headers         gate P1: TUs that include every src/**/*.hpp (not in `all`)
#
# Two libraries and not one: src/fuse is the fuser 0.17 protocol implementation
# that replaced libfuse3, and keeping it separate states the dependency direction
# (ovl is the overlay, fuseproto is the wire) and lets a test link just what it
# needs. fuseproto links no fuse3 and no pkg-config at all: the port speaks the
# protocol itself, and the absence of that library is the mechanical guarantee
# that nothing under src/fuse reaches for a <fuse3/...> header.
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

# ---------------------------------------------------------------------------
# jemalloc: the allocator the daemon and the tests run on
# ---------------------------------------------------------------------------
# third_party/jemalloc is the owner's fork, which carries a CMake build of
# upstream's configure.ac/Makefile.in. On Linux JEMALLOC_PREFIX is empty, so the
# archive defines malloc, free, calloc, realloc, posix_memalign and the other
# public names, and JEMALLOC_CXX (on by default) adds operator new/delete in
# src/jemalloc_cpp.cpp; linking it in front of libc makes the executable's
# references resolve into jemalloc instead of glibc. That is what lets the
# per-worker 16 MiB receive buffer (src/fuse/read_buf.hpp) be an ordinary C++
# allocation: 16 MiB from a fresh glibc thread costs an arena heap and an
# mprotect of 16.6 MiB (400-500 us, measured), while jemalloc serves it from
# its huge page allocator without touching the bytes.
#
# AddressSanitizer is the one exception, and it is not an option: ASan replaces
# malloc/free itself (its interceptor is linked ahead of every definition and it
# needs the shadow mapping of the real allocations), so a second malloc
# implementation in the same binary is at best ignored and at worst a source of
# false reports. With OVL_SANITIZE the sanitizer IS the allocator under test and
# jemalloc is not linked at all -- target jemalloc::jemalloc does not exist,
# which every consumer below checks.
set(OVL_JEMALLOC_TARGET "")
if(OVL_SANITIZE)
    message(STATUS "fuse-overlayfs: sanitizers on, jemalloc not linked (ASan replaces malloc)")
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/jemalloc/CMakeLists.txt")
    # Allocator configuration baked into the library (configure's
    # --with-malloc-conf, i.e. jemalloc's config.malloc_conf); MALLOC_CONF in
    # the environment still overrides it.
    #
    # narenas:1 -- jemalloc's default here is 4*CPU arenas (352), and a thread
    # binds to a not-yet-used arena on its first allocation, which initialises
    # it: measured 1.4 ms for that first malloc against 7-34 us once the arena
    # exists (~/scratch/fuse-overlayfs/jemalloc/mb/threadfirst2.cpp, 8 threads,
    # 1427 1432 1463 1469 1465 1879 us). The session thread allocates right
    # after the mount is published and the 32 pool workers right after it, so
    # those initialisations land exactly on the window
    # tests/test-fix-F8-threads.sh samples. One arena is initialised once, by
    # main, before the mount; the metadata it costs drops from 18.3 MB to
    # 2.5 MB (jemalloc's own stats_print), which also shrinks the idle daemon's
    # RSS. The daemon has at most n_threads + 2 of them (33 at -o threads=32),
    # so 4*CPU arenas were never there to be used.
    set(JEMALLOC_MALLOC_CONF "narenas:1")
    add_subdirectory(third_party/jemalloc EXCLUDE_FROM_ALL)
    set(OVL_JEMALLOC_TARGET jemalloc::jemalloc)
    message(STATUS "fuse-overlayfs: jemalloc from third_party/jemalloc")
else()
    # A tree without the submodule (and without sanitizers) builds against
    # glibc's allocator; the 16 MiB buffer then takes the arena-heap path the
    # perf report measured, which is slow but correct.
    message(STATUS "fuse-overlayfs: jemalloc submodule absent, glibc malloc is the allocator")
endif()

# ---------------------------------------------------------------------------
# ovl: the ported library
# ---------------------------------------------------------------------------

file(GLOB_RECURSE OVL_ALL_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER OVL_ALL_SOURCES EXCLUDE REGEX "/src/main\\.cpp$")
list(SORT OVL_ALL_SOURCES)

set(OVL_FUSER_SOURCES ${OVL_ALL_SOURCES})
list(FILTER OVL_FUSER_SOURCES INCLUDE REGEX "/src/fuse/")

set(OVL_SOURCES ${OVL_ALL_SOURCES})
list(FILTER OVL_SOURCES EXCLUDE REGEX "/src/fuse/")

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
target_link_libraries(ovl PUBLIC Threads::Threads)

# fuseproto: the fuser-protocol stack, no fuse3 (see the header comment). An
# INTERFACE library while the glob is empty, so that everything that links it
# needs no conditionals.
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
    # ovl + fuseproto, rescanned: the two static libraries reference each other
    # (the overlay calls the fuse replies, the fuse stack calls the overlay's
    # sys wrappers), and a plain link line only walks archives once.
    target_link_libraries(fuse-overlayfs PRIVATE "$<LINK_GROUP:RESCAN,ovl,fuseproto>"
                          ${OVL_JEMALLOC_TARGET})
    set_target_properties(fuse-overlayfs PROPERTIES
                          RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
    install(TARGETS fuse-overlayfs RUNTIME DESTINATION bin)
else()
    message(STATUS "fuse-overlayfs: src/main.cpp absent, executable target skipped")
endif()

# ---------------------------------------------------------------------------
# all_headers: gate P1
# ---------------------------------------------------------------------------

# One TU that includes every header of src/. Built on request only
# (`ninja all_headers`), because during P1 the headers appear one by one and an
# `all` build would fail on the first one still missing.
#
# While the libfuse3 adapter existed this had to be two TUs: the adapter's
# fuse.hpp and the stack's request_param.hpp both declare ovl::fuse::Request,
# which is the same name on purpose (PLAN2 section 3). P3 deleted the adapter,
# so the union compiles again as one TU, which is the stronger check.
file(GLOB_RECURSE OVL_HEADERS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.hpp")
list(SORT OVL_HEADERS)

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

ovl_all_headers_tu(all_headers "${OVL_HEADERS}")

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
