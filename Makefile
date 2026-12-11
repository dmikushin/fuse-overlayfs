# Makefile for fuse-overlayfs
#
# The build itself is CMake (preset `default`: Ninja, RelWithDebInfo, C++23,
# build directory build/). These targets exist so that the commands people
# already type keep working.

CMAKE ?= cmake
PRESET ?= default
BUILD_DIR ?= build
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
MANDIR ?= $(PREFIX)/share/man

BINARY = $(BUILD_DIR)/fuse-overlayfs

# Integration test scripts (require root + FUSE)
INTEGRATION_TESTS = \
	tests/test-copyup.sh \
	tests/test-dir-ops.sh \
	tests/test-hardlinks.sh \
	tests/test-readonly.sh \
	tests/test-rename.sh \
	tests/test-special-files.sh \
	tests/test-symlinks.sh \
	tests/test-xattr.sh \
	tests/test-stress.sh

.PHONY: all configure build unit-test integration-test parity parity-ns headers install clean test-single test

all: build

configure:
	$(CMAKE) --preset $(PRESET)

build: configure
	$(CMAKE) --build --preset $(PRESET)

# Unit tests (no root required): one GoogleTest binary per tests/unit/*.cpp,
# collected by ctest. No argument needed, the preset knows the build directory.
unit-test: build
	$(CMAKE) --build $(BUILD_DIR) --target unit_tests
	ctest --preset $(PRESET)

# Every header of src/ must compile on its own and together (gate P1).
headers: configure
	$(CMAKE) --build $(BUILD_DIR) --target all_headers

# Integration tests (require root + FUSE)
integration-test: build
	@if [ $$(id -u) -ne 0 ]; then \
		echo "ERROR: integration tests require root"; \
		exit 1; \
	fi
	@echo "Running integration tests with $(BINARY)..."
	@failed=0; passed=0; \
	for t in $(INTEGRATION_TESTS); do \
		echo ""; \
		echo "=== Running $$t ==="; \
		if PATH="$(CURDIR)/$(BUILD_DIR):$$PATH" bash "$$t"; then \
			echo "PASS: $$t"; \
			passed=$$((passed + 1)); \
		else \
			echo "FAIL: $$t"; \
			failed=$$((failed + 1)); \
		fi; \
	done; \
	echo ""; \
	echo "=== Results: $$passed passed, $$failed failed ==="; \
	if [ $$failed -gt 0 ]; then exit 1; fi

# Oracle parity: the shell tests against this binary, judged against the Rust
# oracle's verdicts. The binary is a positional argument; the harness sets
# FUSE_OVERLAYFS per test itself, so passing it in the environment does nothing.
parity: build
	bash tests/run-parity.sh -j 8 --label build $(CURDIR)/$(BINARY)

# The same in a private mount+PID namespace, which is the only mode in which the
# tests that chown can run without root.
parity-ns: build
	bash tests/run-parity.sh --ns -j 8 --label build-ns $(CURDIR)/$(BINARY)

# Run a single integration test: make test-single TEST=tests/test-copyup.sh
test-single: build
	@if [ -z "$(TEST)" ]; then echo "Usage: make test-single TEST=tests/test-copyup.sh"; exit 1; fi
	PATH="$(CURDIR)/$(BUILD_DIR):$$PATH" bash "$(TEST)"

# All tests
test: unit-test integration-test

install: build
	install -D -m 0755 $(BINARY) $(DESTDIR)$(BINDIR)/fuse-overlayfs
	install -D -m 0644 fuse-overlayfs.1 $(DESTDIR)$(MANDIR)/man1/fuse-overlayfs.1

clean:
	rm -rf $(BUILD_DIR)
