// SPDX-License-Identifier: GPL-2.0
/*
 * sbpipe.c - Character device hoạt động như một pipe, phát triển từ
 *            driver simplebuf (Lab 5 - Modern Character Driver).
 *
 *  - Hai thiết bị /dev/sbpipe0 và /dev/sbpipe1, tạo tự động
 *    (major động, cdev, class, device).
 *  - Mỗi thiết bị có: ring buffer riêng `capacity` byte (tham số module,
 *    mặc định 4096), mutex riêng và wait queue riêng (readq, writeq).
 *  - read()/write() chặn hoặc không chặn (O_NONBLOCK), poll(),
 *    stream_open() nên lseek()/pread()/pwrite() trả về -ESPIPE.
 *  - write() <= SBPIPE_ATOMIC_MAX (64) byte luôn được lưu nguyên khối.
 *
 * Biến thể lỗi cố ý (chỉ dùng để chứng minh bộ test phát hiện được lỗi):
 *   make BUG=nolock       -> -DSBPIPE_BUG_NOLOCK       : bỏ hoàn toàn mutex
 *   make BUG=sleeplocked  -> -DSBPIPE_BUG_SLEEP_LOCKED : read() ngủ khi vẫn giữ mutex
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/minmax.h>
#include <linux/version.h>

#define DRIVER_NAME        "sbpipe"
#define SBPIPE_NR_DEVS     2
#define SBPIPE_ATOMIC_MAX  64U          /* write() <= 64 byte: nguyên khối   */
#define SBPIPE_MAX_CAP     (1U << 20)   /* giới hạn trên của capacity: 1 MiB */

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity,
		 "Ring buffer size of each device in bytes (64..1048576, default 4096)");

/*
 * Trạng thái của MỘT thiết bị. Ring buffer được mô tả bằng (head, count):
 *   - byte cũ nhất nằm ở buf[head];
 *   - dữ liệu hợp lệ là count byte liên tiếp (theo vòng) bắt đầu từ head;
 *   - vị trí ghi tiếp theo: tail = (head + count) % capacity.
 * Bất biến (luôn đúng khi KHÔNG ai giữ lock):
 *   0 <= head < capacity,   0 <= count <= capacity.
 */
struct sbpipe_dev {
	struct cdev cdev;           /* đăng ký Character I/O (như Lab 5)     */
	dev_t devt;                 /* major:minor của thiết bị              */
	struct device *device;      /* đối tượng trong Linux Device Model    */

	struct mutex lock;          /* bảo vệ head, count, nwriters, buf[]   */
	char *buf;                  /* vùng nhớ ring buffer                  */
	size_t capacity;            /* không đổi sau khi khởi tạo            */
	size_t head;                /* chỉ số byte cũ nhất                   */
	size_t count;               /* số byte dữ liệu hợp lệ                */
	unsigned int nwriters;      /* số file đang mở có FMODE_WRITE        */

	wait_queue_head_t readq;    /* tiến trình đọc chờ dữ liệu / EOF      */
	wait_queue_head_t writeq;   /* tiến trình ghi chờ chỗ trống          */
};

static dev_t sbpipe_first;                       /* số hiệu đầu tiên của dải */
static struct class *sbpipe_class;
static struct sbpipe_dev sbpipe_devs[SBPIPE_NR_DEVS];

/* ------------------------------------------------------------------ */
/* Lớp bọc lock: cho phép biên dịch biến thể "bỏ lock" để kiểm thử.    */
/* ------------------------------------------------------------------ */
static inline int sb_lock_interruptible(struct sbpipe_dev *dev)
{
#ifdef SBPIPE_BUG_NOLOCK
	return 0;                               /* LỖI CỐ Ý: không khóa */
#else
	return mutex_lock_interruptible(&dev->lock);
#endif
}

static inline void sb_lock(struct sbpipe_dev *dev)
{
#ifndef SBPIPE_BUG_NOLOCK
	mutex_lock(&dev->lock);
#endif
}

static inline void sb_unlock(struct sbpipe_dev *dev)
{
#ifndef SBPIPE_BUG_NOLOCK
	mutex_unlock(&dev->lock);
#endif
}

/*
 * Điều kiện đánh thức, được wait_event_interruptible() đánh giá KHÔNG giữ
 * lock (giống pipe_readable() trong fs/pipe.c). Vì vậy chỉ đọc bằng
 * READ_ONCE() và chỉ coi là "gợi ý": sau khi thức dậy, luôn lấy lại lock và
 * kiểm tra lại điều kiện trong vòng while.
 */
static bool sbpipe_read_hint(struct sbpipe_dev *dev)
{
	return READ_ONCE(dev->count) > 0 || READ_ONCE(dev->nwriters) == 0;
}

static bool sbpipe_write_hint(struct sbpipe_dev *dev, size_t need)
{
	return dev->capacity - READ_ONCE(dev->count) >= need;
}

/* Kiểm tra bất biến trên bản chụp (head, count) đọc dưới lock. */
static bool sbpipe_state_ok(const struct sbpipe_dev *dev,
			    size_t head, size_t count)
{
	return head < dev->capacity && count <= dev->capacity;
}

/* ------------------------------------------------------------------ */
/* file_operations                                                     */
/* ------------------------------------------------------------------ */
static int sbpipe_open(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *dev = container_of(inode->i_cdev,
					      struct sbpipe_dev, cdev);

	filp->private_data = dev;

	if (filp->f_mode & FMODE_WRITE) {
		sb_lock(dev);
		WRITE_ONCE(dev->nwriters, dev->nwriters + 1);
		sb_unlock(dev);
	}

	/* Thiết bị là luồng tuần tự: bỏ FMODE_LSEEK/PREAD/PWRITE -> ESPIPE. */
	return stream_open(inode, filp);
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *dev = filp->private_data;
	bool last_writer = false;

	if (filp->f_mode & FMODE_WRITE) {
		sb_lock(dev);
		WRITE_ONCE(dev->nwriters, dev->nwriters - 1);
		last_writer = (dev->nwriters == 0);
		sb_unlock(dev);
	}

	/* Writer cuối cùng đóng: đánh thức reader đang ngủ để chúng trả về 0. */
	if (last_writer)
		wake_up_interruptible(&dev->readq);
	return 0;
}

static ssize_t sbpipe_read(struct file *filp, char __user *ubuf,
			   size_t len, loff_t *ppos)
{
	struct sbpipe_dev *dev = filp->private_data;
	size_t head, count, n, first;
	ssize_t ret;

	if (len == 0)
		return 0;

	if (sb_lock_interruptible(dev))
		return -ERESTARTSYS;

	while (dev->count == 0) {
		if (dev->nwriters == 0) {       /* rỗng và không còn writer: EOF */
			ret = 0;
			goto out_unlock;
		}
		if (filp->f_flags & O_NONBLOCK) {   /* lẽ ra phải ngủ */
			ret = -EAGAIN;
			goto out_unlock;
		}
#ifdef SBPIPE_BUG_SLEEP_LOCKED
		/*
		 * LỖI CỐ Ý: ngủ trong khi vẫn giữ dev->lock. Writer cần chính lock
		 * này để thêm dữ liệu nên không ai đánh thức được reader -> treo.
		 */
		if (wait_event_interruptible(dev->readq, sbpipe_read_hint(dev))) {
			sb_unlock(dev);
			return -ERESTARTSYS;
		}
#else
		sb_unlock(dev);                 /* (1) nhả lock TRƯỚC khi ngủ  */
		if (wait_event_interruptible(dev->readq, sbpipe_read_hint(dev)))
			return -ERESTARTSYS;    /* bị signal đánh thức         */
		if (sb_lock_interruptible(dev)) /* (2) lấy lại lock            */
			return -ERESTARTSYS;
#endif
		/* (3) quay lại while: kiểm tra lại điều kiện khi đang giữ lock */
	}

	head = dev->head;
	count = dev->count;
	if (WARN_ON_ONCE(!sbpipe_state_ok(dev, head, count))) {
		ret = -EIO;
		goto out_unlock;
	}

	n = min(len, count);                    /* tối đa số byte yêu cầu   */
	first = min(n, dev->capacity - head);   /* đoạn tới cuối vùng nhớ   */
	if (copy_to_user(ubuf, dev->buf + head, first) ||
	    copy_to_user(ubuf + first, dev->buf, n - first)) {
		ret = -EFAULT;                  /* head/count giữ nguyên     */
		goto out_unlock;
	}

	/* Chỉ cập nhật trạng thái khi đã chép thành công toàn bộ. */
	dev->head = (head + n) % dev->capacity;
	WRITE_ONCE(dev->count, count - n);
	ret = n;

out_unlock:
	sb_unlock(dev);
	if (ret > 0)
		wake_up_interruptible(&dev->writeq);    /* đã có chỗ trống */
	return ret;
}

static ssize_t sbpipe_write(struct file *filp, const char __user *ubuf,
			    size_t len, loff_t *ppos)
{
	struct sbpipe_dev *dev = filp->private_data;
	size_t head, count, tail, n, first, need;
	ssize_t ret;

	if (len == 0)
		return 0;

	/*
	 * <= 64 byte: chỉ ghi khi đủ chỗ cho TOÀN BỘ (nguyên khối, không xen kẽ).
	 * >  64 byte: chỉ cần 1 byte trống, ghi nhiều nhất có thể.
	 * capacity >= 64 nên điều kiện chờ luôn có thể thỏa mãn.
	 */
	need = (len <= SBPIPE_ATOMIC_MAX) ? len : 1;

	if (sb_lock_interruptible(dev))
		return -ERESTARTSYS;

	while (dev->capacity - dev->count < need) {
		if (filp->f_flags & O_NONBLOCK) {
			ret = -EAGAIN;
			goto out_unlock;
		}
		sb_unlock(dev);                 /* (1) nhả lock TRƯỚC khi ngủ  */
		if (wait_event_interruptible(dev->writeq,
					     sbpipe_write_hint(dev, need)))
			return -ERESTARTSYS;
		if (sb_lock_interruptible(dev)) /* (2) lấy lại lock            */
			return -ERESTARTSYS;
		/* (3) quay lại while: kiểm tra lại điều kiện khi đang giữ lock */
	}

	head = dev->head;
	count = dev->count;
	if (WARN_ON_ONCE(!sbpipe_state_ok(dev, head, count))) {
		ret = -EIO;
		goto out_unlock;
	}

	n = min(len, dev->capacity - count);    /* nhiều nhất có thể        */
	tail = (head + count) % dev->capacity;
	first = min(n, dev->capacity - tail);
	if (copy_from_user(dev->buf + tail, ubuf, first) ||
	    copy_from_user(dev->buf, ubuf + first, n - first)) {
		ret = -EFAULT;                  /* count giữ nguyên          */
		goto out_unlock;
	}

	WRITE_ONCE(dev->count, count + n);
	ret = n;

out_unlock:
	sb_unlock(dev);
	if (ret > 0)
		wake_up_interruptible(&dev->readq);     /* đã có dữ liệu */
	return ret;
}

static __poll_t sbpipe_poll(struct file *filp, poll_table *wait)
{
	struct sbpipe_dev *dev = filp->private_data;
	__poll_t mask = 0;

	if (filp->f_mode & FMODE_READ)
		poll_wait(filp, &dev->readq, wait);
	if (filp->f_mode & FMODE_WRITE)
		poll_wait(filp, &dev->writeq, wait);

	sb_lock(dev);
	if (filp->f_mode & FMODE_READ) {
		if (dev->count > 0)
			mask |= EPOLLIN | EPOLLRDNORM;  /* đọc được     */
		if (dev->nwriters == 0)
			mask |= EPOLLHUP;               /* không còn writer */
	}
	if ((filp->f_mode & FMODE_WRITE) && dev->count < dev->capacity)
		mask |= EPOLLOUT | EPOLLWRNORM;         /* ghi được     */
	sb_unlock(dev);

	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner   = THIS_MODULE,     /* file đang mở giữ tham chiếu module */
	.open    = sbpipe_open,
	.release = sbpipe_release,
	.read    = sbpipe_read,
	.write   = sbpipe_write,
	.poll    = sbpipe_poll,
	/* Không khai báo .llseek: stream_open() đã bỏ FMODE_LSEEK -> -ESPIPE. */
};

/* ------------------------------------------------------------------ */
/* Khởi tạo / giải phóng                                               */
/* ------------------------------------------------------------------ */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 2, 0)
static char *sbpipe_devnode(const struct device *dev, umode_t *mode)
#else
static char *sbpipe_devnode(struct device *dev, umode_t *mode)
#endif
{
	if (mode)
		*mode = 0666;   /* cho phép người dùng thường đọc/ghi khi thử nghiệm */
	return NULL;
}

static int sbpipe_setup_one(struct sbpipe_dev *dev, int index)
{
	int ret;

	dev->buf = kvzalloc(capacity, GFP_KERNEL);
	if (!dev->buf)
		return -ENOMEM;
	dev->capacity = capacity;
	dev->head = 0;
	dev->count = 0;
	dev->nwriters = 0;
	mutex_init(&dev->lock);
	init_waitqueue_head(&dev->readq);
	init_waitqueue_head(&dev->writeq);
	dev->devt = MKDEV(MAJOR(sbpipe_first), MINOR(sbpipe_first) + index);

	/* Trạng thái phải sẵn sàng TRƯỚC cdev_add() (bài học của Lab 5). */
	cdev_init(&dev->cdev, &sbpipe_fops);
	dev->cdev.owner = THIS_MODULE;
	ret = cdev_add(&dev->cdev, dev->devt, 1);
	if (ret)
		goto err_free;

	dev->device = device_create(sbpipe_class, NULL, dev->devt, dev,
				    DRIVER_NAME "%d", index);
	if (IS_ERR(dev->device)) {
		ret = PTR_ERR(dev->device);
		goto err_cdev;
	}
	return 0;

err_cdev:
	cdev_del(&dev->cdev);
err_free:
	mutex_destroy(&dev->lock);
	kvfree(dev->buf);
	dev->buf = NULL;
	return ret;
}

static void sbpipe_teardown_one(struct sbpipe_dev *dev)
{
	device_destroy(sbpipe_class, dev->devt);
	cdev_del(&dev->cdev);
	mutex_destroy(&dev->lock);
	kvfree(dev->buf);
	dev->buf = NULL;
}

static int __init sbpipe_init(void)
{
	int i, ret;

	if (capacity < SBPIPE_ATOMIC_MAX || capacity > SBPIPE_MAX_CAP) {
		pr_err("capacity=%u out of range [%u..%u]\n",
		       capacity, SBPIPE_ATOMIC_MAX, SBPIPE_MAX_CAP);
		return -EINVAL;
	}

	ret = alloc_chrdev_region(&sbpipe_first, 0, SBPIPE_NR_DEVS, DRIVER_NAME);
	if (ret < 0)
		return ret;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	sbpipe_class = class_create(DRIVER_NAME);
#else
	sbpipe_class = class_create(THIS_MODULE, DRIVER_NAME);
#endif
	if (IS_ERR(sbpipe_class)) {
		ret = PTR_ERR(sbpipe_class);
		goto err_region;
	}
	sbpipe_class->devnode = sbpipe_devnode;

	for (i = 0; i < SBPIPE_NR_DEVS; i++) {
		ret = sbpipe_setup_one(&sbpipe_devs[i], i);
		if (ret)
			goto err_devs;  /* thiết bị i chưa được tạo (đã tự dọn) */
	}

#if defined(SBPIPE_BUG_NOLOCK)
	pr_warn("intentionally broken build: no locking\n");
#elif defined(SBPIPE_BUG_SLEEP_LOCKED)
	pr_warn("intentionally broken build: read() sleeps holding the lock\n");
#endif
	pr_info("loaded: %d devices, major=%u, capacity=%u bytes\n",
		SBPIPE_NR_DEVS, MAJOR(sbpipe_first), capacity);
	return 0;

err_devs:
	while (--i >= 0)                /* chỉ hủy các thiết bị đã tạo thành công */
		sbpipe_teardown_one(&sbpipe_devs[i]);
	class_destroy(sbpipe_class);
err_region:
	unregister_chrdev_region(sbpipe_first, SBPIPE_NR_DEVS);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i;

	for (i = SBPIPE_NR_DEVS - 1; i >= 0; i--)
		sbpipe_teardown_one(&sbpipe_devs[i]);
	class_destroy(sbpipe_class);
	unregister_chrdev_region(sbpipe_first, SBPIPE_NR_DEVS);
	pr_info("unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("LDD student");
MODULE_DESCRIPTION("sbpipe: pipe-like character device with ring buffer, wait queues and poll");
