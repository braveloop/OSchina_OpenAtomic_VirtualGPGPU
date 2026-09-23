#include "device_intrinsics.hpp"

using namespace gpgpu::device;

extern "C" [[noreturn]] void _start(u32 args)
{
    const float value = load_f32(args);
    const u32 output = load_u32(args + 4);

    store_f32(output, vexp(value));
    finish();
}
