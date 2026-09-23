#include "device_intrinsics.hpp"

using namespace gpgpu::device;

extern "C" [[noreturn]] void _start(u32 args)
{
    const u32 a = load_u32(args);
    const u32 b = load_u32(args + 4);
    const u32 c = load_u32(args + 8);
    const u32 count = load_u32(args + 12) / 32;
    const u32 lane = lane_id();

    for (u32 iteration = 0; iteration < count; ++iteration) {
        const u32 offset = (iteration * 32 + lane) * 4;
        store_f32(c + offset, load_f32(a + offset) * load_f32(b + offset));
    }
    finish();
}
