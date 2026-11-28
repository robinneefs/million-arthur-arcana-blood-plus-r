#!/bin/sh
# Builds the Linux AppImage in an Ubuntu 22.04 container (build 143), so it runs on Ubuntu
# 22.04 and newer, Debian 12, Fedora, Arch, SteamOS and the like.
# Needs podman (or docker: CONTAINER=docker sh tools/build-appimage.sh).
# The result lands in dist/ of this folder. MOD_FILES=<folder inside this repo> passes the mod
# files through (see build-linux-launcher.sh).
set -e
cd "$(dirname "$0")/.."
CONTAINER=${CONTAINER:-podman}
exec $CONTAINER run --rm -v "$(pwd)":/src:Z -w /src -e MOD_FILES="$MOD_FILES" docker.io/library/ubuntu:22.04 sh tools/make-appimage.sh
