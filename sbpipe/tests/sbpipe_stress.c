// SPDX-License-Identifier: GPL-2.0
/*
 * sbpipe_stress.c - Stress test nhiều luồng, dữ liệu tự kiểm chứng.
 *
 *   ./sbpipe_stress <device> [giây=60] [số writer=4] [số reader=4]
 *
 * Mỗi writer ghi các bản ghi 16 byte {magic, writer, check, seq} với seq tăng
 * dần; mỗi lời gọi write() gửi 1..4 bản ghi (16..64 byte, phải nguyên khối).
 * Mỗi reader đọc 1..16 bản ghi mỗi lần. Vì mọi write là bội của 16 byte và
 * nguyên khối, mọi read() phải trả về bội của 16 byte.
 *
 * Kiểm chứng:
 *   - corrupt   : magic/writer/check sai  => byte bị trộn lẫn hoặc hỏng
 *   - duplicate : một (writer, seq) được đọc hơn một lần (bitmap nguyên tử)
 *   - lost      : một (writer, seq) đã ghi thành công nhưng không ai đọc
 *   - order     : trong một reader, seq của cùng một writer phải tăng dần (FIFO)
 *   - misaligned: read() trả số byte không chia hết cho 16
 * Kết thúc: writer dừng sau <giây> giây và đóng fd; reader đọc tới EOF.
 * Mã thoát 0 khi tất cả bộ đếm lỗi bằng 0.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define REC        16
#define MAGIC      0x53425049u              /* "SBPI" */
#define MAXW       16
#define MAXR       16
#define MAX_SEQ    (1ULL << 28)             /* giới hạn seq mỗi writer */

struct rec {
	uint32_t magic;
	uint16_t writer;
	uint16_t check;
	uint64_t seq;
};
_Static_assert(sizeof(struct rec) == REC, "struct rec phải 16 byte");

static uint16_t rec_check(uint16_t w, uint64_t s)
{
	uint64_t x = s * 0x9E3779B97F4A7C15ULL ^ ((uint64_t)w << 48) ^ 0x5bd1e995ULL;

	return (uint16_t)(x ^ (x >> 16) ^ (x >> 32) ^ (x >> 48));
}

static int nw, nr;
static atomic_int stop;
static uint64_t *seen[MAXW];                /* bitmap: đã đọc (w, seq) chưa */

struct wstate {
	int id, fd;
	uint64_t sent;                      /* số bản ghi đã ghi thành công */
	unsigned long errors;
	pthread_t th;
};

struct rstate {
	int id, fd;
	atomic_ulong bytes;
	unsigned long records, corrupt, dup, order, misaligned, errors, unexpected;
	pthread_t th;
};

static struct wstate ws[MAXW];
static struct rstate rs[MAXR];

static void *writer_main(void *arg)
{
	struct wstate *w = arg;
	unsigned int seed = 0x1234u + (unsigned int)w->id * 7919u;
	struct rec buf[4];
	uint64_t seq = 0;

	while (!atomic_load_explicit(&stop, memory_order_relaxed) && seq + 4 <= MAX_SEQ) {
		int k = 1 + (int)(rand_r(&seed) % 4);
		ssize_t n;

		for (int i = 0; i < k; i++) {
			buf[i].magic = MAGIC;
			buf[i].writer = (uint16_t)w->id;
			buf[i].seq = seq + (uint64_t)i;
			buf[i].check = rec_check((uint16_t)w->id, seq + (uint64_t)i);
		}
		n = write(w->fd, buf, (size_t)k * REC);
		if (n == k * REC) {
			seq += (uint64_t)k;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		fprintf(stderr, "writer %d: write(%d) trả %zd (%s) -> vi phạm ghi nguyên khối\n",
			w->id, k * REC, n, n < 0 ? strerror(errno) : "ghi một phần");
		w->errors++;
		break;
	}
	w->sent = seq;
	close(w->fd);                       /* writer cuối đóng -> reader nhận EOF */
	return NULL;
}

static void *reader_main(void *arg)
{
	struct rstate *r = arg;
	unsigned int seed = 0xabcdu + (unsigned int)r->id * 104729u;
	int64_t last[MAXW];
	struct rec buf[16];

	for (int i = 0; i < MAXW; i++)
		last[i] = -1;
	for (;;) {
		size_t len = (size_t)REC * (1 + rand_r(&seed) % 16);
		ssize_t n = read(r->fd, buf, len);

		if (n == 0)
			break;                      /* EOF: không còn writer, đã hết dữ liệu */
		if (n < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "reader %d: read() lỗi: %s\n", r->id, strerror(errno));
			r->errors++;
			break;
		}
		atomic_fetch_add_explicit(&r->bytes, (unsigned long)n, memory_order_relaxed);
		if (n % REC) {
			r->misaligned++;
			continue;
		}
		for (int i = 0; i < n / REC; i++) {
			struct rec *x = &buf[i];
			uint64_t bit;

			if (x->magic != MAGIC || x->writer >= nw || x->seq >= MAX_SEQ ||
			    x->check != rec_check(x->writer, x->seq)) {
				r->corrupt++;
				continue;
			}
			bit = 1ULL << (x->seq & 63);
			if (__atomic_fetch_or(&seen[x->writer][x->seq >> 6], bit, __ATOMIC_RELAXED) & bit)
				r->dup++;
			if ((int64_t)x->seq <= last[x->writer])
				r->order++;
			last[x->writer] = (int64_t)x->seq;
			r->records++;
		}
	}
	close(r->fd);
	return NULL;
}

static int join_timeout(pthread_t th, int sec)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += sec;
	return pthread_timedjoin_np(th, NULL, &ts);
}

int main(int argc, char **argv)
{
	const char *dev = argc > 1 ? argv[1] : "/dev/sbpipe0";
	int secs = argc > 2 ? atoi(argv[2]) : 60;
	unsigned long lost = 0, unexpected = 0, corrupt = 0, dup = 0, order = 0;
	unsigned long misaligned = 0, errors = 0, total_rec = 0, sent_total = 0;
	unsigned long long bytes = 0;
	struct timespec t0, t1;
	double el;
	int fail;

	nw = argc > 3 ? atoi(argv[3]) : 4;
	nr = argc > 4 ? atoi(argv[4]) : 4;
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (nw < 1 || nw > MAXW || nr < 1 || nr > MAXR || secs < 1) {
		fprintf(stderr, "tham số không hợp lệ\n");
		return 2;
	}
	for (int w = 0; w < nw; w++) {
		seen[w] = calloc(MAX_SEQ / 64, sizeof(uint64_t));   /* trang ảo, cấp phát lười */
		if (!seen[w]) {
			perror("calloc");
			return 2;
		}
	}

	/* Mở tất cả fd TRƯỚC khi chạy thread: reader không thấy EOF giả lúc khởi động. */
	for (int i = 0; i < nw; i++) {
		ws[i].id = i;
		ws[i].fd = open(dev, O_WRONLY);
		if (ws[i].fd < 0) { perror(dev); return 2; }
	}
	for (int i = 0; i < nr; i++) {
		rs[i].id = i;
		rs[i].fd = open(dev, O_RDONLY);
		if (rs[i].fd < 0) { perror(dev); return 2; }
	}

	printf("[stress] %s: %d writer, %d reader, %d giây, bản ghi %d byte, mỗi write 16..64 byte\n",
	       dev, nw, nr, secs, REC);
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (int i = 0; i < nr; i++)
		pthread_create(&rs[i].th, NULL, reader_main, &rs[i]);
	for (int i = 0; i < nw; i++)
		pthread_create(&ws[i].th, NULL, writer_main, &ws[i]);

	for (int s = 1; s <= secs; s++) {
		sleep(1);
		if (s % 10 == 0 || s == secs) {
			unsigned long long b = 0;

			for (int i = 0; i < nr; i++)
				b += atomic_load(&rs[i].bytes);
			printf("[stress] %s t=%3ds: đã đọc %.2f MiB\n", dev, s, b / 1048576.0);
		}
	}
	atomic_store(&stop, 1);

	for (int i = 0; i < nw; i++)
		if (join_timeout(ws[i].th, 60)) {
			printf("[stress] FAIL: writer %d treo sau khi dừng (deadlock/không được đánh thức)\n", i);
			_exit(1);
		}
	for (int i = 0; i < nr; i++)
		if (join_timeout(rs[i].th, 60)) {
			printf("[stress] FAIL: reader %d không nhận EOF / treo\n", i);
			_exit(1);
		}
	clock_gettime(CLOCK_MONOTONIC, &t1);
	el = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;

	/* Đối chiếu bitmap: mọi seq < sent phải đã được đọc đúng một lần. */
	for (int w = 0; w < nw; w++) {
		uint64_t s, end = ws[w].sent + 64 * 1024;

		for (s = 0; s < ws[w].sent; s++)
			if (!(seen[w][s >> 6] & (1ULL << (s & 63))))
				lost++;
		/* seq chưa từng được ghi thành công mà lại đọc được => dữ liệu "ma" */
		for (; s < end && s < MAX_SEQ; s++)
			if (seen[w][s >> 6] & (1ULL << (s & 63)))
				unexpected++;
		sent_total += ws[w].sent;
		errors += ws[w].errors;
		printf("[stress]   writer %d: %lu bản ghi\n", w, (unsigned long)ws[w].sent);
	}
	for (int i = 0; i < nr; i++) {
		corrupt += rs[i].corrupt;
		dup += rs[i].dup;
		order += rs[i].order;
		misaligned += rs[i].misaligned;
		errors += rs[i].errors;
		total_rec += rs[i].records;
		bytes += atomic_load(&rs[i].bytes);
		printf("[stress]   reader %d: %lu bản ghi\n", i, rs[i].records);
	}
	printf("[stress] %s: ghi %lu bản ghi, đọc %lu bản ghi (%.2f MiB) trong %.1f s (%.2f MiB/s)\n",
	       dev, sent_total, total_rec, bytes / 1048576.0, el, bytes / 1048576.0 / el);
	printf("[stress] %s: lost=%lu duplicate=%lu corrupt=%lu misaligned=%lu order=%lu unexpected=%lu errors=%lu\n",
	       dev, lost, dup, corrupt, misaligned, order, unexpected, errors);
	fail = lost || dup || corrupt || misaligned || order || unexpected || errors ||
	       sent_total == 0 || total_rec != sent_total;
	printf("[stress] %s: %s\n", dev, fail ? "FAIL" : "PASS");
	return fail ? 1 : 0;
}
