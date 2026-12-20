# bindfs passthrough 后端框架

本工作树在标准 bindfs 上增加了一层表驱动的 passthrough 后端适配，使同一份
bindfs 源码可以对接多种内核 FUSE passthrough 方言。

## 后端

| 值 | 内核 | capability | ioctl | reply 字段 |
|---|---|---|---|---|
| `v1-android` | Android 4.14/5.4 backport（如 OPPO MT6853） | `FUSE_PASSTHROUGH` bit 31 | `PASSTHROUGH_OPEN` nr 127 | `fuse_open_out.passthrough_fh` |
| `v1:<nr>` | 同上，但 ioctl 编号被厂商改过 | bit 31 | nr 由 `<nr>` 指定 | 同上 |
| `v2-upstream` | upstream >= 5.15 | `FUSE_CAP_PASSTHROUGH` | `BACKING_OPEN` nr 1 / `BACKING_CLOSE` nr 2 | `fuse_open_out.backing_id` |
| `auto` | 自动探测 | - | - | - |
| `off` | 关闭 | - | - | - |

## 用法

```sh
./configure --with-fuse3 && make
./src/bindfs --passthrough=auto -u 1000 -g 1000 /src /mnt
./src/bindfs --passthrough=v1-android -u 1000 -g 1000 /src /mnt
./src/bindfs --passthrough=v1:100 -u 1000 -g 1000 /src /mnt
./src/bindfs --passthrough=v2-upstream -u 1000 -g 1000 /src /mnt
```

## 前提与限制

1. 需要 libfuse 3.17+：框架依赖 `fuse_session_fd()` 和
   `struct fuse_file_info::backing_id`。
2. **v1 必须给 libfuse 打补丁**：upstream libfuse 只映射新版 capability，
   不会把 bit 31 放进 FUSE_INIT reply，内核会以 EPERM 拒绝 ioctl。
   `patches/libfuse-v1-capability.patch` 基于 libfuse 3.18.3，包含：
   - `fuse_common.h` 增加 `FUSE_CAP_PASSTHROUGH_V1 (1UL << 30)`；
   - `fuse_lowlevel.c` INIT 双向映射（内核 bit31 ↔ `FUSE_CAP_PASSTHROUGH_V1`）；
   - `lib/meson.build`：`android` 归入 linux 分支（否则编 `mount_bsd.c` 失败）；
   - `include/fuse_android_compat.h` + 根 `meson.build` 自动 `-include`：
     `pthread_cancel`/`pthread_setcancelstate` no-op、`aligned_alloc` 用
     `posix_memalign` 实现（bionic 缺失）。
3. 自动禁用：`--direct-io`、`--forward-odirect`、
   `--read-rate`、`--write-rate` 与 passthrough 语义冲突，同时出现时
   框架会打印警告并回退到普通 pread/pwrite 路径。
4. UID/GID/权限映射可以正常使用：判定在 open/create 的元数据路径完成，
   数据面旁路不影响权限语义。
5. v1 内核在 release 时自动释放 backing file，不需要 close ioctl；
   v2 由框架在 release 时发 `BACKING_CLOSE`。

## 验证

- 内核侧：确认 `CONFIG_FUSE_FS=y`；v1 内核查 `fs/fuse/Makefile` 是否含
  `passthrough.o`；v2 内核查 `CONFIG_FUSE_PASSTHROUGH`。
- 用户态：mount 后 `grep -i fuse /proc/mounts` 应看到 `fuse.bindfs`；
  在 `bindfs_init` 打日志确认 `conn->capable` 包含所选 capability。
- 数据面是否真正旁路：对挂载点做 dd 读，内核侧不应出现对应的
  FUSE READ 请求（可用 `perf trace`/`bpftrace` 观察 `fuse_dev_do_read`）。

## 构建补丁版 libfuse 3.18.3

```sh
git clone --depth 1 --branch fuse-3.18.3 https://github.com/libfuse/libfuse
cd libfuse && git apply /path/to/patches/libfuse-v1-capability.patch
meson setup build --prefix=$PWD/../lf \
    -Dutils=false -Dexamples=false -Dtests=false -Duseroot=false \
    -Ddisable-mtab=true -Denable-io-uring=false
ninja -C build && ninja -C build install
```

然后编译 bindfs 时指向该前缀（Android 用 clang 时需 `-target aarch64-linux-android26`，
默认 android24 会缺 `getpwent/setpwent`）：

```sh
LF=$PWD/../lf
clang -target aarch64-linux-android26 -std=gnu11 \
  -D_DEFAULT_SOURCE -D_BSD_SOURCE -DFUSE_USE_VERSION=34 -include sys/stat.h \
  -I. -Isrc -I$LF/include/fuse3 src/*.c \
  -L$LF/lib -lfuse3 -Wl,-rpath,$LF/lib -o bindfs-pt-v1
```

## 实测（OPPO MT6853 / kernel 4.14.186，Termux + Magisk root，2026-12-20）

- `v1 init capable=0x401fffdb`（bit30 协商通过），`ioctl nr=127 ... -> id=1 errno=0`
- 16MB 文件对照（FUSE debug 计请求数）：

| 后端 | READ 请求 | 读耗时 | WRITE 请求 | 写耗时 |
|---|---|---|---|---|
| off | 132 | 533ms | 4096 | 717ms |
| v1-android | 0 | 413ms | 0 | 117ms |

读耗时差距小是因为 bindfs 默认 `attr_timeout=0` 导致的 GETATTR 开销。
注意 `FUSE_DEV_IOC_PASSTHROUGH_OPEN` 返回 id 的正值即成功；该内核的
`FUSE_CANONICAL_PATH`（opcode 2016）属厂商扩展，与 passthrough 无关。
`BINDFS_PT_DEBUG=1` 可打印 init/ioctl/attach 调试信息。

## 实测（x86_64 Debian，kernel 6.12.117 `CONFIG_FUSE_PASSTHROUGH=y`，2026-12-20）

构建与 Android 相同流程（补丁在干净 Linux 上直接可用）；libfuse 安装前缀
为 `lib/x86_64-linux-gnu/`，bindfs 需要链接该目录下的 `libfuse3.so`。

- **root 运行（daemon 有 CAP_SYS_ADMIN）**：`v2 ioctl backing_open ... -> id=1 errno=0`，
  每个 open 拿到独立 backing id。16MB 读：READ=0 WRITE=0（对照组 off 为
  READ=194）；16MB 写：READ=0 WRITE=0，md5 与源一致。umount 正常。
- **非 root 运行**：`backing_open -> EPERM`（upstream 内核要求
  CAP_SYS_ADMIN），框架自动降级为普通 FUSE 读写，挂载与读写均正常。
- 结论：`v2-upstream` 后端在 upstream 6.12 内核上功能与降级行为均符合预期。
