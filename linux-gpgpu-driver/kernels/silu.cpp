#include "device_intrinsics.hpp"

using namespace gpgpu::device;

extern "C" [[noreturn]] void _start(u32 args)
{
    const u32 input = load_u32(args);
    const u32 output = load_u32(args + 4);
    const u32 count = load_u32(args + 8);
    const u32 index = block_id() * 32 + lane_id();

    if (index < count) {
        const float value = load_f32(input + index * 4);
        store_f32(output + index * 4,
                  value * (1.0F / (1.0F + vexp(-value))));
    }
    finish();
}
