# IsolView Android 管理端

[English](README.md) | 简体中文

[返回项目首页](../README.zh-CN.md) · [实验装配与维护](../docs/integration.zh-CN.md) · [第三方声明](NOTICE)

管理端使用 Kotlin 和 Jetpack Compose，应用 ID 为 `com.isolview.manager`。首页读取设备与内核状态，视图页管理本地方案、目标应用和挂载规则，诊断页显示内核返回的配置和绑定信息。

## 运行前须知

当前命名视图装配要求提前部署 [isolview-storage](storage/README.zh-CN.md)。管理端检查可执行文件和 `/dev/fuse`，由 Root Shell 在新挂载树就绪后调用守护进程。Gradle 只构建管理端。旧版发行包与这里的命名视图装配流程不同。

最低安装版本为 Android 8.0（API 26）。读取隔离状态和执行装配需要 Root 授权及匹配的内核接口。安装 APK 不会自动安装内核、加载 [SELinux 规则](../docs/integration.zh-CN.md#selinux)或准备 EROFS 镜像。

请在专用测试设备上操作。执行装配或卸载视图会改变设备运行状态，并可能停止目标应用。仅验证界面时可查看首页、方案详情和诊断页，无需执行装配。

## 构建与测试

在本目录打开 Android Studio，或使用 JDK 17、Android SDK Platform 37 和仓库中的 Gradle Wrapper。将 `ANDROID_HOME` 指向已安装的 SDK。首次构建需要下载 Gradle 及依赖。Windows 用户建议使用纯英文的短路径。

| 任务 | Linux / macOS | Windows PowerShell |
| --- | --- | --- |
| 单元测试 | `sh gradlew :app:testDebugUnitTest` | `.\gradlew.bat :app:testDebugUnitTest` |
| 调试包 | `sh gradlew :app:assembleDebug` | `.\gradlew.bat :app:assembleDebug` |
| R8 发布包 | `sh gradlew -I release.init.gradle :app:assembleRelease` | `.\gradlew.bat -I release.init.gradle :app:assembleRelease` |

[release.init.gradle](release.init.gradle) 为本次构建启用 R8 优化和混淆。未签名的发布包位于 `app/build/outputs/apk/release/app-release-unsigned.apk`。安装前需自行签名。仓库不含官方签名私钥。

同一应用 ID 的不同签名版本不能直接覆盖安装。切换签名前请先导出并备份方案，卸载应用会清除本地数据。

## 许可证

`storage/` 下的守护进程自有代码及 IsolView 对 fuser 新增的 Android Backing 回复方法和测试采用 [AGPL-3.0-only](LICENSE)。fuser 0.22.0 上游代码保留 [MIT 许可](storage/vendor/fuser/LICENSE.md)。详见[存储组件许可范围](storage/README.zh-CN.md#许可范围)和 [NOTICE](NOTICE)。

Copyright (C) 2026 BaoMaoCat

IsolView Android 管理端自有代码和测试采用 [GNU AGPL 第 3 版](LICENSE)（`AGPL-3.0-only`），不附带任何担保。分发 APK 时请按许可证第 6 条提供对应源码和构建所需文件。若修改版支持用户通过网络远程交互，请按第 13 条向这些用户提供获取对应源码的显著入口。

底栏使用 [AndroidLiquidGlass](https://github.com/Kyant0/AndroidLiquidGlass) 的 Backdrop 和 [Shapes](https://github.com/Kyant0/Shapes)。[glass 目录](app/src/main/java/com/isolview/manager/glass/)中的 5 个改编文件保留 Kyant 的版权、修改声明与 [Apache-2.0 许可](app/src/main/assets/third-party/Apache-2.0.txt)。完整清单见 [NOTICE](NOTICE)。

内核及配套工具中的项目自有代码继续适用[仓库根目录的 GPL-2.0-only 许可](../LICENSE)。
