#include "device_intrinsics.hpp"

using namespace gpgpu::device;

extern "C" [[noreturn]] void _start(u32 args)
{
    const u32 even_output = load_u32(args);
    const u32 odd_output = load_u32(args + 4);
    const u32 lane = lane_id();
    const u32 output = (lane & 1U) ? odd_output : even_output;

    store_u32(output + lane * 4, (lane & 1U) ? 0xBBBBU : 0xAAAAU);
    finish();
}
