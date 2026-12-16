<p align="center">
  <img src="https://cdn.jsdelivr.net/gh/LyuRongjian/AndWellU@main/docs/images/icon.png" width="128" height="128" alt="AndWellU logo">
</p>

<h1 align="center">AndWellU</h1>

---

<p align="center"><strong>在 Android 上玩 Wii U 游戏，像掌机一样顺手。</strong></p>

<p align="center">一个基于 Cemu 的独立 Android Wii U 模拟器：AArch64 动态重编译、Vulkan 渲染、触屏虚拟手柄，开箱即用。</p>

<p align="center">
  <a href="LICENSE.txt"><img alt="License" src="https://img.shields.io/badge/license-MPL--2.0-green?style=flat-square"></a>
  <img alt="Platform" src="https://img.shields.io/badge/platform-Android%209%2B-3DDC84?style=flat-square">
  <img alt="ABI" src="https://img.shields.io/badge/ABI-arm64--v8a%20%7C%20x86__64-informational?style=flat-square">
  <img alt="Status" src="https://img.shields.io/badge/status-early%20development-orange?style=flat-square">
</p>

## About

AndWellU is an experimental Android port of the [Cemu](https://github.com/cemu-project/Cemu) Wii U emulator, rebuilt as a standalone Android Studio project with no external package-manager dependencies.

> **Status:** early development. Only debug builds are produced at the moment; stability and game compatibility vary.

## Highlights

- Runs on-device (arm64-v8a) and on x86_64 hosts/emulators
- PPC (Espresso) recompiler for AArch64 hosts, using the IML optimizer and register allocator from Cemu's JIT
- High-level emulation (HLE) — no decrypted console content or keys are required or included
- Fully vendored third-party sources under `dependencies/` — no vcpkg, no Conan, one Gradle/CMake invocation builds everything
- TLS/crypto stack pinned to [BoringSSL](https://boringssl.googlesource.com/boringssl) (commit recorded in `dependencies/boringssl/PIN.txt`)

## Requirements

- Android Studio (or plain Gradle) with **JDK 17+**
- Android SDK: compileSdk 36, minSdk 28 (Android 9.0+)
- **NDK r29** (`29.0.14206865`) and **CMake 3.31+** (developed with 4.x)
- Windows only for now: the vendored Boost superproject relies on NTFS junctions

## Building

```bash
git clone https://github.com/LyuRongjian/AndWellU.git
cd AndWellU

# Windows: recreate the Boost header junctions skipped by git (see .gitignore)
powershell -ExecutionPolicy Bypass -File tools\recreate-boost-junctions.ps1

gradlew assembleDebug
```

The debug APK is written to `app/build/outputs/apk/debug/app-debug.apk` and covers both configured ABIs (`arm64-v8a`, `x86_64`).

To build a single ABI only, add `-PabiFilters=arm64-v8a` or edit `app/build.gradle.kts`.

## Project layout

```
app/                 Android Gradle module (JNI shell, Kotlin UI)
src/                 C++ engine (Cemu core, rebranded; CMake root is CMakeLists.txt)
  Cafe/              Wii U hardware emulation (Espresso PPC, Latte GPU, ...)
  Cemu/              Emulator components, config, napi services
dependencies/        Vendored third-party sources (boost, boringssl, curl, fmt, glm,
                     glslang, ih264d, imgui, libadrenotools, libpng, libzip, pugixml,
                     rapidjson, stb, xbyak_aarch64, ZArchive, zstd, ...)
tools/               Helper scripts (e.g. recreate-boost-junctions.ps1)
NOTICE.md            Attribution and fork history (please read)
THIRD_PARTY_NOTICES.md
```

## Vendored dependencies

All third-party code is committed directly in this repository so that a plain `gradlew` build works offline:

- **Boost 1.89** — trimmed to the dependency closure of 13 enabled libraries (63 libs incl. transitive); per-library header junctions are created by `tools/recreate-boost-junctions.ps1`
- **BoringSSL** — pinned to `e03ce00244c9e38f60a52245d3c8a4e4669780ea` (`dependencies/boringssl/PIN.txt`); generates its tables at build time, no Go or Perl needed
- **curl** — built against the vendored BoringSSL with `OPENSSL_IS_BORINGSSL` auto-detection; tests/docs/examples removed
- Everything else (fmt, glm, glslang, imgui, libpng, libzip, pugixml, rapidjson, stb, zstd, ...) built via `add_subdirectory`

## Acknowledgements

AndWellU is an independent fork of **Cemu** by Exzap, Petergov and contributors, with the Android baseline derived from **SSimco/Cemu**. Both are licensed under the Mozilla Public License 2.0. See [`NOTICE.md`](NOTICE.md) for full attribution.

## License

This project is licensed under the [Mozilla Public License 2.0](LICENSE.txt).

## Disclaimer

AndWellU does not contain or distribute any Wii U console firmware, decryption keys, games, or copyrighted content. "Wii U" is a trademark of Nintendo; this project is not affiliated with or endorsed by Nintendo.
