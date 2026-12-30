# Quds Tiered Standard Library

Quds keeps its official standard library strictly minimal, general-purpose, and divided into **three progressive tiers**. Domain-specific frameworks (GUIs, web servers, game engines, ORMs) stay external and optional in `quds.toml` `[dependencies]`.

Combined with Quds's two-level **Tree Shaking** (compile-time reachability elimination + linker section garbage collection), importing any module only pays for the functions your program actually calls.

## Tier 1: `core/` — Zero-OS, Zero-Heap Foundation

Works everywhere, including `--freestanding` bare-metal kernels and embedded targets (`@noalloc`-safe):

- `use core/math` — Integer & floating-point math (`core_abs`, `core_min`, `core_max`, `core_clamp`, `core_abs_f64`, `core_lerp`, `core_gcd`, `core_pow_int`).
- `use core/mem` — Alignment and bitwise helpers (`is_power_of_two`, `align_up`, `align_down`, `bit_is_set`, `bit_set`, `bit_clear`, `bit_toggle`).

## Tier 2: `alloc/` — Dynamic Memory Data Utilities

Requires only a heap allocator (`malloc` on hosted OSes, or custom `quds_kalloc`/`quds_kfree` hooks in freestanding kernels):

- `use alloc/buf` — Dynamic string buffer assembly (`StringBuf`, `new_string_buf`, `join_strings`, `repeat_string`).

## Tier 3: `std/` — Hosted Operating System Essentials

Cross-platform primitives for Linux, Windows, and macOS:

- `use std/fs` — File read/write/exists/delete (`read_text`, `write_text`, `file_exists`, `delete_file`).
- `use std/time` — Monotonic clocks, Unix epoch seconds, sleep (`monotonic_ms`, `monotonic_ns`, `unix_seconds`, `wait_ms`).
- `use std/env` — Command-line arguments, environment variables, working directory, host OS/arch (`arg_count`, `arg`, `has_var`, `get_var`, `get_var_or`, `cwd`, `os_name`, `arch_name`).
- `use std/io` — Console streams (`eprint`, `write_stdout`, `read_line`).
- `use std/net` — Cross-platform TCP & UDP networking (`tcp_listen`, `tcp_connect`, `TcpListener`, `TcpStream`, `udp_bind`, `UdpSocket`).
- `use std/math` — Extended math helpers.
- `use std/json` — Typed JSON ADT serializer and scalar parser.
- `use std/testing` — Test assertion helpers for `quds test`.
