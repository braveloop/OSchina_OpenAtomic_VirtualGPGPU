// SPDX-License-Identifier: GPL-2.0
/* Acknowledge only the currently booted and fully initialized slot. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "slot.h"

int main(int argc, char **argv)
{
    struct tgpu_meta pair[2], next;
    int fd, index;

    if (argc != 3)
        return 1;
    fd = open("/dev/nvme0n1p15", O_RDWR | O_SYNC);
    if (fd < 0 || read(fd, pair, sizeof(pair)) != sizeof(pair))
        return 1;
    index = tgpu_latest(pair);
    if (index < 0 || pair[index].active != strtoul(argv[1], NULL, 10) ||
        pair[index].version != strtoul(argv[2], NULL, 10))
        return 1;
    next = pair[index];
    next.slot[next.active].successful_boot = 1;
    next.slot[next.active].bootable = 1;
    next.sequence++;
    next.checksum = tgpu_checksum(&next);
    if (pwrite(fd, &next, sizeof(next), (1 - index) * 512) != sizeof(next) || fsync(fd))
        return 1;
    close(fd);
    printf("TGPU: OS slot %c confirmed\n", 'A' + next.active);
    return 0;
}
