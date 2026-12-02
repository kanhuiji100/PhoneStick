# 原生工具

PhoneStick 的 APK 打包两个 ARM64 静态可执行文件。常规 Gradle 构建直接使用 `app/src/main/assets/` 中的版本。修改下列 C 源码时，先执行相应的编译命令更新资产，再构建 APK。

## 磁盘镜像 pstrim

[`pstrim.c`](pstrim.c) 用于「释放未使用空间」。它识别 FAT32、exFAT、NTFS 和 ext4，按 MBR 主分区、GPT 或整个无分区表的镜像查找文件系统空闲块。ext4 的 `BLOCK_UNINIT` 组按元数据保护范围处理。工具还可对已分配、内容全零的区间打洞，保留镜像逻辑长度。 [磁盘回收设计](../docs/design.md#磁盘镜像回收)

在仓库根目录用 GNU AArch64 交叉编译器构建。运行时 App 将资产释放为 `/data/local/tmp/pstrim`，以 Root 执行。

```bash
aarch64-linux-gnu-gcc -static -O2 -Wall \
  -o app/src/main/assets/pstrim native/pstrim.c
```

使用工具前先卸载镜像，确保没有 USB LUN 或本地 loop 挂载正在访问它。命令的参数顺序如下。

```text
pstrim <image>              # 就地回收空间
pstrim <image> --dry-run    # 预估打洞范围，保留原镜像
pstrim <image> --stats      # 预估回收并输出 ext4 位图／保护区统计
pstrim --map <image>        # 列出实际分配区间，最多 400 条
pstrim --fitrim <mountpoint> # 单独对已挂载的文件系统发出 FITRIM
```

回收结果的 `before`、`after` 是实际已分配的字节数，`punched` 是打洞覆盖的逻辑字节数。后者包含可能已存在的空洞。

在 Linux 上运行主机回归需要 Root、可用的 loop 设备及 `gcc`、`dosfstools`、`exfatprogs`、`ntfs-3g`、`e2fsprogs`、`util-linux` 和提供 `sfdisk` 的包。脚本在工作目录生成测试镜像，用主机编译的 `pstrim` 执行回收并检查内容和文件系统结构。

```bash
sudo bash tools/regression-pstrim.sh "$(mktemp -d)"
```

## 可擦写光盘 pscdrw

[`cdrw/`](cdrw/) 实现 FunctionFS 上的 USB Bulk-Only Transport、SCSI／MMC 命令、稀疏介质和会话状态，以及 UDF 2.01 空间回收。App 以 Root 调用 [`pscdrw-gadget.sh`](../app/src/main/assets/pscdrw-gadget.sh) 管理 USB 接口，并调用 `pscdrw` 创建、导入、擦除和回收镜像。 [CD-RW 使用与真机结果](../docs/cdrw.md)

在 Linux 上用 `make`、C 编译器和 Python 3 编译主机程序并跑回归。测试覆盖介质状态、SCSI 命令及 UDF 空间回收。

```bash
make -C native/cdrw all test
```

使用 Android NDK 的 AArch64、API 24 工具链重新生成 APK 内的 `pscdrw`。以下命令使用 Linux x86-64 的工具链路径。

```bash
make -C native/cdrw android \
  ANDROID_CC="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android24-clang"
./gradlew assembleRelease
```

`pscdrw` 的 `create` 使用字节容量，须为 2,048 的整数倍。`reclaim` 对离线、已格式化且通过校验的 UDF 介质执行回收，输出实际释放的字节数。`erase` 会清空数据和会话状态。创建或修改 `.cdr` 时，请将它与对应的 `.cdr.meta` 一起管理。
