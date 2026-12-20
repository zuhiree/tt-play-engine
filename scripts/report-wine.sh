#!/usr/bin/env bash
# Lists what the built Wine needs from the phone: shared libraries each Unix-side file
# links to, and which of them Android itself does not provide (those TT Play must ship).
# Usage: report-wine.sh <wine install dir> <android ndk dir>
set -uo pipefail

TREE="$1"
NDK="$2"
READELF="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-readelf"
SYSROOT_LIBS="$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/28"

echo "== Size"
du -sh "$TREE"/bin "$TREE"/lib "$TREE"/share 2>/dev/null

echo "== Unix-side files"
find "$TREE" -type f \( -name '*.so' -o -name wine -o -name wine-preloader -o -name wineserver \) | sort | sed "s#$TREE/##"

echo "== Libraries needed (all Unix-side files)"
needed=$(find "$TREE" -type f \( -name '*.so' -o -name wine -o -name wine-preloader -o -name wineserver \) \
  -exec "$READELF" -d {} \; 2>/dev/null | grep NEEDED | sed -E 's/.*\[(.*)\].*/\1/' | sort -u)
echo "$needed"

echo "== Not part of Android (must be shipped by TT Play)"
for lib in $needed; do
  if [ -e "$SYSROOT_LIBS/$lib" ] || [ -e "$SYSROOT_LIBS/${lib%.so}.so" ]; then continue; fi
  case "$lib" in libc.so|libm.so|libdl.so|liblog.so|libandroid.so|libvulkan.so|libEGL.so|libGLESv2.so|libz.so|libaaudio.so|libOpenSLES.so|libmediandk.so) continue ;; esac
  if find "$TREE" -name "$lib" | grep -q .; then continue; fi
  echo "$lib"
done

echo "== RUNPATH of the core files"
for f in "$TREE/lib/wine/aarch64-unix/ntdll.so" "$TREE/bin/wineserver" "$TREE/lib/wine/aarch64-unix/wine"; do
  [ -e "$f" ] && echo "$(basename "$f"): $("$READELF" -d "$f" | grep -E 'RUNPATH|RPATH' | sed -E 's/.*\[(.*)\].*/\1/')"
done
