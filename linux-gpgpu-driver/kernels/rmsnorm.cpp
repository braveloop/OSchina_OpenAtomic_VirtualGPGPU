#include "device_intrinsics.hpp"

using namespace gpgpu::device;

extern "C" [[noreturn]] void _start(u32 args)
{
    const u32 input = load_u32(args);
    const u32 output = load_u32(args + 4);
    const u32 weight = load_u32(args + 8);
    const float inverse_dimension = load_f32(args + 16);
    const float epsilon = load_f32(args + 20);
    const u32 lane_offset = lane_id() * 28 * 4;
    float square_sum = 0.0F;

    for (u32 index = 0; index < 28; ++index) {
        const float value = load_f32(input + lane_offset + index * 4);
        square_sum += value * value;
    }
    square_sum += shuffle_xor<1>(square_sum);
    square_sum += shuffle_xor<2>(square_sum);
    square_sum += shuffle_xor<4>(square_sum);
    square_sum += shuffle_xor<8>(square_sum);
    square_sum += shuffle_xor<16>(square_sum);
    const float scale = 1.0F /
                        square_root(square_sum * inverse_dimension + epsilon);
    for (u32 index = 0; index < 28; ++index) {
        const u32 offset = lane_offset + index * 4;
        store_f32(output + offset,
                  load_f32(input + offset) * scale * load_f32(weight + offset));
    }
    finish();
}
