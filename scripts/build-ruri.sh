#!/bin/bash
# ruri（含 BINDFS:: 集成）构建脚本
#
# 用法：
#   ./scripts/build-ruri.sh           # 构建带 BINDFS:: 集成的 ruri
#
# 环境变量：
#   RURI_DIR     ruri 源码目录（默认 <labs>/projects/ruri）
#   RURI_CONF    额外 configure 参数（默认 --disable-libseccomp --disable-libcap，
#                Termux 缺 <sys/capability.h> 等头文件）
#
# 产物：
#   projects/ruri/ruri                  # 带 BINDFS:: 集成的 ruri

set -euo pipefail

SELF_DIR="$(cd "$(dirname "${0}")/.." && pwd)"
RURI_DIR="${RURI_DIR:-$SELF_DIR/projects/ruri}"
RURI_CONF="${RURI_CONF:---disable-libseccomp --disable-libcap}"

msg() { echo "[build-ruri] $*"; }
die() { echo "[build-ruri] ERROR: $*" >&2; exit 1; }

build_ruri() {
	msg "构建 ruri（BINDFS:: 集成）"
	[ -d "$RURI_DIR" ] || die "ruri 源码目录不存在: $RURI_DIR"
	[ -f "$RURI_DIR/configure" ] || "$RURI_DIR/autogen.sh" >/dev/null 2>&1 || true
	(
		cd "$RURI_DIR"
		./configure $RURI_CONF
		make -j"$(nproc)"
	)
	msg "ruri -> $RURI_DIR/ruri"
}

usage() {
	echo "用法: $0" >&2
}

main() {
	case "${1:-}" in
		"")
			build_ruri
			msg "完成"
			;;
		-h|--help)
			usage
			;;
		*)
			usage
			exit 1
			;;
	esac
}

main "$@"
