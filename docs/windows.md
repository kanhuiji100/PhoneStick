# PhoneStick 2.5.0 Windows 构建与 USB 验证

在 Windows PowerShell 中从仓库根目录运行下列命令。手机需已 root，使用支持数据传输的 USB 线。通过 ADB 安装或排查时，请启用 USB 调试并在手机上接受主机授权。

## 构建与安装

准备 JDK 17 或 21、Android SDK Platform 34、Build-Tools 34.0.0 和 Platform-Tools。项目使用 AGP 8.5.0 和 Gradle Wrapper 8.7。首次构建需要访问 Google Maven、Maven Central 和 JitPack。

```powershell
# 按本机安装位置调整，在当前 PowerShell 会话生效
$env:JAVA_HOME = 'C:\Program Files\Android\Android Studio\jbr'
$env:ANDROID_HOME = "$env:LOCALAPPDATA\Android\Sdk"
$env:Path = "$env:JAVA_HOME\bin;$env:ANDROID_HOME\platform-tools;$env:Path"

java -version
adb devices
.\gradlew.bat :app:assembleDebug
adb install -r .\app\build\outputs\apk\debug\app-debug.apk
```

也可以在仓库根目录的 `local.properties` 中用 `sdk.dir` 指定 SDK，例如 `sdk.dir=C:/Android/Sdk`。构建 release 包运行 `.\gradlew.bat :app:assembleRelease`，产物在 `app\build\outputs\apk\release\app-release.apk`。2.5.0 的 `versionCode` 为 `28`。如遇 `INSTALL_FAILED_UPDATE_INCOMPATIBLE`，改用与已安装应用兼容的 APK，或备份所需数据后通过手机设置卸载旧应用再安装。

打开 PhoneStick 并在 Root 管理器中授权。运行 `adb shell su -c id` 可单独检查 ADB shell 的权限，预期输出含 `uid=0`。

## 验证 U 盘

1. 在手机上选择或创建一个测试磁盘镜像。首次验证可用 FAT32 镜像，保持「只读模式」和「光驱模拟」关闭，再点「挂载 U 盘」。
2. 对比挂载前后的 `Get-Disk` 输出，按设备名称与容量找到手机提供的 USB 磁盘。在资源管理器向对应盘符写入并读回一个测试文件。空白裸盘或 Windows 不识别的文件系统可能只有磁盘设备。Windows 提示初始化或格式化时，先确认该镜像可以清空。
3. 在 Windows 安全弹出测试盘，回到手机点「卸载 U 盘」。核对测试盘已移除或显示无介质。可在 PhoneStick 的镜像浏览页复查刚写入的文件。

```powershell
Get-Disk | Where-Object BusType -eq 'USB' | Format-Table Number,FriendlyName,Size,PartitionStyle
Get-Volume | Format-Table DriveLetter,FileSystemLabel,FileSystem,Size
```

Windows 看不到这块盘时，先运行[只读诊断脚本](../tools/diagnose-windows-usb.ps1)。脚本的手机端检查固定在 `/config/usb_gadget/g1` 的 `mass_storage.0/lun.0` 与 `configs/b.1`，适用于采用这些路径的 ROM。走 `ps0` 直接挂载或使用其他 ConfigFS 路径时，以 App 状态、实际 gadget 和 Windows 枚举结果交叉确认。脚本也会列出其他 USB 盘，按挂载前后差异核对。

```powershell
powershell -ExecutionPolicy Bypass -File .\tools\diagnose-windows-usb.ps1
```

如目标接口的兼容 ID 为 `USB\Class_08&SubClass_06&Prot_50`，却被 OEM ADB 驱动绑定为 `WinUSB`，见[驱动绑定排查](troubleshooting.md#windows-驱动绑定)。

## 验证 CD-ROM 或 CD-RW

| 模式 | 手机端操作 | Windows 侧检查 |
|---|---|---|
| CD-ROM | 选择已有光盘镜像（例如 `.iso`），打开「光驱模拟」，点「挂载 U 盘」 | 查找新光驱并读取已有介质。 |
| CD-RW | 在创建镜像时选择「可擦写光盘（.cdr）」，选中后点「挂载光盘」 | 先确认新光驱出现，再在支持 CD-RW 的软件中查看空白介质和可写状态。 |

```powershell
Get-PnpDevice -PresentOnly -Class CDROM | Format-Table Status,FriendlyName,InstanceId
Get-CimInstance Win32_CDROMDrive | Format-Table Drive,Name,MediaLoaded,PNPDeviceID
```

先关闭电脑上的写入并卸载介质，再到手机卸载。测试 CD-RW 快速擦除时，请使用可丢弃的测试光盘。`Get-Disk` 和 U 盘脚本的磁盘计数只用于磁盘验收。2.5.0 的 CD-RW 刻录、读回和擦除已在 Linux 验证，Windows 光驱枚举、资源管理器和 ImgBurn 尚待实测。刻录及空间回收条件见 [CD-RW 指南](cdrw.md)。

## 常见环境问题

- `adb devices` 显示 `unauthorized` 时，解锁手机并确认 USB 调试授权。切换 USB 模式会重新枚举，等切换完成后再查。静置时持续掉线，可替换数据线并直连主机 USB 口。
- `sdk.dir` 无效时，核对目录及 SDK 组件。Windows 路径可用正斜杠。`libsu` 解析失败时，检查 Gradle 对 JitPack 的访问。
- 手机端 shell 脚本须为 LF。[仓库行尾配置](../.gitattributes)已固定 `*.sh` 为 LF。需要运行多条 root 命令时，可进入 `adb shell` 后再执行 `su`，避免跨两层 shell 转义。
