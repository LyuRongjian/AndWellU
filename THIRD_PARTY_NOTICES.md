# Third-Party Notices

AndWellU is built on Cemu (MPL-2.0) and the SSimco Android port (MPL-2.0). The
following components are included in, linked into, or used to build the Android
APK. Full license texts for the common licenses are in `LICENSES/` and are also
bundled in the APK under `assets/licenses/`.

Kotlin/AndroidX dependency licenses are generated at build time by the
AboutLibraries Gradle plugin and displayed in the in-app **About AndWellU** screen.

## MPL-2.0 components

| Component | Copyright | License | Notes |
|---|---|---|---|
| Cemu | Cemu contributors (Exzap, Petergov, et al.) | MPL-2.0 | Upstream: https://github.com/cemu-project/Cemu |
| SSimco/Cemu Android port | SSimco and contributors | MPL-2.0 | Baseline: https://github.com/SSimco/Cemu |
| AndWellU modifications | AndWellU contributors | MPL-2.0 | Same license as the files they modify |

Modified MPL files remain under MPL-2.0. The complete corresponding source is
published at <https://github.com/LyuRongjian/AndWellU>.

## Native libraries

| Component | License | Use in Android build |
|---|---|---|
| Boost | BSL-1.0 | headers and compiled libraries |
| OpenSSL | Apache-2.0 | TLS for online features |
| curl | curl license | HTTP client |
| zlib | Zlib | compression |
| zstd | BSD-3-Clause | compression |
| libzip | BSD-3-Clause | archive handling |
| libpng | libpng-2.0 | PNG decoding |
| libjpeg-turbo | BSD-3-Clause / IJG | JPEG decoding (via libtiff) |
| libtiff | libtiff license | TIFF decoding |
| liblzma | Public Domain | xz decompression |
| bzip2 | bzip2 license | bzip2 decompression |
| pugixml | MIT | XML parsing |
| rapidjson | MIT | JSON parsing |
| fmt | MIT | formatting |
| glm | MIT | math |
| glslang | BSD-3-Clause and other Khronos licenses | shader compilation |
| libbacktrace | BSD-3-Clause | crash backtraces |
| imgui | MIT | debug UI / overlay |
| cubeb | ISC-style (Mozilla Foundation) | audio output |
| ZArchive | MIT-0 | archive format |
| Vulkan-Headers | Apache-2.0 | Vulkan API headers |
| xbyak_aarch64 | Apache-2.0 | ARM64 JIT assembler |
| libadrenotools | BSD-2-Clause | Android GPU driver loading |
| linkernsbypass | BSD-2-Clause | Android linker namespace hooks |
| ih264d (modified) | Apache-2.0 | H.264 decoding |
| Font Awesome | SIL OFL 1.1 (fonts) / MIT (code) | icons |

`libusb` (LGPL-2.1-or-later) is present in the vcpkg dependency tree but is not
enabled in the Android build (`ENABLE_HIDAPI=OFF`, `ENABLE_NYSHID_LIBUSB=OFF`);
no libusb code is shipped in the APK. `wxWidgets`, `SDL3`, and `dbus` are also
disabled on Android.

## Runtime libraries inside the APK

| File | License |
|---|---|
| `lib/arm64-v8a/libAndWellUAndroid.so` | MPL-2.0 plus the native libraries above linked into it |
| `lib/arm64-v8a/libc++_shared.so` | Apache-2.0 with LLVM exception |
| `lib/*/libandroidx.graphics.path.so` | Apache-2.0 |
| `lib/*/libdatastore_shared_counter.so` | Apache-2.0 |
| `lib/arm64-v8a/libfile_redirect_hook.so` | BSD-2-Clause (linkernsbypass) |
| `lib/arm64-v8a/libgsl_alloc_hook.so` | BSD-2-Clause (linkernsbypass) |
| `lib/arm64-v8a/libhook_impl.so` | BSD-2-Clause (linkernsbypass) |
| `lib/arm64-v8a/libmain_hook.so` | BSD-2-Clause (linkernsbypass) |

## Nintendo

AndWellU ships no Nintendo firmware, title keys, or game data. Wii and Wii U are
trademarks of Nintendo. AndWellU is not affiliated with Nintendo.
