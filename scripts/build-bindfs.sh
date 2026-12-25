#!/bin/bash
# bindfs（含补丁版 libfuse）构建脚本
#
# 用法：
#   ./scripts/build-bindfs.sh host    # x86/主机：补丁版 libfuse + bindfs
#   ./scripts/build-bindfs.sh android # Android 交叉编译（Termux NDK 环境或 on-device）
#
# 环境变量：
#   LIBFUSE_DIR  补丁版 libfuse 源码目录（默认 projects/libfuse/v1-android）
#   NDK_CLANG    Android 交叉编译 clang 路径（android 模式必需，
#                例：$TOOLCHAIN/bin/aarch64-linux-android26-clang）
#   BUILD_DIR    构建产物根目录（默认 <labs>/build）
#
# 产物：
#   projects/bindfs/src/bindfs         # host 版 bindfs（passthrough 框架）
#   projects/bindfs/bindfs-pt-android  # Android 版（android 模式，静态链接 libfuse3.a）
#   build/lf/                     # 补丁版 libfuse 安装前缀（.so + .a + 头文件）

set -euo pipefail

SELF_DIR="$(cd "$(dirname "${0}")/.." && pwd)"
BINDFS_DIR="${BINDFS_DIR:-$SELF_DIR/projects/bindfs}"
LIBFUSE_DIR="${LIBFUSE_DIR:-$SELF_DIR/projects/libfuse/v1-android}"
BUILD_DIR="${BUILD_DIR:-$SELF_DIR/build}"
LF_PREFIX="$BUILD_DIR/lf"

msg() { echo "[build-bindfs] $*"; }
die() { echo "[build-bindfs] ERROR: $*" >&2; exit 1; }

# 补丁检查 + libfuse 构建/安装（.so + .a）
build_patched_libfuse() {
	msg "构建补丁版 libfuse 3.18.3 (prefix=$LF_PREFIX)"
	[ -d "$LIBFUSE_DIR" ] || die "libfuse 源码目录不存在: $LIBFUSE_DIR（subtree 见 docs/SUBTREE.md）"

	if grep -q "FUSE_CAP_PASSTHROUGH_V1" "$LIBFUSE_DIR/include/fuse_common.h" 2>/dev/null; then
		msg "libfuse 已含 V1 补丁，跳过 apply"
	else
		git -C "$LIBFUSE_DIR" apply --check "$BINDFS_DIR/patches/libfuse-v1-capability.patch"
		git -C "$LIBFUSE_DIR" apply "$BINDFS_DIR/patches/libfuse-v1-capability.patch"
	fi

	if [ -f "$LF_PREFIX/include/fuse3/fuse.h" ] && [ -f "$LF_PREFIX/lib/libfuse3.a" ]; then
		msg "libfuse 已安装（含头文件+静态库），跳过"
	elif [ -f "$LF_PREFIX/include/fuse3/fuse.h" ] || [ -f "$LF_PREFIX/include/fuse.h" ]; then
		# 只有头文件没有静态库：补编 static（android 模式必须静态链接，
		# 动态链到 Termux 自带的 libfuse3.so 会拿到未打补丁的版本）
		msg "libfuse 缺静态库，重配 default_library=both 后补编"
		meson configure "$LIBFUSE_DIR/build" -Ddefault_library=both
		ninja -C "$LIBFUSE_DIR/build"
		ninja -C "$LIBFUSE_DIR/build" install
	elif [ -x "$LIBFUSE_DIR/build/lib/libfuse3.so" ] || [ -f "$LF_PREFIX/lib/libfuse3.so" ] || [ -f "$LF_PREFIX/lib/x86_64-linux-gnu/libfuse3.so" ]; then
		# 之前只 build 没 install 的残留：补装头文件，否则编译找不到 fuse.h
		msg "libfuse 已构建但缺头文件，补 ninja install"
		ninja -C "$LIBFUSE_DIR/build" install
	else
		msg "meson setup -> $LIBFUSE_DIR/build（安装前缀 $LF_PREFIX）"
		# android 模式：必须用 NDK clang 编 libfuse，否则 chroot 环境下默认
		# cc 产出 glibc 版 .so，bionic 的 bindfs 链接会失败
		if [ -n "${NDK_CLANG:-}" ]; then
			CC="$NDK_CLANG" meson setup "$LIBFUSE_DIR/build" "$LIBFUSE_DIR" --prefix="$LF_PREFIX" \
				-Ddefault_library=both \
				-Dutils=false -Dexamples=false -Dtests=false -Duseroot=false \
				-Ddisable-mtab=true -Denable-io-uring=false
		else
			meson setup "$LIBFUSE_DIR/build" "$LIBFUSE_DIR" --prefix="$LF_PREFIX" \
				-Ddefault_library=both \
				-Dutils=false -Dexamples=false -Dtests=false -Duseroot=false \
				-Ddisable-mtab=true -Denable-io-uring=false
		fi
		ninja -C "$LIBFUSE_DIR/build"
		ninja -C "$LIBFUSE_DIR/build" install
	fi
}

# host 版：autotools 外树构建（源树内 configure 可能触发安全钩子/污染源树）
build_bindfs_host() {
	msg "构建 bindfs (host, passthrough 框架)"
	mkdir -p "$BUILD_DIR/bindfs"
	(
		cd "$BUILD_DIR/bindfs"
		"$BINDFS_DIR/configure" PKG_CONFIG_PATH="$LF_PREFIX/lib/pkgconfig" \
			CPPFLAGS="-I$LF_PREFIX/include" \
			LDFLAGS="-L$LF_PREFIX/lib -L$LF_PREFIX/lib/x86_64-linux-gnu -Wl,-rpath,$LF_PREFIX/lib" \
			CFLAGS="-DFUSE_USE_VERSION=34"
		make -j"$(nproc)"
	)
	cp -f "$BUILD_DIR/bindfs/src/bindfs" "$BINDFS_DIR/src/bindfs"
	msg "bindfs -> $BINDFS_DIR/src/bindfs"
}

# android 版：NDK clang 直编，静态链接补丁版 libfuse3.a
build_bindfs_android() {
	: "${NDK_CLANG:?android 模式需要 NDK_CLANG（如 \$TOOLCHAIN/bin/aarch64-linux-android26-clang）}"
	msg "Android 编译 bindfs (target aarch64-linux-android26)"
	# 注意：默认 android24 缺 getpwent/setpwent，必须用 android26 及以上 API level。

	# 实际探测 fuse.h 所在目录（install 布局可能是 include/fuse3 或 include）
	local lf_inc
	if [ -f "$LF_PREFIX/include/fuse3/fuse.h" ]; then
		lf_inc="$LF_PREFIX/include/fuse3"
	elif [ -f "$LF_PREFIX/include/fuse.h" ]; then
		lf_inc="$LF_PREFIX/include"
	else
		lf_inc="$(dirname "$(find "$LF_PREFIX" -name fuse.h -print -quit 2>/dev/null)")"
		[ -n "$lf_inc" ] || die "找不到 fuse.h，请检查 $LF_PREFIX 安装"
	fi
	msg "libfuse 头文件目录: $lf_inc"

	local lf_static="$LF_PREFIX/lib/libfuse3.a"
	[ -f "$lf_static" ] || die "找不到 $lf_static，需先构建/安装静态版 libfuse"
	msg "静态链接 $lf_static（避免动态链到 Termux 未打补丁的 libfuse3.so）"

	( cd "$BINDFS_DIR" && "$NDK_CLANG" -target aarch64-linux-android26 -std=gnu11 \
		-D_DEFAULT_SOURCE -D_BSD_SOURCE -DFUSE_USE_VERSION=34 -include sys/stat.h \
		-I. -Isrc -I"$lf_inc" \
		src/*.c \
		"$lf_static" -o bindfs-pt-android )
	msg "bindfs-pt-android -> $BINDFS_DIR/bindfs-pt-android"
}

usage() {
	echo "用法: $0 {host|android}" >&2
}

main() {
	case "${1:-}" in
		host)
			mkdir -p "$BUILD_DIR"
			build_patched_libfuse
			build_bindfs_host
			;;
		android)
			mkdir -p "$BUILD_DIR"
			build_patched_libfuse
			build_bindfs_android
			;;
		*)
			usage
			exit 1
			;;
	esac
	msg "完成"
}

main "$@"
