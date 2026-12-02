# PhoneStick 2.5.0 故障排查

先确认镜像类型和 App 显示的挂载状态。U 盘和只读 CD-ROM 走内核 `mass_storage`，可擦写光盘 `.cdr` 走 `ffs.phonestick-cdrw`。主机侧需要看到对应的设备类别。Windows 操作见[构建与 USB 验证](windows.md)。

## U 盘与只读 CD-ROM

先在手机上挂载，再从电脑检查 ADB 和设备端日志。

```text
adb devices
adb logcat -d -s UsbGadgetController ImageCreator ImageStore ImageFsMount CdrImages
```

[设备体检脚本](../tools/device-doctor.sh)可收集 Root、ConfigFS、LUN、镜像标签及近期内核错误。在仓库根目录运行以下命令。

```text
adb push tools/device-doctor.sh /data/local/tmp/
adb shell su -c "sh /data/local/tmp/device-doctor.sh"
```

脚本优先检查第一个 gadget、配置和 LUN。遇到 `ps0` 与 ROM gadget 并存时，可进入 `adb shell`，执行 `su`，再检查实际路径。

```sh
grep ' configfs ' /proc/mounts
ls -l /config/usb_gadget/*/configs/*/ /sys/kernel/config/usb_gadget/*/configs/*/
# 以下以 /config 下的 g1 为例，按上两条命令的结果换成实际路径
cat /config/usb_gadget/g1/UDC
cat /config/usb_gadget/g1/functions/mass_storage.*/lun.*/file
```

在同一个 gadget 下核对 `UDC` 已绑定、配置链接指向对应 `mass_storage.*` 函数、该函数的 `lun.*/file` 指向存在且非空的镜像。App 用 LUN 路径、配置链接和 UDC 绑定判断传统挂载状态。`sys.usb.config` 和 `sys.usb.state` 可用作上下文，直接挂载时以实际配置为准。

| 现象 | 检查与处理 |
|---|---|
| 切换模式后 ADB 消失 | USB gadget 会重新枚举。某些 ROM 的 `ps0` 直接挂载期间没有 ADB，可在 App 卸载后重连。若未切换模式也反复掉线，换数据线或直连电脑 USB 口复测。 |
| LUN 有路径，主机没有盘 | 检查同一个 gadget 上的 UDC 与配置链接，再从主机确认枚举。Windows 另查驱动绑定。主机可能先出现 0 B 节点，等枚举稳定后再读容量。 |
| 能出盘但无盘符 | 检查镜像是裸盘、所选文件系统在主机上是否可读，以及分区是否超出容量。若主机提示初始化，只对可清空的测试镜像操作。 |
| 能读但写入报 `Medium Error`、`I/O error` | 检查 App 的只读或光驱模拟设置。对读写 U 盘，核对内核日志和镜像文件的 SELinux 标签，并优先将旧镜像通过 App 导入共享 `PhoneStick` 目录。 |
| 格式化失败或内核报告 `extends beyond EOD, truncated` | 检查分区末端是否超出镜像长度。对可丢弃的测试数据，可用当前 App 创建并格式化新的镜像。对需保留的镜像，先备份，再诊断原有分区表。 |
| 镜像大小或占用看起来异常 | 在 App 重新打开镜像列表，以逻辑容量和物理占用两个值核对。稀疏空盘的物理占用可以是零。 |

## Windows 驱动绑定

2.3.1 排查时，Redmi K20 Pro 的 `05C6:9015` 复合设备把大容量存储接口放在 `MI_01`。该 Windows 主机上的 OPLUS OEM INF 按硬件 ID 抢先绑定 `WinUSB`，接口的兼容 ID 仍为 `USB\Class_08&SubClass_06&Prot_50`。移除该主机上的冲突包后，`USBSTOR` 绑定成功，盘符和写入恢复，ADB 继续可用。实际 VID/PID、接口号与 `oemNN.inf` 编号由设备和主机决定。

先用 [PowerShell 只读诊断](../tools/diagnose-windows-usb.ps1)或设备管理器核对目标接口的兼容 ID、服务、INF 和提供商。只有确认目标大容量存储接口被 OEM ADB 驱动绑定时，才需要在管理员 PowerShell 中处理对应包。先导出该包，确认 `pnputil /export-driver` 成功且备份里有实际 INF，再卸载该包并重新扫描。把下面的 `oemNN.inf` 替换为现场确认的编号。

```powershell
$driverInf = 'oemNN.inf'
$driverBackup = Join-Path $env:TEMP ('phonestick-driver-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $driverBackup | Out-Null
pnputil /export-driver $driverInf $driverBackup
if ($LASTEXITCODE -ne 0) { throw '驱动导出失败' }
Get-ChildItem -Path $driverBackup -Filter *.inf -File -Recurse
```

核对导出的 INF 后再继续以下操作。删除包可能影响使用同一驱动包的其他设备。

```powershell
pnputil /delete-driver $driverInf /uninstall /force
pnputil /scan-devices
```

用设备管理器确认目标接口已绑定 `USBSTOR`，重新挂载镜像，再验证磁盘或光驱。若需恢复，在管理员 PowerShell 中对实际导出的 INF 执行 `pnputil /add-driver "导出的 INF 完整路径" /install`，再运行 `pnputil /scan-devices`。[旧版驱动修复脚本](../tools/fix-windows-usb-driver.ps1)会扫描主机上的所有匹配接口并处理相应 INF，`-Restore` 只在指定备份目录顶层查找 INF。定向处理时使用上面的流程。

## 可擦写光盘（`.cdr`）

- **App 报挂载失败或状态未知**。先读取 App 的错误文本。若提示配置中断，先在手机点「卸载光盘」恢复 USB 配置，再重试。已连上 ADB 时可用 `adb shell "su -c 'cat /dev/phonestick-cdrw/log'"` 查看原生进程日志。部分早期失败发生在进程启动之前，以 App 错误为准。
- **系统能看到光驱、打不开空白介质**。在主机的光驱列表和刻录软件里先确认新设备与介质状态。Linux 用 `lsblk -o NAME,TYPE,SIZE,MODEL` 和 `wodim`，Windows 查看 `CDROM` 设备类。空白介质需先刻录或由支持固定包写入的主机格式化为 UDF。
- **回收无变化或提示失败**。在主机关卷并卸载，再从 App 卸载光盘，随后使用「释放光盘空间」。当前回收路径适用于已关卷的受支持 UDF 2.01 布局。ISO9660 顺序刻录会话的全盘重置走「擦除光盘」，这会清除介质内容。
- **迁移后会话或格式化状态变化**。离线备份同时保留 `.cdr` 和同名 `.cdr.meta`。App 单文件导入读取镜像内容并推断初始状态。容量、刻录和恢复说明见 [CD-RW 指南](cdrw.md)。

## 既有版本结论

- **2.3.0 → 2.3.1**。Redmi K20 Pro 的内核 `file-storage` 线程写入 `app_data_file` 时被 SELinux 拒绝。迁到 `/data/media/0/PhoneStick` 后，`media_rw_data_file` 标签下的读写通过。普通权限位和 `nofua` 解决的是不同层面的问题。
- **2.3.0 → 2.3.1**。旧镜像使用写死的 2 GiB MBR 分区长度，小镜像的分区超出文件末端，即使格式化工具退出为零也会丢写入。当前 App 按镜像容量生成 MBR，在 loop 分区上格式化，检查分区长度和文件系统签名。
- **2.4.3 → 2.4.5**。修正 LUN 路径残留导致的挂载误报。后续直接挂载解决了一部分 ROM 的 HAL 回退问题。MI 6 与一加 15 的验证范围见[开发交接](handoff.md)。旧版详细排查过程可在 Git 历史查看。
