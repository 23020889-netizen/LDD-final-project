#!/bin/sh
# run_tests.sh - Chạy TOÀN BỘ bộ test cho driver sbpipe.
#   sudo ./run_tests.sh [đường_dẫn_tới_sbpipe.ko]
# Mã thoát 0 khi tất cả test case đều đạt, khác 0 nếu có test không đạt.
#
# Biến môi trường:
#   STRESS_SECONDS  thời gian stress test (mặc định 60)
#   TEST_TIMEOUT    thời gian tối đa cho mỗi test chức năng (mặc định 60 s)
#   LOGDIR          thư mục lưu log (mặc định ./logs)
#
# Trong suốt quá trình chạy, dmesg được theo dõi: bất kỳ Oops, BUG, WARNING,
# cảnh báo lockdep/KASAN/"sleeping function called from invalid context"...
# xuất hiện trong một test đều làm test đó KHÔNG ĐẠT.

set -u
HERE=$(cd "$(dirname "$0")" && pwd)
KO=${1:-$HERE/sbpipe.ko}
TBIN=$HERE/tests/sbpipe_test
SBIN=$HERE/tests/sbpipe_stress
STRESS_SECONDS=${STRESS_SECONDS:-60}
TEST_TIMEOUT=${TEST_TIMEOUT:-60}
LOGDIR=${LOGDIR:-$HERE/logs}
STAMP=$(date +%Y%m%d-%H%M%S)
LOG=$LOGDIR/test_run_$STAMP.log
DMESG_LOG=$LOGDIR/dmesg_$STAMP.log
RCFILE=$LOGDIR/.rc_$STAMP

BAD_RE='Oops|BUG:|WARNING:|Call Trace|KASAN|UBSAN|general protection fault|kernel BUG|possible circular locking|possible recursive locking|inconsistent lock state|lock held when returning|sleeping function called from invalid context|scheduling while atomic|INFO: task .* blocked|soft lockup|hard LOCKUP|RCU stall'

N=0
PASSED=0
FAILED=0
SUMMARY=""

note()  { echo "sbpipe-test: $*" > /dev/kmsg 2>/dev/null || true; }

# In các dòng dmesg xuất hiện sau dấu mốc $1
dmesg_since() {
	dmesg | awk -v m="$1" 'f { print } index($0, m) { f = 1 }'
}

record() {   # record <ok|fail> <ID> <mô tả>
	N=$((N + 1))
	if [ "$1" = ok ]; then
		PASSED=$((PASSED + 1))
		echo "ok $N - $2 $3"
		SUMMARY="$SUMMARY
  $2  ĐẠT        $3"
	else
		FAILED=$((FAILED + 1))
		echo "not ok $N - $2 $3"
		SUMMARY="$SUMMARY
  $2  KHÔNG ĐẠT  $3"
	fi
}

# check_dmesg <mark> : trả 1 nếu có cảnh báo kernel sau mark
check_dmesg() {
	bad=$(dmesg_since "$1" | grep -E "$BAD_RE" | head -20)
	if [ -n "$bad" ]; then
		echo "    dmesg có cảnh báo kernel:"
		echo "$bad" | sed 's/^/      /'
		return 1
	fi
	return 0
}

# run_case <ID> <mô tả> <lệnh...>
run_case() {
	id=$1; desc=$2; shift 2
	mark="BEGIN $id $STAMP"
	note "$mark"
	echo "# --- $id: $desc"
	case "$1" in
	t1[0-9]_*) "$@"; rc=$? ;;                  # hàm shell (tự giới hạn thời gian)
	*) timeout "$TEST_TIMEOUT" "$@"; rc=$?      # chương trình C
	   case $rc in 124|143) echo "    TIMEOUT: quá $TEST_TIMEOUT s, test bị dừng (treo/deadlock?)"; rc=1 ;; esac ;;
	esac
	check_dmesg "$mark" || rc=1
	if [ $rc -eq 0 ]; then record ok "$id" "$desc"; else record fail "$id" "$desc"; fi
}

wait_nodes() {      # chờ udev/devtmpfs tạo node
	command -v udevadm >/dev/null 2>&1 && udevadm settle 2>/dev/null
	i=0
	while [ $i -lt 20 ]; do
		[ -c /dev/sbpipe0 ] && [ -c /dev/sbpipe1 ] && return 0
		sleep 1; i=$((i + 1))
	done
	return 1
}

wait_gone() {       # chờ node bị xóa sau rmmod
	command -v udevadm >/dev/null 2>&1 && udevadm settle 2>/dev/null
	i=0
	while [ $i -lt 20 ]; do
		[ ! -e /dev/sbpipe0 ] && [ ! -e /dev/sbpipe1 ] && return 0
		sleep 1; i=$((i + 1))
	done
	return 1
}

loaded() { grep -q '^sbpipe ' /proc/modules; }

load_module() {     # load_module [tham số...]
	insmod "$KO" "$@" || return 1
	wait_nodes
}

# ---------------------------------------------------------------- T15
t15_rmmod() {
	exec 3<>/dev/sbpipe0                    # giữ một file đang mở
	if rmmod sbpipe 2>/dev/null; then
		echo "    rmmod THÀNH CÔNG dù còn file đang mở"
		exec 3>&-
		return 1
	fi
	echo "    rmmod khi còn file mở: bị từ chối (đúng)"
	loaded || { echo "    module biến mất dù rmmod báo lỗi"; exec 3>&-; return 1; }
	exec 3>&-                               # đóng hết file
	rmmod sbpipe || { echo "    rmmod thất bại sau khi đã đóng hết file"; return 1; }
	wait_gone || { echo "    /dev/sbpipe* vẫn còn sau rmmod"; return 1; }
	loaded && { echo "    module vẫn còn trong /proc/modules"; return 1; }
	[ -e /sys/class/sbpipe ] && { echo "    /sys/class/sbpipe vẫn còn"; return 1; }
	[ -e /sys/module/sbpipe ] && { echo "    /sys/module/sbpipe vẫn còn"; return 1; }
	grep -q ' sbpipe$' /proc/devices && { echo "    /proc/devices vẫn còn sbpipe"; return 1; }
	if [ -w /sys/kernel/debug/kmemleak ]; then
		echo scan > /sys/kernel/debug/kmemleak; sleep 1
		echo scan > /sys/kernel/debug/kmemleak
		if grep -q sbpipe /sys/kernel/debug/kmemleak; then
			echo "    kmemleak báo rò rỉ bộ nhớ từ sbpipe"; return 1
		fi
		echo "    kmemleak: không có rò rỉ liên quan sbpipe"
	fi
	echo "    sau khi đóng hết file: rmmod thành công, không còn /dev, /sys/class, /proc/devices"
	return 0
}

# ---------------------------------------------------------------- T16
t16_capacity() {
	if loaded; then rmmod sbpipe; wait_gone; fi
	load_module capacity=128 || { echo "    không nạp được với capacity=128"; return 1; }
	"$TBIN" T02 128 || { rmmod sbpipe; return 1; }
	rmmod sbpipe; wait_gone
	if insmod "$KO" capacity=10 2>/dev/null; then
		echo "    capacity=10 (< 64) lẽ ra phải bị từ chối"; rmmod sbpipe; return 1
	fi
	echo "    capacity=10 bị từ chối (EINVAL) như mong đợi"
	return 0
}

# ---------------------------------------------------------------- T17
t17_stress() {
	"$SBIN" /dev/sbpipe0 "$STRESS_SECONDS" 4 4 > "$LOGDIR/stress0_$STAMP.log" 2>&1 &
	p0=$!
	"$SBIN" /dev/sbpipe1 "$STRESS_SECONDS" 4 4 > "$LOGDIR/stress1_$STAMP.log" 2>&1 &
	p1=$!
	wait $p0; r0=$?
	wait $p1; r1=$?
	sed 's/^/    /' "$LOGDIR/stress0_$STAMP.log" "$LOGDIR/stress1_$STAMP.log"
	[ $r0 -eq 0 ] && [ $r1 -eq 0 ]
}

main() {
	[ "$(id -u)" = 0 ] || { echo "Cần chạy với quyền root: sudo $0"; return 2; }
	for f in "$KO" "$TBIN" "$SBIN"; do
		[ -e "$f" ] || { echo "Thiếu $f - hãy chạy 'make' trước"; return 2; }
	done

	RUN_MARK="RUN-START $STAMP"
	note "$RUN_MARK"
	echo "# sbpipe test suite - $(date)"
	echo "# kernel: $(uname -r)  arch: $(uname -m)  CPU: $(nproc)"
	echo "# module: $KO"
	echo "# stress: ${STRESS_SECONDS}s, 4 writer + 4 reader trên mỗi thiết bị"
	[ "$(nproc)" -ge 2 ] || echo "# CẢNH BÁO: chỉ có 1 CPU - race condition khó xuất hiện"

	if loaded; then rmmod sbpipe || { echo "Không gỡ được sbpipe cũ"; return 2; }; wait_gone; fi
	load_module || { echo "Không nạp được $KO"; return 2; }
	echo "# đã nạp: $(dmesg | grep 'sbpipe: loaded' | tail -1)"

	run_case T01 "cấu trúc: hai node tạo tự động, major động"        "$TBIN" T01
	run_case T02 "capacity mặc định 4096"                             "$TBIN" T02 4096
	run_case T03 "hai thiết bị không dùng chung trạng thái"           "$TBIN" T03
	run_case T04 "lseek/pread/pwrite -> ESPIPE"                       "$TBIN" T04
	run_case T05 "read() có dữ liệu"                                  "$TBIN" T05
	run_case T06 "read() rỗng + còn writer -> ngủ"                    "$TBIN" T06
	run_case T07 "read() rỗng + không còn writer -> 0"                "$TBIN" T07
	run_case T08 "write() còn chỗ -> lưu nhiều nhất có thể"           "$TBIN" T08
	run_case T09 "write() đầy -> ngủ tới khi có chỗ"                  "$TBIN" T09
	run_case T10 "write() <= 64 byte nguyên khối"                     "$TBIN" T10
	run_case T11 "O_NONBLOCK -> EAGAIN"                               "$TBIN" T11
	run_case T12 "signal khi ngủ -> -ERESTARTSYS"                     "$TBIN" T12
	run_case T13 "con trỏ hỏng -> EFAULT, buffer không đổi"           "$TBIN" T13
	run_case T14 "poll(): POLLIN/POLLOUT"                             "$TBIN" T14
	run_case T15 "rmmod khi còn file mở bị từ chối, gỡ sạch"          t15_rmmod
	run_case T16 "capacity là tham số module (128; 10 bị từ chối)"    t16_capacity
	if loaded; then rmmod sbpipe; wait_gone; fi
	load_module || { echo "Không nạp lại được module"; return 2; }
	run_case T17 "stress 4W+4R x ${STRESS_SECONDS}s trên cả 2 thiết bị" t17_stress

	# T18: toàn bộ phiên chạy không có cảnh báo kernel
	echo "# --- T18: dmesg toàn phiên"
	if check_dmesg "$RUN_MARK"; then
		echo "    không có Oops/BUG/WARNING/lockdep/KASAN trong toàn bộ phiên"
		record ok T18 "dmesg sạch trong toàn bộ quá trình kiểm thử"
	else
		record fail T18 "dmesg sạch trong toàn bộ quá trình kiểm thử"
	fi

	loaded && rmmod sbpipe
	dmesg_since "$RUN_MARK" > "$DMESG_LOG"
	echo "1..$N"
	echo "# ================= TỔNG KẾT ================="
	echo "$SUMMARY"
	echo "# Đạt: $PASSED / $N    Không đạt: $FAILED"
	echo "# Log: $LOG"
	echo "# dmesg: $DMESG_LOG"
	[ $FAILED -eq 0 ]
}

mkdir -p "$LOGDIR"
# Ghi đồng thời ra màn hình và file log; giữ mã thoát của main.
{ main "$@"; echo $? > "$RCFILE"; } 2>&1 | tee "$LOG"
rc=$(cat "$RCFILE" 2>/dev/null || echo 2)
rm -f "$RCFILE"
exit "$rc"
