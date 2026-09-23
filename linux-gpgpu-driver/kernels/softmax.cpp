#include "device_intrinsics.hpp"

using namespace gpgpu::device;

extern "C" [[noreturn]] void _start(u32 args)
{
    const u32 input = load_u32(args);
    const u32 output = load_u32(args + 4);
    const u32 lane_offset = lane_id() * 28 * 4;
    float row_max = from_bits(0xFF800000U);

    for (u32 index = 0; index < 28; ++index) {
        row_max = maximum(row_max, load_f32(input + lane_offset + index * 4));
    }
    row_max = maximum(row_max, shuffle_xor<1>(row_max));
    row_max = maximum(row_max, shuffle_xor<2>(row_max));
    row_max = maximum(row_max, shuffle_xor<4>(row_max));
    row_max = maximum(row_max, shuffle_xor<8>(row_max));
    row_max = maximum(row_max, shuffle_xor<16>(row_max));

    float sum = 0.0F;
    for (u32 index = 0; index < 28; ++index) {
        sum += vexp(load_f32(input + lane_offset + index * 4) - row_max);
    }
    sum += shuffle_xor<1>(sum);
    sum += shuffle_xor<2>(sum);
    sum += shuffle_xor<4>(sum);
    sum += shuffle_xor<8>(sum);
    sum += shuffle_xor<16>(sum);

    for (u32 index = 0; index < 28; ++index) {
        const u32 offset = lane_offset + index * 4;
        store_f32(output + offset,
                  vexp(load_f32(input + offset) - row_max) / sum);
    }
    finish();
}
