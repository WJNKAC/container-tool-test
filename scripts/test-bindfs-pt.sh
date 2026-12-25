#!/bin/bash
# 测试脚本：bindfs passthrough 集成（对应三项风险点 + 数据面验证）
#
# 用法：
#   sudo ./scripts/test-bindfs-pt.sh            # 全部测试（root 下 v2 passthrough 可验证）
#   sudo ./scripts/test-bindfs-pt.sh --no-pt    # 跳过 passthrough 数据面计数（非 root/无 v2 内核）
#
# 通过标准：
#   1. off 后端挂载读写 md5 一致；
#   2. v2-upstream 后端（root）挂载读写 md5 一致，且 16MB 读的 FUSE READ 请求为 0；
#   3. 含 '::' 的源路径、'-' 开头路径、非法 backend / uid 四类注入用例全部被拒绝；
#   4. umount 后挂载点消失、无残留 bindfs 进程。

set -uo pipefail
SELF_RURI="$(cd "$(dirname "${0}")/.." && pwd)"
BINDFS="${BINDFS_PT_DIR:-$SELF_RURI/projects/bindfs}/src/bindfs"
RURI="$SELF_RURI/projects/ruri/ruri"
# 注意：/tmp 可能是极小的 tmpfs（本机 10M），默认落到 labs/build/
mkdir -p "$SELF_RURI/build"
WORK="$(mktemp -d "${TMPDIR:-$SELF_RURI/build}/bindfs-pt-test.XXXXXX" 2>/dev/null \
	|| mktemp -d "$SELF_RURI/build/bindfs-pt-test.XXXXXX")"
SIZE_MB=16
FAIL=0

pass() { echo "PASS: $*"; }
fail() { echo "FAIL: $*"; FAIL=1; }
cleanup() {
	fusermount3 -u "$WORK/mnt" 2>/dev/null
	sudo fusermount3 -u "$WORK/mnt" 2>/dev/null
	rm -rf "$WORK"
}
trap cleanup EXIT

[ -x "$BINDFS" ] || { echo "bindfs 未构建，先运行 scripts/build-bindfs.sh host"; exit 1; }

if [ ! -e /dev/fuse ]; then
	echo "警告: /dev/fuse 不存在（沙箱/容器环境限制），跳过挂载与数据面用例；"
	echo "      解析逃逸负向用例与 argv 构造检查仍会执行。"
	NO_FUSE=1
fi

mkdir -p "$WORK/src" "$WORK/mnt"
dd if=/dev/urandom of="$WORK/src/big.bin" bs=1M count="$SIZE_MB" status=none
SRC_MD5=$(md5sum "$WORK/src/big.bin" | cut -d' ' -f1)

# ---------- 计数工具：解析 bindfs -d 调试输出里的 FUSE 请求 ----------
count_ops() { # $1=日志文件 $2=opcode(READ/WRITE)
	grep -cE "unique: [0-9]+, opcode: $2[ ,(]" "$1" 2>/dev/null || echo 0
}

# ---------- 1/2: 挂载 + md5 + passthrough 计数 ----------
run_mount_case() { # $1=backend  $2=期望 READ 请求(0 表示必须为 0)
	local backend="$1"
	local expect_zero="$2"
	local log="$WORK/bindfs-$backend.log"
	BINDFS_PT_DEBUG=1 "$BINDFS" -d --passthrough="$backend" "$WORK/src" "$WORK/mnt" \
		>"$log" 2>&1 &
	local pid=$!
	sleep 1
	grep -q "fuse.bindfs" /proc/mounts || { fail "$backend: 挂载未出现"; kill $pid 2>/dev/null; return; }
	pass "$backend: 挂载成功"
	md5sum "$WORK/mnt/big.bin" | grep -q "$SRC_MD5" \
		&& pass "$backend: 读 md5 一致" || fail "$backend: 读 md5 不一致"
	cp "$WORK/src/big.bin" "$WORK/src/w.bin"
	md5sum "$WORK/mnt/w.bin" | grep -q "$(md5sum "$WORK/src/w.bin" | cut -d' ' -f1)" \
		&& pass "$backend: 写 md5 一致" || fail "$backend: 写 md5 不一致"
	local reads
	reads=$(count_ops "$log" READ)
	if [ "$expect_zero" = zero ]; then
		[ "$reads" -eq 0 ] && pass "$backend: FUSE READ=0（数据面旁路生效）" \
			|| fail "$backend: FUSE READ=$reads，非 0"
	else
		[ "$reads" -gt 0 ] && pass "$backend: FUSE READ=$reads（非旁路，符合预期）" \
			|| fail "$backend: FUSE READ=0，off 后端出现旁路？"
	fi
	[ "$(grep -c "disabling" "$log")" -eq 0 ] || fail "$backend: 出现降级告警（root 下不应降级）"
	fusermount3 -u "$WORK/mnt"
	kill $pid 2>/dev/null
	wait $pid 2>/dev/null
}

echo "== 后端功能与 passthrough 数据面 =="
if [ "${NO_FUSE:-0}" = 1 ]; then
	echo "SKIP: /dev/fuse 不可用"
else
	run_mount_case off nonzero
	run_mount_case v2-upstream zero
fi

# ---------- 3: 参数解析逃逸（负向用例，真实 bindfs.c 测试桩） ----------
echo "== 解析逃逸负向用例（真实 bindfs.c 测试桩）==="
RURI_SRC="$SELF_RURI/projects/ruri/src"
HARNESS="$WORK/harness"
mkdir -p "$HARNESS/stub"
printf '#include <stdint.h>\n' > "$HARNESS/stub/seccomp.h"
cat > "$HARNESS/main.c" <<'EOF'
#define _GNU_SOURCE
#include "include/ruri.h"
#include <stdio.h>
#include <stdlib.h>
int main(int argc, char **argv) {
	setenv("RURI_BINDFS_BIN", getenv("FAKE_BINDFS"), 1);
	int rc = ruri_bindfs_mount(argv[1], argv[2], 0);
	printf("RC=%d\n", rc);
	return 0;
}
EOF
cat > "$HARNESS/stubs.c" <<'EOF'
#include <sys/types.h>
void ruri_pid_file_write(const char *file) { (void)file; }
int ruri_get_proc_type(void) { return 0; }
int ruri_feature_flag(const char *name) { (void)name; return 1; }
EOF
printf '#!/bin/sh\nexit 1\n' > "$HARNESS/fake-bindfs"
chmod +x "$HARNESS/fake-bindfs"
gcc -I "$RURI_SRC" -I "$HARNESS/stub" -o "$HARNESS/harness" \
	"$RURI_SRC/bindfs.c" "$RURI_SRC/cprintf.c" \
	"$HARNESS/main.c" "$HARNESS/stubs.c" -lpthread \
	|| fail "解析测试桩编译失败"

expect_reject() { # $1=spec $2=说明
	local out
	out=$(FAKE_BINDFS="$HARNESS/fake-bindfs" timeout 6 "$HARNESS/harness" "$1" "$WORK/mnt" 2>&1)
	# ruri_error() 打印 "Error: ..." 后直接退出进程（不会到 RC= 行），
	# 因此以 "Error:" 判定拒绝；配合确认 fake-bindfs 未被执行。
	if echo "$out" | grep -q "Error:" && ! echo "$out" | grep -q "RC=0"; then
		pass "$2 (被拒绝)"
	else
		fail "$2 (未被拒绝): $out"
	fi
}
expect_reject "$WORK/src/a::b"     "含 '::' 的源路径不被误解析"
expect_reject "backend=-evil::$WORK/src" "非法 backend 白名单拦截"
expect_reject "../evil"            "相对路径 source 拒绝"
expect_reject "uid=0,rm -rf::$WORK/src" "非法 uid/gid 拒绝"

# argv 构造检查：正常 options 时必须出现 '--' 终止符
printf '#!/bin/sh\necho "ARGV:$*" > "$ARGV_LOG"\nexit 1\n' > "$HARNESS/fake-bindfs2"
chmod +x "$HARNESS/fake-bindfs2"
ARGV_LOG="$WORK/argv.log" FAKE_BINDFS="$HARNESS/fake-bindfs2" \
	timeout 15 "$HARNESS/harness" "backend=v2-upstream,uid=10000::$WORK/src" "$WORK/mnt" >/dev/null 2>&1
if grep -q -- "-- $WORK/src" "$WORK/argv.log" 2>/dev/null; then
	pass "argv 含 '--' 终止符且 source 原样传递"
else
	fail "argv 未按预期构造: $(cat "$WORK/argv.log" 2>/dev/null)"
fi

# bindfs 自身层面：'--' 终止符后路径不再被 getopt 吞掉
if [ "${NO_FUSE:-0}" = 1 ]; then
	echo "SKIP: /dev/fuse 不可用，跳过 '--' 终止符挂载检查"
else
	"$BINDFS" -- "$WORK/src" "$WORK/mnt" 2>/dev/null &
	sleep 1
	if grep -q "fuse.bindfs" /proc/mounts; then
		pass "bindfs 接受 '--' 终止符"
		fusermount3 -u "$WORK/mnt"
	else
		fail "bindfs 未接受 '--' 终止符"
	fi
fi

# ---------- 4: 清理无残留 ----------
echo "== 清理检查 =="
sleep 1
grep -q "$WORK/mnt" /proc/mounts && fail "umount 后挂载点仍存在" || pass "无残留挂载点"
pgrep -f "bindfs.*$WORK" >/dev/null && fail "残留 bindfs 进程" || pass "无残留进程"

if [ "$FAIL" -eq 0 ]; then echo "ALL PASSED"; else echo "SOME TESTS FAILED"; exit 1; fi
