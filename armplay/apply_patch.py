#!/usr/bin/env python3
"""ArmPlay's changes to Xeo (run from inside the xeo checkout): adds the libretro core target to Xeo's CMake build.
Usage: python3 apply_patch.py <path to armplay-xenia>"""
import pathlib, shutil, sys

repo = pathlib.Path(sys.argv[1]).resolve()
cpp = pathlib.Path('app/src/main/cpp')
dst = cpp / 'armplay_libretro'
if dst.exists():
    shutil.rmtree(dst)
shutil.copytree(repo / 'armplay' / 'libretro', dst)
cm = cpp / 'CMakeLists.txt'
s = cm.read_text()
if 'armplay_libretro' not in s:
    s += '\n# ArmPlay: the libretro core\nif(ARMPLAY_LIBRETRO)\n  include(${CMAKE_CURRENT_SOURCE_DIR}/armplay_libretro/CMakeLists.txt)\nendif()\n'
    cm.write_text(s)
print('ArmPlay: libretro target added')
