#!/bin/sh
# mutation_test.sh - Chứng minh bộ test phát hiện được lỗi THẬT.
#
# Chạy run_tests.sh trên hai phiên bản driver cố ý sai:
#   mutants/sbpipe_nolock.ko       : bỏ hoàn toàn mutex       (make BUG=nolock)
#   mutants/sbpipe_sleeplocked.ko  : read() ngủ khi giữ mutex (make BUG=sleeplocked)
# Mong đợi: với MỖI mutant, run_tests.sh phải trả mã khác 0 (ít nhất một test thất bại).
#
#   make mutants              # tạo hai file .ko trên (không cần root)
#   sudo ./mutation_test.sh   # mã thoát 0 = cả hai mutant đều bị phát hiện

set -u
HERE=$(cd "$(dirname "$0")" && pwd)
STRESS_SECONDS=${STRESS_SECONDS:-60}
TEST_TIMEOUT=${TEST_TIMEOUT:-20}     # mutant có thể treo: không cần chờ lâu
export STRESS_SECONDS TEST_TIMEOUT
result=0

for v in nolock sleeplocked; do
	ko=$HERE/mutants/sbpipe_$v.ko
	[ -e "$ko" ] || { echo "Thiếu $ko - hãy chạy 'make mutants' trước"; exit 2; }
	echo "################################################################"
	echo "# MUTANT: $v  ($ko)"
	echo "################################################################"
	LOGDIR=$HERE/logs/mutant_$v "$HERE/run_tests.sh" "$ko"
	rc=$?
	if [ "$rc" -ne 0 ]; then
		echo ">>> MUTANT $v: bộ test PHÁT HIỆN lỗi (run_tests.sh trả $rc) -> ĐẠT"
	else
		echo ">>> MUTANT $v: bộ test KHÔNG phát hiện lỗi -> KHÔNG ĐẠT"
		result=1
	fi
done
exit $result
