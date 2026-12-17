# sbpipe – character device hoạt động như pipe (Bài tập lớn LDD 2026–2027)

`sbpipe` phát triển từ driver `simplebuf` (Lab 5): hai thiết bị `/dev/sbpipe0`, `/dev/sbpipe1`,
mỗi thiết bị có ring buffer riêng (`capacity` byte, mặc định 4096), mutex riêng và wait queue riêng.
Hỗ trợ đọc/ghi chặn và không chặn (`O_NONBLOCK`), `poll()`, `stream_open()` (lseek → `ESPIPE`),
ghi nguyên khối với `write()` ≤ 64 byte.

## Cấu trúc thư mục

| Tệp | Nội dung |
|---|---|
| `sbpipe.c` | mã nguồn driver |
| `Makefile` | biên dịch module, chương trình test, các mutant |
| `tests/sbpipe_test.c` | test chức năng T01–T14 (C, pthreads) |
| `tests/sbpipe_stress.c` | stress test nhiều luồng, dữ liệu tự kiểm chứng (T17) |
| `run_tests.sh` | **một script chạy toàn bộ bộ test**, mã thoát 0 khi tất cả đạt |
| `mutation_test.sh` | chạy bộ test trên driver cố ý sai, chứng minh test bắt được lỗi |

## Yêu cầu

- Máy ảo Ubuntu x86-64 (kernel 7.0) có **ít nhất 2 vCPU** (khuyến nghị 4).
- `sudo apt install build-essential linux-headers-$(uname -r)`

## Biên dịch

```sh
make                 # sbpipe.ko + tests/sbpipe_test + tests/sbpipe_stress
make mutants         # (tùy chọn) mutants/sbpipe_nolock.ko, mutants/sbpipe_sleeplocked.ko
```

Mã nguồn phải biên dịch không có cảnh báo; có thể kiểm tra thêm bằng `make module W=1`.

## Nạp module và thử nhanh

```sh
sudo insmod sbpipe.ko                 # hoặc: sudo insmod sbpipe.ko capacity=8192
ls -l /dev/sbpipe*                    # crw-rw-rw- ... 2 node, cùng major
cat /sys/class/sbpipe/sbpipe0/dev     # M:0
cat /proc/devices | grep sbpipe

cat /dev/sbpipe0 &                    # reader ngủ chờ dữ liệu
echo "xin chao" > /dev/sbpipe0        # reader in "xin chao", rồi nhận EOF khi writer đóng
sudo rmmod sbpipe
```

## Chạy bộ test

```sh
sudo ./run_tests.sh                   # toàn bộ T01–T18, stress 60 giây
echo $?                               # 0 = tất cả đạt
STRESS_SECONDS=10 sudo -E ./run_tests.sh   # chạy nhanh khi đang phát triển
sudo ./mutation_test.sh               # mong đợi: cả hai mutant đều bị phát hiện
```

Log được lưu trong `logs/test_run_<thời_gian>.log`, `logs/dmesg_<thời_gian>.log`,
`logs/stress{0,1}_<thời_gian>.log` (dùng cho phần Phụ lục của báo cáo).
`run_tests.sh` tự nạp/gỡ module, ghi dấu mốc vào `/dev/kmsg` trước mỗi test và đánh
một test là KHÔNG ĐẠT nếu dmesg có Oops/BUG/WARNING/lockdep/KASAN trong lúc test đó chạy.

## Dọn dẹp

```sh
make clean
```
