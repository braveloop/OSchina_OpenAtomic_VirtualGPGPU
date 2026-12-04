#include <rvos/os.h>
#include <rvos/device.h>

#define CORE_MAX_DEVICES 384U
#define CORE_MAX_DRIVERS 16U
struct registered_driver {
    const struct device_driver *driver;
    const struct bus_type *bus;
};
static struct device *devices[CORE_MAX_DEVICES];
static struct registered_driver drivers[CORE_MAX_DRIVERS];
static unsigned int device_count, driver_count;

static void bind(struct device *dev, const struct device_driver *driver,
                 const struct bus_type *bus)
{
    if (dev->driver || !bus->match(dev, driver))
        return;
    dev->probe_error = bus->probe(dev, driver);
    if (dev->probe_error)
        printk("%s probe failed driver=%s status=%d\n", bus->name,
               driver->name, dev->probe_error);
    else
        dev->driver = driver;
}

int device_register(struct device *dev)
{
    if (!dev || !dev->bus || !dev->bus->match || !dev->bus->probe ||
        dev->registered || device_count == CORE_MAX_DEVICES)
        return -1;
    dev->registered = 1;
    devices[device_count++] = dev;
    for (unsigned int i = 0; i < driver_count && !dev->driver; i++)
        if (drivers[i].bus == dev->bus)
            bind(dev, drivers[i].driver, dev->bus);
    return 0;
}

int driver_register(const struct device_driver *driver,
                    const struct bus_type *bus)
{
    if (!driver || !driver->name || !bus || !bus->match || !bus->probe ||
        driver_count == CORE_MAX_DRIVERS)
        return -1;
    for (unsigned int i = 0; i < driver_count; i++)
        if (drivers[i].driver == driver)
            return -1;
    drivers[driver_count++] = (struct registered_driver){driver, bus};
    for (unsigned int i = 0; i < device_count; i++)
        if (devices[i]->bus == bus)
            bind(devices[i], driver, bus);
    return 0;
}

int device_is_bound(const struct device *dev)
{
    return dev && dev->driver;
}
