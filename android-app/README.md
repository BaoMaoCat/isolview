# IsolView Manager for Android

English | [简体中文](README.zh-CN.md)

[Project home](../README.md) · [Setup and maintenance](../docs/integration.md) · [Third-party notices](NOTICE)

IsolView Manager is a Kotlin and Jetpack Compose app with the application ID `com.isolview.manager`. The home screen shows device and kernel status. The views screen lets you manage local plans, target apps, and mount rules. The diagnostics screen displays the configuration and bindings reported by the kernel.

## Before you start

Deploy [isolview-storage](storage/README.md) before assembling named views. The manager checks the executable and `/dev/fuse`, then invokes the daemon through a root shell once the new mount tree is ready. Gradle builds only the manager. Older releases use a different assembly process.

Installation requires Android 8.0 (API 26) or later. Reading isolation status and assembling views require root access and a matching kernel interface. Installing the APK leaves kernel installation, [SELinux policy](../docs/integration.md#selinux) loading, and EROFS image preparation to the device administrator.

Use a dedicated test device. Assembling or tearing down a view changes the state of the device and may stop target apps. To inspect the UI without assembling a view, open the home screen, plan details, or diagnostics.

## Build and test

Open this directory in Android Studio, or use JDK 17, Android SDK Platform 37, and the included Gradle Wrapper. Set `ANDROID_HOME` to your SDK installation. The first build downloads Gradle and its dependencies. On Windows, use a short ASCII-only path.

| Task | Linux / macOS | Windows PowerShell |
| --- | --- | --- |
| Unit tests | `sh gradlew :app:testDebugUnitTest` | `.\gradlew.bat :app:testDebugUnitTest` |
| Debug APK | `sh gradlew :app:assembleDebug` | `.\gradlew.bat :app:assembleDebug` |
| Release APK with R8 | `sh gradlew -I release.init.gradle :app:assembleRelease` | `.\gradlew.bat -I release.init.gradle :app:assembleRelease` |

[release.init.gradle](release.init.gradle) enables R8 optimization and obfuscation for this build. Sign the unsigned release APK at `app/build/outputs/apk/release/app-release-unsigned.apk` before installing it. The official signing key is private and excluded from this repository.

Android prevents an in-place update when two builds share the same application ID but use different signing keys. Export and back up your plans before switching keys. Uninstalling the app clears local data.

## License

The original daemon code in `storage/` and IsolView’s Android Backing reply method and test in fuser use [AGPL-3.0-only](LICENSE). Upstream fuser 0.22.0 code retains its [MIT license](storage/vendor/fuser/LICENSE.md). See [storage licensing](storage/README.md#licensing) and [NOTICE](NOTICE).

Copyright (C) 2026 BaoMaoCat

IsolView Manager's own code and tests are licensed under the [GNU AGPL version 3](LICENSE) (`AGPL-3.0-only`), without warranty. When distributing an APK, provide the Corresponding Source and files required to build it under section 6. If a modified version supports remote interaction over a network, prominently offer those users access to its Corresponding Source under section 13.

The bottom navigation bar uses Backdrop from [AndroidLiquidGlass](https://github.com/Kyant0/AndroidLiquidGlass) and [Shapes](https://github.com/Kyant0/Shapes). The five adapted files in the [glass directory](app/src/main/java/com/isolview/manager/glass/) retain Kyant's copyright, modification notices, and the [Apache-2.0 license](app/src/main/assets/third-party/Apache-2.0.txt). See [NOTICE](NOTICE) for the full list.

The project's own kernel and companion tool code remains under the [GPL-2.0-only license at the repository root](../LICENSE).
