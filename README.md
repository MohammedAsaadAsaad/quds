<p align="center">
  <img src="assets/brand/quds-logo.png" alt="Quds Logo" width="128" />
</p>

# Quds (قدس)

**Quds** is a general-purpose, indentation-based, statically typed native programming language compiled to portable **C11** for native machine-code performance across **Linux, macOS, Windows, Android, iOS, WebAssembly, and bare-metal targets** — with zero stop-the-world garbage collector and zero external runtime dependencies.

## Design Pillars

1. **Quds Syntax & Ergonomics:** Colon + indentation blocks, immutable bindings by default (`name = ...`, `var`, `const`), `value class`, unified calls, explicit `return` in multiline functions, `to Type` conversions, `shadow` lexical scoping, and clean diagnostics in original `.quds` coordinates.
2. **Native Performance & Small Binaries:** `value class` compiles to flat stack C `struct`s, generics are monomorphized, `Result<T, E>` lowers to value returns, dead-code tree shaking eliminates unused functions and runtime sections, and generated C11 compiles through `clang` / `gcc` / `msvc` / Android NDK / Xcode with `-O2`/`-O3`.
3. **Progressive-Disclosure Memory Management:** Stack allocation + compile-time ownership & borrowing + automatic move on last use + elided non-atomic RC + in-place reuse, with opt-in `mut`, `take`, `weak`, `Arena`, and `@noalloc`.
4. **Production Tooling & Tiered Standard Library:** Emits `#line` directives for native DWARF/PDB debugging (`gdb`/`lldb`/VS Code), provides a minimal three-tier standard library (`core` / `alloc` / `std`), and works directly with `perf`, Instruments, ASan, UBSan, and TSan.

## Documentation

- [Architecture & Compiler Pipeline](docs/ARCHITECTURE.md)
- [Memory Management Specification](docs/MEMORY_MODEL.md)
- [Core Language & Native Semantics](docs/NATIVE_SPEC_DELTA.md)
- [Tiered Standard Library (`core` / `alloc` / `std`)](docs/STANDARD_LIBRARY.md)
- [Project Layout & `quds.spec` Manifest](docs/PROJECT_LAYOUT.md)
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

### Generic reference classes

Declare `class Box<T>:` with fields and instance methods using T. Supply
explicit arguments at construction and in types, e.g. `Box<int>(1)`.
Assignments share the same object. Each concrete argument list specializes
the fields and methods at compile time and uses ordinary class RC.
See [the executable example](tests/conformance/generic_reference.quds).
Inheritance, interface declarations, weak fields, static methods and casts
on generic reference classes are currently unsupported. The compiler caps
reference class specializations at 1024 per program.
