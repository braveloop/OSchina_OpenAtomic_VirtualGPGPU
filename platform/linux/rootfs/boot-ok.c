// SPDX-License-Identifier: GPL-2.0
/* Acknowledge only the currently booted and fully initialized slot. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "slot.h"

/* Reject a stale acknowledgement even when slot and OS version match. */
static int matches(const char *s, unsigned int expected)
{
    char *end;
    unsigned long value = strtoul(s, &end, 10);
    return *s >= '0' && *s <= '9' && !*end && value == expected;
}

int main(int argc, char **argv)
{
    struct tgpu_meta pair[2], next;
    int fd, index;

    if (argc != 4)
        return 1;
    fd = open("/dev/nvme0n1p15", O_RDWR | O_SYNC);
    if (fd < 0 || read(fd, pair, sizeof(pair)) != sizeof(pair))
        return 1;
    index = tgpu_latest(pair);
    if (index < 0 || !matches(argv[1], pair[index].active) ||
        !matches(argv[2], pair[index].version) ||
        !matches(argv[3], pair[index].sequence))
        return 1;
    next = pair[index];
    next.slot[next.active].successful_boot = 1;
    next.slot[next.active].bootable = 1;
    next.pending[next.active] = 0;
    next.sequence++;
    next.checksum = tgpu_checksum(&next);
    if (pwrite(fd, &next, sizeof(next), (1 - index) * 512) != sizeof(next) || fsync(fd))
        return 1;
    close(fd);
    printf("TGPU: OS slot %c confirmed\n", 'A' + next.active);
    return 0;
}
