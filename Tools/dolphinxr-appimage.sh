#!/bin/bash
# Builds the DolphinVR Redux Linux AppImage from a checkout. See docs/DolphinXR-Updates.md, "The
# Linux AppImage": made for Ubuntu 22.04 (glibc 2.35), with GCC 12, Qt 6.8.3 from aqtinstall, CMake
# 3.25 or newer and linuxdeploy with its Qt plugin.
#
# Usage: Tools/dolphinxr-appimage.sh <version>
# Environment (defaults in brackets):
#   QT_DIR      Qt's gcc_64 directory [~/Qt/6.8.3/gcc_64]
#   TOOLS_DIR   linuxdeploy-x86_64.AppImage and linuxdeploy-plugin-qt-x86_64.AppImage [~/tools]
#   BUILD_DIR   CMake build directory [build]
#   OUT_DIR     where the AppImage goes [~/release]
set -e
VERSION=${1:?usage: $0 <version>}
SRC=$(cd "$(dirname "$0")/.." && pwd)
QT_DIR=${QT_DIR:-$HOME/Qt/6.8.3/gcc_64}
TOOLS_DIR=${TOOLS_DIR:-$HOME/tools}
BUILD_DIR=${BUILD_DIR:-build}
OUT_DIR=${OUT_DIR:-$HOME/release}
cd "$SRC"

if [ ! -f "$BUILD_DIR/build.ninja" ]; then
  # Bundled libraries, so the AppImage needs little of the host; no frame dumps (FFmpeg).
  cmake -S . -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER=gcc-12 -DCMAKE_CXX_COMPILER=g++-12 \
    -DCMAKE_PREFIX_PATH="$QT_DIR" -DCMAKE_INSTALL_PREFIX=/usr \
    -DENABLE_VR=ON -DENABLE_VULKAN=ON \
    -DUSE_SYSTEM_LIBS=OFF -DENCODE_FRAMEDUMPS=OFF -DENABLE_LLVM=OFF
fi
cmake --build "$BUILD_DIR" --target dolphin-emu -j "$(nproc)"

# Sys goes next to the binary: on Linux Dolphin takes <executable's folder>/Sys before its data
# directory.
APPDIR=$(mktemp -d)/AppDir
mkdir -p "$APPDIR/usr/bin" "$APPDIR/usr/share/applications" \
  "$APPDIR/usr/share/icons/hicolor/256x256/apps" "$APPDIR/usr/share/icons/hicolor/scalable/apps" \
  "$APPDIR/usr/share/doc/dolphin-emu"
cp "$BUILD_DIR/Binaries/dolphin-emu" "$APPDIR/usr/bin/"
cp -r Data/Sys "$APPDIR/usr/bin/Sys"
cp Data/dolphin-emu.png "$APPDIR/usr/share/icons/hicolor/256x256/apps/dolphin-emu.png"
cp Data/dolphin-emu.svg "$APPDIR/usr/share/icons/hicolor/scalable/apps/dolphin-emu.svg"
cp COPYING "$APPDIR/usr/share/doc/dolphin-emu/"
cp -r LICENSES "$APPDIR/usr/share/doc/dolphin-emu/Licenses"
cat > "$APPDIR/usr/share/applications/dolphin-emu.desktop" <<'EOF'
[Desktop Entry]
Version=1.0
Icon=dolphin-emu
Exec=dolphin-emu
Terminal=false
Type=Application
Categories=Game;Emulator;
Name=DolphinVR Redux
GenericName=Wii/GameCube Emulator
Comment=A Wii/GameCube emulator with OpenXR VR
EOF

# Dolphin forces Qt's xcb platform (Main.cpp): the xcb plugin is the one it needs.
export PATH="$TOOLS_DIR:$PATH"
export QMAKE="$QT_DIR/bin/qmake"
export LD_LIBRARY_PATH="$QT_DIR/lib"
export APPIMAGE_EXTRACT_AND_RUN=1
export EXTRA_QT_MODULES="svg"
export EXTRA_PLATFORM_PLUGINS="libqxcb.so"
export LINUXDEPLOY_OUTPUT_VERSION="$VERSION"
mkdir -p "$OUT_DIR"
cd "$OUT_DIR"
rm -f DolphinVR_Redux-*.AppImage
linuxdeploy-x86_64.AppImage --appdir "$APPDIR" -e "$APPDIR/usr/bin/dolphin-emu" \
  -d "$APPDIR/usr/share/applications/dolphin-emu.desktop" \
  -i "$APPDIR/usr/share/icons/hicolor/256x256/apps/dolphin-emu.png" --plugin qt --output appimage
mv DolphinVR_Redux-*.AppImage "DolphinVR-Redux-$VERSION-Linux-x86_64.AppImage"
# The newest glibc symbol it needs: the oldest distributions it runs on.
find "$APPDIR/usr" -type f \( -name '*.so*' -o -name dolphin-emu \) -exec objdump -T {} + 2>/dev/null |
  grep -oE 'GLIBC_[0-9.]+' | sort -V | uniq | tail -1
ls -la "$OUT_DIR/DolphinVR-Redux-$VERSION-Linux-x86_64.AppImage"
