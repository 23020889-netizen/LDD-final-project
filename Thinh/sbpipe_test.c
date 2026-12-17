// SPDX-License-Identifier: GPL-2.0
/*
 * sbpipe_test.c - Bộ test chức năng cho driver sbpipe.
 *
 *   ./sbpipe_test list           liệt kê test case
 *   ./sbpipe_test T05            chạy một test case
 *   ./sbpipe_test T02 128        T02 với capacity mong đợi = 128
 *
 * Mỗi lần chạy in "PASS <ID> - <mô tả>" hoặc "FAIL <ID> - <mô tả>" và trả về
 * mã thoát 0 khi đạt, 1 khi không đạt. Trước mỗi test, cả hai thiết bị được
 * làm rỗng; không tiến trình nào khác được mở thiết bị trong lúc chạy.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#define DEV0        "/dev/sbpipe0"
#define DEV1        "/dev/sbpipe1"
#define CAP_PARAM   "/sys/module/sbpipe/parameters/capacity"
#define ATOMIC_MAX  64
#define BLOCK_MS    300     /* quan sát: sau chừng này ms mà chưa xong => đang ngủ */
#define WAKE_MS     3000    /* hạn tối đa để thao tác hoàn tất sau khi được đánh thức */

static size_t cap;          /* capacity hiện tại của module (đọc từ sysfs) */

#define FAIL(...) do {                                                   \
		fprintf(stdout, "    [%s:%d] ", __func__, __LINE__);         \
		fprintf(stdout, __VA_ARGS__);                                \
		fputc('\n', stdout);                                         \
		return 1;                                                    \
	} while (0)
#define CHECK(c, ...) do { if (!(c)) FAIL(__VA_ARGS__); } while (0)
#define INFO(...) do { printf("    "); printf(__VA_ARGS__); putchar('\n'); } while (0)

/* ------------------------------------------------------------------ */
/* Tiện ích                                                            */
/* ------------------------------------------------------------------ */
static int xopen(const char *path, int flags)
{
	int fd = open(path, flags);

	if (fd < 0) {
		printf("    open(%s): %s\n", path, strerror(errno));
		exit(1);
	}
	return fd;
}

static long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void sleep_ms(int ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

static unsigned char pat(size_t i)          /* mẫu dữ liệu dễ kiểm tra */
{
	return (unsigned char)(i * 7 + 13);
}

/* Làm rỗng thiết bị: khi không còn writer, read() trả 0 ở cuối dữ liệu. */
static size_t drain(const char *path)
{
	char b[4096];
	size_t total = 0;
	ssize_t r;
	int fd = xopen(path, O_RDONLY | O_NONBLOCK);

	while ((r = read(fd, b, sizeof(b))) > 0)
		total += (size_t)r;
	close(fd);
	return total;
}

/* Ghi `len` byte theo mẫu pat(start..), fd không chặn; trả số byte đã ghi. */
static size_t write_pattern(int fd, size_t start, size_t len)
{
	unsigned char b[1024];
	size_t done = 0;

	while (done < len) {
		size_t chunk = len - done < sizeof(b) ? len - done : sizeof(b);
		ssize_t r;

		for (size_t i = 0; i < chunk; i++)
			b[i] = pat(start + done + i);
		r = write(fd, b, chunk);
		if (r <= 0)
			break;
		done += (size_t)r;
	}
	return done;
}

/* Đổ đầy thiết bị bằng fd không chặn cho tới khi EAGAIN. */
static size_t fill_full(const char *path)
{
	int fd = xopen(path, O_WRONLY | O_NONBLOCK);
	size_t n = write_pattern(fd, 0, cap + 4096);

	close(fd);
	return n;
}

static size_t read_cap(void)
{
	FILE *f = fopen(CAP_PARAM, "r");
	unsigned long v = 0;

	if (!f || fscanf(f, "%lu", &v) != 1) {
		printf("    không đọc được %s (module chưa nạp?)\n", CAP_PARAM);
		exit(1);
	}
	fclose(f);
	return v;
}

/* Thao tác chặn chạy trong một thread riêng để đo "đang ngủ / đã thức". */
struct op {
	int fd;
	int is_write;
	void *buf;
	size_t len;
	pthread_t th;
	atomic_int done;
	ssize_t ret;
	int err;
};

static void *op_main(void *arg)
{
	struct op *o = arg;
	ssize_t r = o->is_write ? write(o->fd, o->buf, o->len)
				: read(o->fd, o->buf, o->len);

	o->err = errno;
	o->ret = r;
	atomic_store(&o->done, 1);
	return NULL;
}

static void op_start(struct op *o, int fd, int is_write, void *buf, size_t len)
{
	o->fd = fd;
	o->is_write = is_write;
	o->buf = buf;
	o->len = len;
	o->ret = -2;
	o->err = 0;
	atomic_store(&o->done, 0);
	pthread_create(&o->th, NULL, op_main, o);
}

static int op_wait(struct op *o, int ms)
{
	long end = now_ms() + ms;

	while (!atomic_load(&o->done) && now_ms() < end)
		sleep_ms(2);
	return atomic_load(&o->done);
}

static void op_join(struct op *o)
{
	pthread_join(o->th, NULL);
}

/* SIGUSR1: KHÔNG có SA_RESTART -> syscall bị ngắt trả EINTR.
 * SIGUSR2: CÓ SA_RESTART -> syscall trả -ERESTARTSYS sẽ được tự khởi động lại. */
static atomic_int usr2_count;
static void on_usr1(int s) { (void)s; }
static void on_usr2(int s) { (void)s; atomic_fetch_add(&usr2_count, 1); }

static void setup_signals(void)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_usr1;
	sa.sa_flags = 0;
	sigaction(SIGUSR1, &sa, NULL);

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_usr2;
	sa.sa_flags = SA_RESTART;
	sigaction(SIGUSR2, &sa, NULL);
}

/* ------------------------------------------------------------------ */
/* T01 - Cấu trúc: hai node tạo tự động, cùng major, minor 0/1          */
/* ------------------------------------------------------------------ */
static int t01(int argc, char **argv)
{
	const char *nodes[2] = { DEV0, DEV1 };
	unsigned int maj[2];
	char line[256];
	int found = 0;
	FILE *f;

	(void)argc; (void)argv;
	for (int i = 0; i < 2; i++) {
		struct stat st;
		char path[128];
		unsigned int sm, sn;

		CHECK(stat(nodes[i], &st) == 0, "%s không tồn tại", nodes[i]);
		CHECK(S_ISCHR(st.st_mode), "%s không phải character device", nodes[i]);
		CHECK(minor(st.st_rdev) == (unsigned int)i,
		      "%s có minor %u, mong đợi %d", nodes[i], minor(st.st_rdev), i);
		maj[i] = major(st.st_rdev);

		snprintf(path, sizeof(path), "/sys/class/sbpipe/sbpipe%d/dev", i);
		f = fopen(path, "r");
		CHECK(f && fscanf(f, "%u:%u", &sm, &sn) == 2, "không đọc được %s", path);
		fclose(f);
		CHECK(sm == maj[i] && sn == (unsigned int)i,
		      "%s = %u:%u không khớp node %u:%d", path, sm, sn, maj[i], i);
	}
	CHECK(maj[0] == maj[1], "hai thiết bị khác major (%u, %u)", maj[0], maj[1]);

	f = fopen("/proc/devices", "r");
	CHECK(f, "không mở được /proc/devices");
	while (fgets(line, sizeof(line), f)) {
		unsigned int m;
		char name[64];

		if (strncmp(line, "Block", 5) == 0)
			break;
		if (sscanf(line, "%u %63s", &m, name) == 2 &&
		    strcmp(name, "sbpipe") == 0 && m == maj[0])
			found = 1;
	}
	fclose(f);
	CHECK(found, "/proc/devices không có dòng '%u sbpipe'", maj[0]);
	INFO("major=%u (cấp phát động), minor 0 và 1; sysfs và /proc/devices khớp", maj[0]);
	return 0;
}

/* ------------------------------------------------------------------ */
/* T02 - capacity: tham số module và số byte thực sự lưu được           */
/* ------------------------------------------------------------------ */
static int t02(int argc, char **argv)
{
	size_t expect = argc > 2 ? strtoul(argv[2], NULL, 0) : 4096;
	unsigned char b[4096];
	size_t n, total = 0;
	ssize_t r;
	int fd;

	CHECK(cap == expect, "%s = %zu, mong đợi %zu", CAP_PARAM, cap, expect);
	for (int d = 0; d < 2; d++) {
		const char *dev = d ? DEV1 : DEV0;

		n = fill_full(dev);
		CHECK(n == expect, "%s lưu được %zu byte, mong đợi %zu", dev, n, expect);
		fd = xopen(dev, O_RDONLY | O_NONBLOCK);
		total = 0;
		while ((r = read(fd, b, sizeof(b))) > 0) {
			for (ssize_t i = 0; i < r; i++)
				CHECK(b[i] == pat(total + (size_t)i),
				      "%s sai dữ liệu tại byte %zu", dev, total + (size_t)i);
			total += (size_t)r;
		}
		close(fd);
		CHECK(total == expect, "%s đọc lại %zu byte, mong đợi %zu", dev, total, expect);
	}
	INFO("mỗi thiết bị lưu đúng %zu byte rồi trả EAGAIN; đọc lại đúng thứ tự", expect);
	return 0;
}

/* ------------------------------------------------------------------ */
/* T03 - Hai thiết bị độc lập: buffer, lock và wait queue riêng          */
/* ------------------------------------------------------------------ */
static int t03(int argc, char **argv)
{
	char b[64];
	struct op o;
	int w0, r1, w1;

	(void)argc; (void)argv;
	w0 = xopen(DEV0, O_WRONLY);
	w1 = xopen(DEV1, O_WRONLY | O_NONBLOCK);
	r1 = xopen(DEV1, O_RDONLY | O_NONBLOCK);

	CHECK(write(w0, "dev0", 4) == 4, "ghi sbpipe0 thất bại");
	errno = 0;
	CHECK(read(r1, b, sizeof(b)) == -1 && errno == EAGAIN,
	      "sbpipe1 thấy dữ liệu của sbpipe0 (errno=%d)", errno);

	/* sbpipe0 đầy không ảnh hưởng sbpipe1 */
	close(w0);
	CHECK(fill_full(DEV0) == cap - 4, "không đổ đầy được sbpipe0");
	CHECK(write(w1, "x", 1) == 1, "sbpipe1 không ghi được khi sbpipe0 đầy");
	CHECK(read(r1, b, sizeof(b)) == 1 && b[0] == 'x', "sbpipe1 đọc sai dữ liệu");

	/* Reader ngủ trên sbpipe1 không bị đánh thức bởi dữ liệu của sbpipe0 */
	drain(DEV0);
	close(r1);
	r1 = xopen(DEV1, O_RDONLY);
	w0 = xopen(DEV0, O_WRONLY);
	op_start(&o, r1, 0, b, sizeof(b));
	CHECK(!op_wait(&o, BLOCK_MS), "read() sbpipe1 không ngủ khi rỗng");
	CHECK(write(w0, "to-dev0", 7) == 7, "ghi sbpipe0 thất bại");
	CHECK(!op_wait(&o, BLOCK_MS), "reader sbpipe1 bị đánh thức/nhận dữ liệu của sbpipe0");
	CHECK(write(w1, "to-dev1", 7) == 7, "ghi sbpipe1 thất bại");
	CHECK(op_wait(&o, WAKE_MS), "reader sbpipe1 không thức khi sbpipe1 có dữ liệu");
	op_join(&o);
	CHECK(o.ret == 7 && memcmp(b, "to-dev1", 7) == 0, "reader sbpipe1 nhận sai dữ liệu");
	close(w0); close(w1); close(r1);
	CHECK(drain(DEV0) == 7, "sbpipe0 mất dữ liệu");
	INFO("dữ liệu, trạng thái đầy và việc đánh thức của hai thiết bị độc lập");
	return 0;
}

/* ------------------------------------------------------------------ */
/* T04 - stream_open(): lseek/pread/pwrite trả ESPIPE                   */
/* ------------------------------------------------------------------ */
static int t04(int argc, char **argv)
{
	int whence[3] = { SEEK_SET, SEEK_CUR, SEEK_END };
	char b[8] = "abc";
	int fd = xopen(DEV0, O_RDWR);

	(void)argc; (void)argv;
	for (int i = 0; i < 3; i++) {
		errno = 0;
		CHECK(lseek(fd, 0, whence[i]) == -1 && errno == ESPIPE,
		      "lseek(whence=%d) không trả ESPIPE (errno=%d)", whence[i], errno);
	}
	errno = 0;
	CHECK(pread(fd, b, 1, 0) == -1 && errno == ESPIPE, "pread không trả ESPIPE");
	errno = 0;
	CHECK(pwrite(fd, b, 1, 0) == -1 && errno == ESPIPE, "pwrite không trả ESPIPE");
	close(fd);
	INFO("lseek(SEEK_SET/CUR/END), pread, pwrite đều trả -1/ESPIPE");
	return 0;
}

/* ------------------------------------------------------------------ */
/* T05 - read() có dữ liệu: tối đa len byte, cũ nhất trước, xóa khỏi buffer */
/* ------------------------------------------------------------------ */
static int t05(int argc, char **argv)
{
	unsigned char *b = malloc(cap + 64);
	ssize_t r;
	int w = xopen(DEV0, O_WRONLY | O_NONBLOCK);
	int rd = xopen(DEV0, O_RDONLY | O_NONBLOCK);

	(void)argc; (void)argv;
	CHECK(write(w, "ABCDEFGHIJ", 10) == 10, "ghi 10 byte thất bại");
	CHECK(read(rd, b, 4) == 4 && memcmp(b, "ABCD", 4) == 0, "read(4) sai");
	r = read(rd, b, 100);
	CHECK(r == 6 && memcmp(b, "EFGHIJ", 6) == 0,
	      "read(100) phải trả 6 byte 'EFGHIJ', nhận %zd", r);
	errno = 0;
	CHECK(read(rd, b, 100) == -1 && errno == EAGAIN,
	      "dữ liệu chưa bị xóa sau khi đọc (errno=%d)", errno);

	/* Dữ liệu vắt qua cuối ring buffer vẫn đúng thứ tự */
	CHECK(write_pattern(w, 0, cap - 5) == cap - 5, "ghi cap-5 byte thất bại");
	CHECK(read(rd, b, cap - 5) == (ssize_t)(cap - 5), "đọc cap-5 byte thất bại");
	CHECK(write_pattern(w, 1000, 20) == 20, "ghi 20 byte (vắt vòng) thất bại");
	r = read(rd, b, cap);
	CHECK(r == 20, "đọc dữ liệu vắt vòng trả %zd, mong đợi 20", r);
	for (int i = 0; i < 20; i++)
		CHECK(b[i] == pat(1000 + i), "dữ liệu vắt vòng sai tại byte %d", i);
	close(w); close(rd);
	free(b);
	INFO("read(4)='ABCD', read(100)=6 byte 'EFGHIJ', lần đọc sau EAGAIN; vắt vòng đúng thứ tự");
	return 0;
}

/* ------------------------------------------------------------------ */
/* T06 - read() khi rỗng và còn writer: ngủ tới khi có dữ liệu           */
/* ------------------------------------------------------------------ */
static int t06(int argc, char **argv)
{
	char b[100];
	struct op o, wo;
	long t0;
	int w = xopen(DEV0, O_WRONLY);
	int r = xopen(DEV0, O_RDONLY);

	(void)argc; (void)argv;
	op_start(&o, r, 0, b, sizeof(b));
	CHECK(!op_wait(&o, BLOCK_MS), "read() không ngủ khi rỗng (ret=%zd errno=%d)", o.ret, o.err);
	t0 = now_ms();
	/* Ghi trong thread riêng: nếu reader ngủ mà vẫn giữ lock, write() sẽ kẹt
	 * ở bước lấy lock và test báo lỗi rõ ràng thay vì treo. */
	op_start(&wo, w, 1, "WAKEUP", 6);
	CHECK(op_wait(&wo, WAKE_MS),
	      "write() 6 byte vào buffer RỖNG bị chặn > %d ms: writer không lấy được lock "
	      "=> reader đang ngủ mà vẫn giữ lock", WAKE_MS);
	op_join(&wo);
	CHECK(wo.ret == 6, "ghi thất bại (ret=%zd)", wo.ret);
	CHECK(op_wait(&o, WAKE_MS), "read() KHÔNG được đánh thức sau %d ms khi đã có dữ liệu", WAKE_MS);
	op_join(&o);
	CHECK(o.ret == 6 && memcmp(b, "WAKEUP", 6) == 0, "read() trả %zd, sai dữ liệu", o.ret);
	INFO("read() ngủ >= %d ms, thức sau %ld ms khi có dữ liệu, nhận 'WAKEUP'",
	     BLOCK_MS, now_ms() - t0);
	close(w); close(r);
	return 0;
}

/* ------------------------------------------------------------------ */
/* T07 - read() khi rỗng và không còn writer: trả 0 (EOF)               */
/* ------------------------------------------------------------------ */
static int t07(int argc, char **argv)
{
	char b[100];
	struct op o;
	int r, w, w2;

	(void)argc; (void)argv;
	/* (a) chưa từng có writer: trả 0 ngay */
	r = xopen(DEV0, O_RDONLY);
	op_start(&o, r, 0, b, sizeof(b));
	CHECK(op_wait(&o, WAKE_MS), "read() ngủ dù không có writer");
	op_join(&o);
	CHECK(o.ret == 0, "(a) read() trả %zd, mong đợi 0", o.ret);

	/* (b) còn dữ liệu thì đọc hết dữ liệu trước, sau đó mới EOF */
	w = xopen(DEV0, O_WRONLY);
	CHECK(write(w, "XYZ", 3) == 3, "ghi thất bại");
	close(w);
	CHECK(read(r, b, sizeof(b)) == 3 && memcmp(b, "XYZ", 3) == 0, "(b) không đọc được dữ liệu còn lại");
	CHECK(read(r, b, sizeof(b)) == 0, "(b) không trả EOF sau khi đọc hết");

	/* (c),(d) reader đang ngủ được đánh thức khi writer CUỐI CÙNG đóng */
	w = xopen(DEV0, O_WRONLY);
	w2 = xopen(DEV0, O_WRONLY);
	op_start(&o, r, 0, b, sizeof(b));
	CHECK(!op_wait(&o, BLOCK_MS), "(c) read() không ngủ khi còn writer");
	close(w);
	CHECK(!op_wait(&o, BLOCK_MS), "(d) read() trả về khi vẫn còn 1 writer (ret=%zd)", o.ret);
	close(w2);
	CHECK(op_wait(&o, WAKE_MS), "(c) reader không được đánh thức khi writer cuối cùng đóng");
	op_join(&o);
	CHECK(o.ret == 0, "(c) read() trả %zd, mong đợi 0", o.ret);
	close(r);
	INFO("không writer -> 0 ngay; còn dữ liệu -> đọc hết rồi 0; writer cuối đóng -> reader thức, trả 0");
	return 0;
}

/* ------------------------------------------------------------------ */
/* T08 - write() còn chỗ: lưu nhiều nhất có thể, trả số byte đã lưu      */
/* ------------------------------------------------------------------ */
static int t08(int argc, char **argv)
{
	unsigned char *big = malloc(cap + 100);
	unsigned char *b = malloc(cap + 100);
	struct op o;
	ssize_t r;
	size_t total = 0;
	int w = xopen(DEV0, O_WRONLY);
	int rd;

	(void)argc; (void)argv;
	for (size_t i = 0; i < cap + 100; i++)
		big[i] = pat(i + 500);
	CHECK(write(w, "0123456789", 10) == 10, "write(10) không trả 10");
	r = write(w, big, cap + 100);           /* fd chặn nhưng còn chỗ: không ngủ */
	CHECK(r == (ssize_t)(cap - 10), "write(cap+100) trả %zd, mong đợi %zu", r, cap - 10);
	rd = xopen(DEV0, O_RDONLY | O_NONBLOCK);
	while ((r = read(rd, b + total, cap + 100 - total)) > 0)
		total += (size_t)r;
	CHECK(total == cap, "đọc lại %zu byte, mong đợi %zu", total, cap);
	CHECK(memcmp(b, "0123456789", 10) == 0 && memcmp(b + 10, big, cap - 10) == 0,
	      "nội dung đọc lại sai");

	/* Ghi 100 byte khi chỉ còn 30 byte trống: trả 30, không ngủ */
	close(w);
	w = xopen(DEV0, O_WRONLY | O_NONBLOCK);
	CHECK(write_pattern(w, 0, cap - 30) == cap - 30, "không ghi được cap-30 byte");
	close(w);
	w = xopen(DEV0, O_WRONLY);
	op_start(&o, w, 1, big, 100);
	CHECK(op_wait(&o, WAKE_MS), "write(100) ngủ dù còn 30 byte trống");
	op_join(&o);
	CHECK(o.ret == 30, "write(100) khi còn 30 byte trống trả %zd, mong đợi 30", o.ret);
	close(w); close(rd);
	free(big); free(b);
	INFO("write(cap+100) trên buffer còn cap-10 byte trả cap-10; write(100) khi còn 30 byte trả 30");
	return 0;
}

/* ------------------------------------------------------------------ */
/* T09 - write() khi đầy: ngủ tới khi reader giải phóng chỗ              */
/* ------------------------------------------------------------------ */
static int t09(int argc, char **argv)
{
	unsigned char big[100], b[64], *all;
	struct op o;
	size_t total = 0;
	ssize_t r;
	int w = xopen(DEV0, O_WRONLY);
	int rd = xopen(DEV0, O_RDONLY | O_NONBLOCK);

	(void)argc; (void)argv;
	memset(big, 'L', sizeof(big));
	/* (a) ghi lớn (>64 byte) khi đầy: ngủ; reader đọc 1 byte -> ghi được 1 byte */
	CHECK(fill_full(DEV0) == cap, "không đổ đầy được buffer");
	op_start(&o, w, 1, big, sizeof(big));
	CHECK(!op_wait(&o, BLOCK_MS), "(a) write() không ngủ khi buffer đầy (ret=%zd)", o.ret);
	CHECK(read(rd, b, 1) == 1, "đọc 1 byte thất bại");
	CHECK(op_wait(&o, WAKE_MS), "(a) writer không được đánh thức khi có chỗ trống");
	op_join(&o);
	CHECK(o.ret == 1, "(a) write(100) sau khi giải phóng 1 byte trả %zd, mong đợi 1", o.ret);

	/* (b) ghi nhỏ (10 byte) khi đầy: ngủ; reader đọc 10 byte -> ghi đủ 10 byte */
	op_start(&o, w, 1, "abcdefghij", 10);
	CHECK(!op_wait(&o, BLOCK_MS), "(b) write() không ngủ khi buffer đầy");
	CHECK(read(rd, b, 10) == 10, "đọc 10 byte thất bại");
	CHECK(op_wait(&o, WAKE_MS), "(b) writer không được đánh thức khi có đủ chỗ");
	op_join(&o);
	CHECK(o.ret == 10, "(b) write(10) trả %zd", o.ret);
	all = malloc(cap + 64);
	while ((r = read(rd, all + total, cap + 64 - total)) > 0)
		total += (size_t)r;
	CHECK(total == cap, "sau (b) buffer có %zu byte, mong đợi %zu", total, cap);
	CHECK(memcmp(all + cap - 10, "abcdefghij", 10) == 0, "(b) 10 byte cuối sai");
	free(all);
	close(w); close(rd);
	INFO("writer ngủ khi đầy và thức đúng lúc reader giải phóng chỗ (1 byte / 10 byte)");
	return 0;
}

/* ------------------------------------------------------------------ */
/* T10 - write() <= 64 byte: nguyên khối, không xen kẽ                   */
/* ------------------------------------------------------------------ */
#define T10_WRITERS 8
#define T10_BLOCKS  3000

struct t10_arg { int fd; char ch; int ok; };

static void *t10_writer(void *p)
{
	struct t10_arg *a = p;
	char blk[ATOMIC_MAX];

	memset(blk, a->ch, sizeof(blk));
	a->ok = 1;
	for (int i = 0; i < T10_BLOCKS; i++)
		if (write(a->fd, blk, sizeof(blk)) != (ssize_t)sizeof(blk)) {
			a->ok = 0;
			break;
		}
	close(a->fd);
	return NULL;
}

static int t10(int argc, char **argv)
{
	char tw[20] = "abcdefghijklmnopqrst", b[4 * ATOMIC_MAX];
	unsigned char *all = malloc(cap + 64);
	struct t10_arg args[T10_WRITERS];
	pthread_t th[T10_WRITERS];
	long cnt[T10_WRITERS] = { 0 };
	struct op o;
	size_t total = 0;
	ssize_t r;
	int w, rd, wn;

	(void)argc; (void)argv;
	/* (a) đơn luồng: thiếu chỗ thì KHÔNG ghi một phần */
	wn = xopen(DEV0, O_WRONLY | O_NONBLOCK);
	w = xopen(DEV0, O_WRONLY);
	rd = xopen(DEV0, O_RDONLY | O_NONBLOCK);
	CHECK(write_pattern(wn, 0, cap - 10) == cap - 10, "không ghi được cap-10 byte");
	errno = 0;
	r = write(wn, tw, 20);
	CHECK(r == -1 && errno == EAGAIN,
	      "(a) write(20) khi còn 10 byte trống phải EAGAIN, nhận %zd (ghi một phần?)", r);
	op_start(&o, w, 1, tw, 20);
	CHECK(!op_wait(&o, BLOCK_MS), "(a) write(20) chặn không ngủ khi thiếu chỗ (ret=%zd)", o.ret);
	CHECK(read(rd, b, 5) == 5, "đọc 5 byte thất bại");
	CHECK(!op_wait(&o, BLOCK_MS), "(a) write(20) ghi khi mới có 15 byte trống (ret=%zd)", o.ret);
	CHECK(read(rd, b, 5) == 5, "đọc 5 byte thất bại");
	CHECK(op_wait(&o, WAKE_MS), "(a) write(20) không thức khi đã đủ 20 byte trống");
	op_join(&o);
	CHECK(o.ret == 20, "(a) write(20) trả %zd, mong đợi 20", o.ret);
	while ((r = read(rd, all + total, cap + 64 - total)) > 0)
		total += (size_t)r;
	CHECK(total == cap && memcmp(all + cap - 20, tw, 20) == 0,
	      "(a) 20 byte cuối không liền khối (total=%zu)", total);

	/* (a2) biên 64/65 byte */
	CHECK(write_pattern(wn, 0, cap - 63) == cap - 63, "không ghi được cap-63 byte");
	memset(b, 'Q', sizeof(b));
	errno = 0;
	CHECK(write(wn, b, 64) == -1 && errno == EAGAIN, "(a2) write(64) khi còn 63 byte phải EAGAIN");
	r = write(wn, b, 65);
	CHECK(r == 63, "(a2) write(65) (>64, không nguyên khối) phải ghi 63 byte, nhận %zd", r);
	close(w); close(wn); close(rd);
	drain(DEV0);

	/* (b) đa luồng: 8 writer x 3000 khối 64 byte, mỗi writer một ký tự */
	rd = xopen(DEV0, O_RDONLY);
	for (int i = 0; i < T10_WRITERS; i++) {
		args[i].fd = xopen(DEV0, O_WRONLY);
		args[i].ch = (char)('A' + i);
	}
	for (int i = 0; i < T10_WRITERS; i++)
		pthread_create(&th[i], NULL, t10_writer, &args[i]);
	while ((r = read(rd, b, sizeof(b))) > 0) {
		CHECK(r % ATOMIC_MAX == 0, "(b) read() trả %zd byte, không phải bội của 64", r);
		for (ssize_t k = 0; k < r; k += ATOMIC_MAX) {
			char c = b[k];

			CHECK(c >= 'A' && c < 'A' + T10_WRITERS, "(b) byte lạ 0x%02x", (unsigned char)c);
			for (int j = 1; j < ATOMIC_MAX; j++)
				CHECK(b[k + j] == c, "(b) khối 64 byte bị trộn: '%c' lẫn '%c'", c, b[k + j]);
			cnt[c - 'A']++;
		}
	}
	for (int i = 0; i < T10_WRITERS; i++) {
		pthread_join(th[i], NULL);
		CHECK(args[i].ok, "(b) writer %d bị ghi một phần/lỗi", i);
		CHECK(cnt[i] == T10_BLOCKS, "(b) writer %c: đọc được %ld khối, mong đợi %d",
		      'A' + i, cnt[i], T10_BLOCKS);
	}
	close(rd);
	free(all);
	INFO("thiếu chỗ -> EAGAIN/ngủ, không ghi một phần; 8x%d khối 64 byte không bị trộn", T10_BLOCKS);
	return 0;
}

/* ------------------------------------------------------------------ */
/* T11 - O_NONBLOCK: trả EAGAIN thay vì ngủ                             */
/* ------------------------------------------------------------------ */
static int t11(int argc, char **argv)
{
	char b[64];
	size_t n;
	long t0;
	int fd = xopen(DEV0, O_RDWR | O_NONBLOCK);  /* O_RDWR => bản thân là writer */

	(void)argc; (void)argv;
	t0 = now_ms();
	errno = 0;
	CHECK(read(fd, b, sizeof(b)) == -1 && errno == EAGAIN,
	      "read() rỗng + còn writer phải EAGAIN (errno=%d)", errno);
	n = write_pattern(fd, 0, cap + 100);
	CHECK(n == cap, "đổ đầy được %zu byte, mong đợi %zu", n, cap);
	errno = 0;
	CHECK(write(fd, "x", 1) == -1 && errno == EAGAIN, "write(1) khi đầy phải EAGAIN");
	errno = 0;
	CHECK(write(fd, b, sizeof(b)) == -1 && errno == EAGAIN, "write(64) khi đầy phải EAGAIN");
	CHECK(read(fd, b, 10) == 10, "đọc 10 byte thất bại");
	errno = 0;
	CHECK(write(fd, b, 20) == -1 && errno == EAGAIN, "write(20) khi còn 10 byte phải EAGAIN");
	CHECK(write(fd, b, 10) == 10, "write(10) khi còn 10 byte phải thành công");
	CHECK(now_ms() - t0 < 1000, "các lời gọi O_NONBLOCK mất quá lâu (có ngủ?)");
	close(fd);
	INFO("read rỗng, write đầy, write nhỏ thiếu chỗ: đều -1/EAGAIN ngay lập tức");
	return 0;
}

/* ------------------------------------------------------------------ */
/* T12 - Signal khi đang ngủ: -ERESTARTSYS                              */
/* ------------------------------------------------------------------ */
static int t12(int argc, char **argv)
{
	char b[64];
	struct op o;
	size_t n;
	int w = xopen(DEV0, O_WRONLY);
	int r = xopen(DEV0, O_RDONLY);
	int rn;

	(void)argc; (void)argv;
	/* (a) read đang ngủ + SIGUSR1 (không SA_RESTART) -> -1/EINTR */
	op_start(&o, r, 0, b, sizeof(b));
	CHECK(!op_wait(&o, BLOCK_MS), "(a) read() không ngủ");
	pthread_kill(o.th, SIGUSR1);
	CHECK(op_wait(&o, WAKE_MS), "(a) read() không bị signal đánh thức");
	op_join(&o);
	CHECK(o.ret == -1 && o.err == EINTR, "(a) read() trả %zd errno=%d, mong đợi -1/EINTR", o.ret, o.err);

	/* (b) read đang ngủ + SIGUSR2 (SA_RESTART) -> kernel tự gọi lại read(),
	 *     chỉ xảy ra khi driver trả đúng -ERESTARTSYS (không phải -EINTR). */
	atomic_store(&usr2_count, 0);
	op_start(&o, r, 0, b, sizeof(b));
	CHECK(!op_wait(&o, BLOCK_MS), "(b) read() không ngủ");
	pthread_kill(o.th, SIGUSR2);
	CHECK(!op_wait(&o, BLOCK_MS), "(b) read() trả về (ret=%zd errno=%d) thay vì được khởi động lại",
	      o.ret, o.err);
	CHECK(atomic_load(&usr2_count) == 1, "(b) handler SIGUSR2 không chạy");
	CHECK(write(w, "R", 1) == 1, "ghi thất bại");
	CHECK(op_wait(&o, WAKE_MS), "(b) read() đã khởi động lại nhưng không thức khi có dữ liệu");
	op_join(&o);
	CHECK(o.ret == 1 && b[0] == 'R', "(b) read() trả %zd", o.ret);

	/* (c) write đang ngủ (đầy) + SIGUSR1 -> -1/EINTR, buffer không đổi */
	CHECK(fill_full(DEV0) == cap, "không đổ đầy được");
	op_start(&o, w, 1, "0123456789", 10);
	CHECK(!op_wait(&o, BLOCK_MS), "(c) write() không ngủ khi đầy");
	pthread_kill(o.th, SIGUSR1);
	CHECK(op_wait(&o, WAKE_MS), "(c) write() không bị signal đánh thức");
	op_join(&o);
	CHECK(o.ret == -1 && o.err == EINTR, "(c) write() trả %zd errno=%d", o.ret, o.err);

	/* (d) write đang ngủ + SIGUSR2 (SA_RESTART) -> tự khởi động lại */
	atomic_store(&usr2_count, 0);
	op_start(&o, w, 1, "0123456789", 10);
	CHECK(!op_wait(&o, BLOCK_MS), "(d) write() không ngủ");
	pthread_kill(o.th, SIGUSR2);
	CHECK(!op_wait(&o, BLOCK_MS), "(d) write() trả về thay vì được khởi động lại");
	CHECK(atomic_load(&usr2_count) == 1, "(d) handler SIGUSR2 không chạy");
	rn = xopen(DEV0, O_RDONLY | O_NONBLOCK);
	CHECK(read(rn, b, 10) == 10, "đọc thất bại");
	CHECK(op_wait(&o, WAKE_MS), "(d) write() không thức khi có chỗ");
	op_join(&o);
	CHECK(o.ret == 10, "(d) write() trả %zd", o.ret);
	close(w); close(rn); close(r);
	n = drain(DEV0);
	CHECK(n == cap, "(c)(d) buffer còn %zu byte, mong đợi %zu (EINTR không được ghi gì)", n, cap);
	INFO("không SA_RESTART -> EINTR; có SA_RESTART -> syscall được khởi động lại (chứng tỏ -ERESTARTSYS)");
	return 0;
}

/* ------------------------------------------------------------------ */
/* T13 - Con trỏ user không hợp lệ: -EFAULT, buffer không đổi            */
/* ------------------------------------------------------------------ */
static int t13(int argc, char **argv)
{
	long pg = sysconf(_SC_PAGESIZE);
	char *area, *noaccess, *straddle;
	char *volatile nullp = NULL;
	char b[64];
	ssize_t r;
	int w = xopen(DEV0, O_WRONLY | O_NONBLOCK);
	int rd = xopen(DEV0, O_RDONLY | O_NONBLOCK);

	(void)argc; (void)argv;
	area = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(area != MAP_FAILED, "mmap thất bại");
	memset(area, 'S', pg);
	CHECK(mprotect(area + pg, pg, PROT_NONE) == 0, "mprotect thất bại");
	noaccess = area + pg;
	straddle = area + pg - 3;    /* 3 byte hợp lệ rồi tới trang PROT_NONE */

	/* Đặt dữ liệu "HELLO" vắt qua cuối ring (3 byte cuối + 2 byte đầu) */
	CHECK(write_pattern(w, 0, cap - 3) == cap - 3, "ghi cap-3 byte thất bại");
	{
		size_t m = cap > 3 ? cap - 3 : 0;
		char *tmp = malloc(cap + 64);

		CHECK(tmp && read(rd, tmp, m) == (ssize_t)m, "đọc cap-3 byte thất bại");
		free(tmp);
	}
	CHECK(write(w, "HELLO", 5) == 5, "ghi HELLO thất bại");

	errno = 0;
	CHECK(read(rd, nullp, 5) == -1 && errno == EFAULT, "read(NULL) không trả EFAULT");
	errno = 0;
	CHECK(read(rd, noaccess, 5) == -1 && errno == EFAULT, "read(PROT_NONE) không trả EFAULT");
	errno = 0;
	CHECK(read(rd, straddle, 5) == -1 && errno == EFAULT,
	      "read() vào vùng vắt qua trang PROT_NONE không trả EFAULT");
	errno = 0;
	CHECK(write(w, nullp, 10) == -1 && errno == EFAULT, "write(NULL) không trả EFAULT");
	errno = 0;
	CHECK(write(w, noaccess, 10) == -1 && errno == EFAULT, "write(PROT_NONE) không trả EFAULT");
	errno = 0;
	CHECK(write(w, straddle, 10) == -1 && errno == EFAULT,
	      "write() từ vùng vắt qua trang PROT_NONE không trả EFAULT");

	r = read(rd, b, sizeof(b));
	CHECK(r == 5 && memcmp(b, "HELLO", 5) == 0,
	      "buffer bị thay đổi sau EFAULT: đọc được %zd byte", r);
	errno = 0;
	CHECK(read(rd, b, sizeof(b)) == -1 && errno == EAGAIN, "còn dữ liệu thừa sau EFAULT");
	munmap(area, 2 * pg);
	close(w); close(rd);
	INFO("6 lời gọi với con trỏ hỏng (NULL, PROT_NONE, vắt trang) đều EFAULT; buffer vẫn đúng 'HELLO'");
	return 0;
}

/* ------------------------------------------------------------------ */
/* T14 - poll(): POLLIN khi có dữ liệu, POLLOUT khi còn chỗ trống         */
/* ------------------------------------------------------------------ */
static short poll_now(int fd, short events)
{
	struct pollfd p = { .fd = fd, .events = events };

	return poll(&p, 1, 0) < 0 ? -1 : p.revents;
}

struct pollop { int fd; short events; int timeout; short revents; int ret; atomic_int done; };

static void *pollop_main(void *arg)
{
	struct pollop *p = arg;
	struct pollfd pf = { .fd = p->fd, .events = p->events };

	p->ret = poll(&pf, 1, p->timeout);
	p->revents = pf.revents;
	atomic_store(&p->done, 1);
	return NULL;
}

static int pollop_wait(struct pollop *p, int ms)
{
	long end = now_ms() + ms;

	while (!atomic_load(&p->done) && now_ms() < end)
		sleep_ms(2);
	return atomic_load(&p->done);
}

static int t14(int argc, char **argv)
{
	struct pollop po;
	pthread_t th;
	char b[64];
	short ev;
	int fd = xopen(DEV0, O_RDWR | O_NONBLOCK);
	int r, w;

	(void)argc; (void)argv;
	ev = poll_now(fd, POLLIN | POLLOUT);
	CHECK((ev & POLLOUT) && !(ev & POLLIN), "rỗng: revents=0x%x, mong đợi chỉ POLLOUT", ev);
	CHECK(write(fd, "a", 1) == 1, "ghi thất bại");
	ev = poll_now(fd, POLLIN | POLLOUT);
	CHECK((ev & POLLIN) && (ev & POLLOUT), "có dữ liệu: revents=0x%x, mong đợi POLLIN|POLLOUT", ev);
	CHECK(write_pattern(fd, 0, cap) == cap - 1, "không đổ đầy được");
	ev = poll_now(fd, POLLIN | POLLOUT);
	CHECK((ev & POLLIN) && !(ev & POLLOUT), "đầy: revents=0x%x, mong đợi chỉ POLLIN", ev);
	CHECK(read(fd, b, 1) == 1, "đọc thất bại");
	ev = poll_now(fd, POLLOUT);
	CHECK(ev & POLLOUT, "còn 1 byte trống nhưng không có POLLOUT (0x%x)", ev);
	close(fd);
	drain(DEV0);

	/* poll() chặn được đánh thức khi có dữ liệu */
	w = xopen(DEV0, O_WRONLY);
	r = xopen(DEV0, O_RDONLY);
	memset(&po, 0, sizeof(po));
	po.fd = r; po.events = POLLIN; po.timeout = 10000;
	pthread_create(&th, NULL, pollop_main, &po);
	CHECK(!pollop_wait(&po, BLOCK_MS), "poll(POLLIN) trả về khi chưa có dữ liệu (revents=0x%x)", po.revents);
	CHECK(write(w, "p", 1) == 1, "ghi thất bại");
	CHECK(pollop_wait(&po, WAKE_MS), "poll(POLLIN) không được đánh thức khi có dữ liệu");
	pthread_join(th, NULL);
	CHECK(po.ret == 1 && (po.revents & POLLIN), "poll(POLLIN) ret=%d revents=0x%x", po.ret, po.revents);
	close(r);
	close(w);
	drain(DEV0);

	/* poll() chặn được đánh thức khi có chỗ trống */
	CHECK(fill_full(DEV0) == cap, "không đổ đầy được");
	w = xopen(DEV0, O_WRONLY);
	r = xopen(DEV0, O_RDONLY | O_NONBLOCK);
	memset(&po, 0, sizeof(po));
	po.fd = w; po.events = POLLOUT; po.timeout = 10000;
	pthread_create(&th, NULL, pollop_main, &po);
	CHECK(!pollop_wait(&po, BLOCK_MS), "poll(POLLOUT) trả về khi đầy (revents=0x%x)", po.revents);
	CHECK(read(r, b, 1) == 1, "đọc thất bại");
	CHECK(pollop_wait(&po, WAKE_MS), "poll(POLLOUT) không được đánh thức khi có chỗ");
	pthread_join(th, NULL);
	CHECK(po.ret == 1 && (po.revents & POLLOUT), "poll(POLLOUT) ret=%d revents=0x%x", po.ret, po.revents);
	close(w);

	/* Không còn writer: reader nhận POLLHUP (read() sẽ trả 0, không chặn) */
	drain(DEV0);
	ev = poll_now(r, POLLIN);
	CHECK(ev & POLLHUP, "không còn writer nhưng thiếu POLLHUP (0x%x)", ev);
	close(r);
	INFO("rỗng->POLLOUT; có dữ liệu->POLLIN|POLLOUT; đầy->POLLIN; poll chặn được đánh thức đúng");
	return 0;
}

/* ------------------------------------------------------------------ */
struct test {
	const char *id;
	const char *desc;
	int (*fn)(int argc, char **argv);
};

static const struct test tests[] = {
	{ "T01", "cấu trúc: /dev/sbpipe0,1 tạo tự động, major động, sysfs", t01 },
	{ "T02", "capacity: tham số module và dung lượng thực", t02 },
	{ "T03", "hai thiết bị không dùng chung trạng thái", t03 },
	{ "T04", "stream: lseek/pread/pwrite trả ESPIPE", t04 },
	{ "T05", "read() có dữ liệu: tối đa len, cũ nhất trước, xóa khỏi buffer", t05 },
	{ "T06", "read() rỗng + còn writer: ngủ tới khi có dữ liệu", t06 },
	{ "T07", "read() rỗng + không còn writer: trả 0", t07 },
	{ "T08", "write() còn chỗ: lưu nhiều nhất có thể", t08 },
	{ "T09", "write() đầy: ngủ tới khi reader giải phóng chỗ", t09 },
	{ "T10", "write() <= 64 byte: nguyên khối, không xen kẽ", t10 },
	{ "T11", "O_NONBLOCK: EAGAIN thay vì ngủ", t11 },
	{ "T12", "signal khi đang ngủ: -ERESTARTSYS", t12 },
	{ "T13", "con trỏ user không hợp lệ: EFAULT, buffer không đổi", t13 },
	{ "T14", "poll(): POLLIN/POLLOUT đúng trạng thái, đánh thức đúng", t14 },
};

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	setup_signals();

	if (argc < 2 || strcmp(argv[1], "list") == 0) {
		for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++)
			printf("%s  %s\n", tests[i].id, tests[i].desc);
		return argc < 2 ? 1 : 0;
	}
	for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
		int rc;

		if (strcmp(argv[1], tests[i].id) != 0)
			continue;
		cap = read_cap();
		drain(DEV0);
		drain(DEV1);
		rc = tests[i].fn(argc, argv);
		printf("%s %s - %s\n", rc ? "FAIL" : "PASS", tests[i].id, tests[i].desc);
		return rc ? 1 : 0;
	}
	printf("không có test case '%s'\n", argv[1]);
	return 1;
}
