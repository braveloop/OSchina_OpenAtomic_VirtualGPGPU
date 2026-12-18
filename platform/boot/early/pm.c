// SPDX-License-Identifier: GPL-2.0
/* virt has no PMIC. Model the boot-time release of secondary harts. */
__attribute__((section(".entry")))
int pm_main(volatile unsigned *ready, unsigned release)
{
    if (*ready || release > 1)
        return 0;
    if (release) {
        asm volatile("fence rw, rw" ::: "memory");
        *ready = 1;
    }
    return 1;
}
