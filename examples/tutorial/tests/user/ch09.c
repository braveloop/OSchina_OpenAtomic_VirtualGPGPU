/* Historical user-level observation fixture, not an S09 implementation. */
#include "tutorial.h"
#include <rvos/tgpu_runtime_api.h>

int tutorial_lesson_09(void)
{
    enum { WIDTH = 13, HEIGHT = 4, HOST_PITCH = 19, DEVICE_PITCH = 23 };
    u8 *source = 0;
    u8 destination[HOST_PITCH * HEIGHT];
    void *device = 0;
    tgpuStream_t stream = 0;
    int destination_registered = 0;
    int result = -1;

    if (tgpuSetDevice(0) != tgpuSuccess ||
        tgpuStreamCreate(&stream) != tgpuSuccess ||
        tgpuMallocHost(&source, sizeof(destination)) != tgpuSuccess ||
        tgpuMalloc(&device, DEVICE_PITCH * HEIGHT) != tgpuSuccess)
        goto done;
    for (u32 row = 0; row < HEIGHT; row++) {
        for (u32 column = 0; column < HOST_PITCH; column++) {
            source[row * HOST_PITCH + column] = column < WIDTH
                ? (u8)(row * 32 + column + 1) : 0xa5;
            destination[row * HOST_PITCH + column] = 0xcc;
        }
    }
    if (tgpuHostRegister(destination, sizeof(destination), 0) != tgpuSuccess)
        goto done;
    destination_registered = 1;
    if (tgpuMemcpy2DAsync(device, DEVICE_PITCH, source, HOST_PITCH,
                          WIDTH, HEIGHT, tgpuMemcpyHostToDevice,
                          stream) != tgpuSuccess ||
        tgpuMemcpy2DAsync(destination, HOST_PITCH, device, DEVICE_PITCH,
                          WIDTH, HEIGHT, tgpuMemcpyDeviceToHost,
                          stream) != tgpuSuccess ||
        tgpuStreamSynchronize(stream) != tgpuSuccess)
        goto done;
    for (u32 row = 0; row < HEIGHT; row++)
        for (u32 column = 0; column < HOST_PITCH; column++) {
            u8 expected = column < WIDTH
                ? (u8)(row * 32 + column + 1) : 0xcc;
            if (destination[row * HOST_PITCH + column] != expected)
                goto done;
        }
    result = 0;
done:
    if (stream && tgpuStreamSynchronize(stream) != tgpuSuccess)
        result = -1;
    if (destination_registered &&
        tgpuHostUnregister(destination) != tgpuSuccess)
        result = -1;
    if (device && tgpuFree(device) != tgpuSuccess)
        result = -1;
    if (source && tgpuFreeHost(source) != tgpuSuccess)
        result = -1;
    if (stream && tgpuStreamDestroy(stream) != tgpuSuccess)
        result = -1;
    return result;
}
