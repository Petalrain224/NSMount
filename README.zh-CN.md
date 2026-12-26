# NSMount

[English](README.md) | [简体中文](README.zh-CN.md)

NSMount 是一个基于 root/Zygisk 的挂载命名空间管理器。一个 **space** 是一组具名挂载规则。映射应用启动时，NSMount 会等待 Android 完成应用 specialization，再将该 space 的挂载规则应用到该应用最终的私有挂载命名空间。应用进程本身从不读取仅 root 可访问的配置：root companion 和 daemon 会在每次请求时重新校验。未映射的应用会收到 `kNotFound`，不会获得 namespace FD，也不会产生任何 NSMount 挂载。

## 工作原理

- `nsmount-daemon` 持有仅 root 可访问的抽象 Unix socket（`@nsmount`），并在每次请求时以 `apps.conf` 为唯一权威来源进行判定。
- 在 Zygisk `preAppSpecialize` 阶段，模块经 root companion 解析包名。若包已映射，companion 创建共享内存控制页，连同 space ID 返回给应用，并等待应用进入 `postAppSpecialize`；未映射包收到 `kNotFound` 后立即返回。
- 在 `postAppSpecialize` 阶段，应用通过共享控制页写入就绪标志并阻塞。companion 打开该应用进程的 `/proc/<pid>/ns/mnt`，携带最终命名空间 FD 向 daemon 发送 `kApplyNamespace`。
- daemon 再次根据 `apps.conf` 解析包名，fork 一个短生命周期 applier；applier 对应用最终挂载命名空间调用 `setns()`，校验已加入的 namespace inode 与传入 FD 一致，然后在该命名空间中应用 `mounts.conf`。这里不会调用 `unshare()`，因为必须让应用最终的命名空间本身接收到挂载。执行结果先返回给 companion，再返回给阻塞中的应用。
- 模块不安装任何 hook，并请求 `DLCLOSE_MODULE_LIBRARY`，使 Zygisk 在 specialization 后卸载模块库，而不是将其留在目标进程中。
- NSMount 从不执行全局 umount。挂载存在于每个应用的私有挂载命名空间中，并在该命名空间消失后由内核释放。停止 daemon 只会终止后续挂载请求；已经运行的映射应用会保留当前挂载，直到被强制停止。

## 配置

根目录：`/data/adb/nsmount/`

### `apps.conf`

```conf
# <package> <space-id>
com.example.app work
com.example.other media
```

规则：

- 每条非注释行必须恰好包含两个以空白分隔的字段。
- 包名必须是合法的 Android 包名。
- space ID 需匹配 `[A-Za-z0-9][A-Za-z0-9._-]{0,63}`。
- 拒绝重复的包映射。

### `spaces/<space-id>/mounts.conf`

```conf
bind /data/local/tmp/nsmount-src /mnt/nsmount/src ro recursive
tmpfs /mnt/nsmount/cache size=64m nosuid nodev noexec mode=0770
mount none /mnt/nsmount/tmp -t tmpfs -o size=32m
umount /mnt/nsmount/old lazy optional
remount /mnt/nsmount/src ro
move /mnt/nsmount/a /mnt/nsmount/b
propagate /mnt/nsmount shared
mkdir /mnt/nsmount/dir uid=1000 gid=1000 mode=0770 parents
chown 1000:1000 /mnt/nsmount/dir recursive
chmod 0755 /mnt/nsmount/dir recursive
chcon u:object_r:app_data_file:s0 /mnt/nsmount/dir
exec as=0 echo ready
```

完整命令与选项见 [docs/configuration.md](docs/configuration.md)。`exec` 通过 `/system/bin/sh` 执行命令。

路径必须是绝对路径，不能包含空白，不能是 `/`，也不能包含 `..`。末尾和重复的斜杠会被规范化。选项可以用空白或逗号分隔。`/data/data` 这类中间符号链接会被跟随，但最终目标本身不能是符号链接。

支持的选项：

- `ro`
- `nosuid`、`nodev`、`noexec`
- `recursive`（仅 bind）
- `access=app`
- `uid=N`、`gid=N`、`mode=OCTAL`
- `context=auto|app|u:object_r:...`

`access=app` 和 `context=auto|app` 使用 Zygisk 为本次启动上报的精确 `app_data_dir`，读取该目录的 UID/GID 和 `security.selinux` 上下文，然后**递归修改挂载树**。如果目录不可用，NSMount 会回退到请求中的 UID/GID，并跳过上下文复制。这是显式启用的高风险功能。除非请求，bind 挂载不会复制所有者信息。

配置命令在应用最终命名空间中按顺序执行，路径按应用最终视图解析。重复目标会先卸载旧挂载再挂载以避免堆叠；`umount` 支持 `optional` 以忽略已经不存在的挂载点。每次应用启动都会在其最终命名空间中执行完整配置。

daemon 会在每次请求时重新读取 `apps.conf` 和 `mounts.conf`。配置修改会在下一次启动映射应用时生效；已经运行的应用会保留旧命名空间，直到被强制停止。

## 构建

原生组件和 APK 由 GitHub Actions 构建。在 Linux 本地可执行：

```bash
ANDROID_NDK_HOME=/path/to/ndk scripts/build-native.sh
scripts/package-module.sh
./gradlew assembleDebug
```

workflow 还会运行宿主机侧的解析器/IPC 测试。

## 安装与实机验收

1. 在启用 Zygisk 的 Magisk/KernelSU 中安装 `nsmount-module.zip`。
2. 安装 manager APK。
3. 创建两个 space，并分别配置不同的 `bind`/`tmpfs` 挂载。
4. 在管理器中或 `apps.conf` 里，将应用 A 映射到一个 space，将应用 B 映射到另一个 space。
5. 强制停止并启动 A，检查 `cat /proc/<A-pid>/mountinfo`。
6. 启动未映射的应用 C，确认其 mountinfo 中不包含 NSMount 挂载。
7. 停止 daemon，确认不存在全局挂载。此前已经运行的应用会保留其私有命名空间中的挂载，直到被强制停止。

配置修改会在修改后启动的应用上生效。已经运行的应用会保留旧命名空间，直到被强制停止。

## 设备诊断

强制停止并重新启动映射应用后：

```bash
# 应用/companion 决策、映射解析和挂载应用结果
adb logcat -d -s NSMount

# daemon 侧鉴权、映射解析和 applier/挂载错误
adb shell su -c 'tail -n 200 /data/adb/nsmount/daemon.log'

# 确认目标进入了不同的挂载命名空间并能看到挂载
adb shell su -c 'cat /proc/<target-pid>/mountinfo'
adb shell su -c 'readlink /proc/<target-pid>/ns/mnt'
adb shell su -c 'readlink /proc/1/ns/mnt'
```

未映射应用应记录 `package is not mapped`，且其 mountinfo 不能包含配置的 NSMount 目标。映射应用应在 `prepared space` 之后记录 `applied space`；挂载失败会在 logcat 和 `daemon.log` 中记录为 `mount application failed`。

## 已知设备风险

- 在 specialization 之后应用挂载，依赖 root companion 能打开 `/proc/<pid>/ns/mnt`，以及 daemon/applier 保有执行 `setns()` 和 `mount()` 所需的能力。失败会由 companion（`cannot open final app mount namespace`）和 applier 记录。
- 设备上的 SELinux 策略必须允许 companion/daemon/`SCM_RIGHTS` 路径及命名空间操作。
- `DLCLOSE_MODULE_LIBRARY` 会在 specialization 后移除本模块库，但某些实现上 Zygisk 框架自身的注入映射仍可能可见。在将匿名可执行映射归因于本模块前，请先检查 `/proc/<pid>/maps`。
- 某些 ROM 可能在 `postAppSpecialize` 之后才创建或替换应用专属挂载。如果配置的目标缺失或被覆盖，请先检查 `/proc/<target-pid>/mountinfo` 和挂载应用日志，再调整路径。
- `access=app` 会递归修改挂载源树；仅当源目录专用于 NSMount 且你明确需要该操作时使用。
