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

Your system needs `libfuse` >= v3.2.1.

* On Fedora: `dnf install fuse3-devel`
* On openSUSE: `zypper install fuse3-devel`
* On Ubuntu >= 19.04: `apt install libfuse3-dev`

Also, please note that, when using `fuse-overlayfs` **from a user namespace**
(for example, when using rootless `podman`) a Linux Kernel >= v4.18.0 is required.


Building:
=======================================================

fuse-overlayfs is written in C++23. To build:

```
cmake --preset default
cmake --build --preset default
```

The preset uses Ninja, builds in `build/`, and produces the binary at
`build/fuse-overlayfs`. A C++23 compiler, CMake >= 3.25, Ninja, pkg-config and
the libfuse3 development files are required.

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


Known deviations from the Rust implementation
=======================================================

This tree is a line-by-line C++ port of the Rust implementation, and it is
checked against the Rust binary: the same 54 shell tests, the same 81 unit
tests, and a comparison of the INIT reply the kernel receives. Four fields of
that reply are forced by libfuse3 and cannot be made equal to fuser's without
replacing libfuse3 with a fuser-protocol implementation:

| field | this tree (libfuse3) | Rust (fuser) | why |
|---|---|---|---|
| `minor` | the kernel's minor (45 here) | 40, fuser's own ABI | libfuse echoes the kernel's minor |
| `flags` `SPLICE_WRITE\|SPLICE_MOVE\|SPLICE_READ` | not set | set | libfuse3 does not name `SPLICE_MOVE` |
| `max_write` | 1 MiB | 16 MiB | libfuse3 caps it; large writes still go through, chunked |
| `max_pages` | 256 | 4096 | follows `max_write` |

Everything else in the reply is identical (flags apart from those three bits,
`flags2`, `max_readahead`, `max_background`, `congestion_threshold`,
`map_alignment`, `max_stack_depth`, `time_gran`), and the capability lines the
daemon logs are identical to the Rust binary's, one for one.

Passthrough works: with the daemon running as root on a suitable kernel the
kernel serves reads through the backing file and the daemon sees none of them;
as an unprivileged user the kernel refuses the backing and the daemon falls
back to serving the I/O itself, exactly as the Rust binary does.
