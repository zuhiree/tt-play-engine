# TT Play engine – sources and licenses

Everything in the engine release is built from source by this repository's GitHub Actions.

| Part | Source | License | Changes by TT Play |
|---|---|---|---|
| Wine (Valve Proton 11.0-3, with GameNative's Android build scripts and Android patches) | https://github.com/GameNative/proton-wine (branch `proton_11.0-3`), based on https://github.com/ValveSoftware/wine | LGPL-2.1 | Patches in [`patches/wine`](patches/wine) |
| ntsync-android (userspace sync for Wine on Android) | https://github.com/GameNative/ntsync-android (`v0.2.0`) | LGPL-2.1 | none |
| FEX (x86 → ARM translation, as Windows DLLs) | https://github.com/FEX-Emu/FEX | MIT | none |
| Box64 (x86-64 → ARM translation, used by the app) | https://github.com/ptitSeb/box64 | MIT | Android seccomp patch, kept in the app repository build |
| Android libraries for Wine's display, fonts and sound (Wayland client, xkbcommon, FreeType, libpng, zlib, bzip2, brotli, alsa-lib, libffi, libandroid-support) | Termux packages, built by https://github.com/GameNative/termux-on-gha | MIT / FreeType / zlib / BSD / LGPL-2.1 (alsa-lib) / Apache-2.0 – each licence is packed in `runtime-android.tar.zst` under `licenses/` | none |
| `libxkbregistry.so` stand-in | [`runtime/xkbregistry-stub.c`](runtime/xkbregistry-stub.c) | MIT (TT Play) | – |
| TT Audio ALSA plugin (Wine's sound → the TT Play app) | [`runtime/ttaudio-alsa.c`](runtime/ttaudio-alsa.c) | MIT (TT Play) | – |
| TT Vulkan (`libvulkan.so.1`: Wayland presenting, BC texture decoding, 32-bit memory maps and feature reporting for phone GPUs) | [`runtime/ttvulkan`](runtime/ttvulkan) | MIT (TT Play) | – |
| bcdec (BC1–BC7 texture decoder, inside TT Vulkan) | https://github.com/iOrange/bcdec (v0.985) | MIT or Unlicense ([`bcdec-LICENSE.txt`](runtime/ttvulkan/bcdec-LICENSE.txt)) | none |
| DXVK 1.10.3 and 2.7.1 (Direct3D 9/10/11 → Vulkan) | https://github.com/doitsujin/dxvk – official release files, checked by SHA-256 | zlib/libpng (`dxvk/LICENSE.txt` in `dxvk.tar.zst`) | none |
| Windows test programs | [`tests/`](tests) | MIT (TT Play) | – |

Build-time only (not shipped): Khronos Vulkan headers v1.4.309 (https://github.com/KhronosGroup/Vulkan-Headers, Apache-2.0/MIT), Android NDK r27d, llvm-mingw 20250920 (https://github.com/bylaws/llvm-mingw),
Termux-built Android libraries used to compile Wine (https://github.com/GameNative/termux-on-gha).

## Wine patches

| Patch | Origin | What it does |
|---|---|---|
| `0001-ntdll-arm64ec-code-map-47bit-on-39bit-host.patch` | The412Banner/proton-wine, commit d4c9ffa7 (LGPL-2.1) | On phones whose kernel uses a 39-bit address space, Wine's ARM64EC code map only covered 2^39, so a pointer above that crashed the game during error handling. Sizes the map for 47-bit addresses. |
| `0002-win32u-font-fallbacks-without-fontconfig.patch` | TT Play | Wine built with fontconfig but run without it called a NULL fontconfig function while looking for fallback fonts, so the desktop window was never created. Skips fontconfig there when it isn't loaded, like every other fontconfig path. |

The full corresponding source of every LGPL part is the upstream repository at the listed branch plus the
patches in this repository.
