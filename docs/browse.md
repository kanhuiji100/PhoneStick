# 镜像内文件浏览

在主界面选择磁盘镜像后，从右上角菜单点「浏览文件」，也可以从镜像列表每行的 `⋮` 进入。目录浏览显示文件大小和修改时间，支持通过 Android 文件选择器（SAF）将文件「导出到手机」。可写时还能多选导入文件、新建文件夹、重命名和删除。导入遇到同名文件会提示失败，删除文件夹会一并删除其中的内容。

## 支持的镜像与访问方式

| 镜像内文件系统 | 访问方式 |
| --- | --- |
| FAT32、FAT12／16 | 通过内核 `vfat` 浏览，有可写挂载时可修改。 |
| exFAT | 依赖内核 `exfat` 或 `sdfat`。 |
| ext 系列 | 识别 ext2／ext3／ext4，尝试内核 `ext4` 或 `ext2` 驱动。 |
| NTFS | 优先尝试内核 `ntfs3`、`ntfs`、`ufsd`。内核挂载均失败时，可通过内置 NTFS 解析器查看和导出。写入取决于设备上的驱动及实际挂载模式。 |
| ISO9660 | 依赖内核 `iso9660`，只读。 |
| 可擦写光盘 `.cdr` | 在电脑上挂载后浏览。 [CD-RW 使用说明](cdrw.md) |

界面会标注只读状态。内置 NTFS 解析器支持常规文件、非驻留数据和稀疏数据，遇到 NTFS 压缩或 EFS 加密文件会提示读取失败。

## 分区与 USB 挂载

- 支持 512 字节扇区的 MBR 主分区、GPT（最多读取 128 个条目）及无分区表的镜像。MBR 扩展分区中的逻辑分区不会展开。浏览器按容量从大到小尝试内核挂载，只打开第一个能挂载的卷。所有内核挂载失败后，再尝试内置 NTFS 只读解析器。
- 若该镜像正通过 USB 提供给电脑，请先在电脑上弹出介质，再确认 App 的「卸载并浏览」。退出浏览页时，若此次浏览触发了卸载，App 会尝试按原有的只读／CD-ROM 设置重新挂载。
- 内核路径通过 `losetup` 按分区偏移建立 loop 设备，尝试读写和只读挂载，再根据 `/proc/mounts` 判定实际权限。导入和导出以流传输。退出时先卸载文件系统，再释放 loop 设备。排查时，若 Root shell 和 App 处在不同的 mount namespace，请在 App 所用的命名空间查看挂载。
- 文件名含换行符时可能在目录列表里显示异常。单个目录包含大量文件时，首次列出内容会花更长时间。

## 离线验证

在 Linux 上从仓库根目录运行。生成镜像需要 Root、可用的 loop 设备，以及 `dosfstools`、`exfatprogs`、`ntfs-3g`、`e2fsprogs`、`util-linux` 和提供 `sfdisk` 的包。Gradle 测试还需要 [Android 构建环境](../README.md#构建和测试)。先生成镜像再运行测试，使依赖镜像的用例也能执行。

```bash
sudo bash tools/make-fs-test-images.sh "$PWD/.testdata"
./gradlew :app:testReleaseUnitTest \
  -Dps.test.image.fat32="$PWD/.testdata/fat32.img" \
  -Dps.test.image.exfat="$PWD/.testdata/exfat.img" \
  -Dps.test.image.ntfs="$PWD/.testdata/ntfs.img" \
  -Dps.test.image.ext4="$PWD/.testdata/ext4.img" \
  -Dps.test.image.ntfsnopt="$PWD/.testdata/ntfs-nopt.img" \
  -Dps.test.image.gpt="$PWD/.testdata/gpt-fat32.img"
```

JVM 用例覆盖分区／文件系统识别、NTFS 目录读取、中文文件名、非驻留文件校验及 toybox／GNU `stat` 输出解析。 [CI 配置](../.github/workflows/ci.yml)

Xiaomi 15 的既有真机测试验证了 FAT32 导入、删除和导出，exFAT 中文文件名及目录重命名，ext4 和 GPT 浏览，以及 NTFS 在缺少内核驱动时降级为只读。导出的 3 MiB 非驻留文件哈希一致。通过 USB 挂载的镜像在退出浏览后重新挂载成功，loop 设备完成清理。
