# Makefile - dự án sbpipe (bài tập lớn LDD)
#
#   make                 biên dịch module sbpipe.ko và chương trình test
#   make BUG=nolock      biên dịch biến thể lỗi cố ý: bỏ lock
#   make BUG=sleeplocked biên dịch biến thể lỗi cố ý: read() ngủ khi giữ lock
#   make mutants         tạo mutants/sbpipe_nolock.ko, mutants/sbpipe_sleeplocked.ko
#                        rồi biên dịch lại bản đúng
#   sudo ./run_tests.sh  chạy toàn bộ bộ test (mã thoát 0 = tất cả đạt)
#   make clean

ifneq ($(KERNELRELEASE),)
# ---- Phần Kbuild đọc ----
obj-m := sbpipe.o

ifeq ($(BUG),nolock)
ccflags-y += -DSBPIPE_BUG_NOLOCK
endif
ifeq ($(BUG),sleeplocked)
ccflags-y += -DSBPIPE_BUG_SLEEP_LOCKED
endif

else
# ---- Phần người dùng gọi ----
KDIR        ?= /lib/modules/$(shell uname -r)/build
PWD         := $(shell pwd)
USER_CFLAGS ?= -O2 -Wall -Wextra
TESTS       := tests/sbpipe_test tests/sbpipe_stress

.PHONY: all module tests mutants clean load unload test

all: module tests

module:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

tests: $(TESTS)

tests/%: tests/%.c
	$(CC) $(USER_CFLAGS) -pthread -o $@ $<

mutants:
	mkdir -p mutants
	$(MAKE) -C $(KDIR) M=$(PWD) BUG=nolock modules
	cp sbpipe.ko mutants/sbpipe_nolock.ko
	$(MAKE) -C $(KDIR) M=$(PWD) BUG=sleeplocked modules
	cp sbpipe.ko mutants/sbpipe_sleeplocked.ko
	$(MAKE) -C $(KDIR) M=$(PWD) modules

load:
	sudo insmod ./sbpipe.ko

unload:
	sudo rmmod sbpipe

test: all
	sudo ./run_tests.sh

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	rm -f $(TESTS)
	rm -rf mutants
endif
