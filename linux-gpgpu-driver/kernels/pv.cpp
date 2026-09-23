#include "device_intrinsics.hpp"

using namespace gpgpu::device;

extern "C" [[noreturn]] void _start(u32 args)
{
    const u32 probabilities = load_u32(args);
    const u32 values = load_u32(args + 4);
    const u32 output = load_u32(args + 8);
    const u32 lane = lane_id();
    const u32 row = lane >> 1;
    const u32 column_base = (lane & 1U) * 32;

    for (u32 local_column = 0; local_column < 32; ++local_column) {
        float accumulator = 0.0F;
        for (u32 j = 0; j < 16; ++j) {
            accumulator = fused_multiply_add(
                load_f32(probabilities + (row * 16 + j) * 4),
                load_f32(values + (j * 64 + column_base + local_column) * 4),
                accumulator);
        }
        store_f32(output + (row * 64 + column_base + local_column) * 4,
                  accumulator);
    }
    finish();
}
