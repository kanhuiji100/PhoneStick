# PhoneStick

PhoneStick 可以把已取得 Root 权限的 Android 手机变成 **USB U 盘、只读 CD-ROM 光驱或可擦写 CD-RW 光驱**。这是 [mingww64/PhoneStick](https://github.com/mingww64/PhoneStick) 的中文分支，当前版本为 **2.5.1**（versionCode 29）。

<p align="center">
  <img src="docs/img/screenshot_main.png" width="320" alt="PhoneStick 主界面">
  <img src="docs/img/screenshot_cdrw.png" width="320" alt="PhoneStick 可擦写光盘界面">
</p>

## 下载与安装

下载并安装 [`PhoneStick-2.5.1-cn.apk`](https://github.com/kanhuiji100/PhoneStick/releases/download/v2.5.1/PhoneStick-2.5.1-cn.apk)，也可以在电脑上运行 `adb install -r PhoneStick-2.5.1-cn.apk`。如果已安装的版本签名不同，请先备份镜像，再卸载旧版并安装新版。 [GitHub Release](https://github.com/kanhuiji100/PhoneStick/releases/tag/v2.5.1)

- 手机需为 ARM64，运行 Android 7.0 或更新版本，并能为 PhoneStick 授予 Root 权限（例如通过 Magisk、KernelSU 或 APatch）。
- U 盘和 CD-ROM 需要内核提供 USB Mass Storage gadget（`f_mass_storage`）和可用的 ConfigFS gadget。CD-RW 需要 USB gadget ConfigFS 和 FunctionFS，实际可用性取决于手机内核和 ROM。

## 使用

| 目标 | 操作 |
| --- | --- |
| 挂载 U 盘 | 选择或导入裸磁盘镜像（如 `.img`、`.raw`、`.bin`），或者创建 FAT32、exFAT、ext4 或未格式化的镜像，然后点击「挂载 U 盘」。默认读写，需要写保护时打开「只读模式」。在手机上格式化需要 ROM 提供相应工具。 |
| 挂载只读光盘 | 选择 `.iso`，打开「光驱模拟」，再挂载。 |
| 刻录或擦除光盘 | 创建「可擦写光盘（.cdr）」，或导入已有 `.cdr`，然后点击「挂载光盘」。在电脑上刻录或访问光盘文件。卸载后可用「擦除光盘」清空介质，或用「释放光盘空间」回收受支持 UDF 卷的空闲块。详见 [CD-RW 使用与兼容性](docs/cdrw.md)。 |
| 在手机上管理镜像内的文件 | 从主界面或镜像列表的菜单打开「浏览文件」。可查看和导出文件，有可写内核驱动时还可导入、删除、建目录和重命名。内核挂载失败时，NTFS 可使用内置只读解析器。详见 [镜像内文件浏览](docs/browse.md)。 |
| 回收磁盘镜像的占用 | 先从电脑弹出介质，再从 PhoneStick 卸载。对 FAT32、exFAT、NTFS 或 ext4 镜像，选择「释放未使用空间」。支持 MBR 主分区、GPT 和无分区表的镜像，逐个处理识别到的分区。 |

磁盘镜像默认稀疏分配，`.cdr` 始终稀疏创建。电脑看到完整逻辑容量，手机占用随写入增长。在电脑上删除文件后，使用对应的回收菜单才能释放手机上的镜像块。通过普通文件复制、MTP 或 `adb push` 迁移镜像时，空洞可能被填实。备份 CD-RW 时，请同时保留 `.cdr` 与同名 `.cdr.meta`，以保存会话和格式化状态。 [镜像与空间回收设计](docs/design.md)

USB 大容量存储按原始扇区访问后备文件。请先将动态 VHD、QCOW2 或 VDI 等容器转换为 raw 镜像，再用 PhoneStick 挂载。设备上当前挂载的镜像需要先卸载，才能切换到另一种 USB 介质。

### CD-RW 实测

Redmi K20 Pro 搭配 Linux 已验证 USB 枚举、ADB 重连、ISO 刻录与读回、快速擦除和 UDF 空间回收。UDF 测试释放了 **13.23 MiB**，保留文件的 SHA-256 一致。**16 GiB** 空白光盘镜像创建时分配了零个数据块。Windows CD-RW（资源管理器和 ImgBurn）尚未实测。

CD-RW 的 MMC 容量上限为 **8 TiB 减 2,048 字节**。实际容量还受手机文件系统的单文件上限、可用空间和主机刻录软件限制。 [CD-RW 容量说明](docs/cdrw.md#容量限制)

## 构建和测试

在仓库根目录用 Android Studio 打开工程，或配置 JDK 17（也可使用 JDK 21）和 Android SDK 34 后运行 Gradle。SDK 路径可用 `ANDROID_HOME` 或 `local.properties` 的 `sdk.dir` 配置。项目的 `compileSdk` 和 `targetSdk` 均为 34。

```bash
./gradlew assembleRelease
```

也可使用仓库提供的构建容器（JDK 21、Android SDK 34）。

```bash
docker build -t ps-build sdkbuild
docker run --rm -v "$PWD:/work" -w /work ps-build ./gradlew assembleRelease
```

本地 Release 产物为 `app/build/outputs/apk/release/app-release.apk`。构建会打包已有的 ARM64 原生工具 `pstrim` 和 `pscdrw`。修改 C 源码时，按 [原生工具构建说明](native/README.md) 更新相应二进制后再构建 APK。

[GitHub Actions CI](.github/workflows/ci.yml) 生成测试镜像、运行 JVM 单元测试与 `pstrim` 主机回归，并构建 Debug APK。CD-RW 的 C 和 Python 主机回归可在 Linux 上单独运行。

```bash
make -C native/cdrw test
```

## 文档与排查

- [Windows U 盘使用与检查](docs/windows.md) · [常见故障](docs/troubleshooting.md)
- [CD-RW 使用与兼容性](docs/cdrw.md) · [镜像内文件浏览与离线测试](docs/browse.md)
- [镜像与空间回收设计](docs/design.md) · [原生工具](native/README.md) · [维护说明](docs/handoff.md)

## 致谢

冷启动闪屏修复（2.5.1）由 [Jinmax2/PhoneStick](https://github.com/Jinmax2/PhoneStick) 贡献，原作者：Jinmax2。

## 许可证

项目使用 MIT 许可证。CD-RW 的 MMC 实现来自 RP2350 CD-RW emulator，并保留其 MIT 许可和署名。 [项目许可证](LICENSE) · [CD-RW 许可证](native/cdrw/LICENSE)
