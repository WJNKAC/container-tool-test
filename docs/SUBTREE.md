# labs subtree 维护说明

`src/ruri` 与 `src/bindfs` 以 `git subtree` 方式并入 labs 仓库，各自完整历史保留：

- `src/ruri` ← 独立仓库 `history/repos/ruri` 分支 `dev-bindfs-pass-through`（HEAD 02eb209）
- `src/bindfs` ← 独立仓库 `history/repos/bindfs` 分支 `dev-passthrough`（HEAD c0c8a6c）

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
