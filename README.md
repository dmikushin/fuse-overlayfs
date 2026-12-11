fuse-overlayfs
===========

An implementation of overlay+shiftfs in FUSE for rootless containers.

Usage:
=======================================================

```
$ fuse-overlayfs -o lowerdir=lowerdir/a:lowerdir/b,upperdir=up,workdir=workdir merged
```

Specify a different UID/GID mapping:

```
$ fuse-overlayfs -o uidmapping=0:10:100:100:10000:2000,gidmapping=0:10:100:100:10000:2000,lowerdir=lowerdir/a:lowerdir/b,upperdir=up,workdir=workdir merged
```

Requirements:
=======================================================

The daemon speaks the FUSE kernel protocol itself; it does not link
`libfuse`. What it needs at run time is the `fusermount3` helper, which the
`fuse3` package provides, to mount as an unprivileged user:

* On Fedora: `dnf install fuse3`
* On openSUSE: `zypper install fuse3`
* On Ubuntu >= 19.04: `apt install fuse3`

Also, please note that, when using `fuse-overlayfs` **from a user namespace**
(for example, when using rootless `podman`) a Linux Kernel >= v4.18.0 is required.


Building:
=======================================================

fuse-overlayfs is written in C++23. Clone with the submodules, or fetch them
afterwards — the daemon's allocator and the unit tests live in them:

```
git clone --recursive https://github.com/containers/fuse-overlayfs.git
# or, in an existing checkout:
git submodule update --init --recursive
```

Then:

```
cmake --preset default
cmake --build --preset default
```

The allocator is [jemalloc](https://jemalloc.net/), built from the
`third_party/jemalloc` submodule (an embeddable CMake build of it) and linked
into the daemon and into every unit-test binary in place of glibc's `malloc`:
on Linux the submodule's `JEMALLOC_PREFIX` is empty, so `malloc`, `free`,
`calloc`, `realloc`, `posix_memalign` and `operator new`/`delete` are
jemalloc's. It is there for the receive buffers: each FUSE worker thread holds
one of `max_write + 4096` bytes (16 MiB + 4 KiB), and glibc serves 16 MiB by
growing the thread's arena heap — a 64 MiB heap, an `mmap` of 128 MiB and an
`mprotect` of 16.6 MiB, 400-500 µs of kernel work per buffer, which delayed the
worker pool past the moment the mount becomes visible. jemalloc treats the same
allocation as an ordinary one; measurements are in
`~/scratch/fuse-overlayfs/fuser-port/reports/jemalloc.md`.

A tree without the submodule still builds, against glibc's `malloc`; the
`asan` preset always does, because AddressSanitizer replaces the allocator it
is inspecting.

The preset uses Ninja, builds in `build/`, and produces the binary at
`build/fuse-overlayfs`. A C++23 compiler, CMake >= 3.25 and Ninja are required;
no FUSE development package is.

To build and run the unit tests:

```
ctest --preset default
```

To install:

```
make install
```

Pre-built static binaries for multiple architectures (x86_64, aarch64,
armv7l, s390x, ppc64le, riscv64) are available from the
[GitHub Releases](https://github.com/containers/fuse-overlayfs/releases) page.


Comparison with the Rust implementation
=======================================================

This tree is a line-by-line C++ port of the Rust implementation, and it is
checked against the Rust binary: the same shell tests, the same unit tests, and
a comparison of the INIT reply the kernel receives. There is no deviation left
in that reply: `minor`, every capability flag including
`SPLICE_WRITE|SPLICE_MOVE|SPLICE_READ`, `max_write` (16 MiB), `max_pages`
(4096), `max_readahead`, `max_background`, `congestion_threshold`,
`map_alignment`, `max_stack_depth` and `time_gran` are identical, because the
protocol layer is fuser 0.17's, translated, and not libfuse.

The capability lines the daemon logs are identical to the Rust binary's, one
for one, and the INIT reply is compared field by field on every gate run.

Passthrough works the same way it does for the Rust binary: with the daemon
running as root on a suitable kernel the kernel serves reads through the backing
file and the daemon sees none of them; as an unprivileged user the kernel
refuses the backing, the daemon disables passthrough at run time and serves the
I/O itself.
