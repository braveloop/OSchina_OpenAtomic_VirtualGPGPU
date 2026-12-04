#ifndef RVOS_DEVICE_H
#define RVOS_DEVICE_H

/* Builtin, fixed-topology driver core. Registration and probe results differ. */
struct device;
struct device_driver;
struct bus_type {
    const char *name;
    int (*match)(const struct device *, const struct device_driver *);
    int (*probe)(struct device *, const struct device_driver *);
};
struct device {
    const struct bus_type *bus;
    const struct device_driver *driver;
    int probe_error;
    int registered;
};
struct device_driver {
    const char *name;
};

int device_register(struct device *dev);
int driver_register(const struct device_driver *driver,
                    const struct bus_type *bus);
int device_is_bound(const struct device *dev);
#endif
