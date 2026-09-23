#include "device_intrinsics.hpp"

using namespace gpgpu::device;

extern "C" [[noreturn]] void _start(u32 args)
{
    const u32 a = load_u32(args);
    const u32 b = load_u32(args + 4);
    const u32 c = load_u32(args + 8);
    const u32 rows = load_u32(args + 12);
    const u32 inner = load_u32(args + 16);
    const u32 columns = load_u32(args + 20);
    const u32 index = block_id() * 32 + lane_id();

    if (index < rows * columns) {
        const u32 row = static_cast<u32>(static_cast<i32>(index) /
                                         static_cast<i32>(columns));
        const u32 column = static_cast<u32>(static_cast<i32>(index) %
                                            static_cast<i32>(columns));
        float accumulator = 0.0F;
        for (u32 k = 0; k < inner; ++k) {
            accumulator = fused_multiply_add(
                load_f32(a + (row * inner + k) * 4),
                load_f32(b + (k * columns + column) * 4), accumulator);
        }
        store_f32(c + index * 4, accumulator);
    }
    finish();
}
