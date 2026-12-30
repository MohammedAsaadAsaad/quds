# Quds (Native)

**Quds** is a general-purpose, indentation-based, statically typed native programming language compiled to portable **C11** for C-level runtime performance across **Linux, macOS, Windows, Android, iOS, and WebAssembly** — with zero dependency on Dart or a stop-the-world garbage collector.

## Design Pillars

1. **Quds Syntax & Ergonomics:** Colon + indentation blocks, immutable bindings by default (`name = ...`, `var`, `const`), `value class`, unified calls, explicit `return` in multiline functions, `to Type` conversions, `shadow` lexical scoping, and clean diagnostics in original `.quds` coordinates.
2. **C-Level Performance:** `value class` compiles to flat stack C `struct`s, generics are monomorphized, `Result<T, E>` lowers to value returns, and generated C11 compiles through `clang` / `gcc` / `msvc` / Android NDK / Xcode / `zig cc` with `-O2`/`-O3`.
3. **Progressive-Disclosure Memory Management:** Stack allocation + compile-time ownership & borrowing + automatic move on last use + elided non-atomic RC + Perceus in-place reuse, with opt-in `mut`, `take`, `weak`, `Arena`, and `@noalloc`.
4. **Production Tooling from Day 1:** Emits `#line` directives for native DWARF/PDB debugging (`gdb`/`lldb`/VS Code), works directly with `perf`, Instruments, Tracy, ASan, UBSan, and TSan.

## Documentation

- [Architecture & Compiler Pipeline](docs/ARCHITECTURE.md)
- [Memory Management Specification](docs/MEMORY_MODEL.md)
- [Native Specification Delta (from Quds 1.2)](docs/NATIVE_SPEC_DELTA.md)
- [Project Layout & `quds.toml` Manifest](docs/PROJECT_LAYOUT.md)
- [Freestanding, Bare-Metal & Universal Systems Guide](docs/FREESTANDING_AND_SYSTEMS.md)
- [Implementation Roadmap](docs/ROADMAP.md)

## Quick Start

```bash
make build
make test
./build/quds run examples/hello.quds
./build/quds emit-c examples/hello.quds
./build/quds build examples/hello.quds -o build/hello --debug
./build/quds test tests/stdlib_test.quds
./build/quds fmt examples/hello.quds
./build/quds init my_app
./build/quds init my_lib --lib
./build/quds lsp
```

## Status

- **Phase 0 (Formal Specifications):** Complete.
- **Phase 1 (Pure C11 Vertical Slice — `qudsc` v0.1):** Complete.
- **Phase 2 (Ownership Engine, SSO UTF-8 Strings, Monomorphized Generics, `List`/`Map`, `Optional`, `Result`/`?`/`try`/`catch`, `defer`, `Arena`, `@noalloc`, `--memory-report`):** Complete.
- **Phase 3 (Classes + RC/ORC + `weak`, `interface`, `extends`, `sealed`/`match`, closures + `capture`, `extern "C"` + `unsafe:` + `quds bindgen`, incremental `.quds_cache`, `--profile`, GDB/LLDB pretty-printers):** Complete.
- **Phase 4 (Stackless `async`/`await` C11 state machines, OS threads/`task_group`/`Mutex`/`Channel`, `use` modules & stdlib `std/{math,fs,json,testing}`, `quds test`/`fmt`/`init [--lib]`/full `quds.toml` `[package]`+`[build]`+`[dependencies]`/`lsp`, and Stage-1→Stage-2 self-hosting bootstrap in `selfhost/quds_mini.quds`):** Complete.
- **Phase 5 (Universal Systems & Bare-Metal / OS Kernel Mode — `--freestanding` zero-libc runtime, `@export`, `@packed`, `@align(N)`, `Ptr<T>`, `addr_of`, `volatile_read`/`volatile_write`, `size_of`/`align_of`, `-c`/`--emit-obj`, custom `-T` linker scripts, `.S` assembly support, and minimal bare-metal ELF kernel in `examples/baremetal_kernel/`):** Complete and verified (**16/16 unit + ASan/UBSan**, **86/86 E2E** with zero leaks, **CMake/CTest 1/1**).

See [docs/ROADMAP.md](docs/ROADMAP.md) for the full milestone breakdown and verification gates.
