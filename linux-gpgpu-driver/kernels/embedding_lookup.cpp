#include "device_intrinsics.hpp"

using namespace gpgpu::device;

extern "C" [[noreturn]] void _start(u32 args)
{
    const u32 table = load_u32(args);
    const u32 token_buffer = load_u32(args + 4);
    const u32 output = load_u32(args + 8);
    const u32 dimension = load_u32(args + 12);
    const u32 elements_per_lane = load_u32(args + 16);
    const u32 row = table + load_u32(token_buffer) * dimension * 4;
    const u32 lane = lane_id();

    for (u32 k = 0; k < elements_per_lane; ++k) {
        const u32 offset = (k * 32 + lane) * 4;
        store_u32(output + offset, load_u32(row + offset));
    }
    finish();
}
