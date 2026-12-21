#!/usr/bin/env bash
# Packages two things after Wine is built:
#
#  1. runtime-android.tar.zst  - the extra Android libraries Wine needs on the phone to show
#     windows (through TT Play's own display server, TT Display), to draw 3D (TT Vulkan,
#     TT Play's own libvulkan.so.1) and to draw text:
#     Wayland client, xkbcommon, FreeType and what they need. Android itself provides the
#     rest (libc, libm, Vulkan ...). Each library's license is packed next to it.
#
#  2. ttdisplay-devkit.tar.zst - what the TT Play app build needs to compile TT Display:
#     libwayland-server headers and library, and the server code for the extra Wayland
#     protocols Wine uses (xdg-shell, viewporter, pointer constraints, relative pointer),
#     generated from the copies in Wine's source.
#
# Usage: package-runtime.sh <termux usr dir> <wine install dir> <android ndk dir> <workspace>
set -euo pipefail

TFS="$1"
WINE="$2"
NDK="$3"
WS="$4"

TC="$NDK/toolchains/llvm/prebuilt/linux-x86_64"
CC="$TC/bin/aarch64-linux-android28-clang"
READELF="$TC/bin/llvm-readelf"
SYSLIBS="$TC/sysroot/usr/lib/aarch64-linux-android/28"
UNIXLIBS="$WINE/lib/wine/aarch64-unix"

OUT="$WS/runtime-out"
DK="$WS/devkit-out"
rm -rf "$OUT" "$DK"
mkdir -p "$OUT/lib" "$OUT/licenses" "$DK/include" "$DK/lib" "$DK/protocol" "$DK/licenses"

needed_of() { "$READELF" -d "$1" | sed -n 's/.*(NEEDED).*\[\(.*\)\].*/\1/p'; }

# Which Termux package (share/doc/<name>) holds the license of a library.
license_pkg() {
  case "$1" in
    libwayland-*) echo libwayland ;;
    libffi.so*) echo libffi ;;
    libxkbcommon*) echo libxkbcommon ;;
    libfreetype*) echo freetype ;;
    libpng*) echo libpng ;;
    libz.so*) echo zlib ;;
    libbz2*) echo libbz2 ;;
    libbrotli*) echo brotli ;;
    libandroid-*) echo "${1%%.so*}" ;;
    libasound*) echo alsa-lib ;;
    *) echo "" ;;
  esac
}

copy_license() {
  local pkg="$1" dest="$2"
  [ -d "$dest/$pkg" ] && return 0
  if [ ! -d "$TFS/share/doc/$pkg" ]; then
    echo "ERROR: no license files for package $pkg" >&2
    exit 1
  fi
  mkdir -p "$dest/$pkg"
  cp -L "$TFS/share/doc/$pkg"/* "$dest/$pkg/" 2>/dev/null || true
}

# ---------------------------------------------------------------- 1. runtime libraries
echo "== Our stand-in for libxkbregistry (avoids shipping libxml2 + ICU)"
"$CC" -O2 -fPIC -shared -Wl,-soname,libxkbregistry.so -Wl,-z,max-page-size=16384 \
  -o "$OUT/lib/libxkbregistry.so" "$WS/runtime/xkbregistry-stub.c"

echo "== TT Audio ALSA plugin (Wine's sound goes to the TT Play app)"
"$CC" -O2 -fPIC -DPIC -shared -Wall -Wl,-soname,libasound_module_pcm_ttplay.so -Wl,-z,max-page-size=16384 \
  -I"$WS/runtime" -idirafter "$TFS/include" \
  -o "$OUT/lib/libasound_module_pcm_ttplay.so" "$WS/runtime/ttaudio-alsa.c" \
  -L"$TFS/lib" -lasound
# (symbol lists go through a file: "grep -q" in a pipe can stop readelf early and fail the step)
"$READELF" --dyn-syms "$OUT/lib/libasound_module_pcm_ttplay.so" > "$WS/syms-ttaudio.txt"
grep -q "_snd_pcm_ttplay_open_dlsym_pcm_001" "$WS/syms-ttaudio.txt"

echo "== TT Vulkan (libvulkan.so.1): Vulkan for Wine and DXVK on the phone's own GPU driver"
VKH="${VULKAN_HEADERS:-$WS/vulkan-headers/include}"
test -f "$VKH/vulkan/vulkan_core.h"
"$CC" -O2 -fPIC -shared -Wall -Wno-unused-parameter -Wno-missing-field-initializers -fvisibility=hidden \
  -Wl,-soname,libvulkan.so.1 -Wl,-z,max-page-size=16384 -Wl,--no-undefined \
  -I"$WS/runtime/ttvulkan" -I"$VKH" -idirafter "$TFS/include" \
  -o "$OUT/lib/libvulkan.so.1" "$WS"/runtime/ttvulkan/ttvk_*.c \
  -L"$TFS/lib" -lwayland-client -landroid -ldl -llog
"$READELF" --dyn-syms "$OUT/lib/libvulkan.so.1" > "$WS/syms-ttvulkan.txt"
grep -q " vkGetInstanceProcAddr" "$WS/syms-ttvulkan.txt"
mkdir -p "$OUT/licenses/ttvulkan"
cp "$WS/runtime/ttvulkan/LICENSE" "$OUT/licenses/ttvulkan/LICENSE"
cp "$WS/runtime/ttvulkan/bcdec-LICENSE.txt" "$OUT/licenses/ttvulkan/bcdec-LICENSE.txt"

declare -A SEEN=()
SHIPPED=()

add_lib() {
  local soname="$1" src real pkg dep
  [ -n "${SEEN[$soname]:-}" ] && return 0
  SEEN[$soname]=1
  # Android provides it
  if [ -e "$SYSLIBS/$soname" ]; then return 0; fi
  # Part of Wine itself
  if [ -e "$UNIXLIBS/$soname" ] || [ -e "$WINE/lib/$soname" ]; then return 0; fi
  # Already in the runtime (our stand-in)
  if [ -e "$OUT/lib/$soname" ]; then
    for dep in $(needed_of "$OUT/lib/$soname"); do add_lib "$dep"; done
    return 0
  fi
  src="$TFS/lib/$soname"
  if [ ! -e "$src" ]; then
    echo "ERROR: $soname is needed but was not found" >&2
    exit 1
  fi
  real="$(readlink -f "$src")"
  cp "$real" "$OUT/lib/$soname"
  chmod 755 "$OUT/lib/$soname"
  SHIPPED+=("$soname")
  pkg="$(license_pkg "$soname")"
  if [ -z "$pkg" ]; then
    echo "ERROR: unknown license for $soname - add it to license_pkg" >&2
    exit 1
  fi
  copy_license "$pkg" "$OUT/licenses"
  for dep in $(needed_of "$real"); do add_lib "$dep"; done
}

ROOT="$UNIXLIBS/winewayland.so"
if [ ! -e "$ROOT" ]; then
  echo "ERROR: Wine was built without its Wayland display driver (winewayland.so missing)" >&2
  exit 1
fi
echo "== winewayland.so needs:"
needed_of "$ROOT"
for dep in $(needed_of "$ROOT"); do add_lib "$dep"; done
# Sound: Wine's ALSA driver and our plugin need libasound.
SOUND_ROOT="$UNIXLIBS/winealsa.so"
if [ ! -e "$SOUND_ROOT" ]; then
  echo "ERROR: Wine was built without its ALSA sound driver (winealsa.so missing)" >&2
  exit 1
fi
echo "== winealsa.so needs:"
needed_of "$SOUND_ROOT"
for dep in $(needed_of "$SOUND_ROOT"); do add_lib "$dep"; done
for dep in $(needed_of "$OUT/lib/libasound_module_pcm_ttplay.so"); do add_lib "$dep"; done
for dep in $(needed_of "$OUT/lib/libvulkan.so.1"); do add_lib "$dep"; done
# Loaded by Wine at run time (not linked): FreeType draws all text in Windows programs.
add_lib libfreetype.so

{
  echo "TT Play runtime libraries for Wine on Android"
  echo "Built from Termux packages (termux-on-gha build by GameNative); licenses in licenses/."
  echo "libxkbregistry.so is TT Play's own small stand-in (runtime/xkbregistry-stub.c)."
  echo "libasound_module_pcm_ttplay.so is TT Play's own sound plugin (runtime/ttaudio-alsa.c)."
  echo "libvulkan.so.1 is TT Vulkan, TT Play's own Vulkan helper (runtime/ttvulkan, MIT; BC decoding by bcdec, MIT/Unlicense)."
  echo
  echo "Files:"
  for f in "${SHIPPED[@]}"; do echo "  $f  (license: licenses/$(license_pkg "$f"))"; done
  echo "  libxkbregistry.so  (TT Play)"
  echo "  libasound_module_pcm_ttplay.so  (TT Play)"
  echo "  libvulkan.so.1  (TT Play, licenses/ttvulkan)"
} > "$OUT/RUNTIME.txt"

echo "== Runtime libraries"
ls -la "$OUT/lib"
cat "$OUT/RUNTIME.txt"
tar -C "$OUT" -I 'zstd -19 -T0' -cf "$WS/runtime-android.tar.zst" lib licenses RUNTIME.txt
ls -la "$WS/runtime-android.tar.zst"

# ---------------------------------------------------------------- 2. TT Display devkit
echo "== TT Display devkit"
for h in wayland-server.h wayland-server-core.h wayland-server-protocol.h wayland-util.h wayland-version.h; do
  cp "$TFS/include/$h" "$DK/include/"
done
for l in libwayland-server.so libffi.so libandroid-support.so; do
  cp "$(readlink -f "$TFS/lib/$l")" "$DK/lib/$l"
  chmod 755 "$DK/lib/$l"
  echo "$l needs: $(needed_of "$DK/lib/$l" | tr '\n' ' ')"
done
for pkg in libwayland libffi libandroid-support; do copy_license "$pkg" "$DK/licenses"; done

SCANNER="$(command -v wayland-scanner)"
"$SCANNER" --version || true
for p in xdg-shell viewporter pointer-constraints-unstable-v1 relative-pointer-unstable-v1; do
  xml="$WS/proton/dlls/winewayland.drv/$p.xml"
  cp "$xml" "$DK/protocol/"
  "$SCANNER" server-header "$xml" "$DK/protocol/$p-server-protocol.h"
  "$SCANNER" private-code "$xml" "$DK/protocol/$p-protocol.c"
done
grep -h "^#define WAYLAND_VERSION " "$DK/include/wayland-version.h" || true

tar -C "$DK" -I 'zstd -19 -T0' -cf "$WS/ttdisplay-devkit.tar.zst" include lib protocol licenses
ls -la "$WS/ttdisplay-devkit.tar.zst"
tar -tf "$WS/ttdisplay-devkit.tar.zst" --use-compress-program=unzstd
