#ifndef GPGPU_DEVICE_INTRINSICS_HPP
#define GPGPU_DEVICE_INTRINSICS_HPP

namespace gpgpu::device {

using u32 = unsigned int;
using i32 = int;

static_assert(sizeof(u32) == 4, "RV32 device word must be 32 bits");

template <typename T>
inline volatile T *ptr(u32 address)
{
    return reinterpret_cast<volatile T *>(address);
}

inline u32 load_u32(u32 address) { return *ptr<u32>(address); }
inline void store_u32(u32 address, u32 value) { *ptr<u32>(address) = value; }
inline float load_f32(u32 address) { return *ptr<float>(address); }
inline void store_f32(u32 address, float value) { *ptr<float>(address) = value; }

inline u32 hart_id()
{
    u32 value;
    asm volatile("csrr %0, mhartid" : "=r"(value));
    return value;
}

inline u32 lane_id() { return hart_id() & 31U; }
inline u32 block_id() { return hart_id() >> 13; }

template <unsigned Mask>
inline float shuffle_xor(float value)
{
    float result;
    static_assert(Mask == 1 || Mask == 2 || Mask == 4 || Mask == 8 ||
                  Mask == 16, "unsupported shuffle mask");
    if constexpr (Mask == 1) {
        asm volatile(".insn r 0x0b, 0, 0, %0, %1, x1"
                     : "=f"(result) : "f"(value));
    } else if constexpr (Mask == 2) {
        asm volatile(".insn r 0x0b, 0, 0, %0, %1, x2"
                     : "=f"(result) : "f"(value));
    } else if constexpr (Mask == 4) {
        asm volatile(".insn r 0x0b, 0, 0, %0, %1, x4"
                     : "=f"(result) : "f"(value));
    } else if constexpr (Mask == 8) {
        asm volatile(".insn r 0x0b, 0, 0, %0, %1, x8"
                     : "=f"(result) : "f"(value));
    } else {
        asm volatile(".insn r 0x0b, 0, 0, %0, %1, x16"
                     : "=f"(result) : "f"(value));
    }
    return result;
}

inline float vexp(float value)
{
    float result;
    asm volatile(".insn r 0x53, 0, 0x7c, %0, %1, x0"
                 : "=f"(result) : "f"(value));
    return result;
}

inline float from_bits(u32 value)
{
    float result;
    asm volatile("fmv.w.x %0, %1" : "=f"(result) : "r"(value));
    return result;
}

inline u32 to_bits(float value)
{
    u32 result;
    asm volatile("fmv.x.w %0, %1" : "=r"(result) : "f"(value));
    return result;
}

inline float maximum(float left, float right)
{
    float result;
    asm volatile("fmax.s %0, %1, %2"
                 : "=f"(result) : "f"(left), "f"(right));
    return result;
}

inline float square_root(float value)
{
    float result;
    asm volatile("fsqrt.s %0, %1" : "=f"(result) : "f"(value));
    return result;
}

inline float fused_multiply_add(float a, float b, float c)
{
    float result;
    asm volatile("fmadd.s %0, %1, %2, %3"
                 : "=f"(result) : "f"(a), "f"(b), "f"(c));
    return result;
}

[[noreturn]] inline void finish()
{
    asm volatile("ebreak");
    __builtin_unreachable();
}

} // namespace gpgpu::device

#endif
