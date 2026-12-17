# Hướng dẫn triển khai & kiểm thử `sbpipe` trên WSL + QEMU (Linux Kernel 5.15.163)

Tài liệu này tổng hợp các lưu ý tương thích và lộ trình triển khai, kiểm thử dự án `sbpipe` trên môi trường thực hành **WSL (biên dịch)** + **QEMU (Linux Kernel 5.15.163+)**.

---

## 1. Các điểm cần chỉnh để tương thích Linux Kernel 5.15.163

Bộ mã nguồn `sbpipe/sbpipe.c` mặc định được viết cho **Kernel 7.0**. Khi biên dịch trên WSL với cây mã nguồn nhân `~/linux-5.15.163`, cần bổ sung 3 điểm tương thích bằng `#if LINUX_VERSION_CODE` (giúp mã nguồn biên dịch sạch trên **cả 5.15.163 lẫn 6.x/7.0**):

1. **Bổ sung header** (đầu file `sbpipe/sbpipe.c`, gần `#include <linux/slab.h>`):
   ```c
   #include <linux/version.h>
   #include <linux/mm.h>    /* trên 5.15, kvzalloc/kvfree nằm trong mm.h */
   ```

2. **Sửa chữ ký hàm `sbpipe_devnode()`** (`sbpipe/sbpipe.c`, dòng ~325):
   Kernel `< 6.2` không có từ khóa `const` ở tham số `struct device *dev`:
   ```c
   #if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 2, 0)
   static char *sbpipe_devnode(const struct device *dev, umode_t *mode)
   #else
   static char *sbpipe_devnode(struct device *dev, umode_t *mode)
   #endif
   ```

3. **Sửa lời gọi `class_create()`** (`sbpipe/sbpipe.c`, dòng ~395):
   Kernel `< 6.4` yêu cầu 2 tham số (`THIS_MODULE, DRIVER_NAME`):
   ```c
   #if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
   sbpipe_class = class_create(DRIVER_NAME);
   #else
   sbpipe_class = class_create(THIS_MODULE, DRIVER_NAME);
   #endif
   ```

---

## 2. Lộ trình triển khai & kiểm thử (WSL → QEMU)

### Giai đoạn 1: Copy mã nguồn sang WSL và biên dịch

```sh
# 1. Copy thư mục sbpipe vào WSL
mkdir -p ~/FinalProject
cp -r "/mnt/c/Users/minht/OneDrive/Máy tính/Study/LTDKTB/Final project/sbpipe" ~/FinalProject/
cd ~/FinalProject/sbpipe

# 2. Chuẩn hóa line-ending (tránh lỗi \r khi copy từ Windows) và cấp quyền chạy
sed -i 's/\r$//' run_tests.sh mutation_test.sh
chmod +x run_tests.sh mutation_test.sh

# 3. Biên dịch module bản chuẩn + 2 mutant với cây nhân 5.15.163
make KDIR=$HOME/linux-5.15.163 mutants

# 4. Biên dịch tĩnh (-static) các chương trình test để tránh lỗi lệch glibc trên QEMU
make USER_CFLAGS="-O2 -Wall -Wextra -static" tests
```

> **Lưu ý:** Nếu WSL báo thiếu thư viện tĩnh khi biên dịch với `-static`, cài `sudo apt install libc6-dev` hoặc biên dịch trực tiếp `make tests` trên máy ảo QEMU (nếu QEMU có sẵn `gcc`).

---

### Giai đoạn 2: Khởi động QEMU (≥ 2 vCPU) và truyền file qua `scp`

1. Đảm bảo lệnh khởi động QEMU có tham số **`-smp 2`** hoặc **`-smp 4`** (khuyến nghị `4`). Nếu chỉ có 1 vCPU, các lỗi race condition ở stress test và mutant `nolock` rất khó xuất hiện.
2. Truyền toàn bộ thư mục `sbpipe` (gồm `sbpipe.ko`, `tests/`, `mutants/`, `run_tests.sh`, `mutation_test.sh`) từ WSL sang QEMU:
   ```sh
   scp -P <PORT_QEMU> -r ~/FinalProject/sbpipe student@<IP_QEMU>:~/
   ```

---

### Giai đoạn 3: Kiểm thử thủ công trên QEMU (lấy bằng chứng cơ bản)

SSH vào máy ảo QEMU và chạy:

```sh
cd ~/sbpipe
uname -r && nproc          # Xác nhận kernel 5.15.163+ và số vCPU >= 2

# 1. Nạp module và kiểm tra đồng nhất 3 vị trí (/dev, /sys/class, /proc/devices)
sudo insmod ./sbpipe.ko
ls -l /dev/sbpipe*
cat /sys/class/sbpipe/sbpipe0/dev /sys/class/sbpipe/sbpipe1/dev
cat /proc/devices | grep sbpipe
dmesg | tail -n 5

# 2. Thử nghiệm hành vi pipe cơ bản
cat /dev/sbpipe0 &
echo "xin chao sbpipe" > /dev/sbpipe0

# 3. Gỡ module sạch trước khi chạy bộ test tự động
sudo rmmod sbpipe
```

---

### Giai đoạn 4: Chạy bộ test tự động (`T01`–`T18`)

```sh
# Chạy nháp nhanh (stress 10 giây)
STRESS_SECONDS=10 sudo -E ./run_tests.sh

# Chạy bản chính thức (stress 60 giây) để lấy log báo cáo
sudo ./run_tests.sh
echo $?    # Kỳ vọng: 0 (18/18 ĐẠT)
```

Log tự động được lưu trong `~/sbpipe/logs/`:
- `test_run_<timestamp>.log`
- `dmesg_<timestamp>.log`
- `stress0_<timestamp>.log`, `stress1_<timestamp>.log`

---

### Giai đoạn 5: Chạy Mutation Testing (chứng minh bộ test bắt được lỗi thật)

```sh
# Chạy nhanh (10s) hoặc chuẩn (60s)
STRESS_SECONDS=10 sudo -E ./mutation_test.sh
# hoặc:
sudo ./mutation_test.sh
echo $?    # Kỳ vọng: 0 (cả 2 mutant nolock và sleeplocked đều bị phát hiện)
```

Log của từng mutant được lưu tại `~/sbpipe/logs/mutant_nolock/` và `~/sbpipe/logs/mutant_sleeplocked/`.

---

### Giai đoạn 6: Lấy log từ QEMU về WSL/Windows để làm báo cáo

Từ terminal WSL:

```sh
scp -P <PORT_QEMU> -r student@<IP_QEMU>:~/sbpipe/logs ~/FinalProject/sbpipe/
```
