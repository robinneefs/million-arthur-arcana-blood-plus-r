#!/bin/sh
# Builds the Linux launcher (build 141) into build/linux/:
#   arcana-plusr-launcher   the program
#   fonts/, rollback_logo.png   what it shows (next to it, as the AppImage will hold them)
#   mod/                     the mod's Windows files (from build.sh), copied into the mod folder
#                            ~/.local/share/ArcanaPlusR/ when the launcher starts
# Needs g++ and the SDL2 development files (Arch: sdl2; Debian/Ubuntu: libsdl2-dev) and the
# OpenGL headers (mesa), and MinGW-w64 (i686) for the mod itself (build.sh).
# libcurl is opened at run time, so it needs no development files.
set -e
cd "$(dirname "$0")/.."
OUT=build/linux
mkdir -p $OUT/obj $OUT/fonts
CXX=${CXX:-g++}
SDL_CFLAGS=$(sdl2-config --cflags)
SDL_LIBS=$(sdl2-config --libs)
FLAGS="-std=c++17 -O2 -Ithird_party/imgui -Ithird_party/stb -DIM_ASSERT(_EXPR)=((void)0)"
for f in imgui imgui_draw imgui_widgets imgui_tables backends/imgui_impl_sdl backends/imgui_impl_opengl2; do
  o=$OUT/obj/$(basename $f).o
  [ -f $o ] && [ $o -nt third_party/imgui/$f.cpp ] || $CXX $FLAGS $SDL_CFLAGS -c third_party/imgui/$f.cpp -o $o
done
$CXX $FLAGS $SDL_CFLAGS -Wall -o $OUT/arcana-plusr-launcher src/launcher/launcher_linux.cpp $OUT/obj/*.o \
  $SDL_LIBS -lGL -ldl -lpthread -static-libstdc++ -static-libgcc
strip $OUT/arcana-plusr-launcher
cp fonts/* $OUT/fonts/
cp assets/rollback_logo.png assets/icon/arcana_plusr-256.png $OUT/
# the mod (build 142): built for Windows by build.sh, run by the game under Proton.
# MOD_FILES=<folder> takes the mod files from there instead (build 145: the release script hands
# over the Windows release folder, so Windows and Linux players get byte-identical DLLs).
rm -rf $OUT/mod
mkdir -p $OUT/mod/fonts
if [ -n "$MOD_FILES" ]; then
  M="$MOD_FILES"
else
  sh build.sh > $OUT/mod-build.log 2>&1 || { echo "build.sh failed:"; grep -E "error|Error" $OUT/mod-build.log | head -20; tail -20 $OUT/mod-build.log; exit 1; }
  M=build/ArcanaPlusR
fi
cp "$M/arcana_rollback.dll" "$M/dinput8.dll" "$M/rollback.ini" "$M/rollback_logo.png" $OUT/mod/
cp "$M"/fonts/* $OUT/mod/fonts/
ls -la $OUT $OUT/mod
