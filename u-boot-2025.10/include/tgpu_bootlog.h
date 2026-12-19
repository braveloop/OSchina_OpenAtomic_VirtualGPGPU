/* SPDX-License-Identifier: GPL-2.0 */
#ifndef TGPU_BOOTLOG_H
#define TGPU_BOOTLOG_H

/* The virtual board exposes the lifecycle word in the read-only OTP. */
#ifdef CONFIG_CMD_TGPU_BOOT
#include <asm/io.h>
#include <stdio.h>
#define tgpu_boot_log(level, tag, fmt, ...)                          \
	do {                                                         \
		if (readl((void *)0x10101004UL) == 1)                  \
			printf("[" level "] [" tag "] " fmt "\n",      \
			       ##__VA_ARGS__);                         \
	} while (0)
#else
#define tgpu_boot_log(level, tag, fmt, ...) do { } while (0)
#endif
#define tgpu_dbg(tag, fmt, ...) tgpu_boot_log("DEBUG", tag, fmt, ##__VA_ARGS__)
#define tgpu_trace(tag, fmt, ...) tgpu_boot_log("TRACE", tag, fmt, ##__VA_ARGS__)
#endif
