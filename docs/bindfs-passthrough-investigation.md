# bindfs 的 Passthrough 加速调查

调查日期：2026-12-18
对象：`projects/bindfs`（`/media/.../rurima/main/merged/labs/projects/bindfs`）
问题：这个 bindfs 有没有 Passthrough 实现加速？

## 结论

**没有。** 该源码是干净的标准上游 mpartel/bindfs，从未实现 FUSE passthrough 或任何等价的内核旁路加速。

但要纠正一个容易犯的因果错误：**"需要 UID/GID/权限映射"并不排斥 passthrough**。Android 的 sdcard/MediaProvider FUSE daemon 做了同样的权限模拟，却实现了 passthrough。bindfs 缺的是实现，不是被映射逻辑挡住。

## 1. 源码身份

| 项 | 值 |
|---|---|
| 上游 | https://github.com/mpartel/bindfs（origin 经 gh-proxy） |
| 分支/HEAD | `master` @ `54675d757eb029220000d1510ca0692e3a3e3c16` (2026-11-22) |
| 版本描述 | `1.18.4-11-g54675d7` |
| 本地改动 | `git status --short` 无输出 —— 完全干净的上游 |

## 2. 无 passthrough 的直接证据

- `fuse_passthrough` / `passthrough_fh` / `passthrough_open` / `FUSE_PASSTHROUGH` 全仓**零命中**
- `git log --all --grep=passthrough|zero-copy|splice -i` **零命中** —— 上游从未实现
- `splice` / `copy_file_range` / `io_uring` 均未出现 —— 无零拷贝路径

数据面走传统 FUSE buffer 拷贝（`src/bindfs.c`）：

```c
// bindfs_read (1408)
res = pread(fi->fh, target_buf, size, offset);
// bindfs_write (1445)
res = pwrite(fi->fh, source_buf, size, offset);
```

`fi->fh` 是 `bindfs_open()` 里 `open(real_path, flags)` 返回的底层 fd，读写都经用户态 buffer 中转。`bindfs_oper`（1764 行）注册标准 `.read/.write`，无 passthrough 专用回调。

## 3. 容易误认的两处（都不是加速）

- **`--direct-io`**：默认关（`settings.direct_io=false`）。只旁路 FUSE page cache，不是 passthrough。ChangeLog 显示 1.16 曾设为默认、1.18 又 revert。
- **`--forward-odirect=alignment`**：转发 `O_DIRECT`。read/write 里为对齐会 `mmap` 一块 buffer + `memcpy` 中转 —— **多一次拷贝**，是兼容性处理，不是加速。

## 4. 为什么"UID/GID 映射 ⇒ 不能 passthrough"是错的

对照 Android 一手文档 `source.android.com/docs/core/storage/fuse-passthrough`（Android 12 引入，内核 `android12-5.4/5.10/mainline`）：

> Most file access permissions are checked at file open time, with additional permissions checks occurring when reading from and writing to that file. **In some cases, it's possible to know at file open time that the requesting app has full access to the requested file**, so the system doesn't need to continue forwarding read and write requests...

机制：
1. daemon 在 **open/create 时**判定该文件是否可 passthrough
2. 可则对 `/dev/fuse` 的 fd 发 `FUSE_DEV_IOC_PASSTHROUGH_OPEN` ioctl，参数是下层文件 fd + 请求 ID
3. 成功后内核持有下层文件引用，后续 read/write/read-iter/write-iter/mmap 直接构造 VFS 请求打下层 FS，直到文件 close
4. 开关 `persist.sys.fuse.passthrough.enable`；logcat `FuseDaemon: Using FUSE passthrough` 验证；CTS `CtsStorageTest` 覆盖

**关键判据**：权限/映射判定集中在 open 一次完成，数据面就可以 passthrough。Android daemon 同样做 UID/GID 与权限模拟，但把"已完全授权"的结论在 open 时交给内核，跳过逐次用户态往返。

### bindfs 侧的核对

| 项 | 位置 | 结论 |
|---|---|---|
| `fuse_get_context()` | 420、1000、1026、1372 行 | 只在 getattr/create/mknod/chmod/chown 等**元数据路径** |
| `bindfs_read` / `bindfs_write` | 1408 / 1445 | 内**无任何 uid/gid/权限判定**，仅 rate_limiter + pread/pwrite |

⇒ bindfs 的数据面本来就"干净"，技术上完全具备"open 时判一次、数据面 passthrough"的前提，与 Android 情形同构。

## 5. bindfs 缺失 passthrough 的真正原因

1. **上游从未实现**（代码与 git 历史双重确认）
2. **API 层是 high-level**（`fuse_main` + `struct fuse_operations`）；passthrough 需要 lowlevel 路径才能拿到请求 ID 并发 ioctl
3. **libfuse 下限 3.4**（`configure.ac`：`PKG_CHECK_MODULES([fuse3], [fuse3 >= 3.4.0])`）；内核 passthrough 需更高版本配合

## 6. 若要加 passthrough 的可行方向

- 判定点照 Android 放在 open/create：此时 `bindfs_open` 已完成路径处理与底层 `open()`，且 bindfs 的权限判定本就在元数据路径，无需在数据面逐次检查
- 需要切换到 lowlevel API 或扩展现有 high-level 路径以取得请求 ID
- 对下发的 fd 调 `FUSE_DEV_IOC_PASSTHROUGH_OPEN`；需目标内核含该 ioctl 支持、libfuse 版本足够
- 保留 `--direct-io` / `rate-limiter` / UID 映射等语义；对不满足 passthrough 条件的文件回退到现有 pread/pwrite 路径

## 7. 复现核查的命令

```bash
D=<labs>/projects/bindfs
grep -rniE "fuse_passthrough|passthrough_fh|FUSE_PASSTHROUGH|splice|copy_file_range|io_uring" "$D"
grep -n "fuse_get_context" "$D/src/bindfs.c"
sed -n '1408,1470p' "$D/src/bindfs.c"
cd "$D" && git log --all --oneline --grep="passthrough|zero-copy|splice" -i
```
