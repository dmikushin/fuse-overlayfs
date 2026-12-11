# fuse-overlayfs — Development Rules

## Critical: No crashes

This is a FUSE filesystem backing containers. A crash makes the filesystem unreachable and blocks the container permanently. **The process must never panic or abort.**

- All errors must be handled and reported via FUSE error replies, never via an exception, `abort()` or an assertion in product code.
- Use `std::expected<T, E>` for anything that can fail; the code does not throw, and the FUSE dispatch layer catches `...` and replies `EIO` as a last resort.
- Use `reply.error(errno)` to report failures to the kernel.
- All file accesses on the data directories must be done in a safe manner, using `openat2()` or equivalent.

## No syscalls outside `src/sys/`

Every call into libc and every syscall lives in `src/sys/` (`sys::fs`, `sys::io`, `sys::openat2`, `sys::xattr`, `sys::dir`, `sys::process`, `sys::stdfs`, ...). The rest of the code (`overlay/`, `copyup`, `node`, `layer`, ...) is written against those wrappers only. If you need a new syscall, add a wrapper in the matching `src/sys/` module.

## No regressions

- All existing tests must pass before and after any change.
- Do not remove or weaken existing tests.

## No warnings

The code must compile with zero warnings under `-Wall -Wextra`. Fix warnings immediately — do not suppress them, except a compiler false positive with a scoped `#pragma GCC diagnostic` around the single statement, a comment naming the compiler version and the reason, and no global suppression.

Format with the repository `.clang-format` (`clang-format -i <file>`) before committing.

## Build and test commands

```sh
# Configure and build (Ninja, RelWithDebInfo, C++23; build directory build/)
cmake --preset default
cmake --build --preset default

# Run the unit tests (one GoogleTest binary per tests/unit/*.cpp)
ctest --preset default

# Every header of src/ must compile on its own and all of them together
cmake --build build --target all_headers

# Warnings as errors, the configuration the final gate uses
cmake --preset default -DOVL_WERROR=ON

# Shell tests against the reference binary (parity), one mode at a time
tests/run-parity.sh -j 8 --label build build/fuse-overlayfs
tests/run-parity.sh --ns -j 8 --label build-ns build/fuse-overlayfs
```

`make` keeps working: `make build`, `make unit-test`, `make headers`, `make parity`, `make parity-ns`, `make install`, `make clean`.

## The allocator is jemalloc

`third_party/jemalloc` is a submodule (the owner's fork with a CMake build) and
is linked into the daemon and into every unit-test binary; `malloc`,
`free`, `calloc`, `realloc`, `posix_memalign` and `operator new`/`delete` are
jemalloc's, not glibc's. Do not add a second allocator path, a `malloc` wrapper
or an `mmap` that stands in for an allocation: a 16 MiB allocation is cheap on
this allocator precisely because the whole process uses it.

The one exception is the `asan` preset: AddressSanitizer replaces `malloc`
itself, so `OVL_SANITIZE` builds link no jemalloc (see CMakeLists.txt). That is
a condition on the sanitizer flag, not a user-facing option.

All of `src/` still goes through `src/sys/`; the allocator is not a new escape
hatch for raw syscalls.

## No libfuse

The daemon speaks the FUSE kernel protocol itself: the protocol layer under
`src/fuse/` is a C++ translation of fuser 0.17, and the tree neither links
`libfuse` nor includes `<fuse3/...>`. Only the `fusermount3` *binary* is used,
to mount as an unprivileged user, exactly as fuser's `mnt/fuse_pure.rs` does.

The INIT reply the kernel receives must stay identical to the Rust oracle's,
field by field, with no exception list: `tools/init-reply-diff.sh` compares it
and fails on any difference. Do not reintroduce a "known deviation" table.

Passthrough has been verified as root by the project owner: with the daemon
running as root the kernel serves reads through the backing file and the daemon
sees none of them; unprivileged, the kernel refuses the backing and the daemon
disables passthrough at run time, as the Rust binary does.
