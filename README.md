# WellYou — Android Wii U emulator

WellYou 是 [Cemu](https://github.com/cemu-project/Cemu) 的独立 Android 分支，只做 HLE（High Level Emulation），不做 LLE，也不提供桌面平台构建。

- 包名：`dev.wellyou.emulator`
- 平台：Android，`arm64-v8a`，minSdk 30，targetSdk 35
- 状态：早期开发阶段，当前只保证 debug APK 可编译；运行时兼容性仍在验证
- 分支基线：`SSimco/Cemu` 的 Android 移植 + Cemu 上游 `main`（2026-11-20）

## 范围

- 只维护 Android 前端与 HLE 路径；不引入 LLE、不引入 GPL/decaf 代码。
- 不内置任天堂固件、title key、游戏 ROM 或系统字体；用户需自行提供合法 dump。
- 不保证桌面端可构建；`BUILD.md` 中与 Windows/Linux/macOS 相关的内容仅作上游参考。

## 构建

Android 构建步骤、WSL 环境依赖和已知合并冲突记录见
[`docs/android-port-baseline.md`](docs/android-port-baseline.md)。

## 许可证与合规

- 代码以 **MPL-2.0** 发布，全文见 [`LICENSE.txt`](LICENSE.txt)。
- 上游归属、源码获取方式与商标声明见 [`NOTICE.md`](NOTICE.md)。
- 第三方组件清单见 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)，许可证全文在 `LICENSES/`，并随 APK 打包到 `assets/licenses/`。
- 发布前检查表见 [`docs/compliance.md`](docs/compliance.md)。

## 上游与商标

WellYou 基于 Cemu（Copyright (C) 2016-2026 Cemu contributors，MPL-2.0）与 SSimco/Cemu Android 移植（MPL-2.0）。修改过的上游文件继续以 MPL-2.0 提供。

“Cemu”仅用于事实性说明来源；WellYou 与 Cemu 项目、任天堂均无隶属或背书关系。Wii 与 Wii U 是任天堂商标。

## 问题与贡献

当前为本地开发分支，尚未建立公开 issue 流程。提交前请先阅读 [`docs/compliance.md`](docs/compliance.md)，避免引入不兼容许可证的代码。
