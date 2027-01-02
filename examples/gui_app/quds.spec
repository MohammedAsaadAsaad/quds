package:
  name: quds_studio
  version: 0.1.0
  entry: src/main.quds

build:
  opt: release
  include_dirs: native
  c_sources: native/quds_gui.c
  links: X11
