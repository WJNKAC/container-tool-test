# System A (system-alphabet) Debian 打包说明

`projects/system-alphabet`（systema subtree）使用 **cargo-deb** 打包为 Debian 包。
打包配置独立放在 packaging crate `crates/packaging/systema-deb/`，
构建入口是仓库根目录的 `pack-deb.sh`。

## 产物布局

- 15 个后端二进制（`systema-sysa`、`systema-sysi`、`systema-sysf(.systemd)`、`systema-sysf.systemd` 额外装到 `/etc/systema/finder/`、
  `systema-syss/syst/sysk/sysc/sysd/sysn/syse`、`systema-sysm.linux/.unix`、
  `systema-sysr`、`systema-sysw.systemd`）
  → `/usr/libexec/systema/`（与 `SYSTEMA_BIN_PATH` 默认值一致）
- 3 个用户工具（`systema-stagingctl`、`systema-unitstatectl`、`systema-bootlog`）→ `/usr/bin/`
- `README.md` → `/usr/share/doc/systema/README.md`

## 本机打包（host 架构）

```sh
cd projects/system-alphabet
./pack-deb.sh
# 产物：target/debian/systema_0.1.0-1_amd64.deb
```

`pack-deb.sh` 做三件事：
1. workspace release 构建（该工程需要 nightly cargo 的 `different-binary-name`
   特性，脚本会自动检测并在需要时改用 `cargo +nightly`）；
2. 校验 18 个资产二进制都存在于 `target/release/`；
3. `cargo deb -p systema-deb --no-build` 出包。

## 交叉打包 arm64（aarch64-unknown-linux-gnu）

```sh
cd projects/system-alphabet
cargo +nightly build --workspace --release --target aarch64-unknown-linux-gnu
cargo +nightly deb -p systema-deb --no-build \
	--target aarch64-unknown-linux-gnu --variant arm64
# 产物：target/aarch64-unknown-linux-gnu/debian/systema_0.1.0-1_arm64.deb
```

验证（host 为 x86_64 时）：

```sh
dpkg -I target/aarch64-unknown-linux-gnu/debian/*.deb   # Architecture: arm64
dpkg -c target/aarch64-unknown-linux-gnu/debian/*.deb
file target/aarch64-unknown-linux-gnu/debian/systema_0.1.0-1_arm64.deb  # 解包后确认 ELF
```

arm64 产物对应 ruri chroot 的 **debian (glibc) rootfs** 场景，不是 bionic。

## 关键坑位（务必注意）

1. **必须 nightly**：stable 下 cargo-deb 报
   `feature 'different-binary-name' is required`。stable 的 `cargo deb` 不可用。
2. **`--no-build`**：pack-deb.sh 先整仓构建再单独出包，避免 cargo-deb
   重复构建 workspace。
3. **assets 路径按 manifest 目录解析**：默认 variant 从
   `crates/packaging/systema-deb/` 出发，必须写
   `../../../target/release/<bin>`；少一级 `../` 会报 asset 找不到。
4. **cross 路径用标准 `target/release/` 前缀**：arm64 variant 写的是
   `target/release/<bin>`（不带 target 三元组目录）。cargo-deb 在指定
   `--target` 时会自动把它替换成 `target/aarch64-unknown-linux-gnu/release/`，
   **不要手写** `target/aarch64-unknown-linux-gnu/release/`，写了反而找不到。
5. **等号/白名单类问题与 bindfs 无关**：deb 包内不涉及 bindfs 参数，
   出错时先确认用的是重编后的最新二进制。
6. `depends = "$auto"`：cargo-deb 依据实际动态链接自动生成依赖，无需手填。

## 相关文件

- `crates/packaging/systema-deb/Cargo.toml` —— `[package.metadata.deb]`
  主 variant + `[package.metadata.deb.variants.arm64]`
- `pack-deb.sh` —— 本机构建入口
- `docs/SUBTREE.md` —— system-alphabet subtree 的来源与维护
