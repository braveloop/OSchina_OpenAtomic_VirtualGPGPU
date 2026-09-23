#include "device_intrinsics.hpp"

using namespace gpgpu::device;

extern "C" [[noreturn]] void _start(u32 args)
{
    const u32 a = load_u32(args);
    const u32 b = load_u32(args + 4);
    const u32 c = load_u32(args + 8);
    const u32 offset = lane_id() * 4;

    store_f32(c + offset, fused_multiply_add(load_f32(a + offset),
                                             load_f32(b + offset),
                                             load_f32(c + offset)));
    store_u32(a, c);
    store_u32(a + 4, c + offset);
    store_u32(a + 8, args);
    finish();
}
