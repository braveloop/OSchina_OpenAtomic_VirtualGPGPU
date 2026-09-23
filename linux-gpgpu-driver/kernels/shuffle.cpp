#include "device_intrinsics.hpp"

using namespace gpgpu::device;

extern "C" [[noreturn]] void _start(u32 args)
{
    const u32 input = load_u32(args);
    const u32 output = load_u32(args + 4);
    const u32 lane = lane_id();
    float sum = load_f32(input + lane * 4);

    sum += shuffle_xor<1>(sum);
    sum += shuffle_xor<2>(sum);
    sum += shuffle_xor<4>(sum);
    sum += shuffle_xor<8>(sum);
    sum += shuffle_xor<16>(sum);
    store_f32(output + lane * 4, sum);
    finish();
}
