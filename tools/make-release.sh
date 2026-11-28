#!/bin/sh
# Builds a release in dist/:
#   ArcanaBlood-PlusR-v<version>-Setup.exe   installer
#   ArcanaBlood-PlusR-v<version>.zip         the same files in one folder (unzip anywhere, start
#                                            "Arcana Blood +R.exe"); the v0.1.0 launcher's updater
#                                            also takes this zip (first .zip of the release)
#   ArcanaBlood-PlusR-v<version>-files.tar   the same files, flat: what the launcher's updater
#                                            (build 120+) downloads; GitHub's asset digest checks it
#   ArcanaBlood-PlusR-x86_64.AppImage        build 145: the Linux launcher with the same mod files
#                                            (tools/make-appimage.sh); the Linux launcher's updater
#                                            takes it, so the name has no version in it
#   SHA256SUMS.txt
# Upload all of them to the GitHub release, the zip FIRST (older updaters take the first .zip).
# Needs: MinGW-w64 (i686), zip, tar, nsis (apt install g++-mingw-w64-i686 zip nsis), and for the
# AppImage podman or docker (or running this in Ubuntu 22.04 itself). NO_APPIMAGE=1 skips it.
# The version comes from src/mod/version.h (MOD_VERSION, MOD_BUILD).
set -e
cd "$(dirname "$0")/.."
VER=$(sed -n 's/^#define MOD_VERSION "\(.*\)"/\1/p' src/mod/version.h)
BUILD=$(sed -n 's/^#define MOD_BUILD \([0-9]*\).*/\1/p' src/mod/version.h)
[ -n "$VER" ] && [ -n "$BUILD" ] || { echo "no MOD_VERSION / MOD_BUILD in src/mod/version.h"; exit 1; }
VNUM=$(echo "$VER" | sed 's/-.*//')
NAME="ArcanaBlood-PlusR-v$VER"
sh build.sh > /dev/null
rm -rf "dist/$NAME" "dist/$NAME.zip" "dist/$NAME-files.tar" "dist/$NAME-Setup.exe" dist/SHA256SUMS.txt dist/ArcanaBlood-PlusR-x86_64.AppImage
D="dist/$NAME/Arcana Blood +R"
mkdir -p "$D/fonts"
cp "build/ArcanaPlusR/Arcana Blood +R.exe" build/ArcanaPlusR/arcana_rollback.dll build/ArcanaPlusR/dinput8.dll \
   assets/rollback_logo.png config/rollback.ini "$D/"
cp fonts/* "$D/fonts/"
# Windows line endings for the text files players open
sed 's/\r*$/\r/' config/README.txt > "$D/README.txt"
sed 's/\r*$/\r/' LICENSE > "$D/LICENSE.txt"
sed -i 's/\r*$/\r/' "$D/rollback.ini"
(cd "dist/$NAME" && zip -qr "../$NAME.zip" "Arcana Blood +R")
# plain ustar, flat names, fixed owner and time, so the updater can read it without tar.exe
(cd "$D" && tar --format=ustar --owner=0 --group=0 --numeric-owner --mtime=@0 --sort=name -cf "../../$NAME-files.tar" \
   "Arcana Blood +R.exe" arcana_rollback.dll dinput8.dll rollback_logo.png rollback.ini README.txt LICENSE.txt fonts)
makensis -V2 -DVERSION="$VER" -DVERSION_RC="$VNUM.$BUILD" -DICON="$(pwd)/assets/icon/arcana_plusr.ico" -DSRC="$(pwd)/$D" -DOUT="$(pwd)/dist/$NAME-Setup.exe" installer/installer.nsi
# build 145: the Linux AppImage, with exactly these mod files
APPIMG=""
if [ "$NO_APPIMAGE" != 1 ]; then
  if grep -q 'VERSION_ID="22.04"' /etc/os-release 2>/dev/null && [ "$(id -u)" = 0 ]; then MOD_FILES="$D" sh tools/make-appimage.sh
  elif command -v podman >/dev/null; then MOD_FILES="$D" sh tools/build-appimage.sh
  elif command -v docker >/dev/null; then CONTAINER=docker MOD_FILES="$D" sh tools/build-appimage.sh
  else echo "No podman or docker: no AppImage in this release (NO_APPIMAGE=1 hides this)."; fi
  [ -f dist/ArcanaBlood-PlusR-x86_64.AppImage ] && APPIMG=ArcanaBlood-PlusR-x86_64.AppImage
fi
(cd dist && sha256sum "$NAME-Setup.exe" "$NAME.zip" "$NAME-files.tar" $APPIMG > SHA256SUMS.txt)
ls -la "dist/$NAME.zip" "dist/$NAME-files.tar" "dist/$NAME-Setup.exe" ${APPIMG:+dist/$APPIMG}
cat dist/SHA256SUMS.txt
