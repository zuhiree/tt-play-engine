#!/usr/bin/env bash
# Builds FEX (MIT License, github.com/FEX-Emu/FEX) as Windows DLLs for Wine on ARM:
#   libarm64ecfex.dll  translates 64-bit x86 programs (ARM64EC)
#   libwow64fex.dll    translates 32-bit x86 programs (WOW64)
# Same CMake settings as FEX's own "Wine DLL artifacts" workflow.
# Usage: build-fex.sh <fex source> <llvm-mingw bin dir> <output dir>
set -euo pipefail

SRC="$1"
MINGW_BIN="$2"
OUT="$3"
export PATH="$MINGW_BIN:$PATH"
mkdir -p "$OUT"

for target in arm64ec wow64; do
  case "$target" in
    arm64ec) triple=arm64ec-w64-mingw32 ;;
    wow64)   triple=aarch64-w64-mingw32 ;;
  esac
  echo "==> FEX $target ($triple)"
  cmake -S "$SRC" -B "$SRC/build_$target" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$SRC/Data/CMake/toolchain_mingw.cmake" \
    -DMINGW_TRIPLE="$triple" \
    -DCMAKE_INSTALL_PREFIX=/usr \
    -DCMAKE_INSTALL_LIBDIR=/usr/lib/wine/aarch64-windows \
    -DENABLE_LTO=False -DENABLE_ASSERTIONS=False -DENABLE_JEMALLOC_GLIBC_ALLOC=False \
    -DBUILD_TESTING=False -DTUNE_ARCH=generic -DTUNE_CPU=none -DRANGES_NATIVE=OFF
  cmake --build "$SRC/build_$target"
  DESTDIR="$SRC/install" cmake --build "$SRC/build_$target" -t install
done

cp "$SRC"/install/usr/lib/wine/aarch64-windows/lib*.dll "$OUT/"
cp "$SRC/LICENSE" "$OUT/FEX-LICENSE.txt"
ls -la "$OUT"
test -f "$OUT/libarm64ecfex.dll" && test -f "$OUT/libwow64fex.dll"
echo "FEX_BUILD_OK"
