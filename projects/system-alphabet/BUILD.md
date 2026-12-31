# 编译与打包简明说明

## 依赖

- Rust 工具链：workspace 使用了 `cargo-features = ["different-binary-name"]`
  （生成 `systema-sysf.systemd`、`systema-sysm.*`、`systema-sysw.systemd` 等带点号
  的二进制名），官方流程需要 **nightly Cargo**：`rustup toolchain install nightly`。
- 系统依赖：`protoc`（prost-build 编译 `proto/*.proto`）、`gettext`（`gettext-rs`
  链接系统 libgettext）。
- 打包需要 `cargo-deb`（`cargo install cargo-deb`）。
- 交叉编译 arm64 需要 `aarch64-linux-gnu-gcc` 和 Rust 目标
  `aarch64-unknown-linux-gnu`。

```sh
sudo apt-get install protobuf-compiler gettext gcc-aarch64-linux-gnu
rustup target add aarch64-unknown-linux-gnu
```

> 当前环境没有 nightly 时，可用
> `__CARGO_TEST_CHANNEL_OVERRIDE_DO_NOT_USE_THIS=nightly cargo ...` 临时替代
> `cargo +nightly`（仅用于构建调试，不建议写入 CI 或脚本）。

## 本机（host）编译

```sh
cd projects/system-alphabet
cargo +nightly build --workspace
# release：
cargo +nightly build --workspace --release
```

常用产物在 `target/debug/` 或 `target/release/`，例如
`systema-sysi`、`systema-sysf.systemd`、`systema-bootlog`。

## arm64 交叉编译（aarch64-unknown-linux-gnu）

```sh
cd projects/system-alphabet
CARGO_TARGET_AARCH64_UNKNOWN_LINUX_GNU_LINKER=aarch64-linux-gnu-gcc \
  cargo +nightly build --workspace --release --target aarch64-unknown-linux-gnu
```

产物位于 `target/aarch64-unknown-linux-gnu/release/`。只编单个工具时追加
`-p systema-bootlog` 等包名即可：

```sh
CARGO_TARGET_AARCH64_UNKNOWN_LINUX_GNU_LINKER=aarch64-linux-gnu-gcc \
  cargo +nightly build --release --target aarch64-unknown-linux-gnu -p systema-bootlog
```

## 打包 Debian 包

本机打包（调用 workspace release 构建 + cargo-deb）：

```sh
cd projects/system-alphabet
./pack-deb.sh
# 产物：target/debian/systema_0.1.0-1_amd64.deb
```

arm64 打包（先完成上面的交叉编译）：

```sh
cargo +nightly deb -p systema-deb --no-build \
  --target aarch64-unknown-linux-gnu --variant arm64
# 产物：target/aarch64-unknown-linux-gnu/debian/systema_0.1.0-1_arm64.deb
```

打包内容：

- 后端程序 → `/usr/libexec/systema/`；
- systemd 单元发现器 `systema-sysf.systemd` 同时安装到
  `/etc/systema/finder/`（`systema-sysf` 默认只在该搜索路径中查找 finder）；
- 用户工具 → `/usr/bin/`：`systema-stagingctl`、`systema-unitstatectl`、
  `systema-bootlog`；
- 文档 → `/usr/share/doc/systema/README.md`。

## 快速校验

```sh
file target/aarch64-unknown-linux-gnu/release/systema-bootlog
target/aarch64-unknown-linux-gnu/release/systema-bootlog --version
sh -n pack-deb.sh
```

相关细节见 `docs/SYSTEMA-PACKAGE.md`（仓库顶层 `容器运行工具/docs/`）。
