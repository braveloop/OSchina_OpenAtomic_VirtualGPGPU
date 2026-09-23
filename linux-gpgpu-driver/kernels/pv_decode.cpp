#include "device_intrinsics.hpp"

using namespace gpgpu::device;

extern "C" [[noreturn]] void _start(u32 args)
{
    const u32 probabilities = load_u32(args);
    const u32 value_cache = load_u32(args + 4);
    const u32 output = load_u32(args + 8);
    const u32 current_position = load_u32(args + 12);
    const u32 max_sequence = load_u32(args + 16);
    const u32 head_dimension = load_u32(args + 20);
    const u32 queries_per_key = load_u32(args + 24);
    const u32 lane = lane_id();
    const u32 query_head = block_id();
    const u32 key_head = static_cast<u32>(static_cast<i32>(query_head) /
                                          static_cast<i32>(queries_per_key));
    const u32 sequence = current_position + 1;
    const u32 chunks = head_dimension / 32;
    const u32 probability_row = probabilities + query_head * max_sequence * 4;
    const u32 value_table = value_cache +
                            key_head * max_sequence * head_dimension * 4;
    const u32 output_row = output + query_head * head_dimension * 4;

    for (u32 chunk = 0; chunk < chunks; ++chunk) {
        const u32 k = chunk * 32 + lane;
        if (k < head_dimension) {
            float accumulator = 0.0F;
            for (u32 position = 0; position < sequence; ++position) {
                accumulator += load_f32(probability_row + position * 4) *
                               load_f32(value_table +
                                        (position * head_dimension + k) * 4);
            }
            store_f32(output_row + k * 4, accumulator);
        }
    }
    finish();
}
