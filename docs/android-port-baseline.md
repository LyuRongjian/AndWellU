# Android 移植基线与上游合并记录

记录时间：2026-11-27。目的：把 WellYou 的 Android 基线从"自建空壳"切换为社区成熟移植，并合并 Cemu 主线最新代码。

## 1. 选定的移植项目

| 项 | 值 |
|---|---|
| 仓库 | `SSimco/Cemu`（GitHub） |
| 许可证 | MPL-2.0（与 Cemu 上游一致，可合法 fork/修改/商用） |
| 社区地位 | Cemu 生态中被引用的 Android 参考移植，约 1.3k star；版本线 0.1–0.5 |
| 默认分支 | `android-port`（2026-09-12 最后推送，287 commits ahead / 242 behind main） |
| 提交给上游的 PR | `cemu-project/Cemu#1909` "Add Android port"，2026-05-09 创建，2026-11-17 最后更新，**仍为 open**；21 commits，+34191/−401，353 files；GitHub 标记 `mergeable=false (dirty)` |

上游官方 FAQ 明确写"Android 不在路线图，应用商店里的 Cemu APK 是骗局"；SSimco 移植是非官方社区项目，但代码公开、许可证干净。WellYou 沿用其 Android 前端与核心适配，属于合法的 MPL 下游分支，但**不得使用 Cemu 名称与图标**。

## 2. 基线选择

没有直接使用默认分支 `android-port`，而是使用 PR 分支 `SSimco:android`（`7c2324ed`）：

- 该分支是整理过的 21 个提交，已 rebase 到 2026-06-30 的 main（merge-base `c2e807f8`），只落后主线 168 个提交；
- `android-port` 默认分支与主线分叉 7 个月（merge-base 2026-04-18），合并成本高得多，且包含大量历史迭代提交；
- PR 分支包含完整的 Android 应用、CI、构建文档，是"可维护基线"的最优起点。

合并结果：

```
d2c6d4e0  Merge upstream main (2f49c079) into Android port base
2f49c079  Vulkan: Always use identity view for attachments   (上游 main, 2026-11-20)
7c2324ed  docs: add Android build steps & Kotlin coding style (移植 PR head)
```

## 3. 冲突与解决

168 个上游提交合入后仅 4 个文件冲突，说明移植的核心改动与主线耦合度可控。

| 文件 | 冲突性质 | 解决方式 |
|---|---|---|
| `CMakeLists.txt` | 移植把 Feral Gamemode 排除在 Android 外；上游新增 `HAS_WIIMOTE` 定义 | 保留 `HAS_WIIMOTE` 块，条件改为 `UNIX AND NOT APPLE AND NOT ANDROID` |
| `src/CMakeLists.txt` | 移植把 `CemuBin` 在 Android 下改为 STATIC 库并挂 `android/app/src/main/cpp`；上游重写了 MSVC 链接器/PDB 选项 | 保留 `if(ANDROID) add_library(...) else() add_executable(...) endif()` 结构，else 分支完整采用上游新代码 |
| `src/util/CMakeLists.txt` | 移植新增 `ZArchiveHelpers.h`，上游新增 `ZipArchive.h` | 两者都保留 |
| `src/Cafe/OS/libs/swkbd/swkbd.cpp` | 移植在旧版 `swkbdExport_*` 包装函数里加 Android 软键盘回调；上游把 swkbd 重构成 `CafeStaticVar` + 纯函数直接注册导出 | 采用上游重构版本，把 `showSoftwareKeyboard/hideSoftwareKeyboard` 回调重新接到 `SwkbdAppearInputForm / SwkbdAppearKeyboard / SwkbdDisappear*` 四个纯函数里 |

合并后工作区无冲突标记，`wellyou/android-base` 干净。

## 4. 构建要求（尚未在本机完成验证）

移植的 CI（`.github/workflows/build.yml` 的 `build-android` job）在 **ubuntu-24.04** 上构建，关键依赖：

- JDK 21
- Android SDK Platform 36、Build Tools 36
- **NDK 29.0.14206865**（本机现有 29.0.14033849，版本号不一致，AGP 会要求精确版本）
- CMake 3.25+
- Gradle 9.4.1 + AGP 9.2.1 + Kotlin 2.3.21（`src/android/gradle/libs.versions.toml`）
- vcpkg（`dependencies/vcpkg` 子模块），Android triplet 源码构建 boost 等依赖；CI 使用 NuGet 二进制缓存加速

本机（MF-UM580D-Office）已有 Android Studio + JBR 21 + SDK 36，但**没有 cmdline-tools、没有 vcpkg 依赖缓存、子模块未初始化**。Windows 下用 vcpkg 交叉编译 Android 依赖属于上游未验证路径，建议在 WSL2 Ubuntu 中按 CI 相同流程构建，避免平台差异。

## 5. 待办

1. ~~初始化子模块，在 Ubuntu 环境跑 `./gradlew assembleDebug`，验证合并后的核心代码能编译。~~ 已于 2026-11-27 在 WSL2 Ubuntu 24.04 完成，详见第 6 节。
2. 改名 WellYou：`info.cemu.cemu` → `dev.wellyou.emulator`，替换应用名/图标/关于页/URL，保留 MPL 版权与来源声明。
3. 移除与 Android 无关的 wxWidgets 前端依赖，收缩 APK。
4. 建立与上游的固定同步节奏：以上游 `main` 为上游、每两周合并一次，而不是长期分叉。

## 6. 构建结果（2026-11-27，WSL2 Ubuntu 24.04）

环境：JDK 21（Temurin 21.0.13.1）、Android SDK Platform 36 / Build Tools 36.0.0 / NDK 29.0.14206865 / CMake 3.31.6、Gradle 9.4.1、vcpkg Android arm64 triplet。

产物：`dist/wellyou-android-debug-20261127.apk`，77,373,864 字节（约 73.8 MB），`arm64-v8a`，含 `lib/arm64-v8a/libCemuAndroid.so`，包名仍为 `info.cemu.cemu.debug`（改名待办 #2）。

SHA-256：`7F849A99B1C9C5450A0E49B8D47ABEC80FCADE9066122527A7EB2967B7E38150`

合并到最新上游 `main` 后，Android 构建额外暴露并修复了 4 处移植与上游重构的语义冲突（均为移植代码引用了上游已删除的旧符号）：

| 文件 | 问题 | 修复 |
|---|---|---|
| `src/Common/unix/FileStream_unix.cpp` | 上游新增 `FileStream::WriteFileAtomic`，Android 下 `FileStream` 宏别名指向 `FileStreamAndroid`，定义与声明不匹配 | 用真实类名 `FileStreamUnix::` 限定定义与 `createFile2` 调用 |
| `src/input/api/Device/DeviceController.h` | 上游收紧了头文件包含，`WiiUMotionHandler` 不再被间接引入 | 显式 `#include "input/motion/MotionHandler.h"` |
| `src/Cafe/OS/libs/coreinit/coreinit_Thread.cpp` | 移植的 `SuspendActiveThreads/ResumeActiveThreads` 仍引用上游已删除的 `activeThread[]/activeThreadCount` 全局变量 | 改为在 `s_activeThreadListSRWLock` 下快照 `s_activeThreads` 后遍历 |
| `src/Cafe/OS/libs/swkbd/{swkbd.h,swkbd.cpp}` + `LatteRenderTarget.cpp` + `NativeSwkbd.cpp` + wx GUI | 上游把 `swkbd::render/keyInput/hasKeyboardInputHook` 改成全局自由函数，移植的 JNI 与调用点仍用旧命名空间 | 头文件同时保留 Android 回调/常量命名空间并导出自由函数；所有调用点改用 `swkbd_*` |

结论：`assembleDebug` 通过，说明「SSimco 移植 + 上游 2026-11-20 main」的组合在 Android arm64 上可编译、可链接。下一阶段先做改名与最小运行验证（安装到真机，确认能进入 UI、加载 disc 前不崩溃），再做 HLE 行为修正。

## 7. 商标与许可证合规改造（2026-11-27）

在保持代码功能不变的前提下完成产品层去 Cemu 化：

| 项目 | 改造前 | 改造后 |
|---|---|---|
| applicationId / namespace | `info.cemu.cemu` | `dev.wellyou.emulator`（debug 变体加 `.debug`） |
| Kotlin 包 | `info.cemu.cemu.*` | `dev.wellyou.emulator.*` |
| JNI 符号 | `Java_info_cemu_cemu_*` | `Java_dev_wellyou_emulator_*` |
| 应用类 | `CemuApplication` | `WellYouApplication` |
| native 库 | `libCemuAndroid.so` | `libWellYouAndroid.so` |
| 应用名 | `Cemu` | `WellYou` |
| 启动图标 | Cemu 图标 | 新绘制的 W 字标（`scripts/make_android_icons.py`） |
| 关于页 | About Cemu / cemu.info | About WellYou、源码与 MPL-2.0 链接、上游归属与任天堂声明 |

许可证文件：`LICENSE.txt` 保留；新增 `NOTICE.md`、`THIRD_PARTY_NOTICES.md`、`docs/compliance.md`、`LICENSES/`，并把许可证文本与声明打包进 APK 的 `assets/licenses/`。关于页由 AboutLibraries 生成 Kotlin/AndroidX 依赖许可证列表。发布前仍需按 `docs/compliance.md` 打 tag 并提供对应源码压缩包；当前未推送远端，仅本地测试。

验证结果：`assembleDebug` 成功，产物包名 `dev.wellyou.emulator.debug`、应用名 `WellYou debug`、native 库 `libWellYouAndroid.so`，APK 内含 `assets/licenses/`。
