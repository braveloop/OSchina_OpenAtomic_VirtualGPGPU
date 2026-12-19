// SPDX-License-Identifier: GPL-2.0
/* M-mode early firmware for virt. The ROM exposes a checked copy of one
 * signed manifest entry at a time. No secondary hart leaves ROM on error. */
__attribute__((section(".entry")))
int se_main(unsigned long base, volatile unsigned *ready,
            int (*load)(unsigned long, unsigned), void (*log)(const char *))
{
    volatile unsigned long *ram = (void *)0x86400000UL;
    int (*pm)(volatile unsigned *, unsigned) = (void *)0x86300000UL;
    for (int i = 0; i < 256; i++)
        ram[i] = 0x5a5a5a5aUL ^ i;
    for (int i = 0; i < 256; i++)
        if (ram[i] != (0x5a5a5a5aUL ^ i)) {
            log("TGPU SE: RAM check failed\r\n");
            return 0;
        }
    log("TGPU SE: RAM check passed\r\n");
    if (!load(base, 1))
        return 0;
    asm volatile("fence.i" ::: "memory");
    if (!pm(ready, 0)) {
        log("TGPU PM: hart gate not closed\r\n");
        return 0;
    }
    log("TGPU PM: hart gate closed\r\n");
    if (!load(base, 2) || !load(base, 3) || !load(base, 4) || !load(base, 5))
        return 0;
    log("TGPU SE: verified PBL, firmware and SPL DT\r\n");
    return pm(ready, 1);
}
