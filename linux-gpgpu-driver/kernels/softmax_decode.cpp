#include "device_intrinsics.hpp"

using namespace gpgpu::device;

extern "C" [[noreturn]] void _start(u32 args)
{
    const u32 scores = load_u32(args);
    const u32 current_position = load_u32(args + 4);
    const u32 max_sequence = load_u32(args + 8);
    const u32 lane = lane_id();
    const u32 query_head = block_id();
    const u32 sequence = current_position + 1;
    const u32 row = scores + query_head * max_sequence * 4;
    const u32 iterations = lane < sequence ? (sequence - lane + 31) / 32 : 0;
    float row_max = from_bits(0xFF800000U);

    for (u32 index = 0; index < iterations; ++index) {
        row_max = maximum(row_max, load_f32(row + (lane + index * 32) * 4));
    }
    row_max = maximum(row_max, shuffle_xor<1>(row_max));
    row_max = maximum(row_max, shuffle_xor<2>(row_max));
    row_max = maximum(row_max, shuffle_xor<4>(row_max));
    row_max = maximum(row_max, shuffle_xor<8>(row_max));
    row_max = maximum(row_max, shuffle_xor<16>(row_max));

    float sum = 0.0F;
    for (u32 index = 0; index < iterations; ++index) {
        const u32 address = row + (lane + index * 32) * 4;
        const float value = vexp(load_f32(address) - row_max);
        store_f32(address, value);
        sum += value;
    }
    sum += shuffle_xor<1>(sum);
    sum += shuffle_xor<2>(sum);
    sum += shuffle_xor<4>(sum);
    sum += shuffle_xor<8>(sum);
    sum += shuffle_xor<16>(sum);
    for (u32 index = 0; index < iterations; ++index) {
        const u32 address = row + (lane + index * 32) * 4;
        store_f32(address, load_f32(address) / sum);
    }
    finish();
}
