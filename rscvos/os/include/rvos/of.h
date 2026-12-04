#ifndef RVOS_OF_H
#define RVOS_OF_H
#include <rvos/platform.h>

/* OF parser boundary: libfdt types stay inside of.c. */
int of_open(const void *dtb);
int of_next_device(int previous, DeviceNode *out);
int of_device_compatible(const DeviceNode *device, const char *compatible);

#endif
