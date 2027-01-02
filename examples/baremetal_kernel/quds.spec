package:
  name: quds_kernel
  version: 0.1.0
  entry: src/kernel.quds

build:
  opt: release
  freestanding: true
  cycle_check: false
  linker_script: native/linker.ld
  asm_sources: native/boot.S
  cflags: -fno-stack-protector -fno-pic -fno-pie
  ldflags: -no-pie -Wl,--build-id=none
