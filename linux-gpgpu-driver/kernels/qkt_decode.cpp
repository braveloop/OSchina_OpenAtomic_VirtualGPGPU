#include "device_intrinsics.hpp"

using namespace gpgpu::device;

extern "C" [[noreturn]] void _start(u32 args)
{
    const u32 query = load_u32(args);
    const u32 key_cache = load_u32(args + 4);
    const u32 scores = load_u32(args + 8);
    const u32 current_position = load_u32(args + 12);
    const u32 max_sequence = load_u32(args + 16);
    const u32 head_dimension = load_u32(args + 20);
    const u32 queries_per_key = load_u32(args + 24);
    const float scale = from_bits(load_u32(args + 28));
    const u32 query_head = block_id();
    const u32 key_head = static_cast<u32>(static_cast<i32>(query_head) /
                                          static_cast<i32>(queries_per_key));
    const u32 sequence = current_position + 1;
    const u32 query_row = query + query_head * head_dimension * 4;
    const u32 score_row = scores + query_head * max_sequence * 4;
    const u32 key_table = key_cache +
                          key_head * max_sequence * head_dimension * 4;

    for (u32 position = lane_id(); position < sequence; position += 32) {
        float accumulator = 0.0F;
        const u32 key_row = key_table + position * head_dimension * 4;
        for (u32 k = 0; k < head_dimension; ++k) {
            accumulator = fused_multiply_add(load_f32(key_row + k * 4),
                                             load_f32(query_row + k * 4),
                                             accumulator);
        }
        store_f32(score_row + position * 4, accumulator * scale);
    }
    finish();
}
