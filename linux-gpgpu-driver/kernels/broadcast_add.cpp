#include "device_intrinsics.hpp"

using namespace gpgpu::device;

extern "C" [[noreturn]] void _start(u32 args)
{
    const u32 input = load_u32(args);
    const u32 output = load_u32(args + 4);
    const u32 bias = load_u32(args + 8);
    const u32 rows = load_u32(args + 12);
    const u32 columns = load_u32(args + 16);
    const u32 index = block_id() * 32 + lane_id();

    if (index < rows * columns) {
        const u32 column = static_cast<u32>(static_cast<i32>(index) %
                                            static_cast<i32>(columns));
        store_f32(output + index * 4,
                  load_f32(input + index * 4) + load_f32(bias + column * 4));
    }
    finish();
}
