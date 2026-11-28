#!/bin/sh
# Builds the Linux launcher as one AppImage (build 143), in dist/:
#   ArcanaBlood-PlusR-x86_64.AppImage   (build 145: no version in the name, so the file a player
#                                       keeps, links and adds to Steam keeps its name after updates)
#
# Run it inside Ubuntu 22.04 so the AppImage also runs on older Linux versions (an AppImage
# needs a C library at least as new as the one it was built with):
#   sh tools/build-appimage.sh          (starts the container with podman, then runs this)
# Inside the container this script installs what it needs itself (apt), so a plain
# "ubuntu:22.04" image is enough.
#
# What goes in (AppDir):
#   AppRun                       starts usr/bin/arcana-plusr-launcher with the bundled SDL2
#   usr/bin/arcana-plusr-launcher, fonts/, rollback_logo.png    the launcher and what it shows
#   usr/bin/mod/                 the mod's Windows files; the launcher copies them into
#                                ~/.local/share/ArcanaPlusR/ where the game reads them
#   usr/lib/libSDL2-2.0.so.0     SDL2 (not every desktop has it); OpenGL, libc and libcurl
#                                come from the system
set -e
cd "$(dirname "$0")/.."
VER=$(sed -n 's/^#define MOD_VERSION "\(.*\)"/\1/p' src/mod/version.h)

if [ -f /etc/os-release ] && grep -q 'VERSION_ID="22.04"' /etc/os-release && [ "$(id -u)" = 0 ]; then
  export DEBIAN_FRONTEND=noninteractive
  if ! command -v i686-w64-mingw32-g++ >/dev/null || ! command -v sdl2-config >/dev/null; then
    apt-get update -qq
    apt-get install -y -qq g++ g++-mingw-w64-i686 binutils-mingw-w64-i686 libsdl2-dev libgl-dev file wget ca-certificates >/dev/null
  fi
else
  echo "Note: not in Ubuntu 22.04 (as root): the AppImage will need a Linux at least as new as this one."
fi

# a clean build: objects from another compiler (the host's MinGW) must not be reused
# (with MOD_FILES set the mod is not built here at all: see build-linux-launcher.sh)
rm -rf build/linux
[ -n "$MOD_FILES" ] || rm -rf build/obj build/mz build/res
sh tools/build-linux-launcher.sh

APP=build/AppDir
rm -rf $APP
mkdir -p $APP/usr/bin $APP/usr/lib
cp build/linux/arcana-plusr-launcher $APP/usr/bin/
cp -r build/linux/fonts build/linux/mod build/linux/rollback_logo.png build/linux/arcana_plusr-256.png $APP/usr/bin/
SDL=$(ldd build/linux/arcana-plusr-launcher | sed -n 's/.*libSDL2-2.0.so.0 => \([^ ]*\).*/\1/p')
[ -n "$SDL" ] && cp -L "$SDL" $APP/usr/lib/libSDL2-2.0.so.0
cp assets/icon/arcana_plusr-256.png $APP/arcana-plusr.png
cat > $APP/arcana-plusr.desktop <<EOF
[Desktop Entry]
Type=Application
Name=Arcana Blood +R
Comment=Rollback netcode mod for Million Arthur: Arcana Blood (launcher)
Exec=arcana-plusr-launcher
Icon=arcana-plusr
Categories=Game;
Terminal=false
StartupWMClass=arcana-plusr
EOF
cat > $APP/AppRun <<'EOF'
#!/bin/sh
HERE="$(dirname "$(readlink -f "$0")")"
export LD_LIBRARY_PATH="$HERE/usr/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
exec "$HERE/usr/bin/arcana-plusr-launcher" "$@"
EOF
chmod +x $APP/AppRun $APP/usr/bin/arcana-plusr-launcher

# appimagetool (with its own static runtime: the AppImage needs no FUSE 2 on the player's PC)
TOOL=build/appimagetool-x86_64.AppImage
if [ ! -x $TOOL ]; then
  wget -q -O $TOOL https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-x86_64.AppImage
  chmod +x $TOOL
fi
mkdir -p dist
OUTF=dist/ArcanaBlood-PlusR-x86_64.AppImage
ARCH=x86_64 APPIMAGE_EXTRACT_AND_RUN=1 $TOOL --no-appstream $APP $OUTF
ls -la $OUTF
sha256sum $OUTF
