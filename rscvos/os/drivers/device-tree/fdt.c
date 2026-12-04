#include <libfdt.h>
#include <rvos/of.h>

#define RVOS_DTB_LIMIT 0x80000U
static unsigned long dtb_storage[RVOS_DTB_LIMIT / sizeof(unsigned long)];
static const void *owned_dtb;

static int valid(const DeviceNode *device)
{
    return device && owned_dtb && device->dtb == owned_dtb &&
           device->node >= 0;
}

static int enabled(int node)
{
    for (; node >= 0; node = fdt_parent_offset(owned_dtb, node)) {
        int len;
        const char *status = fdt_getprop(owned_dtb, node, "status", &len);
        if (status && !((len == 5 && !memcmp(status, "okay", 5)) ||
                        (len == 3 && !memcmp(status, "ok", 3))))
            return 0;
    }
    return 1;
}

int of_open(const void *dtb)
{
    if (owned_dtb || !dtb || fdt_check_header(dtb))
        return -1;
    unsigned int size = fdt_totalsize(dtb);
    if (size < sizeof(struct fdt_header) || size > RVOS_DTB_LIMIT ||
        fdt_check_full(dtb, RVOS_DTB_LIMIT))
        return -1;
    memcpy(dtb_storage, dtb, size);
    if (fdt_check_full(dtb_storage, RVOS_DTB_LIMIT))
        return -1;
    owned_dtb = dtb_storage;
    return 0;
}

int of_next_device(int previous, DeviceNode *out)
{
    if (!owned_dtb || !out)
        return -1;
    int node = previous;
    for (;;) {
        node = fdt_next_node(owned_dtb, node, 0);
        if (node < 0)
            return -1;
        int len;
        if (enabled(node) && fdt_getprop(owned_dtb, node,
                                         "compatible", &len) && len > 0) {
            out->dtb = owned_dtb;
            out->node = node;
            return node;
        }
    }
}

int of_device_compatible(const DeviceNode *device,
                         const char *compatible)
{
    if (!valid(device) || !compatible)
        return 0;
    int len;
    const char *p = fdt_getprop(owned_dtb, device->node,
                                "compatible", &len);
    if (!p || len <= 0)
        return 0;
    while (len > 0) {
        size_t n = strnlen(p, len);
        if (n == (size_t)len)
            return 0;
        if (!strcmp(p, compatible))
            return 1;
        p += n + 1;
        len -= n + 1;
    }
    return 0;
}

int of_get_cells(const DeviceNode *device, const char *name,
                 unsigned int *values, unsigned int capacity)
{
    if (!valid(device) || !name || (!values && capacity))
        return -1;
    int len;
    const fdt32_t *p = fdt_getprop(owned_dtb, device->node, name, &len);
    if (!p || len < 0 || len % 4 || (unsigned int)(len / 4) > capacity)
        return -1;
    for (int i = 0; i < len / 4; i++)
        values[i] = fdt32_to_cpu(p[i]);
    return len / 4;
}

int of_get_u32(const DeviceNode *device, const char *name,
               unsigned int *value)
{
    return value && of_get_cells(device, name, value, 1) == 1 ? 0 : -1;
}

int of_find_phandle(const DeviceNode *device, unsigned int phandle,
                    DeviceNode *out)
{
    if (!valid(device) || !out || !phandle)
        return -1;
    int node = fdt_node_offset_by_phandle(owned_dtb, phandle);
    if (node < 0 || !enabled(node))
        return -1;
    out->dtb = owned_dtb;
    out->node = node;
    return 0;
}

int of_parent(const DeviceNode *device, DeviceNode *out)
{
    if (!valid(device) || !out)
        return -1;
    int node = fdt_parent_offset(owned_dtb, device->node);
    if (node < 0)
        return -1;
    out->dtb = owned_dtb;
    out->node = node;
    return 0;
}

int of_find_node(const char *path, DeviceNode *out)
{
    if (!owned_dtb || !path || !out)
        return -1;
    int node = fdt_path_offset(owned_dtb, path);
    if (node < 0 || !enabled(node))
        return -1;
    out->dtb = owned_dtb;
    out->node = node;
    return 0;
}

unsigned int of_phandle(const DeviceNode *device)
{
    return valid(device) ? fdt_get_phandle(owned_dtb, device->node) : 0;
}
