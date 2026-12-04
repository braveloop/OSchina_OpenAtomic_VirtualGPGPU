#ifndef RVOS_PLATFORM_H
#define RVOS_PLATFORM_H
#include <rvos/device.h>

/* An OF node is firmware data; a platform device is a registered bus object. */
typedef struct device_node {
    const void *dtb;
    int node;
} DeviceNode;
typedef struct platform_device {
    struct device dev;
    DeviceNode of_node;
} PlatformDevice;
typedef struct of_device_id { const char *compatible; } PlatformId;
typedef struct platform_driver {
    struct device_driver driver;
    const PlatformId *of_match_table;
    int (*probe)(const PlatformDevice *device);
} PlatformDriver;

int of_platform_populate(void);
int platform_driver_register(const PlatformDriver *driver);
int platform_ioremap(const PlatformDevice *device,
                     unsigned long *base, unsigned long *size);
void platform_iounmap(unsigned long base, unsigned long size);
const PlatformId *of_match_device(const PlatformId *matches,
                                  const PlatformDevice *device);
int platform_device_bound_phandle(unsigned int phandle);
int platform_bound_count(const char *compatible);
int platform_probe_error_count(void);
int of_get_u32(const DeviceNode *node, const char *name,
               unsigned int *value);
int of_get_cells(const DeviceNode *node, const char *name,
                 unsigned int *values, unsigned int capacity);
int of_find_phandle(const DeviceNode *node, unsigned int phandle,
                    DeviceNode *out);
int of_parent(const DeviceNode *node, DeviceNode *out);
int of_find_node(const char *path, DeviceNode *out);
unsigned int of_phandle(const DeviceNode *node);
#endif
