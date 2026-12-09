# WellYou (Android) — Windows / Android Studio 构建说明

本文档随导出包一起提供，描述这个包**有什么、缺什么、怎么在 Windows 上用 Android Studio 打开并构建**。

## 1. 包里有什么

| 内容 | 说明 |
|---|---|
| `src/` 全量 | 引擎 + Android 层源码。Android 构建实际会编译到的文件都在，另外保留了 `src/` 全部跟踪文件（含头文件闭包），避免 CMake 源列表引用缺失 |
| `src/android/` | Android Studio 工程根（`settings.gradle.kts` 在这里，**不是仓库根目录**） |
| `bin/` | gradle 把它整个当作 APK assets（`app/build.gradle.kts` 里 `cemuDataFilesFolder = "../../../bin"`）：`gameProfiles/` 236 个、`resources/` 22 个。缺了它 APK 里没有游戏配置文件 |
| `dependencies/` 中 Android 用到的部分 | `cubeb` / `ih264d` / `imgui` / `xbyak_aarch64` / `libadrenotools` / `ZArchive` / `Vulkan-Headers` / `stb` / `vcpkg_overlay_ports`。这些原本是 git submodule，本包**已按普通文件落盘**，不需要 `git submodule update` |
| 根配置 | `CMakeLists.txt`、`vcpkg.json`、`CMakeSettings.json`、`LICENSE.txt`、`NOTICE.md`、`THIRD_PARTY_NOTICES.md`、`BUILD.md`、`CODING_STYLE.md`、`CONTRIBUTING.md`、`docs/`、`LICENSES/`、`.github/` |
| git 历史 | 1 个基线快照根提交 + **我们相对上游的 51 个提交**（见第 5 节） |

明确**不包含**：

- `dependencies/vcpkg`（原目录 3.9 GB，含 buildtrees/downloads）。需要自己在 Windows 上拉一次，见第 3 节
- 任何构建产物：`.cxx/`、`app/build/`、`vcpkg_installed/`
- 任何日志/临时文本：`build-*.log`、`log.txt`、`fps_trace.txt` 之类
- 桌面平台专属依赖：`dependencies/DirectX_2010`、`dependencies/metal-cpp`、`dependencies/gamemode`、`vcpkg_overlay_ports_win|mac`

## 2. 打开工程

1. 解压到**不含空格**的短路径，例如 `D:\wellyou-android\`
2. Android Studio → **Open** → 选择 `D:\wellyou-android\src\android`（选仓库根会被当成非 Android 工程）
3. 首次 Sync 需要联网下载 Gradle 与依赖（maven 仓库已在 `settings.gradle.kts` 里配好阿里云镜像 + google()）

工程真实版本要求（按包内 `gradle/wrapper/gradle-wrapper.properties`、`gradle/libs.versions.toml`、`app/build.gradle.kts` 实测值）：

- Gradle **9.4.1**（wrapper 自动下载）
- Android Gradle Plugin **9.2.1** → 需要较新的 Android Studio（2025.1+ 系）；JDK 17 或 21
- Kotlin **2.3.21**
- `compileSdk = 36`、`targetSdk = 35`、`minSdk = 28`、buildTools 35.0.0
- `ndkVersion = "29.0.14206865"`

你当前 Windows SDK 的实际情况：**platform 只有 android-35、NDK 只有 27.0.12077973**。所以 Sync 时 Studio 会提示补装 `Android 36 (API 36)` 与 `NDK 29.0.14206865`，点安装即可（或 SDK Manager 手动装）。

> NDK 版本不是随便选的：`CMakeLists.txt` 里有 `CMAKE_ANDROID_NDK_VERSION_MAJOR EQUAL 27` 判定，用 r27 会 **关掉 LPTOP**（`DISABLE_LPTOP_WITH_NDK_27`），重编译器和我们与 WSL 上验证过的 o83 行为不一致，帧率会有差异。请装 29.0.14206865。

## 3. native 依赖：vcpkg（必须先做，否则构建会在 CMake configure 阶段失败）

`CMakeLists.txt` 把工具链路径解析成**源码树内**的 `dependencies/vcpkg`，所以必须把 vcpkg 放到仓库的 `dependencies/vcpkg`：

```powershell
cd D:\wellyou-android\dependencies
git clone https://github.com/microsoft/vcpkg
cd vcpkg
.\bootstrap-vcpkg.bat
```

说明：

- 本包保留了 `.gitmodules`，也可以直接 `git submodule update --init dependencies/vcpkg`
- `vcpkg.json` 里 `builtin-baseline = 99541cc939bf01ae3c42f928266d648f5acb88fd`，端口版本由此锁定；浅克隆会被 `CMakeLists.txt` 自动 `git fetch --unshallow`
- Android 走 manifest 模式 + overlay ports：`dependencies/vcpkg_overlay_ports`，triplet 由 `CMakeLists.txt` 按 ABI 设为 `arm64-android` / `x64-android`
- **首次构建会把 Boost、curl、libzip、glslang、pugixml、rapidjson、zlib、zstd 等全部从源码为 arm64-android 编一遍**，20～60 分钟量级，属正常
- 依赖清单已对 Android 做了裁剪（`sdl3`、`wxwidgets` 标了 `"platform": "!android"`），不需要为 Android 改 `vcpkg.json`

## 4. 构建 APK

```powershell
cd D:\wellyou-android\src\android
.\gradlew.bat assembleDebug
```

产物：`src\android\app\build\outputs\apk\debug\app-debug.apk`
包名 `dev.wellyou.emulator.debug`，装机：`adb install -r -d app-debug.apk`

Android 侧固定的 CMake 参数（写在 `app/build.gradle.kts` 里，无需手工传）：
`ENABLE_SDL=OFF`、`ENABLE_WXWIDGETS=OFF`、`ENABLE_OPENGL=OFF`、`ENABLE_HIDAPI=OFF`、`ENABLE_BLUEZ=OFF`、`ENABLE_DISCORD_RPC=OFF`、`ENABLE_NSYSHID_LIBUSB=OFF`、`ENABLE_WAYLAND=OFF`、`BUNDLE_SPEEX=ON`、`ANDROID_STL=c++_shared`、`CEMU_CXX_FLAGS=-O2`、`CEMU_NO_DEBUG_ASSERT=ON`。

`-O2` 与关闭 debug 断言是**刻意的**（OE347：原生代码默认跟 Debug 构建类型走 -O0，性能不可用；-O2 暴露出的断言误报按上游 Release 口径关掉）。不要随手改回。

## 5. git 历史说明

```
* (根) Baseline snapshot: Cemu upstream + Android port (pruned to Android build set)
|      = d2c6d4e0 的树，裁剪到 Android 构建集；无父提交
* 51 个提交 = 我们相对上游的全部改动（rebrand → OE32x → OE33x → OE345-349 → o83）
```

- 根提交对应源仓库 `d2c6d4e0`（11-27 "Merge upstream main (2f49c079) into Android port base"，其父即 SSimco 的 Android 端口末尾）。它**没有父提交**，因为源仓库是浅克隆，上游更深的对象本地不存在
- 之后每个提交都保留原作者、原日期、原文字（含 OE 编号），只是把不在 Android 构建集内的文件从树里剪掉了。因此某些提交会显示为 0 变更而被跳过（纯桌面侧改动）
- 想核对上游原始代码：去 `https://github.com/cemu-project/Cemu`，本包不含上游历史
- 源仓库（WSL `/home/lrj/wellyou`，分支 `wellyou/android-base`，HEAD `11822d94`）未被修改

## 6. 设备上要用的数据（不在包里，也不该在包里）

- 游戏镜像：`.wud` / `.app` / `.wuhb`，通过 SAF 选择目录；存档在 `files/mlc01/usr/save/00050000/<titleid>`
- 手柄配置：`files/controllerProfiles/controller0.xml`。**整体移走 mlc01 会丢这个文件，导致永久卡在 "Wii U GamePad の接続を確認しました" 对话框**——只删存档目录，别动 mlc01 根
- 系统 RPL / cafeLibs：装在 `files/cafeLibs`（本包刻意不含，版权原因）
- 调试开关（system property，改完必须 force-stop 冷启动才生效）：
  `debug.wellyou.inflight`、`debug.wellyou.bchost`、`debug.wellyou.bcring`、`debug.wellyou.inpassclear`、`debug.wellyou.useinternalstorage`
- `log.txt` / `fps_trace.txt` 是运行期产物，本包不包含，也别提交

## 7. 已知会踩的坑

1. **选错打开目录** → Studio 里看不到 `:app`。必须打开 `src/android`
2. **API 36 / NDK 29 没装** → Sync 报 "Failed to find target" 或 "NDK not configured"
3. **vcpkg 没 bootstrap** → configure 阶段报找不到 `vcpkg.cmake`
4. 在 `C:\Program Files\` 下解压 → 权限 + 长路径问题。放 `D:\` 短路径
5. 中文/空格路径 → NDK 与 vcpkg 的某些端口会挂
6. Gradle wrapper 从 `services.gradle.org` 下载，国内可能需要代理；`settings.gradle.kts` 里的阿里云镜像只覆盖 maven 依赖，不覆盖 Gradle 本体
