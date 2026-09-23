#include "device_intrinsics.hpp"

using namespace gpgpu::device;

extern "C" [[noreturn]] void _start(u32 args)
{
    const u32 values = load_u32(args);
    const u32 sincos = load_u32(args + 4);
    const u32 head_count = load_u32(args + 8);
    const u32 head_dimension = load_u32(args + 12);
    const u32 token_position = load_u32(args + 16);
    const u32 lane = lane_id();
    const u32 pair_offset = lane * 4;
    const u32 table_address = sincos + token_position * head_dimension * 4 +
                              lane * 8;
    const float cosine = load_f32(table_address);
    const float sine = load_f32(table_address + 4);
    const u32 high_offset = (head_dimension / 2) * 4;

    for (u32 head = 0; head < head_count; ++head) {
        const u32 address = values + head * head_dimension * 4 + pair_offset;
        const float low = load_f32(address);
        const float high = load_f32(address + high_offset);
        store_f32(address, low * cosine - high * sine);
        store_f32(address + high_offset,
                  fused_multiply_add(low, sine, high * cosine));
    }
    finish();
}
