# Quds Project Layout & `quds.toml` Manifest

Quds uses a clean, Rust/Zig-inspired project layout designed for both single-file scripts and multi-module native applications with C FFI dependencies.

## Standard Directory Layout

### Application Project (`quds init my_app`)

```text
my_app/
├── quds.toml             # Project manifest ([package], [build], [dependencies])
├── .gitignore            # Ignores build/, .quds_cache/, *.o, *.out, *.gen.c
├── src/
│   ├── main.quds         # Entry point (`main()`)
│   └── ...               # Submodules imported via `use foo` or `use core/model`
├── tests/
│   └── basic_test.quds   # Discovered and executed by `quds test`
└── native/               # Optional C headers/sources bridged via `extern "C"`
```

### Library Project (`quds init my_lib --lib`)

```text
my_lib/
├── quds.toml             # Declares `lib = "src/lib.quds"`
├── .gitignore
├── src/
│   ├── lib.quds          # Library root module (imported via `use my_lib`)
│   └── ...               # Submodules (imported via `use my_lib/sub`)
├── tests/
│   └── basic_test.quds   # Uses `use lib` to test `src/lib.quds` directly
└── native/               # Optional native C glue
```

> Single-file programs (`quds run hello.quds`) never require `quds.toml` or any folder structure.

## `quds.toml` Schema

```toml
[package]
name = "my_app"
version = "0.1.0"
entry = "src/main.quds"       # Use `lib = "src/lib.quds"` for libraries

[build]
cc = "clang"                      # Optional C11 compiler override (overridden by --cc)
opt = "release"                   # "debug" | "release" (overridden by --debug/--release)
cycle_check = true                # ORC cycle collector (overridden by --cycle-check=off|on)
freestanding = false              # true for bare-metal OS kernels / firmware (-ffreestanding -nostdlib)
linker_script = "native/linker.ld"# Optional custom linker script (-T)
links = ["m"]                     # System libraries (-l<name>)
include_dirs = ["native"]         # Header search paths (-I<dir>)
c_sources = ["native/glue.c"]     # C11 sources compiled and cached in .quds_cache/
asm_sources = ["native/boot.S"]   # Assembly sources (.S/.s) assembled and linked
cflags = ["-fno-stack-protector"] # Extra compiler flags
ldflags = ["-no-pie"]             # Extra linker flags

[dependencies]
my_lib = { path = "../my_lib" } # Local path dependency (shorthand: my_lib = "../my_lib")
```

## Module Resolution Order (`use <path>`)

When compiling a `.quds` file, `use <path>` resolves in this deterministic order:

1. **Named local dependencies** from `[dependencies]` in `quds.toml`:
   - `use my_lib` checks `<dep_path>/quds.toml` (`lib` or `entry`), then `<dep_path>/src/lib.quds`, `<dep_path>/src/<name>.quds`, `<dep_path>/<name>.quds`.
   - `use my_lib/sub` checks `<dep_path>/src/sub.quds`, then `<dep_path>/sub.quds`.
2. **Relative to the importing file's directory** (`<dir>/<path>.quds`).
3. **Project `src/` directory** (`src/<path>.quds` and `<dir>/../src/<path>.quds`), allowing tests under `tests/` to import `use lib` or `use core/model`.
4. **Current working directory** (`<path>.quds`, e.g., `std/math`).
5. **Local standard library directory** (`std/<path>.quds`).
6. **`$QUDS_HOME`** (`$QUDS_HOME/<path>.quds` and `$QUDS_HOME/std/<path>.quds`).

## CLI Workflows Inside a Project

Run these commands from the directory containing `quds.toml`:

```bash
quds check                    # Type-check & ownership-check entry/lib
quds run                      # Build & run entry with [build] + [dependencies]
quds run --sanitize           # Run with ASan + UBSan + leak detection
quds build                    # Build native executable named `[package].name`
quds test                     # Run all tests under tests/ with project deps & C FFI
```

Explicit CLI flags (`--cc`, `--debug`, `--release`, `--cycle-check=off|on`) always take precedence over `[build]` settings in `quds.toml`, while `--link`, `--include-dir` (`-I`), and `--c-src` append to the manifest lists.
