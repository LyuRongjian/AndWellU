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

1. 初始化子模块（vcpkg、imgui、cubeb、ZArchive、Vulkan-Headers、libadrenotools、xbyak_aarch64），在 Ubuntu 环境跑 `./gradlew assembleDebug`，验证合并后的核心代码能编译（重点：FileStream、GameProfile、Vulkan Android surface 这几处上游改动密集区）。
2. 改名 WellYou：`info.cemu.cemu` → `dev.wellyou.emulator`，替换应用名/图标/关于页/URL，保留 MPL 版权与来源声明。
3. 移除与 Android 无关的 wxWidgets 前端依赖，收缩 APK。
4. 建立与上游的固定同步节奏：以上游 `main` 为上游、每两周合并一次，而不是长期分叉。
