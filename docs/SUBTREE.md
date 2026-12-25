# labs subtree 维护说明

`projects/ruri` 与 `projects/bindfs` 以 `git subtree` 方式并入 labs 仓库，各自完整历史保留：

- `projects/ruri` ← 独立仓库 `history/repos/ruri` 分支 `dev-bindfs-pass-through`（HEAD 02eb209）
- `projects/bindfs` ← 独立仓库 `history/repos/bindfs` 分支 `dev-passthrough`（HEAD c0c8a6c）
- `projects/libfuse` ← 独立仓库 `history/repos/libfuse` 标签 `fuse-3.18.3`（HEAD 3dbcfce6）。**实现用文件夹区分**（不用 labs 分支）：
  - `projects/libfuse/upstream/` —— upstream 原样，subtree pull 的目标前缀；
  - `projects/libfuse/v1-android/` —— 打好 V1 capability 补丁的完整源码副本，构建脚本直接使用它。
- `projects/system-alphabet` ← 独立仓库 `history/repos/systema` 分支 `dev-chroot`（HEAD 7fca214）。
  上游 <https://github.com/system-alphabet/systema>；System A（systemd 风格容器 init），
  chroot 场景开发（degraded boot 语义等），Rust 工程，需 nightly cargo（`different-binary-name` 特性）。
  Debian 打包（cargo-deb，含 arm64 交叉）见 `docs/SYSTEMA-PACKAGE.md`。

`history/repos/` 下的独立 clone 是 subtree 的源仓库（remote），labs 顶层不再引用嵌套仓库。

## 日常提交

直接在 labs 顶层 `git add/commit` 即可，subtree 目录内改动与普通目录无异。

## 从 labs 推回独立仓库

```sh
git subtree push --prefix=projects/ruri history/repos/ruri dev-bindfs-pass-through
git subtree push --prefix=projects/bindfs history/repos/bindfs dev-passthrough
```

## 从独立仓库拉取更新

```sh
git subtree pull --prefix=projects/ruri history/repos/ruri dev-bindfs-pass-through
git subtree pull --prefix=projects/bindfs history/repos/bindfs dev-passthrough
```

## 对照上游

```sh
git subtree pull --prefix=projects/bindfs https://github.com/mpartel/bindfs master
git subtree pull --prefix=projects/ruri <ruri 上游 remote> master
```

注意：不要在 subtree 目录内单独 `git init`/建仓库；`history/self-ruri` 为已退役的旧工作区存档，仅供查阅。

## libfuse 的补丁维护（文件夹方案）

补丁以提交形式固化在 `projects/libfuse/v1-android/`，`upstream/` 保持原样；
补丁原件唯一来源：`projects/bindfs/patches/libfuse-v1-capability.patch`。
注意：在 subtree 子目录里 `git apply` 会误报"已应用"，须用 GNU `patch -p1`
或在 `history/repos/libfuse`（真 git 仓库）里 apply 后同步文件。

upstream 更新流程：

```sh
git subtree pull --prefix=projects/libfuse/upstream history/repos/libfuse fuse-3.18.3
# 重放补丁：在 history/repos/libfuse 里 apply 后，同步改动文件到 v1-android/
git -C history/repos/libfuse apply projects/bindfs/patches/libfuse-v1-capability.patch
cp <5 个改动文件> projects/libfuse/v1-android/<对应路径>/
git -C history/repos/libfuse checkout -- .   # 恢复源仓库
git add projects/libfuse && git commit
```
