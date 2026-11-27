# 合规说明（发布前检查表）

本文档记录 WellYou 作为 Cemu 下游分支的许可证与商标义务。任何对外发布 APK
之前，逐项确认。

## 1. 许可证

- 根目录保留 `LICENSE.txt`（MPL-2.0 全文），不得删除。
- 修改过的 Cemu/SSimco 源文件继续以 MPL-2.0 提供，保留原始版权头。
- 新增文件可以沿用 MPL-2.0，避免混入 GPL/AGPL 代码（如 decaf）。
- 第三方依赖变更时更新 `THIRD_PARTY_NOTICES.md`，并把新增许可证文本放入
  `LICENSES/` 与 `src/android/app/src/main/assets/licenses/`。

## 2. 源码可获得性（MPL-2.0 §3.2）

对外分发 APK 时，必须让接收者能拿到对应源码：

1. 发布所用 commit 打 tag（例如 `v0.1.0`），不要用浮动分支。
2. Release 说明中给出该 tag 的源码链接，并附一份 `wellyou-<version>-source.zip`。
3. APK 内“关于 WellYou”页已链接到 <https://github.com/LyuRongjian/WellYou>，
   发布前确认该链接可访问且指向同一版本。

## 3. 商标

- 应用名、包名、图标、启动页、关于页不得使用 Cemu 名称或图标作为产品标识。
- 仅在“关于/致谢”中事实性说明 “independent fork of Cemu”，不得暗示官方背书。
- `applicationId` 为 `dev.wellyou.emulator`；debug 变体自动加 `.debug`。
- 不使用 Nintendo 商标作为产品名，不内置 Nintendo logo。

## 4. 任天堂内容

- 仓库与 APK 不包含 title keys、固件、游戏 ROM、系统字体等任天堂版权材料。
- 首次启动引导用户自行提供合法 dump；不提供下载链接。

## 5. 发布前命令

```bash
# 在 WSL/Linux 构建环境中
cd src/android
./gradlew assembleRelease

# 校验包名、应用名、ABI、许可证资源
aapt2 dump badging app/build/outputs/apk/release/app-release.apk | head -8
unzip -l app/build/outputs/apk/release/app-release.apk | grep -E 'assets/licenses|lib/arm64'
```

确认输出包含 `package: name='dev.wellyou.emulator'`、`application-label:'WellYou'`、
`native-code: 'arm64-v8a'`，且 `assets/licenses/` 下有 MPL-2.0、Apache-2.0 等文本。

## 6. 已知待办

- 正式上架前由法务复核 `THIRD_PARTY_NOTICES.md` 与所有随包 `.so` 的许可证。
- 若未来启用 libusb（LGPL-2.1），需改为动态链接并提供可重链接的目标文件，
  或取得其他合规方案；当前 Android 构建已关闭 libusb。
- 图形包下载仍访问 cemu.info 与 cemu-project 的公开 API；这是上游服务依赖，
  发布说明中应注明，避免用户误认为 WellYou 官方服务。
