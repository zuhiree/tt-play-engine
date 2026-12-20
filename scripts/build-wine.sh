#!/usr/bin/env bash
# Builds Wine (Valve Proton source, GameNative's Android build scripts) for Android, ARM64EC.
# Usage: build-wine.sh <proton source dir> <directory with TT Play wine patches>
# Output: $HOME/compiled-files-aarch64/{bin,lib,share}
set -euo pipefail

SRC="$1"
PATCHES="$2"
STEP="build-scripts/build-step-arm64ec.sh"

cd "$SRC"

if [ ! -f configure ]; then
  echo "==> autogen"
  bash autogen.sh
fi
if [ ! -d wine-tools ]; then
  echo "==> wine-tools (build-machine helpers)"
  bash build-scripts/build-step0.sh
fi

echo "==> TT Play build options: Wayland display driver on (our own display server, TT Display)"
sed -i 's/--without-wayland/--with-wayland/' "$STEP"
grep -q -- "--with-wayland" "$STEP"
# The build machine's wayland-scanner generates the protocol code (the one in the Android
# libraries is an Android program and can't run here).
export WAYLAND_SCANNER=/usr/bin/wayland-scanner

echo "==> android_sysvshm"
bash "$STEP" --build-sysvshm
echo "==> ntsync-android"
bash "$STEP" --build-ntsync-android
echo "==> configure (also applies GameNative's Android patches)"
bash "$STEP" --configure

echo "==> TT Play patches"
for p in "$PATCHES"/*.patch; do
  [ -e "$p" ] || continue
  if git apply --reverse --check "$p" 2>/dev/null; then
    echo "already applied: $(basename "$p")"
  else
    git apply --verbose "$p"
  fi
done

echo "==> build"
bash "$STEP" --build
echo "==> install"
bash "$STEP" --install
echo "WINE_BUILD_OK"
