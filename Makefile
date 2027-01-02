CC ?= cc
CFLAGS := -std=c11 -Wall -Wextra -Werror -pedantic -O2
ASAN_FLAGS := -std=c11 -Wall -Wextra -Werror -pedantic -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer

CORE_HDRS := $(wildcard src/*.h)
CORE_SRCS := src/arena.c src/source.c src/diag.c src/lexer.c src/ast.c src/parser.c src/module.c src/sema.c src/codegen_c.c src/bindgen.c src/manifest.c src/pkg_lock.c src/tools.c src/lsp.c src/driver.c
CLI_SRCS := $(CORE_SRCS) src/main.c

.PHONY: all build asan test clean

all: build

build: build/quds

build/quds: $(CLI_SRCS) $(CORE_HDRS)
	@mkdir -p build
	$(CC) $(CFLAGS) -Isrc $(CLI_SRCS) -o build/quds

build/test_unit: $(CORE_SRCS) $(CORE_HDRS) runtime/quds_rt.c runtime/quds_rt.h tests/test_unit.c
	@mkdir -p build
	$(CC) $(CFLAGS) -pthread -Isrc -Iruntime $(CORE_SRCS) runtime/quds_rt.c tests/test_unit.c -o build/test_unit

build/test_unit_asan: $(CORE_SRCS) $(CORE_HDRS) runtime/quds_rt.c runtime/quds_rt.h tests/test_unit.c
	@mkdir -p build
	$(CC) $(ASAN_FLAGS) -pthread -Isrc -Iruntime $(CORE_SRCS) runtime/quds_rt.c tests/test_unit.c -o build/test_unit_asan

build/quds_asan: $(CLI_SRCS) $(CORE_HDRS)
	@mkdir -p build
	$(CC) $(ASAN_FLAGS) -Isrc $(CLI_SRCS) -o build/quds_asan

asan: build/quds_asan build/test_unit_asan

test: build build/test_unit build/test_unit_asan build/quds_asan
	@echo "=== Running C11 Unit Tests ==="
	./build/test_unit
	@echo "=== Running C11 Unit Tests (ASan + UBSan) ==="
	./build/test_unit_asan
	@echo "=== Running End-to-End Conformance, Negative, Tooling, LSP, Self-Host & Benchmark Tests ==="
	bash tests/run_e2e.sh

clean:
	rm -rf build .quds_cache
