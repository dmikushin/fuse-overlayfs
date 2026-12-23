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
    # Two settings, each measured in the daemon's own startup phases
    # (OVL_SPAWN_TRACE, reports/jemalloc.md section 4):
    #
    # oversize_threshold:33554432 -- jemalloc's default threshold is 8 MiB and
    #   an allocation at or above it is served by the single global huge arena,
    #   a fresh mmap and one lock per call. The daemon allocates one 16 MiB +
    #   4 KiB receive buffer per loop thread, 32 of them at startup with
    #   -o threads=32. Under the threshold they take an arena's normal
    #   large-extent path. Measured (mb/alloc16.cpp, 32 threads allocating one
    #   buffer each, pool_done_us, 5 runs):
    #     8 MiB (default)  4237 4621 4713 3301 5431
    #     32 MiB (this)    2977 3041 3615 4077 3516
    #
    # narenas:1 -- with jemalloc's default (4*CPU = 352 here) the thread that
    #   first allocates binds to an unused arena and initialises it. The FUSE
    #   session thread's first allocation is the first of the 32 channel clones
    #   in Session::run, which happens right after the mount is published:
    #   measured 933-1264 us for those clones with the default arena count
    #   against 144-332 us with one arena (the arena having been initialised by
    #   main long before the mount). mb/threadfirst2.cpp is the isolated form:
    #   85-171 us average for a fresh thread's first malloc against 60-102 us
    #   with a warm arena. narenas:2, 4, 8 and percpu_arena:phycpu were all
    #   measured and do NOT remove it (the session thread still lands on a
    #   fresh arena): 975-1098 us with narenas:2, 1154-1494 us with
    #   percpu_arena:phycpu.
    #
    #   What one arena costs in throughput was re-measured interleaved on this
    #   branch (reports/opt.md): the 10-19% the branch first reported does not
    #   reproduce. The same create benchmark run twice under two labels gives
    #   medians 1.8% apart with individual rounds 47% apart, and narenas:1
    #   against narenas:352 comes out at 2615 against 2498 ops/s (6 rounds
    #   each, interleaved) -- the benchmark is bound by its client and by the
    #   filesystem, not by the allocator (79% of the daemon's CPU is kernel
    #   file operations, and the daemon is half idle: 2300 ops/s with the
    #   shell client against 6200 with a compiled one). In a pure parallel
    #   malloc/free microbenchmark one arena is 1.8x FASTER than 352. The
    #   setting stays because F8 needs it (measured above) and it costs
    #   nothing measurable here.
    # thp:never -- jemalloc asks for transparent huge pages on its own
    #   mappings, and with THP [always] on this host every 2 MiB it touches
    #   becomes resident: an idle daemon with -o threads=32 held 16.2 MB
    #   against 11.2 MB with thp:never (median of 4 mounts each, measured with
    #   idlerss.sh; the allocator's share of it is 6.3 MB of the 10 MB
    #   anonymous mapping, 3 huge pages, for receive buffers nobody has written
    #   to yet -- bench/alloc16.c shows 6312 kB anon for one untouched 16 MiB
    #   malloc against 100 kB for the same program on glibc). No cost was
    #   measured for it: 32 concurrent creates 6366 against 6018 ops/s
    #   (interleaved, medians of 4 rounds, within the noise the same pair shows
    #   twice in the other direction) and 32 parallel 8 MiB readers + writers
    #   6919-7211 MB/s against 8000-8678 MB/s.
    set(JEMALLOC_MALLOC_CONF "narenas:1,oversize_threshold:33554432,thp:never")
    if(ANDROID)
        # jemalloc's C++ integration (operator new/delete, src/jemalloc_cpp.cpp) does not compile
        # against libc++: NDK r28c's <malloc.h> declares `malloc_usable_size(const void*)` with no
        # exception specification, and jemalloc's own declaration of the same symbol carries
        # JEMALLOC_CXX_THROW, which libc++ rejects with "exception specification in declaration
        # does not match previous declaration". Off, jemalloc is still the allocator (it defines
        # malloc, which libc++'s operator new calls through); what is lost is only operator new's
        # direct je_malloc entry point.
        # A plain variable, not a cache entry: jemalloc's CMakeLists turns it into an option()
        # with the same name, and option() keeps a value that is already set as a normal
        # variable (CMP0077), so this wins without overriding the user's own cache.
        set(JEMALLOC_CXX OFF)
    endif()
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
