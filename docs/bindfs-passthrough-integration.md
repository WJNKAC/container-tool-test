# bindfs passthrough 集成 self-ruri（ruri）分析

> 2026-12-20。目标：把 `src/bindfs-passthrough` 的内核 FUSE passthrough 能力
> 2026-12-21：`bindfs-passthrough` 源码已迁出 self-ruri，独立仓库为 `labs/projects/bindfs`（分支 `dev-passthrough`，即原 worktree 转正）。
> 接入 ruri，**沿用"外置二进制"思路**——bindfs 不链入 ruri，而是作为独立
> 二进制随包分发，由 ruri 在挂载时调用。
>
> **实施状态（2026-12-20）**：第 1、2 步已完成并入库（ruri `rurima` 分支
> 提交 `7fa3469`）。x86_64 宿主实测通过；Android 侧验证待设备密码。
> 与最初设计的差异：经实测**不需要两段挂载**——ruri 传入的 target 已是
> 宿主侧绝对路径（`container_dir/target`），bindfs 直接单段挂载即可；
> `umount.c` 现有的 `fuse*` 类型 MNT_DETACH（无 FORCE）分支直接复用，
> 卸载后 daemon 自灭，零清理代码。

## 1. 背景与动机

- `bindfs-passthrough`（`dev-passthrough` 分支）已实现多后端内核 passthrough：
  - `v1-android`：Android 4.14/5.4 backport（bit31 + ioctl 127），
    MT6853 真机验证：16MB 读/写 0 次 FUSE READ/WRITE 请求；
  - `v2-upstream`：upstream ≥5.15（`FUSE_CAP_PASSTHROUGH` + `BACKING_OPEN`），
    x86_64 6.12 内核验证：同样 0 请求，非 root 自动降级；
  - `auto`/`off`：协商降级逻辑完整。
- ruri 的痛点场景：容器 rootfs 放在宿主目录时，bindfs 可顺带做 uid/gid
  映射（`-u/-g/--force-user`），passthrough 让大文件 IO 不再绕过 FUSE daemon。

## 2. 为什么选外置二进制（对照：链入 ruri）

| 维度 | 链入 ruri（libfuse + bindfs 代码编进去） | 外置二进制（推荐） |
|---|---|---|
| 依赖 | ruri 新增 libfuse3 硬依赖，静态构建（musl/bionic）负担重 | ruri 零新依赖，缺二进制时功能整体跳过 |
| 升级 | bindfs/libfuse 升级要重发 ruri | 单独换一个文件 |
| 攻击面 | FUSE daemon 逻辑进入 ruri 的 setuid/特权路径 | daemon 在独立进程，崩了不连累 ruri |
| 先例 | — | ruri 已有 `busybox_exists()` 探测模式（`chroot.c`）；rurima 的静态工具（file-static 等）也是外置分发 |

结论：与 busybox 探测、rurima 外置工具链同一模式。

## 3. 现状要点（代码事实）

- ruri 无任何 fuse 依赖（grep 全源码为零）；构建系统是
  `configure.ac`/`Makefile.am` + `CMakeLists.txt` 双轨。
- 特殊挂载源是前缀解析：`mount.c:140` `fstypes[]`（`OVERLAY:`、`TMPFS:`、
  `EXT4:`…）+ `mount.c:100` `flags[]`（`BIND:`、`RDONLY:`…）。
  新类型走 `mount_other_type()`（`mount.c:743`）分支即可。
- 卸载：`umount.c` 用 `umount2(..., MNT_DETACH)`，对 FUSE 挂载天然适用；
  FUSE umount 会令 bindfs daemon 收到 ENODEV 自行退出，无需 ruri 管 daemon 生命周期。
- `RURI_CONTAINER` 配置可经 `-D -o xx.conf` 落盘/`-c xx.conf` 恢复，
  新选项需要同时进 config dump/restore（`config.c`）。

## 4. 集成设计

### 4.1 语法（新增挂载源前缀 `BINDFS:`）

```
-m BINDFS[:backend=<v1-android|v2-upstream|auto|off>][,uid=<u>][,gid=<g>][,other][:<bindfs 透传选项>]  <source> <target>
```

示例：
```
-m BINDFS:uid=10000,gid=10000 /data/rootfs-home /home
-m BINDFS:backend=v2-upstream,other /data/big-assets /opt/assets
```
- `source`/`target` 与现有语义一致（target 相对容器内路径，自动创建）。
- `uid/gid` 映射到 bindfs 的 `-u/-g`（daemon 在宿主命名空间跑，容器内看到的就是映射后的属主）。
- `other` → `--create-for-user`/`--create-for-group`（后续可细化，第一版先不透传自由选项）。

### 4.2 外置二进制的发现顺序（与 busybox 思路一致）

1. `RURI_BINDFS_BIN` 环境变量（显式指定路径）；
2. ruri 可执行文件同目录下的 `ruri-bindfs`（随包分发的默认位置）；
3. `$PATH` 中的 `bindfs`（用户自装）。

均未命中 → 打一条 warning，该挂载点**静默跳过**（不失败整个容器启动），
同时把该条挂载写进 `.rurienv`/config，下次仍按声明语义处理。

### 4.3 生命周期

```
ruri 启动容器
  └─ mount 阶段: fork+exec bindfs --passthrough=<backend> --no-detach? /source /host_target
       (bindfs 先挂到宿主侧临时路径 /run 或 <container>/.ruri-bindfs/<n>)
  └─ 容器内再 bind-mount 宿主挂载点 -> <container>/<target>（保持现有 target 语义）
  └─ 退出/umount 阶段: umount2(MNT_DETACH) → bindfs 自灭
```

注意两点：
- **两段挂载**是必须的：bindfs 的 FUSE 挂载点必须在宿主命名空间可见，
  再 bind 进容器；直接让 bindfs 往 `<container>/target` 挂会撞上 chroot 后的可见性问题。
- **backend 自动探测**：`auto` 已在 pt-backend 里实现，ruri 侧不做内核版本
  判断，把决策完全留给 bindfs（单一职责）。

### 4.4 ruri 侧代码改动清单

| 文件 | 改动 |
|---|---|
| `src/mount.c` | `fstypes[]` 加 `"BINDFS:"`；`mount_other_type()` 加分支：解析参数 → 找外置二进制 → 两段挂载 |
| `src/umount.c` | 无需改（MNT_DETACH 已覆盖），但补一条 FUSE 挂载点遍历时的日志 |
| `src/config.c` | BINDFS 挂载参数进 config dump/restore |
| `src/include/ruri.h` | 若需在 RURI_CONTAINER 里记 daemon pid（排查用），加字段；非必须 |
| `doc/mount.md` | 新章节 |

bindfs 侧（`bindfs-passthrough` 分支）无需改动；可选加 `--ruri-mode`：
挂载点路径存在性校验失败时立刻退出非零，方便 ruri 判定。

### 4.5 分发与构建矩阵（外置二进制本体）

| 目标 | 工具链 | 说明 |
|---|---|---|
| Android aarch64（Termux/Magisk，ruri 主场景） | clang `-target aarch64-linux-android26` + 补丁版 libfuse 3.18.3 | 已在 MT6853 验证过全套构建命令；产物动态链 `libfuse3.so`，随包带一份或用 Termux 包 |
| Linux 静态 | musl-gcc + libfuse 3.18.3（补丁版）静态链 | `file-static` 同款打包方式；upx 压缩 |
| x86_64 动态 | 系统gcc + 补丁版 libfuse | 开发/CI 用 |

libfuse 补丁（`patches/libfuse-v1-capability.patch`）在 Linux 与 Android
均已验证干净可 apply，静态构建时一并打进。

## 5. 风险与边界

1. **v2-upstream 需 CAP_SYS_ADMIN**：ruri 通常以 root 跑，问题不大；
   非 root 时 bindfs `auto` 自动降级（已验证）。
2. **selinux**（Android）：Magisk su 上下文 `u:r:magisk:s0` 已实测可 ioctl；
   但普通 app 域不行，文档要写明 root 场景限定。
3. **卸载顺序**：容器退出时 ruri 的 MNT_DETACH 若落在容器内的 bind 副本上，
   宿主侧 FUSE 挂载点还需要单独 umount——需要在 umount 阶段遍历
   `/proc/self/mounts` 里 `fuse.bindfs*` 且路径属于本次容器的条目。
4. **与 `--direct-io`/`--forward-odirect`/限速互斥**：bindfs 已在启用
   passthrough 时自动关掉这些，ruri 侧透传选项时要防冲突参数。

## 6. 实施步骤建议（分四步，每步可独立验证）

1. **ruri 侧骨架**：`BINDFS:` 前缀解析 + 外置二进制发现 + 跳过逻辑，
   backend 先固定 `off`（纯 bindfs uid/gid 映射，无 passthrough）→
   在 x86 上验证挂载/卸载/config dump。
2. **接通 passthrough**：透传 `backend=`，x86 root 下验证 `v2-upstream`
   数据面（对照 `opcode: READ` 计数）；Android 真机验证 `v1-android`。
3. **分发**：musl 静态构建 `ruri-bindfs`（Linux）+ Termux aarch64 构建，
   与 ruri 同目录打包；CI 加构建 job。
4. **文档**：`doc/mount.md` 新章节 + `bindfs-passthrough/docs/PASSTHROUGH.md`
   互相链接；FAQ 补 CAP_SYS_ADMIN / selinux 限制。

## 7. 实施与实测记录（2026-12-20，x86_64 Debian kernel 6.12.117）

改动（ruri `rurima` 分支 `7fa3469`）：

- 新增 `src/bindfs.c`：`ruri_bindfs_find_binary()`（发现顺序
  `$RURI_BINDFS_BIN` → ruri 旁的 `ruri-bindfs` → `$PATH` 的 `bindfs`）、
  `ruri_bindfs_mount()`（解析 `BINDFS::[opts::]<src>`，fork+exec 外置
  bindfs，轮询 statfs FUSE_SUPER_MAGIC 等待挂载出现，超时 8s）
- `src/mount.c`：`fstypes[]` 加 `BINDFS::`；三处绝对路径转换跳过
  BINDFS 源（源串内嵌选项，不能 realpath）；`mount_other_type()` 加分支
- `src/include/ruri.h`、`Makefile.am` 声明；CMake 是 glob 无需改
- config 序列化零改动（source 字符串 verbatim 进 k2v3，dump/restore 实测可用）

**关键坑：ruri 的 memfd 重执行与环境清理**

- `ruri_clear_env()` 只保留 `PATH`/`ruri_path`/`ruri_no_logs`，重执行后
  `/proc/self/exe` 指向 memfd；
- 但 `ruri()` 主流程在解析完参数后 `unsetenv("ruri_path")`（ruri.c:1627），
  早于挂载——**`ruri_path` 回退不可用**；
- 最终方案：从 `/proc/self/cmdline` 取 argv[0]（重执行原样保留 argv），
  相对路径时按 cwd 解析。**教训：凡依赖 ruri 自身路径的外置资源发现，
  用 argv[0]，不要依赖环境变量。**

**实测结果**（busybox 静态 rootfs + bindfs-pt/补丁版 libfuse，root 运行）：

| 测试 | 结果 |
|---|---|
| `BINDFS::backend=v2-upstream::<src>` 挂载 | `fuse.ruri-bindfs` 挂载成功，4MB blob md5 与源一致 |
| `BINDFS::uid=0,gid=0::<src>` | 容器内 `ls -ln` 显示 0:0（映射生效） |
| 不带 uid | 容器内显示原始 1000:1001（透传属主） |
| `-D -o conf` 配置 dump | `extra_mountpoint=["BINDFS::backend=auto,uid=1000::…","/data"]` 原样落盘 |
| 外置二进制缺失 | warning + 挂载跳过，容器正常启动 |
| `ruri -U rootfs` | FUSE 挂载与全部子挂载卸载干净，无 bindfs 进程残留 |

**测试运维坑**：`.ruri_umounted`/`.rurienv` 残留会让 ruri 走"已挂载"分支
静默跳过挂载；重测前要 `umount -R <rootfs>` 并删掉这两个标记文件。

**待办（第 3 步 Android 侧）**：

1. 设备重建补丁版 libfuse + bindfs-pt（设备 `~/pt-test` 上轮已清理），
   以 `ruri-bindfs` 名字放 ruri 旁；
2. Termux clang 编译 ruri（bionic：`--disable-libcap --disable-libseccomp`），
   `su` 下建最小 rootfs 实测 `v1-android`；
3. 数据面验证方式同 x86（对照 FUSE debug 的 READ/WRITE 计数）。

## 8. 附：上游 ruri cgroup 卸载问题核查

用户问过"上游 ruri 是否有 unshare 卸载时卸载系统 cgroup 的修复"。核查结论：
本地 `chroot.c:1305` 的 cgroup2 重挂段（umount2×3 + mount cgroup2）已被
`enable_unshare && first_init && systemd_init` 守护，**与上游 HEAD 逐字一致**；
上游比本地只多一个提交 `e4bb544`（2026-09-18，注释/小修，未触碰此段），
issues 区也无相关报告。即该问题在现有树里已修复，无需额外动作。


## 解析与降级加固（commit 02eb209）

针对开发期三项风险点的核查与修复：

1. **FUSE detach 残留**：`ruri -U` 的 `umount2(MNT_DETACH|FORCE)` 多轮循环 + 守护进程 `/dev/fuse` ENODEV 自退，路径闭合；新增：等待超时后终检若挂载迟到出现则主动 lazy detach，避免孤儿挂载。
2. **passthrough 降级异常**：原实现将 bindfs stderr 重定向到 /dev/null，显式 backend 不被内核支持时静默降级。现保留 stderr，降级告警（"...disabling"）对用户可见。
3. **`:` 参数解析逃逸**：
   - 含 `::` 的源路径不再被误解析为 options（仅当首个段所有逗号项均为已知选项时才视为 options）；
   - source 必须为绝对路径（阻断 `-` 参数注入）；
   - bindfs argv 加入 `--` 终止符（双保险）；
   - backend 值白名单校验，uid/gid 必须为纯数字。

测试桩验证：真实 bindfs.c 编译运行，含 `::` 路径、非法 backend、相对路径、非法 uid 四类注入用例全部正确拒绝；正常 options 场景 argv 为 `--passthrough=v2-upstream -u 10000 -- <src> <tgt>`。
