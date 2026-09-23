#include "device_intrinsics.hpp"

using namespace gpgpu::device;

extern "C" [[noreturn]] void _start(u32 args)
{
    const u32 scores = load_u32(args);
    const u32 probabilities = load_u32(args + 4);
    const u32 lane = lane_id();
    const u32 row_offset = block_id() * 16 * 4;
    const bool real_lane = lane < 16;
    const u32 address = scores + row_offset + lane * 4;
    float row_max = real_lane ? load_f32(address) : from_bits(0xFF800000U);

    row_max = maximum(row_max, shuffle_xor<1>(row_max));
    row_max = maximum(row_max, shuffle_xor<2>(row_max));
    row_max = maximum(row_max, shuffle_xor<4>(row_max));
    row_max = maximum(row_max, shuffle_xor<8>(row_max));
    row_max = maximum(row_max, shuffle_xor<16>(row_max));
    const float exponential = real_lane ? vexp(load_f32(address) - row_max)
                                        : 0.0F;
    float sum = exponential;
    sum += shuffle_xor<1>(sum);
    sum += shuffle_xor<2>(sum);
    sum += shuffle_xor<4>(sum);
    sum += shuffle_xor<8>(sum);
    sum += shuffle_xor<16>(sum);
    if (real_lane) {
        store_f32(probabilities + row_offset + lane * 4, exponential / sum);
    }
    finish();
}
