# SPDX-License-Identifier: GPL-2.0+
#
# Copyright (C) 2018, Bin Meng <bmeng.cn@gmail.com>

obj-y	+= qemu-riscv.o

ifndef CONFIG_SPL_BUILD
obj-$(CONFIG_CMD_TGPU_BOOT) += tgpu_boot.o tgpu_storage.o
CFLAGS_tgpu_boot.o += -I$(srctree)/../platform/boot/include
CFLAGS_tgpu_storage.o += -I$(srctree)/../platform/boot/include
endif
