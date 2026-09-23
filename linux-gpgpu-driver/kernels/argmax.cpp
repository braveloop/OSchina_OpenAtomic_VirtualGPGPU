#include "device_intrinsics.hpp"

using namespace gpgpu::device;

template <unsigned Mask>
static inline void reduce(float &best_value, u32 &best_index)
{
    const float partner_value = shuffle_xor<Mask>(best_value);
    const u32 partner_index =
        to_bits(shuffle_xor<Mask>(from_bits(best_index)));
    const u32 take = static_cast<u32>(partner_value > best_value) |
                     (static_cast<u32>(partner_value == best_value) &
                      static_cast<u32>(partner_index < best_index));
    const u32 select_mask = 0U - take;
    const u32 best_bits = to_bits(best_value);
    const u32 partner_bits = to_bits(partner_value);

    best_value = from_bits((best_bits & ~select_mask) |
                           (partner_bits & select_mask));
    best_index = (best_index & ~select_mask) |
                 (partner_index & select_mask);
}

extern "C" [[noreturn]] void _start(u32 args)
{
    const u32 logits = load_u32(args);
    const u32 count = load_u32(args + 4);
    const u32 output = load_u32(args + 8);
    const u32 debug = load_u32(args + 12);
    const u32 lane = lane_id();
    float best_value = from_bits(0xFF800000U);
    u32 best_index = 0x7F7FFFFFU;

    for (u32 index = lane; index < count; index += 32) {
        const float value = load_f32(logits + index * 4);
        if (value > best_value) {
            best_value = value;
            best_index = index;
        }
    }
    store_u32(debug + lane * 32, best_index);
    reduce<16>(best_value, best_index);
    store_u32(debug + lane * 32 + 4, best_index);
    reduce<8>(best_value, best_index);
    store_u32(debug + lane * 32 + 8, best_index);
    reduce<4>(best_value, best_index);
    store_u32(debug + lane * 32 + 12, best_index);
    reduce<2>(best_value, best_index);
    store_u32(debug + lane * 32 + 16, best_index);
    reduce<1>(best_value, best_index);
    store_u32(debug + lane * 32 + 20, best_index);
    store_u32(debug + lane * 32 + 24, best_index);
    if (lane == 0) {
        store_u32(output, best_index);
    }
    finish();
}
