# labs subtree 维护说明

`src/ruri` 与 `src/bindfs` 以 `git subtree` 方式并入 labs 仓库，各自完整历史保留：

- `src/ruri` ← 独立仓库 `history/repos/ruri` 分支 `dev-bindfs-pass-through`（HEAD 02eb209）
- `src/bindfs` ← 独立仓库 `history/repos/bindfs` 分支 `dev-passthrough`（HEAD c0c8a6c）
- `src/libfuse` ← 独立仓库 `history/repos/libfuse` 标签 `fuse-3.18.3`（HEAD 3dbcfce6，upstream 原样）；V1 capability 补丁在 `libfuse-a72` 分支上提交，见下节

`history/repos/` 下的独立 clone 是 subtree 的源仓库（remote），labs 顶层不再引用嵌套仓库。

## 日常提交

直接在 labs 顶层 `git add/commit` 即可，subtree 目录内改动与普通目录无异。

## 从 labs 推回独立仓库

```sh
git subtree push --prefix=src/ruri history/repos/ruri dev-bindfs-pass-through
git subtree push --prefix=src/bindfs history/repos/bindfs dev-passthrough
```

## 从独立仓库拉取更新

```sh
git subtree pull --prefix=src/ruri history/repos/ruri dev-bindfs-pass-through
git subtree pull --prefix=src/bindfs history/repos/bindfs dev-passthrough
```

## 对照上游

```sh
git subtree pull --prefix=src/bindfs https://github.com/mpartel/bindfs master
git subtree pull --prefix=src/ruri <ruri 上游 remote> master
```

注意：不要在 subtree 目录内单独 `git init`/建仓库；`history/self-ruri` 为已退役的旧工作区存档，仅供查阅。

## libfuse 的补丁维护（libfuse-a72 分支）

`src/libfuse` 保持 upstream 原样；V1 capability 补丁
（`src/bindfs/patches/libfuse-v1-capability.patch`）以提交形式打在
labs 的 `libfuse-a72` 分支上：

```sh
# 查看补丁内容
git diff main libfuse-a72 -- src/libfuse

# upstream 更新后重新打补丁：
git subtree pull --prefix=src/libfuse history/repos/libfuse fuse-3.18.3
git switch libfuse-a72 && git merge main
git -C src/libfuse apply --3way src/bindfs/patches/libfuse-v1-capability.patch
git add src/libfuse && git commit
```

设备端构建直接使用 `src/libfuse`（build-bindfs-pt.sh 默认取它，
已打补丁则跳过 apply），无需网络 clone。
