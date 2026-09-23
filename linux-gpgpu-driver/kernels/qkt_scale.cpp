#include "device_intrinsics.hpp"

using namespace gpgpu::device;

extern "C" [[noreturn]] void _start(u32 args)
{
    const u32 query = load_u32(args);
    const u32 key = load_u32(args + 4);
    const u32 scores = load_u32(args + 8);
    const float scale = from_bits(load_u32(args + 12));
    const u32 lane = lane_id();
    const u32 query_row = lane >> 1;
    const u32 key_row_base = (lane & 1U) * 8;

    for (u32 local_row = 0; local_row < 8; ++local_row) {
        float accumulator = 0.0F;
        for (u32 k = 0; k < 64; ++k) {
            accumulator = fused_multiply_add(
                load_f32(query + (query_row * 64 + k) * 4),
                load_f32(key + ((key_row_base + local_row) * 64 + k) * 4),
                accumulator);
        }
        store_f32(scores + (lane * 8 + local_row) * 4,
                  accumulator * scale);
    }
    finish();
}
