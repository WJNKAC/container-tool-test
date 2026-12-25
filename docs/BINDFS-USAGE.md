# BINDFS passthrough 挂载：使用说明与单独编译

本文面向使用者：如何在 ruri 里用 `BINDFS::` 挂载源（§1–§3），以及如何只编译
bindfs/libfuse 而不编 ruri（§4）。集成设计见
`bindfs-passthrough-integration.md`，ruri 侧构建与测试见 `BINDFS-BUILD-TEST.md`。

## 1. 挂载语法

```sh
ruri -m "BINDFS::<source>" <容器内目标路径> <容器目录>
ruri -m "BINDFS::<选项>::<source>" <容器内目标路径> <容器目录>
```

选项段（可选，逗号分隔，最后用 `::` 与 source 分隔）：

| 选项 | 值 | 说明 |
|---|---|---|
| `backend=` | `auto`（默认） / `off` / `v1-android` / `v1:<nr>` / `v2-upstream` | passthrough 后端；`auto` 自动探测，不支持则降级为普通 bindfs 并在 stderr 告警 |
| `uid=` | 纯数字 | bindfs 的 `--force-user` |
| `gid=` | 纯数字 | bindfs 的 `--force-group` |
| `other` | 标志位 | 允许其他用户访问（fuse `allow_other`） |
| `create-as-user` | 标志位 | 新文件按调用者身份落盘（root 挂载时默认） |
| `create-as-mounter` | 标志位 | 新文件按 bindfs 挂载进程身份落盘 |
| `create-user=<n>` | 纯数字 | 落盘 uid 强制为 `<n>`（`--create-for-user`） |
| `create-group=<n>` | 纯数字 | 落盘 gid 强制为 `<n>`，如 1023=media_rw（`--create-for-group`） |
| `create-perms=<spec>` | 字符集限定的权限规则 | 新文件权限位（`--create-with-perms`）；**spec 不能含逗号**（选项段以逗号分隔），多规则需直接调 bindfs |

约束（加固规则，commit 02eb209 + f749190b）：

- source 必须是**宿主绝对路径**；
- 选项段中任何一项不在上表内 → 整串视为 source 路径（防 `::` 逃逸注入）；
- backend 值白名单校验，uid/gid 必须纯数字。

## 2. 典型用法

### 2.1 Android 设备端（Termux）

```sh
# bindfs 二进制路径任选其一：
#  a) 环境变量
sudo RURI_BINDFS_BIN=$PWD/tool/bin/bindfs-pt-android \
  ./tool/bin/ruri -u -S \
  -m "BINDFS::backend=auto,uid=1000,gid=1000,other::/data/media/0" /mnt ./rootfs

#  b) 放到 ruri 旁边，命名为 ruri-bindfs（免环境变量）
cp tool/bin/bindfs-pt-android tool/bin/ruri-bindfs
sudo ./tool/bin/ruri -u -S -m "BINDFS::/data/media/0" /mnt ./rootfs

#  c) 或放入 $PATH 并命名为 bindfs
```

容器内验证：

```sh
md5sum /mnt/某文件          # 与源一致
stat -f /mnt               # 显示 fuse.bindfs
ls -ln /mnt                # uid/gid 映射生效
```

卸载：

```sh
sudo ./tool/bin/ruri -U ./rootfs   # 多轮 umount + 超时 lazy detach，无残留
findmnt | grep -i fuse             # 确认无 fuse.bindfs 残留
```

### 2.2 视图权限 vs 落盘权限

`uid=/gid=`（`--force-user/--force-group`）**只改挂载视图的显示**，不影响真实落盘。落盘身份由 create 请求决定：

- root 挂载时 bindfs 默认 `--create-as-user`：按容器内调用者的 uid/gid 落盘；
- group 常由底层父目录的 setgid 位继承（如 `/data/media/0` → media_rw）。

控制落盘身份/权限：容器内以普通用户操作（`ruri -E 1000`）、`create-as-mounter`、`create-user=/create-group=/create-perms=`，例如：

```sh
# 容器内新文件统一落成 uid=1000、gid=1023(media_rw)
-m "BINDFS::backend=auto,uid=1000,gid=1000,other,create-user=1000,create-group=1023::/data/media/0"
```

### 2.3 主机（x86 Linux）

```sh
export RURI_BINDFS_BIN=$PWD/projects/bindfs/src/bindfs
sudo ./projects/ruri/ruri -r <rootfs> -m "BINDFS::backend=auto,uid=0::$PWD/test-src" /mnt/data sh
```

## 3. 常见问题排查

| 现象 | 原因 / 处理 |
|---|---|
| `realpath() failed for source BINDFS:...` | 前缀写成了单冒号 `BINDFS:`，必须 `BINDFS::` |
| `BINDFS source must be an absolute path: backend=...` | ① 设备 ruri 二进制旧于 f749190b（选项段校验 bug，重编）；② 命令里混入全角逗号/负号 |
| `unknown option '−u'` | 复制粘贴引入了 U+2212 数学负号，手敲 ASCII 减号；可用 `echo -n '-u' \| od -c` 验证（应为 `2d 75`） |
| bindfs 动态链到 Termux 的 `libfuse3.so` | 那是**未打补丁**的版本，无 passthrough 能力；必须静态链接补丁版 `libfuse3.a`（见 §4），`ldd bindfs` 中不应出现 `libfuse3.so` |
| 挂载成功但无 passthrough | `backend=auto` 降级；内核需支持对应 passthrough（V1: MTK bit31+bit30，V2: ≥5.15），stderr 有 `...disabling` 告警 |
| Termux 编 ruri 时 configure 失败 | 用 `RURI_CONF` 变量，默认已带 `--disable-libseccomp --disable-libcap`（Termux 缺 `<sys/capability.h>`） |
| `-U` 报 "container directory does not exist" | 必须给容器目录：`ruri -U ./rootfs` |

## 4. 单独编译（不编 ruri）

### 4.1 主机（x86 Linux）

libfuse（补丁版，subtree 位于 `projects/libfuse/v1-android`）：

```sh
LIBFUSE_DIR=projects/libfuse/v1-android
meson setup "$LIBFUSE_DIR/build" "$LIBFUSE_DIR" --prefix="$PWD/build/lf" \
  -Ddefault_library=both -Dutils=false -Dexamples=false -Dtests=false \
  -Duseroot=false -Ddisable-mtab=true -Denable-io-uring=false
ninja -C "$LIBFUSE_DIR/build" && ninja -C "$LIBFUSE_DIR/build" install
```

bindfs（autotools，源树内亦可，见 `projects/bindfs/docs/BUILD-TEST.md` §8）：

```sh
cd projects/bindfs
PKG_CONFIG_PATH="$OLDPWD/build/lf/lib/pkgconfig" \
CPPFLAGS="-I$OLDPWD/build/lf/include" \
LDFLAGS="-L$OLDPWD/build/lf/lib -Wl,-rpath,$OLDPWD/build/lf/lib" \
CFLAGS="-DFUSE_USE_VERSION=34" ./configure && make
# 产物：projects/bindfs/src/bindfs
```

### 4.2 Android（Termux on-device 或 NDK 交叉）

一键脚本（推荐，自动处理补丁检查、头文件/静态库缺失补装、include 路径探测）：

```sh
NDK_CLANG=$TOOLCHAIN/bin/aarch64-linux-android26-clang \
  ./scripts/build-bindfs.sh android
# 产物：projects/bindfs/bindfs-pt-android（静态链接 libfuse3.a）
```

手动等价步骤（理解脚本行为用）：

```sh
LF=$PWD/build/lf
# 1) 编 libfuse：必须用 NDK clang（默认 cc 产出 glibc 版 .so，bionic 链接失败）
CC=$NDK_CLANG meson setup projects/libfuse/v1-android/build projects/libfuse/v1-android \
  --prefix=$LF -Ddefault_library=both -Dutils=false -Dexamples=false \
  -Dtests=false -Duseroot=false -Ddisable-mtab=true -Denable-io-uring=false
ninja -C projects/libfuse/v1-android/build && ninja -C projects/libfuse/v1-android/build install
# 2) 编 bindfs：android26 起 API（android24 缺 getpwent/setpwent），静态链接补丁版 libfuse
cd projects/bindfs
$NDK_CLANG -target aarch64-linux-android26 -std=gnu11 \
  -D_DEFAULT_SOURCE -D_BSD_SOURCE -DFUSE_USE_VERSION=34 -include sys/stat.h \
  -I. -Isrc -I"$LF/include/fuse3" \
  src/*.c "$LF/lib/libfuse3.a" -o bindfs-pt-android
```

注意：

- libfuse 需 `-Ddefault_library=both` 产出 `libfuse3.a`；脚本检测到只有
  头文件没有静态库时会自动 `meson configure -Ddefault_library=both` 补编；
- 头文件目录可能是 `include/fuse3` 或 `include`，脚本会自动探测；
- 产物用 `ldd` 自检：不应出现 `libfuse3.so` / `libc++_shared.so` /
  `libandroid-spawn.so`（动态链 Termux 库意味着拿到未打补丁的 libfuse）。

## 5. 版本注意

- ruri 解析需含 commit **f749190b**（选项段校验 bug 修复：此前任何带
  options 的 `BINDFS::` 挂载都会被误判为纯 source）；
- bindfs 构建脚本需含 **01772451**（静态链接补丁版 libfuse）；
- libfuse 补丁唯一来源：`projects/bindfs/patches/libfuse-v1-capability.patch`，
  补丁重放流程见 `SUBTREE.md`。
