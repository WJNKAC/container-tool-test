# labs：ruri 的 bindfs 外置二进制集成——构建与测试

bindfs 是**外部引入**的二进制（不链入 ruri，随包分发），文档随之分仓。
2026-12-21 起 bindfs passthrough 源码已迁出 self-ruri，作为 labs subtree 维护，位于
`projects/bindfs`（labs subtree，分支 `dev-passthrough`）；其构建与 passthrough 数据面验证见
`projects/bindfs/docs/BUILD-TEST.md`（及 `PASSTHROUGH.md`）；
本文档只覆盖 ruri 侧 `BINDFS::` 挂载源的集成。

## 0. 目录与产物一览

| 路径 | 内容 |
|---|---|
| `scripts/build-bindfs.sh` | bindfs 构建脚本（host/android，含补丁版 libfuse） |
| `scripts/build-ruri.sh` | ruri 构建脚本（BINDFS:: 集成） |
| `scripts/test-bindfs-pt.sh` | 测试脚本（解析逃逸负向用例 + argv 构造 + 清理检查；挂载/数据面用例见 bindfs 侧文档） |
| `projects/ruri/ruri` | 带 `BINDFS::` 集成的 ruri |
| `projects/ruri/src/bindfs.c` | 外置二进制发现 + `ruri_bindfs_mount()` |
| `docs/bindfs-passthrough-integration.md` | 集成设计与加固记录 |
| `docs/BINDFS-USAGE.md` | 使用说明（挂载语法/示例/排错）与 bindfs 单独编译说明 |

> 使用方法（`BINDFS::` 语法、选项表、设备端示例、常见报错排查）请直接看
> `docs/BINDFS-USAGE.md`。

## 1. 构建

### 1.1 只构建 ruri

```sh
./scripts/build-ruri.sh
# 等价于：
cd projects/ruri && ./configure --disable-libseccomp && make -j$(nproc)
```

### 1.2 连带构建 bindfs

```sh
./scripts/build-bindfs.sh host     # 补丁版 libfuse + bindfs
./scripts/build-bindfs.sh android  # NDK_CLANG=... 交叉编译
```

bindfs 构建细节（libfuse 补丁、android26 API level、bionic 兼容）见
`projects/bindfs/docs/BUILD-TEST.md`。

## 2. ruri 侧集成行为

### 2.1 二进制发现顺序

`projects/ruri/src/bindfs.c` 的 `ruri_bindfs_find_binary()`：

1. `$RURI_BINDFS_BIN` 环境变量；
2. ruri 可执行文件旁的 `ruri-bindfs`（经 `/proc/self/cmdline` argv[0] 定位——
   ruri memfd 重执行后 `/proc/self/exe` 指向 memfd，`ruri_path` 被 unset，
   argv[0] 是唯一可靠线索）；
3. `$PATH` 中的 `bindfs`。

找不到时跳过该挂载并告警（不致命）。

### 2.2 挂载语法

```
-m BINDFS::<source>                                  /mnt/...
-m BINDFS::backend=<v1-android|v1:<nr>|v2-upstream|auto|off>,uid=<n>,gid=<n>,other::<source>  /mnt/...
```

- source 原样存入 k2v3 config（零改动序列化），`ruri -U` 卸载无需感知 backend；
- MS_RDONLY 透传为 bindfs `-o ro`。

### 2.3 校验规则（commit 02eb209 + f749190b）

- options 段仅在**所有**逗号项均为已知选项时才被识别——先在第一个 `::`
  处临时断开、只校验选项段（f749190b 修复：原先拿整条 spec 校验，最后
  一个逗号 token 会带上 `::source`，导致任何带 options 的挂载都解析失败），
  含 `::` 的源路径不会被误解析；
- source 必须为绝对路径（阻断 `-` 参数注入）；
- bindfs argv 加 `--` getopt 终止符（双保险）；
- backend 值白名单校验；uid/gid/create-user/create-group 必须纯数字；create-perms 值做字符集白名单（禁逗号/空白）；
- bindfs **stderr 保留**（stdout 才重定向到 /dev/null）：显式 backend
  不被内核支持时的 `...disabling` 降级告警对用户可见。

## 3. 测试

### 3.1 解析逃逸负向用例（真实 bindfs.c 测试桩）

```sh
./scripts/test-bindfs-pt.sh    # 无 /dev/fuse 的环境自动跳过挂载类用例
```

脚本现场编译测试桩（真实 `bindfs.c` + stub seccomp.h + 3 个桩函数 +
假 bindfs 脚本），断言以 `ruri_error` 输出的 `Error:` 行为准（该函数打印
后直接退出进程，不返回 RC）：

| 用例 | 期望 |
|---|---|
| 含 `::` 的源路径 | 被 `stat` 失败拒绝（不误解析成 options） |
| `backend=-evil` | 白名单拦截 |
| 相对路径 source | 绝对路径校验拒绝 |
| `uid=0,rm -rf` | 整段视为 source 后被绝对路径校验拒绝 |
| 正常 options 场景 | argv 为 `--passthrough=... -u ... -- <src> <tgt>` |

验证记录（2026-12-20）：以上全部 PASS（沙箱内无 `/dev/fuse`，挂载/数据面
用例按预检跳过；挂载行为已在 x86 端到端实测，见 §3.2）。

### 3.2 ruri 端到端（需容器 rootfs）

```sh
export RURI_BINDFS_BIN=$PWD/projects/bindfs/src/bindfs
sudo ./projects/ruri/ruri -r <rootfs> \
  -m "BINDFS::backend=auto,uid=0::$PWD/test-src" /mnt/data sh
# 容器内：md5 /mnt/data/big.bin 与源一致；stat -f /mnt/data → fuse.bindfs
sudo ./projects/ruri/ruri -U <rootfs>   # 卸载，确认无残留
```

已实测：v2 后端挂载 md5 一致、uid=0,gid=0 映射生效、config dump 可用、
`ruri -U` 清理干净。

## 4. 三项持续对照风险点 → ruri 侧状态

| 风险点 | ruri 侧机制/修复（02eb209） |
|---|---|
| FUSE detach 后残留挂载点 | `ruri -U` 多轮 `umount2(MNT_DETACH\|FORCE)`；等待超时后终检，迟到挂载主动 lazy detach 避免孤儿 |
| passthrough 版本降级异常 | bindfs stderr 不再被重定向吞掉，降级告警可见 |
| `:` 参数解析逃逸 | options 段全量白名单校验 + source 绝对路径 + argv `--` + backend/uid/gid 校验 |

bindfs 侧职责见 `projects/bindfs/docs/BUILD-TEST.md` §3。

## 5. 已知坑位备忘

- ruri memfd 重执行 → `/proc/self/exe` 失效、`ruri_path` 被 unset，二进制
  发现必须走 `/proc/self/cmdline` argv[0]；
- 测试残留 `.ruri_umounted` / `.rurienv` 会让 ruri 静默跳过挂载流程；
- auto 模式下逐文件 attach 时 v2 ioctl EPERM 属正常降级（每文件静默）；
  若未来需要"必须拿到 passthrough 否则失败"的严格模式，需加开关；
- configure/make 需 `--disable-libseccomp`（依赖缺失时）。
