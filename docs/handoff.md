# PhoneStick 2.5.1 开发交接

当前源码版本为 **2.5.1**，`versionCode` 为 **29**。应用保留 USB U 盘、只读 CD-ROM、稀疏镜像、文件浏览和磁盘空间回收，并新增 USB CD-RW、稀疏 `.cdr` 镜像、光盘擦除及 UDF 空间回收。

## 2.5.0 真机验证

设备为 Redmi K20 Pro（raphael，Android 17、Magisk、F2FS），USB 主机为 Linux。

| 用例 | 结果与证据 |
|---|---|
| 枚举、刻录和读回 | Linux 识别到 USB CD-RW，ADB 在 USB 重枚举后重连。`wodim` 写入 ISO，卸载重挂后逐字节读回一致。 |
| 快速擦除 | 主机快速擦除 700 MiB 光盘后，镜像分配的数据块回到 0，逻辑容量保留。 |
| UDF 空间回收 | 使用 Linux 生成的固定包镜像，将删除前后的扇区写入 USB 光驱，回收 **13,873,152 字节（13.23 MiB）**，保留文件的 SHA-256 一致。 |
| 稀疏容量 | 16 GiB 空白光盘刚创建时分配 **0 个数据块**。 |
| App 与导入 | App 内创建 96 MiB 光盘并验证挂载、卸载、回收和擦除。Android 文件选择器导入的 8 MiB 镜像逐字节一致，实际数据块占用 4 KiB。 |
| Windows 光驱 | Windows 光驱枚举、资源管理器和 ImgBurn 尚待实测。 |

## 当前维护

- **U 盘与只读 CD-ROM**。[`UsbGadgetController.kt`](../app/src/main/java/mingww64/phonestick/UsbGadgetController.kt) 支持 HAL 系统属性管线和 `ps0` ConfigFS 直接管线。`ps_gadget_active` 同时用于挂载轮询和状态检测，以 UDC 绑定和配置链接确认已生效。更改判定时，同步更新 [设备侧差分工具](../tools/verify-status-logic.sh) 的相同函数。该工具固定检查 `/config/usb_gadget/g1`，在其他 gadget 上复用时需核对设备侧测试配置。修改后在真机上复测挂载、读写、卸载及 USB 配置恢复。
- **CD-RW**。[`CdrImages.kt`](../app/src/main/java/mingww64/phonestick/CdrImages.kt) 处理镜像和离线维护，[gadget 脚本](../app/src/main/assets/pscdrw-gadget.sh)管理 FunctionFS 接口，[原生实现](../native/cdrw/main.c)提供光驱服务。改动后覆盖主机枚举、ADB 重连、写入、重挂读回、擦除后的数据块占用和 UDF 回收后的文件校验。`.cdr` 与 `.cdr.meta` 是备份和迁移时的一对文件。构建内置原生程序及运行主机测试的方法见 [CD-RW 指南](cdrw.md)。
- **磁盘回收与浏览**。通用回收由 [`native/pstrim.c`](../native/pstrim.c) 实现，支持 FAT32、exFAT、NTFS 和 ext4，覆盖 GPT、MBR 主分区和无分区表镜像。镜像浏览选择容量最大的可识别分区，NTFS 无可写驱动时使用内置只读解析器。实现和回归方法见[稀疏与回收设计](design.md)和[镜像内文件浏览](browse.md)。
- **构建回归**。[当前 CI](../.github/workflows/ci.yml) 生成文件系统测试镜像，运行 release JVM 单测、`pstrim` 主机回归并构建 debug APK。CD-RW 的原生测试从仓库根目录执行 `make -C native/cdrw test`。改动挂载逻辑或 R8 设置后，另跑 `./gradlew :app:assembleRelease` 并用 release 包做真机回归。

## 既有版本回归

| 版本 | 可复用的结论 |
|---|---|
| 2.3.1 | Redmi K20 Pro 的传统 Windows 大容量存储接口曾被 OEM ADB 驱动绑定为 WinUSB。修复主机绑定后，FAT32 盘符与写入正常。见[驱动绑定排查](troubleshooting.md#windows-驱动绑定)。 |
| 2.4.2 | Xiaomi 15 / Android 17 验证了 FAT32、exFAT 文件操作，ext4 与 GPT 镜像浏览，NTFS 只读回退，以及卸载 USB 后浏览再恢复挂载。 |
| 2.4.5 | R8 release 包在一加 15 / Android 17 走 HAL 管线，在 MI 6 / Android 14 走 `ps0`，均通过挂载、内容校验和卸载恢复。两机都验证了 LUN 路径残留时的状态判定。 |

MI 6 的 2.4.5 回归确认，vendor 的 `/config` 上应进入 gadget 目录后使用相对路径建立配置链接，绝对路径曾返回 `EPERM`。一加 15 的 HAL 路径在该轮实测需要开启 USB 调试，关闭时会回退 MTP。诊断这些 ROM 时先看现场 gadget、配置链接和 UDC。完整的早期记录可通过 `git log -p -- docs/handoff.md` 查看。

## 2.4.6 冷启动闪屏（2026-12-04，来自下游 fork，作者：Jinmax2）

`targetSdk 34` 下 Android 12+ 会用 `android:icon` 画系统 splash，与 `SplashActivity` 首帧是两套视觉，冷启动会闪一下。现引入 `androidx.core:core-splashscreen:1.0.1`：`Theme.PhoneStick.Splash`（parent `Theme.SplashScreen`）把系统 splash 的图标与底色同启动页统一（`ic_splash_logo` 为同款 SD 卡矢量，颜色取 `@color/md_theme_primary`，随夜间模式解析）；`SplashActivity.installSplashScreen()` 必须早于 `setContentView`（它会同步应用 `postSplashScreenTheme`），再用 `setKeepOnScreenCondition { !rootChecked }` 挂到 Root 检测结束，正常路径不再出现第二个启动画面；无 Root 时先切 Root Guard 再放行首帧。验证：小米 12S（Android 16 / HyperOS）release 包逐帧对比，日夜模式一致，APK +18KB。
