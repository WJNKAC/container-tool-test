# Janux 使用说明（USAGE）

> 风格参照 `projects/ruri/doc/USAGE.md`：先给命令形式与选项表，再按场景给可直接复制的用例。
> Janux 是**进程内** syscall 虚拟化运行时：不 chroot、不 mount、不需要 root、不需要 ptrace/proot。
> 命令在**当前进程**里加载客体 ELF 后安装 seccomp BPF，客体发出的 syscall 被 `SIGSYS` 截获并在用户态翻译路径/挂载/凭据后直达宿主内核。

## 命令形式

```sh
janux [--no-fake-root] [--user <name>] [--ro-root] [-w <guest_path>]... \
      [--append-path <guest_dir>]... [-e KEY[=VALUE]]... [--pass-env] \
      [-b host[:guest[:ro|:rw]]]... <rootfs_dir> <guest_cmd> [args...]
```

最小例子：

```sh
./janux /path/to/rootfs /bin/sh
```

`<rootfs_dir>` 是客体 `/` 映射到的宿主目录；`<guest_cmd>` 是该根目录内的可执行文件（相对客体 `/` 解析）。退出 janux 后**不留任何挂载或 `.rurienv` 类残留**——所有视图都在进程内。

## 选项

| 选项 | 说明 |
|---|---|
| `--no-fake-root` | 关闭默认伪装 root：客体看到的 uid/gid 就是宿主的真实 uid/gid（默认 janux 在客体里伪装为 `uid=0`） |
| `--user <name>` | 以客体 `/etc/passwd` 中的用户名身份运行（只接受合法用户名），配合 `--no-fake-root` 使用 |
| `--ro-root` | 把客体 `/` 和所有 `-b` 挂载设为只读（`DMNT_RDONLY`）；`/proc` `/sys` `/dev` `/dev/shm` 保持可写 |
| `-w <guest_path>` | 在 `--ro-root` 下开一个可写白名单路径（可重复，最多 128 个；会解析符号链接） |
| `--append-path <guest_dir>` | 追加一个客体绝对路径到默认 `PATH`（可重复，按顺序、去重、去尾部斜杠）。**janux 默认丢弃宿主 `PATH`**；仅 `-b` 不改变 `PATH`；显式 `-e PATH=...` 时不再套用默认 `PATH` |
| `-e KEY=VALUE` / `--env KEY=VALUE` / `--setenv KEY=VALUE` / `--env=KEY=VALUE` | 显式设置客体环境变量（单参数 `KEY=VALUE` 格式，可重复，同名后者覆盖前者）。优先级高于默认重建值，也能设置默认被剥离的变量（如 `PATH`、`HOME`、`LD_LIBRARY_PATH`）。`KEY=` 表示设为空字符串 |
| `-e KEY`（无 `=`） | 从宿主环境继承 `KEY` 的当前值并放行（即使它属于默认剥离名单如 `LD_*`/`PATH`）；宿主未设置该变量则忽略 |
| `--pass-env` | **全量直通宿主环境变量**，跳过默认剥离过滤；仍受 `-e` 显式覆盖，且只对缺失的 `PATH`/`HOME`/`TMPDIR`/`TERM` 补默认值 |
| `-b host[:guest[:ro\|:rw]]` | 用户态 bind 挂载（可重复）：`host` 是宿主源，`guest` 省略时等于 `host`；`:ro` 是不可突破的只读锁（`DMNT_LOCK_RDONLY`，客体 remount/mount_setattr 无法清除，`-EPERM`），`:rw` 默认。若 `host` 是 ISO9660/EROFS 镜像文件，自动作为**只读镜像目录**挂载（见用例 9） |
| `--` | 结束选项解析，后面全部作为客体命令 |

> `--ro-root` / `-w` 需要编译期 `JANUX_ENABLE_DYN_MOUNT=1`（默认开）；关闭该开关时传这两个选项会直接报 `requires JANUX_ENABLE_DYN_MOUNT=1` 并退出。

## 环境变量

### 默认行为（不加 `-e`/`--pass-env`）

janux 对宿主环境做卫生过滤后透传其余变量：

- **默认剥离**：`PATH`、`HOME`、`TMPDIR`、`TMP`、`TEMP`、`LD_*`（防宿主动态库污染客体加载器）、`NIX_*`、`ANDROID_*`、`BOOTCLASSPATH`、`DEX2OATBOOTCLASSPATH`、`SYSTEMSERVERCLASSPATH`、`STANDALONE_SYSTEMSERVER_JARS`；`--user <name>` 时额外剥离宿主 `USER`/`LOGNAME`。
- **默认补入**：`PATH`（默认 `/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin`，可用 `--append-path` 追加）、`HOME=/root`（或 `--user` 的 `/home/<name>`）、`TMPDIR=/tmp`；`TERM`/`USER` 缺失时补 `TERM=xterm-256color`、`USER`。
- **本来就透传的变量**：不在上述名单里的宿主变量（如 `LANG`、`LC_*`、`TZ`、代理变量等）默认就会传给客体。

### 直通/覆盖选项与优先级

优先级从高到低：**显式 `-e`/`--env`/`--setenv` > `--pass-env` 放行的宿主变量 / 默认未剥离透传的宿主变量 > janux 默认重建值**。同一变量名在客体 `envp` 中保证只有一份（`getenv` 不会读到重复项）。

```sh
# 1) 只放行单个通常被剥离的变量（如让客体用指定动态库目录）
./janux -e LD_LIBRARY_PATH=/opt/mylib ./rootfs /opt/bin/prog

# 2) 覆盖 PATH / HOME（--append-path 只作用于默认 PATH，显式 -e PATH 完全接管）
./janux -e PATH=/opt/tools/bin:/usr/bin:/bin -e HOME=/work ./rootfs /bin/sh

# 3) KEY 不带 '='：从宿主环境取值直通（宿主没设就不传）；KEY= 则是传空串
export MY_TOKEN=secret123
./janux -e MY_TOKEN -e EMPTY_OK= ./rootfs /bin/sh -c 'echo "$MY_TOKEN"; env | grep EMPTY_OK'

# 4) 全量直通宿主环境（含宿主 PATH、LD_LIBRARY_PATH、代理变量等），但单独覆盖 PATH
./janux --pass-env ./rootfs /usr/bin/env
./janux --pass-env -e PATH=/usr/bin:/bin ./rootfs /usr/bin/env

# 5) 注意：-e 后面必须是单个参数 KEY=VALUE；值含空格/等号由 shell 引号包住即可
./janux -e 'MSG=hello world' -e 'SPECIAL=a=b=c' ./rootfs /usr/bin/env | grep -E '^(MSG|SPECIAL)='
```

边界说明：
- `-e` 仅影响**初始**客体进程的 `envp`；客体内部后续 `execve` 传什么 `envp` 由客体程序自己决定。
- `-e` 的变量名校验非空且不含控制字符/`=`；`--env=...` 形式必须写全 `KEY=VALUE`（继承宿主值请用 `-e KEY`）。
- janux 运行时自身识别的宿主开关变量：

| 变量 | 说明 |
|---|---|
| `ORONIX_ALLOW_PTRACE_ATTACH=1` | 放行客体 `PTRACE_ATTACH`/`PTRACE_SEIZE`（默认 `-EPERM`，防止 Breakpad 类崩溃处理器在 SIGSYS 里死锁线程） |
| `ORONIX_TEST_FORCE_EXECMOD_FALLBACK=1` | 强制走 execmod 回退路径（仅 `JANUX_ENABLE_TEST_HOOKS=1` 时有效） |

## 用例

### 1. 最简运行 / 验证发行版

```sh
./janux ./rootfs /bin/sh
./janux ./rootfs /bin/sh -c 'cat /etc/os-release'
./janux ./rootfs /bin/true
```

### 2. 身份：默认伪装 root vs 真实身份 / 指定用户

```sh
# 默认客体里 uid=0（无需真实 root）
./janux ./rootfs /bin/sh -c 'id'

# 关闭伪装，客体看到宿主真实 uid/gid
./janux --no-fake-root ./rootfs /bin/sh -c 'id'

# 以客体 /etc/passwd 里的 alice 身份运行
./janux --no-fake-root --user alice ./rootfs /bin/sh -l
```

### 3. 文件与目录 bind（`-b`）

```sh
# 把宿主 <host>/work 挂到客体 /mnt/work，宿主 <host>/tools 只读挂到 /opt/tools
./janux -b "$PWD/work:/mnt/work" -b "$PWD/tools:/opt/tools:ro" \
        ./rootfs /bin/sh

# guest 省略 = 等于 host 路径（常用于工具链路径直通）
./janux -b "$HOME/nix:/nix" ./rootfs /bin/sh

# 单文件 bind
./janux -b "$PWD/config.json:/etc/app/config.json:ro" ./rootfs /bin/sh
```

只读 `:ro` bind 是**不可绕过**的：客体自己 `mount -o remount,rw`、`mount_setattr` 清除只读位一律 `-EPERM`，`fchmod`/`fchown`/`fsetxattr` 也被拦，`statfs` 回报 `ST_RDONLY`。

### 4. 只读根 + 白名单可写（`--ro-root` + `-w`）

```sh
./janux --ro-root \
  -w /tmp -w /var/tmp -w /home/alice -w /mnt \
  -b "$HOME/work:/mnt/work" \
  ./rootfs /bin/sh -l
```

适合“根文件系统只读、只放行少数可写目录”的开发/构建环境。

### 5. 补齐客体 `PATH`

```sh
# janux 丢弃宿主 PATH；用 --append-path 追加客体内的工具目录
./janux --append-path /opt/tools --append-path /nix/var/nix/profiles/default/bin \
        -b "$HOME/tools:/opt/tools:ro" \
        ./rootfs /bin/sh -c 'echo $PATH'
```

### 6. 组合示例（官方 README 完整形态）

```sh
./janux --no-fake-root --user alice --ro-root \
  -w /tmp -w /var/tmp -w /home/alice -w /mnt \
  --append-path /opt/tools \
  -b "$HOME/nix:/nix" -b "$HOME/tools:/opt/tools:ro" -b "$HOME/work:/mnt/work" \
  ./work/rootfs /bin/sh -l
```

### 7. 用户态 OverlayFS（实测用例）

janux 在客体 `mount("overlay", ...)` 时进入用户态 overlay 引擎（最多 32 个实例、每层 16 lower；元数据写 `workdir/.jx_wh/`，copy-up 经 `workdir/.jx_cu/` 原子发布）。**必须用裸 `mount(2)` 或 bwrap；util-linux 的 `mount(1)` 当前在 janux 里会报 EACCES。**

**overlay 的 data 参数（`lowerdir=` / `upperdir=` / `workdir=`）按客体路径解析**，不是宿主路径——须先用 `-b` 把宿主真实目录映射成客体路径，再在参数里引用那个客体路径。

可直接复现的最小 C 探针（在 PC711 Devuan excalibur 上实测通过）：

```c
/* 把 upper/work 用 -b 映射成客体 /ovl/upper、/ovl/work 后，在 guest 里： */
mkdir("/ovl/merged", 0755);
mount("overlay", "/ovl/merged", "overlay", 0,
      "lowerdir=/,upperdir=/ovl/upper,workdir=/ovl/work");
/* 读 lower 透出、写新文件进 upper、改 lower 文件触发 copy-up、
   unlink lower 文件在 workdir/.jx_wh/d_etc/w_issue 生成白化，
   合并 getdents64 过滤白化项 —— 全部无内核 overlayfs 参与 */
```

```sh
./janux -b "$PWD/upperdir:/ovl/upper" -b "$PWD/workdir:/ovl/work" \
        -b "$PWD/probe:/probe" \
        ./lowerdir /probe/overlay_probe
```

或在 guest 里跑真实 `bwrap`（janux 模拟 `bwrap --overlay` / `--tmp-overlay` / `--ro-overlay` 而不碰宿主内核 mount/userns）：

```sh
./janux -b "$PWD/upperdir:/ovl/upper" -b "$PWD/workdir:/ovl/work" \
        ./lowerdir bwrap --overlay /ovl/upper /ovl/work ... /bin/sh
```

实测宿主侧效果：
- `upperdir/` 出现新建文件与 copy-up 副本；
- `workdir/.jx_wh/d_etc/w_issue` 为删除 `/etc/issue` 的白化标记；
- `lowerdir/` 完全未被修改；
- 合并目录 readdir 中 `issue` 被隐藏、`hostname`（upper 版）正常出现。

### 8. overlay 作根 + 共享目录用 bind（推荐形态）

CLI `-b` 与客体动态 `mount` 共用一张 `g_dmnt` 挂载表，查找走**最长 guest 前缀优先**。`mount("overlay", "/", ...)` 只把 overlay 设为**兜底根**（`g_dmnt.root_ovl_id`），**不清除表里已注册的 `-b` 条目**——因此 overlay 生效后，`-b` 覆盖的路径（共享目录）依然命中 bind，其余路径落到 overlay 根。这就是「rootfs 用 overlay、共享目录用 bind」的组合方式（PC711 实测通过）。

```sh
D=/path/to/Devuan/excalibur/janux
U=$D/overlay/manual/rootfs/upperdir
W=$D/overlay/manual/rootfs/workdir

# upper/work/共享目录/探针 全部以 -b 注入；rootfs 用只读 base
./janux -b "$U:/jx_upper" -b "$W:/jx_work" \
        -b /host/share:/share:ro \      # 共享目录，只读锁（或省略 :ro 为可写）
        -b /tmp:/probe \
        "$D/base" /probe/ovlroot
```

客体里用裸 `mount(2)` 把 overlay 挂到 `/`：

```c
mount("overlay", "/", "overlay", 0,
      "lowerdir=/,upperdir=/jx_upper,workdir=/jx_work");
/* lowerdir=/ 指 CLI 的原始 rootfs（base）；
   upperdir/workdir 是 -b 映射进来的客体路径 */
```

实测结果：
- `/etc/os-release` → Devuan excalibur（overlay lower 透出）；
- 写 `/OVL_ROOT_NEW` → 落宿主 `upperdir/OVL_ROOT_NEW`，`base/` 未被污染；
- 读 `/share/note.txt` → 读到 bind 的共享内容（bind 盖在 overlay 根之上）。

要点：
1. `-b` 与 overlay 挂根**无先后依赖**（`-b` 在启动注册，overlay 在客体运行时挂 `/`）；但 `upperdir`/`workdir` 的 `-b` 必须存在且可写，`workdir` 会被 janux 用来放 `.jx_wh`/`.jx_cu` 元数据，勿与 upperdir 或共享目录重叠；
2. 共享目录加 `:ro` 即不可绕过只读（`DMNT_LOCK_RDONLY`）；
3. 依旧只能用裸 `mount(2)` 或 bwrap，`mount(1)` 会 EACCES。

## 编译 / 测试 / 基准

```sh
make -C projects/janux                       # 编出 ./janux（含零重定位、无 PT_INTERP 校验）
make -C projects/janux test                  # 全套回归
make -C projects/janux test SUITE=fs         # 单套件：fs/proc/sig/sysv/execmod/android/vinput/vusb/vtty/mount/robind
make -C projects/janux bench                 # 微基准
make -C projects/janux EXTRA_CFLAGS="-DJANUX_ENABLE_VINPUT=0 -Werror"
make -C projects/janux clean
```

### 9. ISO9660 / EROFS 镜像直读（`-b image:guest`）

`-b` 的宿主源为普通文件且魔数匹配时自动识别为镜像（ISO9660：扇区 16 的 `CD001`；EROFS：偏移 1024 的 `0xE0F5E1E2`），在客体路径上呈现为**只读目录树**——解析在进程内完成，不解包、不走 loop/内核 mount/FUSE，读取文件时直接从镜像内容生成 fd：

```sh
# 挂 ISO9660（Rock Ridge：长文件名/权限/符号链接）到 /mnt/iso
./janux -b "$PWD/debian.iso:/mnt/iso:ro" ./rootfs /bin/sh -c 'ls -la /mnt/iso; cat /mnt/iso/README'

# 挂 EROFS（未压缩 flat/inline 布局）到 /mnt/erofs
./janux -b "$PWD/rootfs.erofs:/mnt/erofs" ./rootfs /bin/sh -c 'cd /mnt/erofs && ls -R . && cat etc/os-release'

# 可与其他 bind 组合；镜像挂载始终只读（即使省略 :ro）
./janux -b ./a.iso:/mnt/a -b ./b.erofs:/mnt/b ./rootfs /bin/sh
```

行为要点 / 限制：
- 支持 ISO9660 + Rock Ridge（`NM`/`PX`/`SL`/`CE`，长名、mode/uid/gid、符号链接、时间；根目录取 `.` 记录元数据）；无 RR 的纯 ISO 名称为大写 8.3 并去掉 `;1`/尾部 `.`。
- EROFS 支持未压缩 `flat plain`(0) / `flat inline`(2)、compact/extended inode、xattr 跳过、符号链接与多块目录；`feature_incompat != 0`（压缩/chunk/48bit 等）启动时报错退出。
- 目录 `getdents64` 由镜像目录记录合成，支持 `rewinddir`/`telldir`/`seekdir`；`cd`/`pwd`/`fchdir` 为虚拟 cwd；`stat`/`statx`/`fstat`/`access`/`readlink`/xattr 均走镜像元数据。
- 普通文件打开时把镜像内字节读入 `memfd` 再返回，因此 `read`/`pread`/`mmap` 等未 trap 调用原生可用；**暂不支持从镜像内 exec 可执行文件**（仅读取/复制/脚本解释请先落入可写目录）。
- 镜像挂载自动标 `DMNT_RDONLY|DMNT_LOCK_RDONLY` 语义：`open` 可写、`mkdir`/`unlink`/`rename`/`chmod`/`chown`/`truncate`/xattr 写均返回 `-EROFS`，`access(W_OK)` 返回 `-EROFS`。

### 10. fake-root 的 DAC 权限模拟（方案 A：临时放宽属主 mode + 立即恢复）

fake-root 下客体看到的 `uid=0` 只是 `getuid`/`stat` patch，底层 syscall 仍以宿主真实 uid（`g_real_uid`）执行。为了通过 `dpkg` 解包 `0440` conffile（如 sudo 的 `/etc/sudoers.d/README`）后二次 `O_WRONLY` 重开、`chmod` 后写回这类场景，janux 内置了 `CAP_DAC_OVERRIDE` 的近似模拟：

**机制**：当一次宿主 `open/openat/creat`（含动态挂载 special open）、`access/faccessat/faccessat2`、`execve/execveat` 的 ELF 本体 / 已打开 fd / `PT_INTERP` 解释器打开返回 `-EACCES` 时：
1. 校验防护条件与 Linux `generic_permission` 规则（见下）；
2. 对目标 inode 执行 `fchmodat`，**只补属主位**（`S_IRUSR`/`S_IWUSR`/`S_IXUSR` 中当前请求所需的最小集合，不加 group/other 位）；
3. 重新发起**真实的**宿主 `openat` / `faccessat` 调用（不伪造成功返回值）；
4. **立即**用原 `07777` 掩码把 mode 恢复原值，然后把第 3 步的真实结果返回给客体。fd 的读写权限在 open 时已确定，后续 `read`/`write` 不受恢复后 mode 影响。

**四条硬防护**：
1. **触发条件严格限定**：仅当 `g_fake_root && g_euid == 0 && ret == -EACCES`（客体 euid 为 0，且宿主返回权限拒绝）时才考虑重试；`seteuid(1000)` 降权后、`-EEXIST`/`EROFS`/`ELOOP` 等其他 errno、`O_PATH` 打开均不触发。
2. **只读挂载 / EROFS / 设备文件直接跳过**：
   - 只读按**客体挂载命名空间的 vpath** 判定（`vpath_or_procfd_is_ro` 覆盖 `:ro` bind、`--ro-root`、动态 `DMNT_RDONLY`、`/proc/self/fd` 指向 RO 路径）。即使同一宿主目录同时被 rw 挂到 `/mnt/t`、ro 挂到 `/mnt/ro`，也只跳过 `/mnt/ro` 下的路径。ISO9660/EROFS 镜像挂载同样跳过。只读挂载上的写打开/`access(W_OK)` 仍按 Linux 返回 `EROFS`。
   - 字符/块设备节点（以及 FIFO、socket）一律不 chmod、不重试。
   - 底层宿主文件系统本身若是只读，`fchmodat` 会直接失败 `EROFS`，自然终止重试。
3. **`execve` / `access` 严格对齐 Linux `generic_permission`（对照 v6.6 `fs/namei.c`、`fs/open.c`）**：
   - 非目录文件的 `X`（`execve`、`access(X_OK)`）：必须至少有一个执行位 `(mode & 0111) != 0`（`S_IXUGO`），否则即使是真 root 也返回 `EACCES`——所以 `0644`/`0440` 文件在 fake root 下 `test -x` / 直接执行照样失败；
   - `noexec` 挂载上的常规文件 `X` 拒绝；
   - 目录的 DAC override 允许（如 `0333` 无属主读位的目录可 `open(O_DIRECTORY)` 列出）；
   - `access`/`faccessat` 只覆盖请求的 `R_OK`/`W_OK`/`X_OK` 位，`F_OK` 不处理；`AT_EACCESS`/`AT_EMPTY_PATH` 透传给宿主 `faccessat2` 做最终判定，绝不“无脑返回 0”。
4. **外部非属主文件不绕过**：目标 `st_uid` 不等于宿主真实 uid（`g_real_uid`）直接跳过重试（如宿主 `root:root` 的 `/etc/shadow`、`root` 属主的设备），`fchmodat` 对非属主也会返回 `EPERM`。父目录本身缺少搜索权限（`x`）导致路径解析失败的情况也不在重试范围内。

**⚠️ 风险与使用限制（务必阅读）**：
- **多用户宿主不要使用 fake-root**：chmod 放宽与恢复之间存在极短的 TOCTOU 窗口（同一系统调用内，微秒级）。虽然只放宽属主 `u+` 位（仅放宽到宿主真实用户自己，不放 group/other），但在多用户共享或同 uid 多进程不可信并发的宿主上仍有窗口竞态，**多用户宿主请使用 `--no-fake-root` 或 userns 隔离方案**。
- **存在极小概率 mode 残留**：正常路径在 open/access 返回后立即恢复 mode；但如果进程恰好在 chmod 与恢复之间被 `SIGKILL`、致命信号硬杀或宿主掉电，目标文件的 mode 会**残留为放宽后的值**。另外若原文件带 setgid 位而真实属主不在对应组，恢复 chmod 时宿主内核可能清掉 setgid 位。
- **外部不可属的文件无法绕过权限**：非宿主真实 uid 拥有的文件（如 root 所有的外部文件）改不动 mode，依旧 `EACCES`；需要真实完整 root 能力时请在支持的用户命名空间（userns）或真 root 下运行。

```sh
# 开启 fake-root（默认开启）即可自动生效；关闭 fake-root 则完全不启用：
./janux --no-fake-root ./rootfs /bin/sh
```

### 11. fake-root 虚拟凭据与 `sudo` / `su` 提权链

在 `g_fake_root`（默认开启）下，janux 维护一组进程级虚拟凭据（`g_ruid/g_euid/g_suid/g_fsuid`、对应 gid、`g_vgroups`、虚拟 `cap_eff/prm/inh/amb/bset`、`securebits`、虚拟 `no_new_privs`），而不是只 patch `getuid`/`stat`：

- **execve 的 setuid/setgid 位**：在 exec 提交点（地址空间切换、不可回退之后）按 Linux 语义处理 `S_ISUID`/`S_ISGID`——`euid` 变为 inode 属主映射后的客体 uid（宿主真实 uid `g_real_uid` 映射为客体 `0`，属主非 `g_real_uid` 时保留其 uid），`suid/sgid` 同步为新 `euid/egid`（`ruid/rgid` 保持不变，与真 Linux 一致），auxv `AT_UID/AT_EUID/AT_GID/AT_EGID` 同步更新；`euid==0` 时虚拟 capabilities 设为满集。若进程设置了虚拟 `no_new_privs`（`PR_SET_NO_NEW_PRIVS`），exec 跳过 setuid/setgid 提权。
- **虚拟 `capget`/`capset`**：两者均被 seccomp trap（`g_fake_root` 时生效），读写虚拟 cap 集合，**不调用宿主 `capset`**（宿主进程无真实 capability，调用必 `EPERM`）；`capset` 校验 `effective ⊆ permitted` 与非特权不可扩大 permitted 的约束。
- **虚拟 `prctl` 能力/特权接口**：`fake_root` 下 BPF 对通用 `prctl` 走 syscall 列表 trap，由 `handle_prctl_virtual` 处理 `PR_GET/SET_NO_NEW_PRIVS`（初始报 `0`，避免 `sudo` 因 janux 安装 seccomp 所需的宿主 `no_new_privs=1` 而拒绝运行）、`PR_CAPBSET_READ/DROP`（操作虚拟 `bset`）、`PR_GET/SET_SECUREBITS`、`PR_CAP_AMBIENT`（`RAISE` 校验 `permitted` 与 `inheritable` 交集）。宿主自身的 `no_new_privs=1` 和 seccomp 始终保留，不会被客体清除。
- **凭据 setter**：`setuid/setgid/setreuid/setregid/setresuid/setresgid/setfsuid/setfsgid/setgroups` 走虚拟 cred 表；`setgroups` 要求虚拟 `euid==0`（与 CAP_SETGID 对应）。

典型效果：`root` 执行 `su - custom`（`pam_rootok` 因 `getuid()==0` 直接放行、无密码）→ 在 `custom`（`uid=1000`）下执行 `sudo`（rootfs 中 mode `4755`，`stat` 显示属主为客体 root）：exec 时虚拟 `euid` 变为 `0`、`ruid` 保持 `1000`（真 setuid-root 形态），`sudo` 通过 `PR_GET_NO_NEW_PRIVS`/`capget`/`getresuid` 检查后按 `sudoers` 放行（组 `sudo` 默认需密码，输 `custom` 的真实 rootfs 密码；或配置 `NOPASSWD`）→ `sudo -i` 得到 `uid=0(root)` shell，退出后外层 shell 仍是 `uid=1000(custom)`。

**边界与常见坑**：
1. **`/usr/bin/su` 需要 setuid 位（`4755`）**：非 root 用户解包 rootfs tar 时会把 `su`/`sudo` 的 setuid 位丢掉（解出来变 `0755`）。`su` 若是 `0755`，普通用户跑 `su` 的认证后阶段调 `setgroups` 时虚拟 `euid` 仍是普通用户，会因无 `CAP_SETGID` 报 `su: cannot set groups: Operation not permitted`——这与真 Linux 的非 setuid `su` 行为一致。修复宿主侧文件权限即可：
   ```sh
   chmod 4755 /path/to/rootfs/usr/bin/su /path/to/rootfs/usr/bin/sudo
   ```
2. **`su` 的密码规则按真 Linux 语义**：初始 root（`getuid()==0`）`su` 到普通用户走 `pam_rootok` 免密；普通用户 `custom` 再 `su` 到 root（或非本账号）由 PAM `pam_unix` 校验目标账号真实密码（`su` 是 setuid-root 只代表它能改 id，不代表绕过 PAM 密码）。想从普通用户免密/凭用户密码提权到 fake root 用 `sudo`。
3. 宿主侧看到/存储的文件属主仍是真实用户（如 `union`），属主为 `g_real_uid` 的文件在客体 `stat` 里统一显示为 uid `0`。
4. 审计告警 `sudo: unable to send audit message: Invalid argument` 是非致命告警（Linux audit netlink 不可写），不影响 `sudo` 正常执行。
5. `/proc/self/status` 中的 `CapEff`/`NoNewPrivs` 字段尚未做虚拟化重写（`capget`/`prctl` 已虚拟化）；多线程 `CLONE_VM` 共享同一组全局 cred 变量（进程级模型），多用户宿主仍不建议使用 fake-root。

### 编译期特性开关（`-DEXTRA_CFLAGS=...`）

| 开关 | 默认 | 说明 |
|---|---|---|
| `JANUX_ENABLE_SYSV` | `1` | 用户态 SysV `shm*`/`sem*` IPC 模拟 |
| `JANUX_ENABLE_BINFMT` | `1` | 外部 ELF trampoline 门控（需 exec policy 指定解释器，独立构建无策略时外部 ELF 返回 `ENOEXEC`） |
| `JANUX_ENABLE_VINPUT` | `1` | 虚拟 `/dev/input/event*`、`/dev/hidraw*`、uevent |
| `JANUX_ENABLE_VUSB` | `1` | 虚拟 `/dev/bus/usb/BBB/DDD` |
| `JANUX_ENABLE_VTTY` | `1` | 虚拟 TTY 层 |
| `JANUX_ENABLE_DIR_CACHE` | `1` | 目录非符号链接缓存（动态挂载模式自动旁路） |
| `JANUX_ENABLE_DYN_MOUNT` | `1` | 进程内动态挂载表 / 虚拟命名空间 / OverlayFS |
| `JANUX_ENABLE_TEST_HOOKS` | `1` | 测试钩子（Android NDK 构建关闭） |

## 与 ruri 的用法对照

| 需求 | ruri | janux |
|---|---|---|
| 运行 rootfs | `sudo ruri -r <dir> /bin/sh` / `ruri <dir>` | `./janux <dir> /bin/sh`（无需 sudo） |
| 额外挂载 | `-m host target` / `-m OVERLAY:... /` | `-b host:target`；overlay 由客体 `mount -t overlay` 触发 |
| 只读根 | `-R` | `--ro-root` + `-w <path>` |
| 卸载 | `-U <dir>`（会留 `.ruri_umounted` 等） | **不需要**，进程退出视图自动消失 |
| 隔离性 | 真 mount / chroot / namespace | 进程内 syscall 虚拟化（无内核 mount ns） |

> 适用场景差异：ruri 面向有 root 的内核级容器；janux 面向无 root、无 mount/userns 权限（典型是未 root 的 Android app 进程）的进程内运行时，代价是每个被截获 syscall 的信号往返与 io_uring 禁用（SQE 会绕过 seccomp，janux 一律 `-ENOSYS`）。
