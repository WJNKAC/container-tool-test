# labs

实验仓库：`ruri` 容器工具的 bindfs 内核 FUSE passthrough 集成，以及相关调查文档。

## 结构

```
labs/
├── projects/
│   ├── ruri/     # subtree：ruri（分支 dev-bindfs-pass-through，含 BINDFS:: 挂载源集成）
│   ├── bindfs/   # subtree：bindfs（分支 dev-passthrough，含多后端 passthrough 框架）
│   ├── system-alphabet/ # subtree：systema（分支 dev-chroot，容器 init，degraded boot）
│   ├── Linuxhub/ # 不入库
│   └── rurima/   # 不入库
├── docs/         # 顶层文档（见下表）
├── scripts/      # 跨仓构建/测试脚本
└── history/      # 归档（gitignore）：退役的 self-ruri 工作区、subtree 源仓库 clone
```

## 项目说明

**ruri**（`projects/ruri`）—— Android/Linux chroot 容器工具。在本分支上新增了
`BINDFS::[backend=...,uid=...,gid=...]::/src` 前缀式挂载源：bindfs 作为**外置
二进制**随包分发（不链入 ruri），提供 passthrough 目录挂载与 uid/gid 映射。
ruri 侧通过 `/proc/self/cmdline` argv[0] 发现 bindfs 二进制（memfd 重执行后
`/proc/self/exe` 失效），spec 解析带白名单校验（`::` 逃逸、`-` 参数注入、
backend/uid/gid 数值）。

**bindfs**（`projects/bindfs`）—— 基于 mpartel/bindfs 的 passthrough 框架分支，
支持多后端：`v1-android`（MTK bit31 capability + ioctl 注册 backing fd）、
`v1:<nr>`、`v2-upstream`（kernel ≥5.15，CAP_SYS_ADMIN）、`auto`、`off`。
配套 libfuse 3.18.3 补丁（`patches/libfuse-v1-capability.patch`）。

**systema**（`projects/system-alphabet`）—— System A：systemd 风格的容器 init
（sysa 管理器 + sysi init 监督 + sysf 单元发现，Rust）。本分支实现 chroot
场景适配：boot 时 `start_units` 部分失败不再整体退出，管理器以 degraded
状态继续（对齐上游 systemd 语义）。构建需 nightly cargo。

## 文档索引

| 文档 | 内容 |
|---|---|
| [docs/SUBTREE.md](docs/SUBTREE.md) | subtree 的 push/pull/上游对照工作流 |
| [docs/BINDFS-BUILD-TEST.md](docs/BINDFS-BUILD-TEST.md) | ruri 侧 BINDFS:: 集成：构建、语法、校验规则、端到端测试 |
| [docs/bindfs-passthrough-integration.md](docs/bindfs-passthrough-integration.md) | 外置二进制集成设计与实施记录 |
| [docs/bindfs-passthrough-investigation.md](docs/bindfs-passthrough-investigation.md) | passthrough 技术调查 |
| [projects/bindfs/docs/BUILD-TEST.md](projects/bindfs/docs/BUILD-TEST.md) | bindfs 构建与 passthrough 数据面验证 |
| [projects/bindfs/docs/PASSTHROUGH.md](projects/bindfs/docs/PASSTHROUGH.md) | passthrough 实测数据（MT6853 真机 + x86 6.12） |

## 快速开始

```sh
# 构建（host：补丁版 libfuse + bindfs + ruri；android：NDK 交叉编译）
./scripts/build-bindfs.sh host

# 测试（root 下可验证 v2 passthrough 数据面；非 root 自动跳过挂载用例）
sudo ./scripts/test-bindfs-pt.sh

# 端到端：容器内挂载
export RURI_BINDFS_BIN=$PWD/projects/bindfs/src/bindfs
# ruri 挂载 spec 示例：
#   BINDFS::backend=auto,uid=0::/data/local/tmp/src  /mnt/pt
```

## 已知环境坑

- `/tmp` 是 10M tmpfs——脚本 workdir 默认落 `build/`，勿重定向回 /tmp；
- 无 `/dev/fuse` 的沙箱/容器中，测试脚本自动跳过挂载与数据面用例；
- 数据盘与根分区接近满盘，构建前留意空间。
