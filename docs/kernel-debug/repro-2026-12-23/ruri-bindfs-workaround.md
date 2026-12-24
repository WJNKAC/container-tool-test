# 复现记录：ruri/BINDFS + SIGINT（2026-12-23）

## 环境与过程
- 内核：4.14.186-kuan-jsbsbxjxh66-compile #5（含 wb_blktrace v2 补丁，/proc/wb_blktrace 环形缓冲 32768）
- 设备：OPPO A72 (PDYT20)，Magisk root；容器目录 `/data/用户/应用/操作系统/虚拟化/容器/debian`
- 流程：清理残留挂载 → 清空追踪环 → `setsid ruri -S --auto-umount -m "BINDFS::/data/media/0" /mnt rootfs /bin/sh -c '...读写探测... sleep 30'` → 8 秒后向 ruri 进程组 `kill -INT` 两次 → 立即 dump `/proc/wb_blktrace` + dmesg

## 发现的 ruri/bindfs 集成问题（未复现出故障的原因线索）
1. **ruri 传 `--` 导致 bindfs 挂载失败**：ruri 的 `ruri_bindfs_mount()`（src/bindfs.c）构造 argv 时加入 `--` getopt 终止符；本 bindfs 构建（1.18.4-passthrough，12-23 16:57）解析 `--` 后报 `fuse: invalid argument '-s'` 直接退出 → ruri 等待 8 秒超时警告，BINDFS 挂载静默失败，容器 /mnt 为空。
   - Workaround：PATH 中放 wrapper（本目录 `wb_bindfs_wrap`），过滤 `--` 再 exec 真 bindfs。手动/经 ruri 挂载均成功（fuse.bindfs）。
2. **BINDFS 选项段解析 bug**：`bindfs_opts_valid()` 对整个 spec（含 `::source`）按逗号切分校验，`other::/data/media/0` 这一段不是已知选项 → 带 `backend=auto,uid=...,gid=...,other::` 的写法一律报 "source must be an absolute path"。目前只能用裸 `BINDFS::<abs-path>`。
3. **ruri 环境变量 RURI_BINDFS_BIN 不可达**：设为 /data/local/tmp 下 wrapper 后 ruri 仍报 "No bindfs binary found"（疑似 memfd 重执行/环境清理），PATH 方式可用。
4. **rootfs 残留挂载会让挂载初始化被跳过**：rootfs/proc 等挂载残留时，ruri 因 `statfs(rootfs/proc)==PROC_SUPER_MAGIC` 跳过整个 mount_mountpoints → extra_mountpoint 全部不挂载且无警告。复现前需先清理挂载（见 wb_repro_full.sh 第一步）。

## 本次复现结果：未复现故障
- 容器启动、FUSE passthrough 读（dd 读 /mnt/.dev md5 正常）、写探测（echo→cat→rm OK）、sync 均正常；SIGINT 两次后 ruri 退出。
- 追踪 7858 条：F2FS 6432 / BLK 783 / UFS 642；全部 op=1(WRITE)（另 128 条 op=3 DISCARD）；UFS 全 0x2a(WRITE10)。主要写入来自 f2fs_gc(6616) 与 sync(189)，属正常回写/GC，无异常扇区、无异常写放大。
- dmesg：WB_MARK_REPRO_BEGIN/END 之间无 f2fs/UFS 错误、无 oops。
- 复核 Termux：usr/bin 1020 个文件、关键 md5 与测试前一致（d576aa17...）；/data/media/0 探测文件已删。

## 文件
- `wb_repro_full.sh` 复现脚本（主机 /tmp 版丢失，此处为推送至设备的脚本内容副本；重新生成见 git 历史/会话）
- `wb_bindfs_wrap` bindfs wrapper
- `wb_repro_full_trace.txt` / `wb_repro_full_dmesg.txt` / `wb_repro_full_run.log`
- `wb_repro_trace_1.txt` / `wb_repro_trace_2.txt` 前两次尝试（挂载未成功时的对照数据）

## 补充（12-24）：传不存在路径的变体测试（模拟用户写错路径）
| 变体 | 结果 |
|---|---|
| 容器目录不存在 | 立即报错退出（is_container_dir: does not exist），不卡 |
| -m 源不存在（普通路径） | 立即报错（realpath failed），不卡 |
| BINDFS:: 源不存在 | 立即报错（source does not exist），不卡 |
| 容器目录是普通文件 | 立即报错，不卡 |
| **-m 目标是不存在的深层路径（/mnt/deep/nonexist）** | **ruri 自动 mkdir + 挂载成功，容器正常运行**；SIGINT 正常退出 |

关键发现：变体 C 结束后 `rootfs/mnt` 处于 **"Transport endpoint is not connected"**（bindfs daemon 已死但 FUSE 挂载点残留的死挂载状态）。若该状态发生在用户交互环境（Termux PTY），后续对挂载点的任何访问都会阻塞（stale FUSE，SIGINT 不可中断），观感即"卡死"。设备端复现脚本 `wb_repro_badrootfs.sh` / `wb_bad_variants.sh`（/data/local/tmp），主机日志 `wb_bad_variants.log`。全程 wb_blktrace 无异常，Termux 完好（1020 文件）。
