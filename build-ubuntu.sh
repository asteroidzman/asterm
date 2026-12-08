#!/usr/bin/env bash
# Build asterm on Ubuntu (24.04+) / Debian.
#
#   ./build-ubuntu.sh            install deps and build
#   ./build-ubuntu.sh --install  also `sudo make install`
#
# asterm needs a few staging protocols (cursor-shape, ext-background-effect)
# that older distro wayland-protocols packages lack; when the system copy is
# missing them, a newer wayland-protocols source tree is fetched into build/
# and used for code generation only.
set -euo pipefail

cd "$(dirname "$0")"

WLP_VERSION=1.50
INSTALL=0
[[ "${1:-}" == "--install" ]] && INSTALL=1

SUDO=sudo
[[ $EUID -eq 0 ]] && SUDO=

echo ">> installing build dependencies"
$SUDO apt-get update
$SUDO apt-get install -y --no-install-recommends \
    build-essential pkg-config ca-certificates curl xz-utils \
    libwayland-dev wayland-protocols libxkbcommon-dev \
    libvulkan-dev glslc \
    libfreetype-dev libharfbuzz-dev libfontconfig-dev \
    libpng-dev libjpeg-dev zlib1g-dev \
    libmpv-dev libegl-dev

WLP="$(pkg-config --variable=pkgdatadir wayland-protocols)"
need=(stable/xdg-shell/xdg-shell.xml
      unstable/xdg-decoration/xdg-decoration-unstable-v1.xml
      staging/cursor-shape/cursor-shape-v1.xml
      unstable/tablet/tablet-unstable-v2.xml
      staging/ext-background-effect/ext-background-effect-v1.xml)
missing=0
for p in "${need[@]}"; do [[ -f "$WLP/$p" ]] || missing=1; done

if (( missing )); then
    dir="build/wayland-protocols-$WLP_VERSION"
    if [[ ! -d "$dir" ]]; then
        echo ">> system wayland-protocols too old; fetching $WLP_VERSION"
        mkdir -p build
        curl -fsSL "https://gitlab.freedesktop.org/wayland/wayland-protocols/-/releases/$WLP_VERSION/downloads/wayland-protocols-$WLP_VERSION.tar.xz" \
            | tar -xJ -C build
    fi
    WLP="$PWD/$dir"
    for p in "${need[@]}"; do
        [[ -f "$WLP/$p" ]] || { echo "error: $p not found in $WLP" >&2; exit 1; }
    done
fi

echo ">> building"
# -march=native is the Makefile default; override CFLAGS for a portable binary.
make -j"$(nproc)" WLP="$WLP"

if (( INSTALL )); then
    echo ">> installing"
    $SUDO make install WLP="$WLP"
fi

echo ">> done: ./asterm"
