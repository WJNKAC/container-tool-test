#!/bin/bash
# 构建脚本：bindfs passthrough + ruri（含 BINDFS: 集成）
#
# 用法：
#   ./scripts/build-bindfs-pt.sh host    # x86/主机：补丁版 libfuse + bindfs + ruri
#   ./scripts/build-bindfs-pt.sh android # Android 交叉编译（Termux NDK 环境或 on-device）
#   ./scripts/build-bindfs-pt.sh ruri    # 只构建 ruri
#
# 环境变量：
#   LIBFUSE_DIR     已 clone 的 libfuse 3.18.3 源码目录（host 模式必需，
#                   若不存在会自动 clone）
#   NDK_CLANG       Android 交叉编译 clang 路径（android 模式必需，
#                   例：$TOOLCHAIN/bin/aarch64-linux-android26-clang）
#
# 产物：
#   src/bindfs/src/bindfs         # host 版 bindfs（passthrough 框架）
#   src/bindfs/bindfs-pt-android  # Android 版（android 模式）
#   src/ruri/ruri                              # 带 BINDFS:: 集成的 ruri

set -euo pipefail
SELF_RURI="$(cd "$(dirname "${0}")/.." && pwd)"
# bindfs passthrough 源码已迁出 self-ruri（独立仓库 labs/src/bindfs，
# 分支 dev-passthrough）。可用 $BINDFS_PT_DIR 覆盖。
BINDFS_PT_DIR="${BINDFS_PT_DIR:-$SELF_RURI/src/bindfs}"
BP="$BINDFS_PT_DIR"
RURI="$SELF_RURI/src/ruri"
BUILD="$SELF_RURI/build"
mkdir -p "$BUILD"
LF_PREFIX="$BUILD/lf"

msg() { echo "[build-bindfs-pt] $*"; }

build_patched_libfuse() {
	msg "构建补丁版 libfuse 3.18.3 (prefix=$LF_PREFIX)"
	if [ ! -d "${LIBFUSE_DIR:-}" ]; then
		# libfuse 已作为 labs subtree 维护（src/libfuse，fuse-3.18.3 + 补丁提交，
		# 见 docs/SUBTREE.md）；设备端无需再 clone。
		LIBFUSE_DIR="$SELF_RURI/src/libfuse/v1-android"
		mkdir -p "$BUILD"
		if [ ! -d "$LIBFUSE_DIR" ]; then
			# 兜底：subtree 不存在时（极少数独立部署场景）自动 clone
			git clone --branch fuse-3.18.3 \
				https://github.com/libfuse/libfuse "$LIBFUSE_DIR"
		fi
	fi
	if grep -q "FUSE_CAP_PASSTHROUGH_V1" "$LIBFUSE_DIR/include/fuse_common.h" 2>/dev/null; then
		msg "libfuse 已含 V1 补丁，跳过 apply"
	else
		git -C "$LIBFUSE_DIR" apply --check "$BP/patches/libfuse-v1-capability.patch"
		git -C "$LIBFUSE_DIR" apply "$BP/patches/libfuse-v1-capability.patch"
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
		# 之前只 build 没 install 的残留：补装头文件，否则 android 编译找不到 fuse.h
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

build_bindfs_host() {
	msg "构建 bindfs (host, passthrough 框架)"
	# autotools 源树内 configure 可能触发安全钩子/污染源树，用外树构建。
	mkdir -p "$BUILD/bindfs"
	(
		cd "$BUILD/bindfs"
		"$BP/configure" PKG_CONFIG_PATH="$LF_PREFIX/lib/pkgconfig" \
			CPPFLAGS="-I$LF_PREFIX/include" \
			LDFLAGS="-L$LF_PREFIX/lib -L$LF_PREFIX/lib/x86_64-linux-gnu -Wl,-rpath,$LF_PREFIX/lib"
		make -j"$(nproc)"
	)
	cp -f "$BUILD/bindfs/src/bindfs" "$BP/src/bindfs"
	msg "bindfs -> $BP/src/bindfs"
}

build_bindfs_android() {
	: "${NDK_CLANG:?android 模式需要 NDK_CLANG（如 \$TOOLCHAIN/bin/aarch64-linux-android26-clang）}"
	msg "Android 交叉编译 bindfs (target aarch64-linux-android26)"
	# 注意：默认 android24 缺 getpwent/setpwent，必须用 android26 及以上 API level。
	SRCDIR="$(dirname "$NDK_CLANG")/../.."
	LF="$LF_PREFIX"
	# 实际探测 fuse.h 所在目录（install 布局可能是 include/fuse3 或 include）
	if [ -f "$LF/include/fuse3/fuse.h" ]; then
		LF_INC="$LF/include/fuse3"
	elif [ -f "$LF/include/fuse.h" ]; then
		LF_INC="$LF/include"
	else
		LF_INC="$(dirname "$(find "$LF" -name fuse.h -print -quit 2>/dev/null)")"
		[ -n "$LF_INC" ] || { echo "ERROR: 找不到 fuse.h，请检查 $LF_PREFIX 安装" >&2; exit 1; }
	fi
	msg "libfuse 头文件目录: $LF_INC"
	LF_STATIC="$LF/lib/libfuse3.a"
	[ -f "$LF_STATIC" ] || { echo "ERROR: 找不到 $LF_STATIC，需先构建/安装静态版 libfuse" >&2; exit 1; }
	msg "静态链接 $LF_STATIC（避免动态链到 Termux 未打补丁的 libfuse3.so）"
	( cd "$BP" && "$NDK_CLANG" -target aarch64-linux-android26 -std=gnu11 \
		-D_DEFAULT_SOURCE -D_BSD_SOURCE -DFUSE_USE_VERSION=34 -include sys/stat.h \
		-I. -Isrc -I"$LF_INC" \
		src/*.c \
		"$LF_STATIC" -o bindfs-pt-android )
	msg "bindfs-pt-android -> $BP/bindfs-pt-android"
}

build_ruri() {
	msg "构建 ruri（BINDFS: 集成）"
	(
		cd "$RURI"
		RURI_CONF="${RURI_CONF:---disable-libseccomp --disable-libcap}"
		./configure $RURI_CONF
		make -j"$(nproc)"
	)
	msg "ruri -> $RURI/ruri"
}

case "${1:-}" in
host)
	mkdir -p "$BUILD"
	build_patched_libfuse
	build_bindfs_host
	build_ruri
	;;
android)
	mkdir -p "$BUILD"
	build_patched_libfuse
	build_bindfs_android
	build_ruri
	;;
ruri)
	build_ruri
	;;
*)
	echo "用法: $0 {host|android|ruri}" >&2
	exit 1
	;;
esac
msg "完成"
