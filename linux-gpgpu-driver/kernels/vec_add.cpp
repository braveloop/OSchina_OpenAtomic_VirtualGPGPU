#include "device_intrinsics.hpp"

using namespace gpgpu::device;

extern "C" [[noreturn]] void _start(u32 args)
{
    const u32 a = load_u32(args);
    const u32 b = load_u32(args + 4);
    const u32 c = load_u32(args + 8);
    const u32 offset = lane_id() * 4;

    store_u32(c + offset, load_u32(a + offset) + load_u32(b + offset));
    finish();
}
