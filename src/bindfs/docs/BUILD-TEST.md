# bindfs passthrough：构建与验证

本文档只覆盖 bindfs-passthrough 自身（外部二进制）的构建与 passthrough
验证；ruri 侧 `BINDFS::` 集成的构建/测试见 self-ruri
`docs/BINDFS-BUILD-TEST.md`（对应脚本 `self-ruri/scripts/`）。

## 1. 构建

### 1.1 host（x86_64 Linux）

```sh
../self-ruri/scripts/build-bindfs-pt.sh host
```

脚本自动完成：

1. clone libfuse 3.18.3（或使用 `$LIBFUSE_DIR` 指定的现有源码），
   应用 `patches/libfuse-v1-capability.patch`，meson 外树构建并安装到
   `self-ruri/build/lf/`（`-Dutils=false -Dexamples=false -Dtests=false`）；
2. bindfs autotools **外树构建**（`self-ruri/build/bindfs/`），
   `PKG_CONFIG_PATH` 指向补丁版 libfuse，产物复制回
   `src/bindfs-passthrough/src/bindfs`；
3. ruri 构建（见 self-ruri 文档）。

> 注意：不要在本源树内直接跑 `./configure`（会污染源树，且在某些环境下
> configure 的 conftest/生成文件写入会被安全钩子干扰导致 Makefile 丢失）。
> 全自动构建被环境阻断时，可手工绕过 autotools 直接 gcc 编译验证：
>
> ```sh
> gcc -std=gnu11 -DFUSE_USE_VERSION=34 -DPACKAGE_STRING=\"bindfs\" \
>     -include confdefs.h -I. -Isrc -I$LF/include/fuse3 src/*.c \
>     -L$LF/lib/x86_64-linux-gnu -Wl,-rpath,$LF/lib/x86_64-linux-gnu \
>     -lfuse3 -lpthread -o bindfs
> ```
>
> `confdefs.h` 取自任一次 configure 运行目录（提供 `_GNU_SOURCE` 等特性宏）。

### 1.2 Android（NDK 交叉编译，或 Termux 内原生编译）

```sh
NDK_CLANG=$TOOLCHAIN/bin/aarch64-linux-android26-clang \
  ../self-ruri/scripts/build-bindfs-pt.sh android
```

要点（沿用 PASSTHROUGH.md 实测结论）：

- API level 必须 ≥ 26：默认 android24 缺 `getpwent/setpwent`；
- 补丁版 libfuse 需先构建（host meson 构建即可；Termux on-device 则在设备
  上重复 1.1 流程）；
- bionic 兼容（`pthread_cancel` no-op、`aligned_alloc`→`posix_memalign`、
  `android` 归入 linux 分支）都已在补丁内，无需手工处理。

## 2. passthrough 数据面验证

### 2.1 自动化（host，root）

```sh
sudo ../self-ruri/scripts/test-bindfs-pt.sh
```

覆盖：off 后端挂载（FUSE READ > 0，非旁路）、v2-upstream 后端（root 下
FUSE READ = 0，数据面旁路、无 "disabling" 降级告警）、挂载/清理无残留。
脚本预检 `/dev/fuse`，沙箱/容器缺设备时自动跳过挂载类用例。

非 root 时 v2 ioctl EPERM 自动降级为普通 FUSE——这是预期行为
（详见 PASSTHROUGH.md 实测记录），数据面断言在非 root 下不适用。

### 2.2 手工验证（v1-android / MT6853 等真机）

```sh
# 设备上（Termux + Magisk root）
BINDFS_PT_DEBUG=1 ./bindfs-pt-android -d --passthrough=v1-android \
  -u 1000 -g 1000 /data/local/tmp/src /mnt/pt 2>debug.log &
sleep 1
dd if=/mnt/pt/big.bin of=/dev/null bs=1M
grep -c "opcode: READ" debug.log    # 期望 0
grep -c "opcode: WRITE" debug.log   # 期望 0（写场景）
# init 协商：debug.log 应有 capable=0x401fffdb（bit30 协商通过）
# ioctl：v1 ioctl nr=127 ... -> id=<正数> errno=0
fusermount3 -u /mnt/pt
```

`BINDFS_PT_DEBUG=1` 打印 init/ioctl/attach 全链路；`opcode 2016` 是
MTK 厂商扩展 `FUSE_CANONICAL_PATH`，与 passthrough 无关。

### 2.3 降级行为验证（应可见、不静默）

显式指定不被支持的 backend 时，bindfs 向 stderr 打印
`passthrough backend ... is not supported ... disabling` 并回退普通 FUSE。
下游（ruri）侧必须保留 bindfs stderr，保证该告警对用户可见（ruri
commit 02eb209）。手工验证：

```sh
./src/bindfs --passthrough=v1-android /src /mnt
# 在无 V1 补丁内核的 host 上：stderr 出现 disabling，挂载仍成功（普通 FUSE）
```

## 3. 风险点对照（bindfs 侧职责）

| 风险点 | bindfs 侧行为 |
|---|---|
| FUSE detach 后残留挂载点 | 守护进程在连接 abort 后从 `/dev/fuse` 读到 ENODEV 自行退出；`fusermount3 -u` 正常清理 |
| passthrough 版本降级异常 | `auto` 在 conn_init 顺序探测 v2→v1→off；显式 backend 不支持时 stderr 告警（勿吞） |
| 参数解析逃逸 | bindfs 支持 `--` getopt 终止符（上游调用方应使用）；backend/uid/gid 值由调用方校验 |

实测数据（MT6853、x86 6.12）见 `PASSTHROUGH.md`。

## 8. autotools 构建路径（autogen.sh + configure + make）

本分支保留标准 autotools 入口，实测可用（x86 6.12 内核、gcc），但**裸跑会失败**，
需补两个条件：

```sh
# 1) 生成构建系统
./autogen.sh                      # autoreconf -fi，需要 autoconf/automake/libtool

# 2) configure 时必须提供：
#    - CFLAGS 加 -DFUSE_USE_VERSION=34（源码未默认定义，缺了报
#      "only API version 30 or greater is supported" / "FUSE_USE_VERSION not defined"）
#    - PKG_CONFIG_PATH 指向补丁版 libfuse3（或版本 >=3.17 的系统 libfuse3）
#    - 若用补丁版 libfuse，建议 LDFLAGS 加 rpath，否则运行时会解析到系统库
PKG_CONFIG_PATH=$LF/lib/x86_64-linux-gnu/pkgconfig \
CFLAGS="-DFUSE_USE_VERSION=34" \
LDFLAGS="-L$LF/lib/x86_64-linux-gnu -Wl,-rpath,$LF/lib/x86_64-linux-gnu" \
./configure
make -j$(nproc)   # 产物 src/bindfs

# 3) distclean 支持
make distclean
```

实测记录（2026-12-23）：autogen.sh=0、configure=0、make=0，产物 `src/bindfs
--version` 正常输出 1.18.4。

后端兼容性说明：
- **v2-upstream / off**：系统 libfuse3 >= 3.17 即可（FUSE_CAP_PASSTHROUGH 由
  libfuse 映射，pt-compat.h 自动适配）；
- **v1-android（V1 capability）**：运行时必须链接补丁版 libfuse（静态链接的
  Android 构建不受影响；host 动态链接需 rpath 指向补丁版）。

`scripts/build-bindfs-pt.sh host`（labs/scripts）走的是同一逻辑的自动化版本。
