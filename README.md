<p align="center">
  <img src="https://cdn.jsdelivr.net/gh/LyuRongjian/AndWellU@main/docs/images/icon.png" width="128" height="128" alt="AndWellU logo">
</p>

<h1 align="center">AndWellU</h1>

---

<p align="center"><strong>Play Wii U games on Android, as naturally as a handheld.</strong></p>

<p align="center"><strong>在 Android 上玩 Wii U 游戏，像掌机一样顺手。</strong></p>

<p align="center">A standalone Wii U emulator for Android built on Cemu: AArch64 dynamic recompilation, Vulkan rendering, and an on-screen virtual GamePad — ready to play out of the box.</p>

<p align="center">一个基于 Cemu 的独立 Android Wii U 模拟器：AArch64 动态重编译、Vulkan 渲染、触屏虚拟手柄，开箱即用。</p>

<p align="center">
  <a href="LICENSE.txt"><img alt="License" src="https://img.shields.io/badge/license-MPL--2.0-green?style=flat-square"></a>
  <img alt="Platform" src="https://img.shields.io/badge/platform-Android%209%2B-3DDC84?style=flat-square">
  <img alt="ABI" src="https://img.shields.io/badge/ABI-arm64--v8a-informational?style=flat-square">
  <img alt="Status" src="https://img.shields.io/badge/status-early%20development-orange?style=flat-square">
</p>

## About / 简介

AndWellU is an experimental Android port of the [Cemu](https://github.com/cemu-project/Cemu) Wii U emulator, rebuilt as a standalone Android Studio project with no external package-manager dependencies.  
AndWellU 是 [Cemu](https://github.com/cemu-project/Cemu) Wii U 模拟器的实验性 Android 移植版，已重构为独立的 Android Studio 工程，不依赖任何外部包管理器。

> **Status:** early development. Only debug builds are produced at the moment; stability and game compatibility vary.  
> **状态：** 早期开发阶段。目前仅提供调试构建，稳定性和游戏兼容性因游戏而异。

## Highlights / 特性

- Runs on-device on arm64-v8a Android devices  
  仅在 arm64-v8a Android 设备上本地运行
- PPC (Espresso) recompiler for AArch64 hosts, using the IML optimizer and register allocator from Cemu's JIT  
  面向 AArch64 设备的 PPC（Espresso）重编译器，复用 Cemu JIT 的 IML 优化器和寄存器分配器
- High-level emulation (HLE) — no decrypted console content or keys are required or included  
  高层模拟（HLE）——无需也未包含任何解密的主机内容或密钥
- Fully vendored third-party sources under `dependencies/` — no vcpkg, no Conan, one Gradle/CMake invocation builds everything  
  第三方源码已完整内置在 `dependencies/` 下——无需 vcpkg 或 Conan，一次 Gradle/CMake 调用即可完成全部构建
- TLS/crypto stack pinned to [BoringSSL](https://boringssl.googlesource.com/boringssl) (commit recorded in `dependencies/boringssl/PIN.txt`)  
  TLS/加密栈固定使用 [BoringSSL](https://boringssl.googlesource.com/boringssl)（提交记录见 `dependencies/boringssl/PIN.txt`）

## Requirements / 构建要求

- Android Studio (or plain Gradle) with **JDK 17+**  
  Android Studio（或独立 Gradle），需要 **JDK 17+**
- Android SDK: compileSdk 36, minSdk 28 (Android 9.0+)  
  Android SDK：compileSdk 36，minSdk 28（Android 9.0+）
- **NDK r29** (`29.0.14206865`) and **CMake 3.31+** (developed with 4.x)  
  **NDK r29**（`29.0.14206865`）和 **CMake 3.31+**（开发时使用 4.x）
- Windows only for now: the vendored Boost superproject relies on NTFS junctions  
  目前仅支持在 Windows 上构建：内置的 Boost superproject 依赖 NTFS junction

## Building / 构建

```bash
git clone https://github.com/LyuRongjian/AndWellU.git
cd AndWellU

# Windows: recreate the Boost header junctions skipped by git (see .gitignore)
# Windows：重建被 git 忽略的 Boost 头文件 junction（见 .gitignore）
powershell -ExecutionPolicy Bypass -File tools\recreate-boost-junctions.ps1

gradlew assembleDebug
```

The debug APK is written to `app/build/outputs/apk/debug/app-debug.apk` and targets `arm64-v8a` only.  
调试 APK 输出到 `app/build/outputs/apk/debug/app-debug.apk`，仅支持 `arm64-v8a`。

## Project layout / 项目结构

```
app/                 Android Gradle module (JNI shell, Kotlin UI)
                     Android Gradle 模块（JNI 外壳、Kotlin UI）
src/                 C++ engine (Cemu core, rebranded; CMake root is CMakeLists.txt)
                     C++ 引擎（基于 Cemu 核心并已重命名；CMake 根目录为 CMakeLists.txt）
  Cafe/              Wii U hardware emulation (Espresso PPC, Latte GPU, ...)
                     Wii U 硬件模拟（Espresso PPC、Latte GPU 等）
  Cemu/              Emulator components, config, napi services
                     模拟器组件、配置与 napi 服务
dependencies/        Vendored third-party sources (boost, boringssl, curl, fmt, glm,
                     glslang, ih264d, imgui, libadrenotools, libpng, libzip, pugixml,
                     rapidjson, stb, xbyak_aarch64, ZArchive, zstd, ...)
                     内置第三方源码（boost、boringssl、curl、fmt、glm、
                     glslang、ih264d、imgui、libadrenotools、libpng、libzip、pugixml、
                     rapidjson、stb、xbyak_aarch64、ZArchive、zstd 等）
tools/               Helper scripts (e.g. recreate-boost-junctions.ps1)
                     辅助脚本（如 recreate-boost-junctions.ps1）
NOTICE.md            Attribution and fork history (please read)
                     致谢与 fork 历史（请阅读）
THIRD_PARTY_NOTICES.md
```

## Vendored dependencies / 内置依赖

All third-party code is committed directly in this repository so that a plain `gradlew` build works offline:  
所有第三方代码都直接提交在本仓库中，因此一次普通的 `gradlew` 构建即可离线完成：

- **Boost 1.89** — trimmed to the dependency closure of 13 enabled libraries (63 libs incl. transitive); per-library header junctions are created by `tools/recreate-boost-junctions.ps1`  
  **Boost 1.89** —— 精简到 13 个启用库的依赖闭包（含传递依赖共 63 个库）；逐库的头文件 junction 由 `tools/recreate-boost-junctions.ps1` 创建
- **BoringSSL** — pinned to `e03ce00244c9e38f60a52245d3c8a4e4669780ea` (`dependencies/boringssl/PIN.txt`); generates its tables at build time, no Go or Perl needed  
  **BoringSSL** —— 固定到 `e03ce00244c9e38f60a52245d3c8a4e4669780ea`（`dependencies/boringssl/PIN.txt`）；构建时自动生成所需表，无需 Go 或 Perl
- **curl** — built against the vendored BoringSSL with `OPENSSL_IS_BORINGSSL` auto-detection; tests/docs/examples removed  
  **curl** —— 针对内置的 BoringSSL 构建，自动检测 `OPENSSL_IS_BORINGSSL`；已移除测试、文档和示例
- Everything else (fmt, glm, glslang, imgui, libpng, libzip, pugixml, rapidjson, stb, zstd, ...) built via `add_subdirectory`  
  其余依赖（fmt、glm、glslang、imgui、libpng、libzip、pugixml、rapidjson、stb、zstd 等）通过 `add_subdirectory` 构建

## Acknowledgements / 致谢

AndWellU is an independent fork of **Cemu** by Exzap, Petergov and contributors, with the Android baseline derived from **SSimco/Cemu**. Both are licensed under the Mozilla Public License 2.0. See [`NOTICE.md`](NOTICE.md) for full attribution.  
AndWellU 是 **Cemu**（作者 Exzap、Petergov 及贡献者）的独立 fork，Android 基线来自 **SSimco/Cemu**。两者均采用 Mozilla Public License 2.0 授权。完整署名信息见 [`NOTICE.md`](NOTICE.md)。

## License / 许可协议

This project is licensed under the [Mozilla Public License 2.0](LICENSE.txt).  
本项目采用 [Mozilla Public License 2.0](LICENSE.txt) 授权。

## Disclaimer / 免责声明

AndWellU does not contain or distribute any Wii U console firmware, decryption keys, games, or copyrighted content. "Wii U" is a trademark of Nintendo; this project is not affiliated with or endorsed by Nintendo.  
AndWellU 不包含也不分发任何 Wii U 主机固件、解密密钥、游戏或受版权保护的内容。“Wii U”是 Nintendo 的商标；本项目与 Nintendo 无关联，也未获得其认可。